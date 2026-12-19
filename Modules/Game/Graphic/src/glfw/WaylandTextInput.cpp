#include "graphic/glfw/GLFWHeader.h"
#include "graphic/window/PlatformTextInput.h"
#include "imgui.h"
#include "mmm-text-input-v3.h"

#define GLFW_EXPOSE_NATIVE_WAYLAND
#include <GLFW/glfw3native.h>
#include <wayland-client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

namespace MMM::Graphic
{
namespace
{
// 部分仅支持 X11 的 GLFW 构建不导出 Wayland 入口，即使系统有协议开发包。
// Linux 的弱引用允许这类构建继续链接；创建输入会话前再验证两个入口。
#pragma weak glfwGetWaylandDisplay
#pragma weak glfwGetWaylandWindow

/// @brief 将主视口的文本焦点和插入点同步给 Wayland 输入法。
/// @details GLFW 负责从默认事件队列分发协议回调。只借用其显示连接和表面，
/// 不再读取套接字，也不替换字符回调，未被输入法处理的按键仍经 GLFW 到达。
class WaylandTextInput final : public PlatformTextInput
{
public:
    /// @brief 异步获取 seat 和输入管理器，创建时不等待服务器往返。
    /// @param registry 接管当前连接的独立注册表代理。
    /// @param surface 只匹配主窗口，其他表面获取焦点时不接受文本。
    WaylandTextInput(wl_registry* registry, wl_surface* surface)
        : m_registry(registry), m_surface(surface)
    {
        // 注册表使用默认事件队列，初始全局对象与运行中热插拔走相同路径。
        static constexpr wl_registry_listener LISTENER{ onGlobal, onRemove };
        wl_registry_add_listener(m_registry, &LISTENER, this);
        // ImGui 将插入点变动合并到帧尾。保留后端原有的回调及其配套数据，
        // 使图形上下文先于窗口拆除时仍能恢复到安装前的状态。
        auto& platform                 = ImGui::GetPlatformIO();
        m_previousCallback             = platform.Platform_SetImeDataFn;
        m_previousData                 = platform.Platform_ImeUserData;
        platform.Platform_ImeUserData  = this;
        platform.Platform_SetImeDataFn = onIme;
    }

    /// @brief 按输入会话、协议全局对象、注册表的依赖顺序释放。
    ~WaylandTextInput() override
    {
        // 图形上下文先撤销本桥，再关闭 GLFW 后端和 ImGui。
        if ( ImGui::GetCurrentContext() ) {
            auto& platform = ImGui::GetPlatformIO();
            // 仅撤销自己持有的注册，不覆盖后续接管输入法的平台实现。
            if ( platform.Platform_ImeUserData == this ) {
                platform.Platform_SetImeDataFn = m_previousCallback;
                platform.Platform_ImeUserData  = m_previousData;
            }
        }
        releaseInput();
        if ( m_manager ) zwp_text_input_manager_v3_destroy(m_manager);
        if ( m_seat ) wl_seat_destroy(m_seat);
        wl_registry_destroy(m_registry);
    }

    /// @brief 在插入点显示尚未上屏的组词串，候选列表由输入法负责。
    /// @warning 每帧仅在组词期间绘制，不创建窗口或截获键盘焦点。
    void drawPreedit() const override
    {
        if ( m_preedit.empty() || !m_enabled ) return;
        // 预编辑内容不写入 InputText 缓冲区，取消组词无需模拟退格，
        // 也不会误触发搜索、校验或撤销历史更新。
        const auto* text     = m_preedit.c_str();
        const auto  size     = ImGui::CalcTextSize(text);
        const auto* viewport = ImGui::GetMainViewport();
        // 光标位置属于表面逻辑坐标；靠近右边界时向左收回，避免截断候选读音。
        const ImVec2 pos{
            viewport->Pos.x +
                std::min(float(m_x), std::max(0.0f, viewport->Size.x - size.x)),
            viewport->Pos.y + m_y
        };
        const ImVec2 end{ pos.x + size.x, pos.y + size.y };
        auto*        draw = ImGui::GetForegroundDrawList();
        // 用当前主题的底色遮住光标后的内容。下划线区分预编辑和已提交文本。
        draw->AddRectFilled(pos, end, ImGui::GetColorU32(ImGuiCol_FrameBg));
        draw->AddText(pos, ImGui::GetColorU32(ImGuiCol_Text), text);
        draw->AddLine(
            { pos.x, end.y }, end, ImGui::GetColorU32(ImGuiCol_TextLink));
    }

private:
    /// @brief 处理 ImGui 焦点或插入点变化；不由普通快捷键切换输入法。
    /// @param viewport 插入点所属视口，可能为空或已离开主窗口。
    /// @param data 帧尾快照，只在回调内有效，按需复制标量。
    /// @warning 每帧结束时可能调用。只提交状态变化，不阻塞或主动派发事件。
    static void onIme(ImGuiContext*, ImGuiViewport* viewport,
                      ImGuiPlatformImeData* data)
    {
        auto& self = *static_cast<WaylandTextInput*>(
            ImGui::GetPlatformIO().Platform_ImeUserData);
        // 失焦时 ImGui 的插入点可能是无效值，不对隐藏的坐标做整数转换。
        // 仅主表面完成了 text-input 绑定。其他视口的屏幕坐标
        // 不能直接解释为主表面坐标，也不应让主窗口继续接收上屏文字。
        self.m_wantsInput =
            data->WantVisible && viewport == ImGui::GetMainViewport();
        if ( self.m_wantsInput ) {
            // 与 GLFW 的客户区坐标一致，不能再次乘以 framebuffer 的 DPI 倍率。
            self.m_x      = int(std::floor(data->InputPos.x - viewport->Pos.x));
            self.m_y      = int(std::floor(data->InputPos.y - viewport->Pos.y));
            self.m_height = std::max(1, int(std::ceil(data->InputLineHeight)));
        }
        self.sync();
    }

    /// @brief 只有表面和文本框同时获得焦点才开启输入会话。
    /// @warning 仅在焦点和输入位置变化时发送协议请求，禁止等待服务端确认。
    void sync()
    {
        // 注册表获取、enter 和控件聚焦没有固定顺序。先缓存控件状态，
        // 只有对应主表面的 enter 到达后，协议才接受 enable 和光标位置。
        if ( !m_input || !m_entered ) return;
        if ( m_wantsInput ) {
            // 重复 enable 会重置正在进行的组词。仅光标变化时只更新候选框锚点。
            if ( !m_enabled ) zwp_text_input_v3_enable(m_input);
            zwp_text_input_v3_set_cursor_rectangle(
                m_input, m_x, m_y, 1, m_height);
        } else if ( m_enabled ) {
            // 切到画布时立即结束组词，确保普通按键重新交给编辑器快捷键。
            zwp_text_input_v3_disable(m_input);
            clearComposition();
        } else {
            return;
        }
        // v3 的 enable、disable 和光标矩形均为双缓冲状态。
        zwp_text_input_v3_commit(m_input);
        m_enabled = m_wantsInput;
    }

    /// @brief 绑定协议版本一的事件集，兼容后续增加事件的协议描述文件。
    /// @param name 注册表分配的全局对象编号，仅对当前连接有效。
    /// @param interface 由合成器通告的接口名，用协议描述符匹配。
    /// @details 使用固定的最低接口版本，避免本机生成器与运行环境不一致时
    /// 向旧版合成器请求它不支持的事件或请求。
    static void onGlobal(void* data, wl_registry* registry, uint32_t name,
                         const char* interface, uint32_t)
    {
        auto& self = *static_cast<WaylandTextInput*>(data);
        // 按第一个通告的座席建立会话，不接管 GLFW 自己的键盘对象。
        // 只需用 seat 标识输入目标，无需再向合成器申请键盘事件。
        if ( !self.m_seat &&
             std::strcmp(interface, wl_seat_interface.name) == 0 ) {
            self.m_seat = static_cast<wl_seat*>(
                wl_registry_bind(registry, name, &wl_seat_interface, 1));
            self.m_seatName = name;
        } else if ( !self.m_manager &&
                    std::strcmp(interface,
                                zwp_text_input_manager_v3_interface.name) ==
                        0 ) {
            self.m_manager =
                static_cast<zwp_text_input_manager_v3*>(wl_registry_bind(
                    registry, name, &zwp_text_input_manager_v3_interface, 1));
            self.m_managerName = name;
        } else {
            return;
        }
        // 注册表不保证全局对象的顺序，两个代理同时有效才创建输入会话。
        if ( !self.m_manager || !self.m_seat || self.m_input ) return;
        self.m_input = zwp_text_input_manager_v3_get_text_input(self.m_manager,
                                                                self.m_seat);
        if ( !self.m_input ) return;
        // libwayland 保留监听器指针，表必须覆盖会话寿命。
        // 所有会话共享不可变事件表，状态通过最后一个参数按实例区分。
        static constexpr auto LISTENER = [] {
            // 显式清零较新协议中的扩展回调；版本一不会派发这些事件。
            zwp_text_input_v3_listener listener{};
            listener.enter                   = onEnter;
            listener.leave                   = onLeave;
            listener.preedit_string          = onPreedit;
            listener.commit_string           = onCommit;
            listener.delete_surrounding_text = onDelete;
            listener.done                    = onDone;
            return listener;
        }();
        zwp_text_input_v3_add_listener(self.m_input, &LISTENER, &self);
    }

    /// @brief 将座席的键盘焦点与主窗口表面关联。
    /// @param surface 合成器当前聚焦的表面，可能是同一连接上的其他窗口。
    static void onEnter(void* data, zwp_text_input_v3*, wl_surface* surface)
    {
        auto& self = *static_cast<WaylandTextInput*>(data);
        // 恢复前台时控件可能仍处于编辑状态，ImGui 不一定重新报告坐标。
        self.m_entered = surface == self.m_surface;
        self.sync();
    }

    /// @brief 离开表面时丢弃未完成的批次，保留 ImGui 的控件焦点。
    static void onLeave(void* data, zwp_text_input_v3*, wl_surface*)
    {
        auto& self = *static_cast<WaylandTextInput*>(data);
        // leave 已使服务端的输入状态失效。此时不能发送 disable，
        // 下次 enter 需重新提交 enable 与光标位置。
        self.m_entered = false;
        self.m_enabled = false;
        self.clearComposition();
    }

    /// @brief 缓存输入法当前的完整组词串，直到同一批次结束才显示。
    /// @param text 可空的 UTF-8 字符串，空值表示撤销当前预编辑。
    /// @details 协议光标偏移是字节数。本层仅标记整段，不将其用作字符索引。
    static void onPreedit(void* data, zwp_text_input_v3*, const char* text,
                          int32_t, int32_t)
    {
        auto& self = *static_cast<WaylandTextInput*>(data);
        // 事件内存由 Wayland 管理，回调返回后不能保留原始指针。
        if ( self.m_enabled ) self.m_pendingPreedit = text ? text : "";
    }

    /// @brief 缓存待上屏文本，防止未完成的输入事务提前修改业务控件。
    /// @param text 输入法已确认的内容，可能包含多个 Unicode 码点。
    static void onCommit(void* data, zwp_text_input_v3*, const char* text)
    {
        auto& self = *static_cast<WaylandTextInput*>(data);
        // disable 之后仍可能有旧事件在队列中，不能让它们污染下个输入框。
        if ( self.m_enabled && text ) self.m_pendingCommit += text;
    }

    /// @brief 不提供 surrounding_text，因此没有可由输入法删除的上下文。
    /// @details ImGui 输入队列不能按 UTF-8 字节范围删除。模拟退格会误删
    /// 选区或多字节字符，保留空回调以安全接收此类协议事件。
    static void onDelete(void*, zwp_text_input_v3*, uint32_t, uint32_t) {}

    /// @brief 在事务边界投递已确认字符并替换前景中的预编辑串。
    /// @details 光标更新可能已推进 serial，协议仍要求应用这一批文字。
    /// 无需在此回发状态，ImGui 消费文本后会按实际插入点更新候选框。
    static void onDone(void* data, zwp_text_input_v3*, uint32_t)
    {
        auto& self = *static_cast<WaylandTextInput*>(data);
        if ( !self.m_enabled ) return;
        // GLFW 的事件分发与 ImGui 在同一线程，仅投递字符，不直接改控件。
        // 由控件统一执行字符过滤、选区替换和撤销记录。
        if ( !self.m_pendingCommit.empty() )
            ImGui::GetIO().AddInputCharactersUTF8(self.m_pendingCommit.c_str());
        self.m_pendingCommit.clear();
        // 未发送新预编辑串的批次也要清空旧显示，否则选词后仍会残留拼音。
        // 交换缓冲区使下一次组词可以复用之前的存储空间。
        self.m_preedit.swap(self.m_pendingPreedit);
        self.m_pendingPreedit.clear();
    }

    /// @brief 只处理本桥已绑定的全局对象，等待注册表重新通告可用设备。
    /// @param name 被撤回的全局编号。名称匹配后还需验证代理仍存活，
    /// 防止销毁后的旧编号与新注册的其他接口冲突。
    static void onRemove(void* data, wl_registry*, uint32_t name)
    {
        auto& self = *static_cast<WaylandTextInput*>(data);
        // 先释放依赖被移除对象的输入会话；未移除的一端可继续用于重建。
        if ( self.m_seat && name == self.m_seatName ) {
            self.releaseInput();
            wl_seat_destroy(self.m_seat);
            self.m_seat = nullptr;
        } else if ( self.m_manager && name == self.m_managerName ) {
            self.releaseInput();
            zwp_text_input_manager_v3_destroy(self.m_manager);
            self.m_manager = nullptr;
        }
    }

    /// @brief 清除预编辑和未提交批次，避免焦点切换后文字进入下一输入框。
    void clearComposition()
    {
        m_preedit.clear();
        m_pendingPreedit.clear();
        m_pendingCommit.clear();
    }

    /// @brief 释放当前座席的输入会话，保留控件需求供重新连接后恢复。
    void releaseInput()
    {
        if ( !m_input ) return;
        // destroy 会隐式停用会话，后续事件不再引用监听器。
        zwp_text_input_v3_destroy(m_input);
        m_input   = nullptr;
        m_entered = false;
        m_enabled = false;
        clearComposition();
    }

    /// @brief 本桥独立持有的注册表代理，释放时不影响 GLFW 的监听器。
    /// @details 注册表最后销毁，确保管理器与座席的析构均在有效连接上执行。
    wl_registry* m_registry;
    /// @brief GLFW 持有的主窗口表面，仅比较身份。
    wl_surface* m_surface;
    /// @brief 注册表中选定的座席及其移除事件编号。
    wl_seat* m_seat{};
    /// @brief 记录注册表编号，避免无关设备拔出时终止输入。
    uint32_t m_seatName{};
    /// @brief 合成器提供的输入协议工厂及其全局编号。
    zwp_text_input_manager_v3* m_manager{};
    /// @brief 管理器与座席独立通告，移除时分别匹配。
    uint32_t m_managerName{};
    /// @brief 只在管理器和座席均存在时持有的输入会话。
    zwp_text_input_v3* m_input{};
    /// @brief 安装前的平台回调，退出时与其用户数据一并恢复。
    decltype(ImGuiPlatformIO::Platform_SetImeDataFn) m_previousCallback{};
    /// @brief 与原回调配套的借用数据，生命周期仍由原后端管理。
    void* m_previousData{};
    /// @brief 表面焦点、控件文本需求和已提交的协议状态互相独立。
    bool m_entered{};
    /// @brief 最近一次 ImGui 帧尾报告的主视口输入需求。
    bool m_wantsInput{};
    /// @brief 已在当前表面提交 enable，后续组词期间不能重复启用。
    bool m_enabled{};
    /// @brief 表面坐标系下的插入点及行高。
    int m_x{}, m_y{}, m_height{ 1 };
    /// @brief 上一批已经确认的预编辑串。
    std::string m_preedit;
    /// @brief 下一次 done 同时生效的预编辑串和上屏文本。
    std::string m_pendingPreedit;
    /// @brief 本批次待交给 ImGui 的文本，提交或失焦时清空。
    std::string m_pendingCommit;
};
}  // namespace

/// @brief 只为当前正式窗口借用 GLFW 连接，连接和原生表面的所有权均保持不变。
/// @pre GLFW 后端为 Wayland，窗口已创建且 ImGui 上下文处于当前线程。
/// @details 首次枚举异步完成。合成器未提供输入协议时仍保留注册表监听，
/// 既不妨碍 GLFW 派发原有按键，也允许稍后出现的服务启用输入法。
std::unique_ptr<PlatformTextInput> createWaylandTextInput(GLFWwindow* window)
{
    // 编译时探测到的协议工具与链接的 GLFW 平台集合可能不同。
    if ( !glfwGetWaylandDisplay || !glfwGetWaylandWindow ) return {};
    auto* display = glfwGetWaylandDisplay();
    auto* surface = glfwGetWaylandWindow(window);
    if ( !display || !surface ) return {};
    // 不执行 roundtrip。初始全局通告随下一次 GLFW 轮询自然到达。
    auto* registry = wl_display_get_registry(display);
    if ( !registry ) return {};
    return std::make_unique<WaylandTextInput>(registry, surface);
}
}  // namespace MMM::Graphic
