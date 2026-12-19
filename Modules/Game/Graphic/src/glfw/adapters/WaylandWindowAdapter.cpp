#include "graphic/glfw/window/adapters/WaylandWindowAdapter.h"
#include "config/AppConfig.h"
#include "event/core/EventBus.h"
#include "event/ui/UpdateDragAreaEvent.h"
#include "graphic/glfw/GLFWHeader.h"
#include "graphic/glfw/window/adapters/IWindowFrameAdapter.h"
#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "mmm-xdg-shell.h"

#define GLFW_EXPOSE_NATIVE_WAYLAND
#include <GLFW/glfw3native.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

// GLFW #2874 尚未进入正式头文件。仅引用公开扩展入口，不读取 GLFW 私有结构。
// 旧库或仅包含 X11 的构建没有这些符号，弱引用使其仍能使用标准窗框。
extern "C" GLFWAPI xdg_toplevel* glfwGetWaylandToplevel(GLFWwindow*)
    __attribute__((weak));
#pragma weak glfwGetWaylandDisplay
#pragma weak glfwGetWaylandWindow

namespace MMM::Graphic
{
namespace
{
/// @brief 将业务方向映射到协议定义的边角编号。
/// @details xdg-shell 的角点编码不遵循本地枚举顺序，不能直接转换整数。
/// @param edge 按下时确定的逻辑边角，不随拖动过程重新计算。
/// @return 合成器用来固定相对边的协议值，未知方向不设置锚点。
constexpr xdg_toplevel_resize_edge protocolEdge(WindowFrameResizeEdge edge)
{
    using enum WindowFrameResizeEdge;
    switch ( edge ) {
    case TopLeft: return XDG_TOPLEVEL_RESIZE_EDGE_TOP_LEFT;
    case Top: return XDG_TOPLEVEL_RESIZE_EDGE_TOP;
    case TopRight: return XDG_TOPLEVEL_RESIZE_EDGE_TOP_RIGHT;
    case Right: return XDG_TOPLEVEL_RESIZE_EDGE_RIGHT;
    case BottomRight: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT;
    case Bottom: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM;
    case BottomLeft: return XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_LEFT;
    case Left: return XDG_TOPLEVEL_RESIZE_EDGE_LEFT;
    }
    return XDG_TOPLEVEL_RESIZE_EDGE_NONE;
}

/// @brief 借用 GLFW 表面，在自绘窗框上发起合成器管理的交互式移动和缩放。
/// @details GLFW 按键回调没有协议序列号。为同一座席申请独立的指针观察者，
/// 使表面、按下坐标和序列号来自同一事件流，不依赖两个回调的先后顺序。
/// 不设置指针图像、不重复投递业务输入，事件派发继续由 GLFW 负责。
/// @note 表面失焦、左键释放以及设备拔除均会终止尚未开始的手势。
/// 已交给合成器的手势由服务端结束，应用只负责复位本地按键队列。
/// @warning 监听器与 GLFW 共用默认事件队列，必须在窗口线程上创建和析构。
/// 不能另外调用 wl_display_dispatch 抢先消费 GLFW 等待的事件。
class WaylandWindowAdapter final : public IWindowFrameAdapter
{
public:
    /// @brief 注册异步协议监听和标题栏快照订阅。
    /// @param window 正式窗口，生命周期覆盖本对象。
    /// @param surface 主窗口客户区，其他表面的输入不参与窗框命中。
    /// @param registry 独立的注册表代理，与 GLFW 共用显示连接。
    WaylandWindowAdapter(GLFWwindow* window, wl_surface* surface,
                         wl_registry* registry)
        : m_window(window), m_surface(surface), m_registry(registry)
    {
        // 不主动 roundtrip，初始设备通告随下一次窗口轮询送达。
        // Wayland 保存监听器表的地址，使用静态存储避免构造返回后悬空。
        // 通过 data 关联本实例，同一个表可用于重建后的窗口。
        static constexpr wl_registry_listener LISTENER{ onGlobal, onRemove };
        wl_registry_add_listener(m_registry, &LISTENER, this);
        // 每帧覆盖最近的允许区与遮挡区，仅按下时进行命中判断。
        m_subscription =
            Event::EventBus::instance().subscribe<Event::UpdateDragAreaEvent>(
                [this](const Event::UpdateDragAreaEvent& event) {
                    m_areas   = event.areas;
                    m_blocked = event.blockedAreas;
                });
    }

    /// @brief 窗口销毁前撤销订阅，按输入设备依赖顺序释放协议代理。
    ~WaylandWindowAdapter() override
    {
        // 退出期间后端可能已拆除，不应在析构中重新投递输入。
        m_requested = false;
        m_subscription.reset();
        releaseSeat();
        wl_registry_destroy(m_registry);
    }

    /// @brief 使用左键按下时保存的序列号启动标题栏移动。
    /// @return 请求已发送时为真。合成器仍可拒绝已过期或不允许的移动。
    /// @details 移动过程中窗口的绝对位置对客户端不可见，不能用本地坐标
    /// 模拟逐帧移动，也不能按惯性偏移改写上一次保存的项目布局。
    /// @warning 指针移动热路径，仅在越过拖动阈值时调用一次，不等待响应。
    bool requestMove() override
    {
        if ( !m_press ) return false;
        // 隐藏后重映射可能重建顶层角色，不能跨手势缓存原生指针。
        auto* top = glfwGetWaylandToplevel(m_window);
        if ( top ) xdg_toplevel_move(top, m_seat, m_press->serial);
        m_press.reset();
        m_requested = top != nullptr;
        return m_requested;
    }

    /// @brief 让合成器锚定对边，左侧或上侧拖动时无需设置全局坐标。
    /// @param edge 当前按下位置对应的边或角。
    /// @return 成功发起请求时为真，最终大小由窗口配置事件给出。
    /// @warning 只从带有原生序列号的按下事件调用，不提前重建交换链。
    bool requestResize(WindowFrameResizeEdge edge) override
    {
        if ( !m_press ) return false;
        // 缩放请求与 GLFW 自身的 configure 事件使用同一个顶层角色。
        // 不向 wl_surface 再次分配 xdg_surface，否则合成器会断开连接。
        auto* top = glfwGetWaylandToplevel(m_window);
        if ( top )
            xdg_toplevel_resize(
                top, m_seat, m_press->serial, protocolEdge(edge));
        // 一次按下只能发起一项请求，避免同一序列号再用于移动。
        m_press.reset();
        m_requested = top != nullptr;
        return m_requested;
    }

    /// @brief 在业务事件总线前拦截边角按下，标题栏点击仍交给双击检测。
    /// @warning 输入热路径，协议请求由原生指针监听发出，此处不重复发送。
    /// @details GLFW 回调与独立指针事件属于两条通知路径。
    /// 这里不能以 m_press 判断命中，另一条路径可能还未收到原生事件，
    /// 也可能已经完成请求并消费了序列号。
    bool handleClientMouseButton(int button, int action, double x,
                                 double y) override
    {
        return button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_PRESS &&
               m_pointer && resizeEdge(x, y).has_value();
    }

    /// @brief 保留 GLFW 的光标反馈，使用带序列号的独立事件流识别拖动。
    /// @warning 每次指针移动调用，不轮询显示连接。
    bool handleClientCursorPos(double, double) override { return false; }

    /// @brief 失焦时丢弃尚未越过阈值的按下，防止切回窗口时误拖。
    void handleClientFocusChange(bool focused) override
    {
        if ( !focused ) m_press.reset();
    }

    /// @brief 允许 UI 在边缘显示与缩放方向一致的光标。
    /// @warning 每帧查询，使用最近一次设备能力通知，不主动刷新座席。
    [[nodiscard]] bool supportsClientFrameRequests() const override
    {
        return m_pointer != nullptr;
    }

    /// @brief 无装饰窗口使用 MMM 的边框和内阴影。
    /// @warning 每帧查询。即使鼠标暂时拔出，边框也要继续绘制。
    [[nodiscard]] bool usesClientFrameOverlay() const override { return true; }

    /// @brief 窗框由主视口绘制，不改写 GLFW 表面输入区域。
    void refreshFrameShape() override {}

private:
    /// @brief 一次尚未交给合成器的左键按下。
    struct Press {
        uint32_t serial;  ///< 原始按钮事件编号，不能用进入事件的编号代替。
        double   x, y;    ///< 表面逻辑坐标下的拖动起点。
    };

    /// @brief 匹配主视口的缩放光标热区，角点优先于单边。
    /// @warning 仅在按下时执行，不查询合成器或读取全局坐标。
    /// @param x 指针相对主表面左边缘的逻辑距离。
    /// @param y 指针相对主表面顶部的逻辑距离。
    /// @return 非缩放区域返回空值，调用方可继续测试标题栏。
    std::optional<WindowFrameResizeEdge> resizeEdge(double x, double y) const
    {
        // 最大化后边缘留给菜单和窗口按钮。
        if ( glfwGetWindowAttrib(m_window, GLFW_MAXIMIZED) ) return {};
        int w{}, h{};
        glfwGetWindowSize(m_window, &w, &h);
        // 隐式指针抓取允许报告负坐标；表面外不能启动新的缩放。
        // 使用客户区大小，避免重复应用 framebuffer 的整数缩放。
        if ( x < 0 || y < 0 || x >= w || y >= h ) return {};
        // 与 MainDockSpaceUI::resolveNativeFrameHit 保持相同的逻辑像素宽度。
        const auto scale =
            Config::AppConfig::instance().getWindowContentScale();
        const float border = std::max(4.0f, std::floor(7.0f * scale));
        const bool  top = y <= border, bottom = y >= h - border;
        // 水平方向先命中时仍检查纵向分量，确保左上角和右上角
        // 优先于标题栏的菜单与关闭按钮。
        using enum WindowFrameResizeEdge;
        if ( x <= border ) return top ? TopLeft : bottom ? BottomLeft : Left;
        if ( x >= w - border )
            return top ? TopRight : bottom ? BottomRight : Right;
        if ( top ) return Top;
        if ( bottom ) return Bottom;
        return {};
    }

    /// @brief 按下时检查菜单栏当前有效拖拽片段，浮窗遮挡优先。
    /// @warning 每次左键按下只检查 UI 已发布的矩形，不遍历 ImGui 窗口树。
    /// @return 首帧尚无快照或交互点被覆盖时返回假。
    bool draggable() const
    {
        // 负宽度来自小窗口布局重叠，不能将其反转为额外热区。
        const auto hit = [this](const Event::DragArea& area) {
            return m_x >= area.x && m_x < area.x + area.w && m_y >= area.y &&
                   m_y < area.y + area.h;
        };
        // 重叠区可能同时落入多个允许片段；任一遮挡都应否决整个请求。
        return std::ranges::none_of(m_blocked, hit) &&
               std::ranges::any_of(m_areas, hit);
    }

    /// @brief 绑定第一个座席，只协商本适配器使用的基础指针事件。
    /// @param name 注册表的全局对象编号，用于匹配后续撤销通告。
    /// @param version 服务端支持的最高版本，旧合成器不可超版本绑定。
    /// @details 指针从第三版提供 release，支持热插拔时显式回收服务端资源。
    /// 无需第五版的滚动帧事件，避免为未使用的能力安装额外回调。
    static void onGlobal(void* data, wl_registry* registry, uint32_t name,
                         const char* interface, uint32_t version)
    {
        auto& self = *static_cast<WaylandWindowAdapter*>(data);
        if ( self.m_seat ||
             std::strcmp(interface, wl_seat_interface.name) != 0 )
            return;
        // 注册表可能同时通告多个座席。只为一个座席保留手势状态，
        // 避免将来自不同用户设备的序列号混用于同一次请求。
        self.m_seat = static_cast<wl_seat*>(wl_registry_bind(
            registry, name, &wl_seat_interface, std::min(version, 3u)));
        if ( !self.m_seat ) return;
        self.m_seatName = name;
        // 设备名可变，始终按编号匹配。第二版开始仍需接收名称通知。
        static constexpr wl_seat_listener LISTENER{
            onCapabilities, [](void*, wl_seat*, const char*) {}
        };
        wl_seat_add_listener(self.m_seat, &LISTENER, data);
    }

    /// @brief 仅在当前座席被移除时释放关联设备，等待后续重新通告。
    static void onRemove(void* data, wl_registry*, uint32_t name)
    {
        auto& self = *static_cast<WaylandWindowAdapter*>(data);
        if ( self.m_seat && self.m_seatName == name ) self.releaseSeat();
    }

    /// @brief 设备热插拔时只在指针能力变化的边沿创建或释放观察者。
    /// @param caps 当前完整能力集合，键盘或触摸变化也会产生通知。
    /// @details 必须先收到指针能力再申请指针，不能假定设备始终可用。
    static void onCapabilities(void* data, wl_seat* seat, uint32_t caps)
    {
        auto& self = *static_cast<WaylandWindowAdapter*>(data);
        if ( !(caps & WL_SEAT_CAPABILITY_POINTER) ) {
            self.releasePointer();
            return;
        }
        // 重复申请会收到多份相同按下，导致对同一窗口发起多个交互。
        if ( self.m_pointer ) return;
        self.m_pointer = wl_seat_get_pointer(seat);
        // 与代理同寿命的静态回调表，未协商的扩展事件留空。
        static constexpr auto LISTENER = [] {
            wl_pointer_listener listener{};
            listener.enter  = onEnter;
            listener.leave  = onLeave;
            listener.motion = onMotion;
            listener.button = onButton;
            // 滚轮由 GLFW 转换为业务事件，本观察者不重复处理。
            listener.axis =
                [](void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) {};
            return listener;
        }();
        if ( self.m_pointer )
            wl_pointer_add_listener(self.m_pointer, &LISTENER, data);
    }

    /// @brief 进入表面后即记录位置，首个点击前可能没有 motion。
    /// @param surface 事件目标，连接上的启动窗口和其他表面均不匹配。
    /// @warning 只保存客户区坐标。enter 序列号只能用于此时的指针操作，
    /// 不可替代后续用户按下时的按钮编号。
    static void onEnter(void* data, wl_pointer*, uint32_t, wl_surface* surface,
                        wl_fixed_t x, wl_fixed_t y)
    {
        auto& self = *static_cast<WaylandWindowAdapter*>(data);
        self.m_press.reset();
        self.m_inside = surface == self.m_surface;
        self.m_x      = wl_fixed_to_double(x);
        self.m_y      = wl_fixed_to_double(y);
    }

    /// @brief 合成器接管鼠标后，结束客户端已经收到的那次按下。
    /// @details KWin 发出 leave 后可能直接以 enter 结束操作，并不回送松开。
    /// 只清除拖动候选不能复位 ImGui 的按键队列，会吞掉下一次真实点击。
    /// @warning 仅在已请求系统交互的离开事件执行一次，不轮询输入设备。
    void finishGrab()
    {
        if ( !m_requested ) return;
        // 回调可能经 GLFW 后端转发给 NativeWindow，先清标记防止重复投递。
        m_requested = false;
        if ( !ImGui::GetCurrentContext() ||
             !ImGui::GetIO().BackendPlatformUserData )
            return;
        // 座席事件与 GLFW 的监听顺序不固定。先让鼠标离开客户区，
        // 避免把右上角缩放的松开误解释为关闭按钮点击。
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        // 经已安装的后端同步 ImGui 和应用事件总线，不合成系统输入。
        ImGui_ImplGlfw_MouseButtonCallback(
            m_window, GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
    }

    /// @brief 交互式操作接管指针时，合成器可能只发送离开事件。
    /// @warning 指针跨出表面时也会触发，普通离开不得合成鼠标松开。
    static void onLeave(void* data, wl_pointer*, uint32_t, wl_surface*)
    {
        auto& self    = *static_cast<WaylandWindowAdapter*>(data);
        self.m_inside = false;
        self.m_press.reset();
        self.finishGrab();
    }

    /// @brief 保存表面位置，越过拖动阈值后再从标题栏移动。
    /// @warning 高频指针事件仅更新标量，不能按帧轮询按钮或发送位置。
    static void onMotion(void* data, wl_pointer*, uint32_t, wl_fixed_t x,
                         wl_fixed_t y)
    {
        auto& self = *static_cast<WaylandWindowAdapter*>(data);
        if ( !self.m_inside ) return;
        self.m_x = wl_fixed_to_double(x);
        self.m_y = wl_fixed_to_double(y);
        if ( !self.m_press ) return;
        // 给单击和双击保留轻微抖动余量；协议接管后由合成器持续更新位置。
        // 两点都是 wl_fixed 转换后的逻辑坐标，用距离平方避免开方。
        // 原点始终取按下位置，慢速移动的多个短步也能累计越过阈值。
        const double dx = self.m_x - self.m_press->x;
        const double dy = self.m_y - self.m_press->y;
        if ( dx * dx + dy * dy >= 9.0 ) self.requestMove();
    }

    /// @brief 只使用当前主表面的左键按下序列号，边角优先于标题栏。
    /// @param serial 合成器用此序列号验证启动交互的用户动作。
    /// @param button 物理按键的 evdev 码，与 GLFW 鼠标枚举不能直接比较。
    /// @param state 区分按下和松开，右键事件不能打断左键的在途手势。
    /// @warning 仅处理主窗口输入，不阻塞等待下一次 configure。
    static void onButton(void* data, wl_pointer*, uint32_t serial, uint32_t,
                         uint32_t button, uint32_t state)
    {
        auto& self = *static_cast<WaylandWindowAdapter*>(data);
        if ( !self.m_inside || button != BTN_LEFT ) return;
        // 合成器拒绝交互时仍能收到真实松开，不再补发本地事件。
        self.m_requested = false;
        // 松开前未启动拖动视为普通点击，之后的悬浮不能再使用旧序列号。
        self.m_press.reset();
        if ( state != WL_POINTER_BUTTON_STATE_PRESSED ) return;
        // serial 是无符号循环计数，零也可能有效，使用可选对象表示缺席。
        self.m_press = Press{ serial, self.m_x, self.m_y };
        if ( auto edge = self.resizeEdge(self.m_x, self.m_y) )
            self.requestResize(*edge);
        else if ( !self.draggable() )
            self.m_press.reset();
    }

    /// @brief 设备移除时一并清除焦点和未提交手势。
    void releasePointer()
    {
        if ( !m_pointer ) return;
        // 设备被拔除时也可能缺少 leave。先回收在途手势，再释放代理。
        finishGrab();
        // 旧版座席没有 release 请求，仅销毁客户端代理，不能越版本调用。
        if ( wl_pointer_get_version(m_pointer) >=
             WL_POINTER_RELEASE_SINCE_VERSION )
            wl_pointer_release(m_pointer);
        else
            wl_pointer_destroy(m_pointer);
        m_pointer = nullptr;
        m_inside  = false;
        m_press.reset();
    }

    /// @brief 座席是指针设备的来源，先销毁子对象。
    void releaseSeat()
    {
        releasePointer();
        if ( m_seat ) wl_seat_destroy(m_seat);
        m_seat = nullptr;
    }

    /// @brief GLFW 持有的窗口和客户区表面，仅借用。
    GLFWwindow* m_window;
    /// @brief 仅用于与 enter 的表面身份比较，不能在此提交缓冲区。
    wl_surface* m_surface;
    /// @brief 独立的注册表和当前设备代理，均在窗口线程访问。
    wl_registry* m_registry;
    /// @brief 发起交互必须使用产生按键的同一座席。
    wl_seat* m_seat{};
    /// @brief 用于区分注册表撤销通告，不代表输入事件序列号。
    uint32_t m_seatName{};
    /// @brief 独立指针观察者，注销不影响 GLFW 对鼠标的监听。
    wl_pointer* m_pointer{};
    /// @brief 只跟踪主表面的指针位置。
    bool m_inside{};
    /// @brief button 不携带位置，只能使用最近的 enter 或 motion 坐标。
    double m_x{}, m_y{};
    /// @brief 仅在有效按下和释放、离开或提交之间存在。
    std::optional<Press> m_press;
    /// @brief 已发出交互请求，等待合成器接管指针或用户正常松开。
    /// @details 该阶段不再持有可重用的 serial，且与等待拖动阈值的状态互斥。
    bool m_requested{};
    /// @brief 标题栏快照和阻挡它的悬浮窗口区域。
    std::vector<Event::DragArea> m_areas, m_blocked;
    /// @brief 先注销事件监听，再销毁区域缓存。
    Event::ScopedSubscription<Event::UpdateDragAreaEvent> m_subscription;
};
}  // namespace

/// @brief 检测原生接口，允许同一代码兼容未合入扩展的 GLFW。
bool hasWaylandFrameSupport()
{
    return glfwGetWaylandDisplay && glfwGetWaylandWindow &&
           glfwGetWaylandToplevel;
}

/// @brief 只有正式主窗口可提供完整的顶层角色，启动窗口不安装观察者。
std::unique_ptr<IWindowFrameAdapter> createWaylandWindowAdapter(
    GLFWwindow* window)
{
    if ( !hasWaylandFrameSupport() || !glfwGetWaylandToplevel(window) )
        return {};
    auto* surface = glfwGetWaylandWindow(window);
    auto* display = glfwGetWaylandDisplay();
    if ( !surface || !display ) return {};
    // 先验证原生句柄再创建代理，失败返回时不遗留未托管的注册表。
    auto* registry = wl_display_get_registry(display);
    if ( !registry ) return {};
    return std::make_unique<WaylandWindowAdapter>(window, surface, registry);
}
}  // namespace MMM::Graphic
