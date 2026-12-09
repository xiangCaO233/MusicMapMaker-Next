#include "graphic/sdl/MobileNativeWindow.h"
#include "config/AppConfig.h"
#include "event/core/EventBus.h"
#include "event/ui/GLFWNativeEvent.h"
#include "graphic/mobile/MobileTouchInput.h"
#include "graphic/window/BackNavigation.h"
#include "graphic/window/InputDevices.h"
#include "log/colorful-log.h"
#include <SDL3/SDL.h>
#ifdef MMM_IOS
#    include <SDL3/SDL_metal.h>
#endif
#include <atomic>
#include <chrono>
#include <cmath>
#include <imgui.h>
#include <imgui_impl_sdl3.h>

// Android 显示模式可能在系统授权页返回后变化，刷新率不能永久沿用启动值。
// 逻辑更新频率和渲染上限继续由公共配置计算，此后端只提供当前显示能力。
// 刷新率更新仅由 SDL 低频窗口事件触发，禁止逐帧查询系统显示模式。
// 系统实际模式可能低于请求上限，不能用 Surface 偏好伪造显示测量值。
namespace MMM::Graphic
{
namespace
{
/// @brief Android 只有一个 Activity 窗口，此观察指针仅在 SDL 主线程使用。
NativeWindow* activeWindow = nullptr;
/// @brief Activity 线程写、SDL UI 线程读的独立鼠标能力快照。
/// @warning 仅设备连接变化时写入；不与资源生命周期关联，relaxed 已足够。
/// 避免每帧跨 JNI 枚举输入设备，也不让设置页等待 Android 主线程。
std::atomic_bool externalMouseConnected{ false };
/// @brief Java 返回手势仅投递 SDL 事件，由原 UI 线程决定返回或退出确认。
Uint32 mobileBackEventType()
{
    // 事件编号只分配一次；SDL 的注册与投递接口允许来自 Activity 线程。
    static const Uint32 type = SDL_RegisterEvents(1);
    return type;
}
}  // namespace

/// @brief 将系统返回请求转为应用自己的 SDL 用户事件。
/// @details 独立类型避免把返回误认为不可取消的 SDL_QUIT。
/// 调用线程不拥有窗口，也不读取 UI 管理器成员。
/// @warning 仅用户导航时投递，由 UI 线程在正常事件泵中消费。
void requestMobileBackNavigation()
{
    // Java 线程只向 SDL 的线程安全队列发送值对象，不能触碰 ImGui 上下文。
    SDL_Event event{};
    event.type = mobileBackEventType();
    if ( event.type != 0 ) SDL_PushEvent(&event);
}

/// @brief 读取独立设备能力，不访问窗口或 Android 系统服务。
/// @warning 每帧由移动外壳读取；Activity 是唯一写入方，无其他数据发布关系。
bool hasExternalMouse()
{
    return externalMouseConnected.load(std::memory_order_relaxed);
}
/// @brief 接收 Activity 的低频输入设备快照，原生窗口尚未创建时也可调用。
/// @warning 不调用 ImGui 或配置保存；独立布尔值采用 relaxed 写入。
void publishExternalMouse(bool connected)
{
    externalMouseConnected.store(connected, std::memory_order_relaxed);
}

/// @brief 使用同一 SDL3 实例创建 Vulkan 窗口，正式 UI 与启动流程共用该边界。
NativeWindow::NativeWindow(int width, int height, const char* title,
                           NativeWindowMode)
{
    // 单指控件仍使用 SDL 主触点鼠标合成，真实多指身份另由轻量快照发布。
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "1");
    SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");
    // Android 使用系统 Vulkan loader。iOS 的 SDL 窗口承载静态 MoltenVK 的 Metal
    // 层。
#ifdef MMM_IOS
    constexpr auto graphicsFlag = SDL_WINDOW_METAL;
#else
    constexpr auto graphicsFlag = SDL_WINDOW_VULKAN;
#endif
    m_window = SDL_CreateWindow(title,
                                width,
                                height,
                                graphicsFlag | SDL_WINDOW_FULLSCREEN |
                                    SDL_WINDOW_RESIZABLE |
                                    SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if ( !m_window ) {
        XERROR("Failed to create SDL window: {}", SDL_GetError());
        return;
    }
#ifdef MMM_IOS
    // Metal 视图随窗口拥有，交换链重建期间保持同一个 CAMetalLayer。
    // 创建失败时完全回收窗口，调用者看到的空句柄仍走原有启动错误处理。
    m_metalView = SDL_Metal_CreateView(m_window);
    if ( !m_metalView ) {
        XERROR("Failed to create iOS Metal view: {}", SDL_GetError());
        SDL_DestroyWindow(m_window);
        m_window = nullptr;
        return;
    }
#endif
    // 只有创建成功的窗口能成为活动观察对象，失败对象不能接收 UI 关闭请求。
    // SDLActivity 当前只承载一个原生窗口，桌面多窗口功能仍由 GLFW 实现。
    activeWindow = this;
    // 帧率倍数基于当前显示模式，不能保留 AppConfig 的桌面默认 60Hz。
    // 当前速率可能随后因 Activity 的高刷请求变化，显示事件会再次同步。
    if ( const auto* mode =
             SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(m_window)) ) {
        Config::AppConfig::instance().setDeviceRefreshRate(
            static_cast<int>(std::lround(mode->refresh_rate)));
    }
#ifdef MMM_IOS
    // SDL 的 iOS 窗口和输入坐标已经以点为单位。Retina 倍率只用于
    // ImGui 的 framebuffer 和 Vulkan 交换链，布局保持逻辑尺寸。
    Config::AppConfig::instance().setWindowContentScale(1.0f);
#else
    // Android Surface 的实际尺寸来自系统，布局使用 SDL 报告的像素缩放。
    Config::AppConfig::instance().setWindowContentScale(
        SDL_GetWindowDisplayScale(m_window));
#endif
    // 保留业务已经使用的原生窗口命令类型，避免 Android 分支复制 UI 事件层。
    // 状态回传事件不会再次触发命令，防止关闭与最小化事件形成反馈环。
    m_subscription =
        Event::EventBus::instance().subscribe<Event::GLFWNativeEvent>(
            [this](const Event::GLFWNativeEvent& event) {
                if ( event.hasStateChange ) return;
                if ( event.type == Event::NativeEventType::GLFW_CLOSE_WINDOW )
                    m_shouldClose = true;
                else if ( event.type ==
                          Event::NativeEventType::GLFW_ICONFY_WINDOW )
                    SDL_MinimizeWindow(m_window);
            });
}

/// @brief Vulkan 已释放后回收平台窗口，取消订阅以免回调访问析构对象。
NativeWindow::~NativeWindow()
{
    // 回调捕获本对象，必须先取消订阅，再释放平台资源。
    // 活动句柄只是非拥有观察指针，不能跨本对象生命周期缓存。
    if ( m_subscription )
        Event::EventBus::instance().unsubscribe<Event::GLFWNativeEvent>(
            m_subscription);
    // 初始化失败的对象未必注册为活动窗口，不能清掉其他仍有效的观察对象。
    // 对象退出后 UI 平台辅助函数安全返回未请求关闭的状态。
    if ( activeWindow == this ) activeWindow = nullptr;
    // VKContext 关闭视频子系统时可能已经销毁窗口，不能再次解引用旧指针。
#ifdef MMM_IOS
    // 调用方先释放 Vulkan Surface，再从 UIKit 层级移除 Metal 视图。
    if ( m_metalView ) SDL_Metal_DestroyView(m_metalView);
#endif
    if ( SDL_WasInit(SDL_INIT_VIDEO) && m_window ) SDL_DestroyWindow(m_window);
}

/// @brief SDL 主线程只发布状态，不在事件回调中操作 Vulkan 资源。
/// @warning 每帧事件入口：不访问文件，不等待会话或音频线程持有的锁。
void NativeWindow::pollEvents() const
{
    // ImGui 上下文建立前的窗口事件仍须消费，但不能调用未初始化的后端。
    // 所有输入直接使用 SDL 后端的坐标与触点鼠标合成，不额外修改业务状态。
    SDL_Event event;
    while ( SDL_PollEvent(&event) ) {
        // 同一轮事件泵内的多指按下和抬起按顺序处理，不能只读取最终鼠标状态。
        // 即使 UI 渲染时已无活跃手指，消费方仍能读取本次手势的最高触点数量。
        // 先发布原始身份，再交给 ImGui 的单指兼容入口，业务层不读取 SDL
        // 联合体。 坐标保留窗口归一化值，避免混用物理像素和 ImGui 内容倍率。
        if ( event.type == SDL_EVENT_FINGER_DOWN ||
             event.type == SDL_EVENT_FINGER_MOTION ||
             event.type == SDL_EVENT_FINGER_UP ||
             event.type == SDL_EVENT_FINGER_CANCELED ) {
            const auto phase =
                event.type == SDL_EVENT_FINGER_DOWN     ? TouchPhase::Down
                : event.type == SDL_EVENT_FINGER_MOTION ? TouchPhase::Move
                : event.type == SDL_EVENT_FINGER_UP     ? TouchPhase::Up
                                                        : TouchPhase::Cancel;
            // 去掉事件在 SDL 队列中的等待时间，再映射到画布快照的单调时钟。
            const auto   ticks  = SDL_GetTicksNS();
            const auto   queued = ticks > event.tfinger.timestamp
                                      ? ticks - event.tfinger.timestamp
                                      : 0;
            const double steadySeconds =
                std::chrono::duration<double>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            publishMobileTouch(
                phase,
                event.tfinger.touchID,
                event.tfinger.fingerID,
                event.tfinger.x,
                event.tfinger.y,
                static_cast<double>(event.tfinger.timestamp) * 1e-9,
                steadySeconds - static_cast<double>(queued) * 1e-9);
        }
        // 多指快照仅由这个事件泵写入，UI 同线程借用，无需跨线程原子发布。
        // 平台输入与业务命令解耦，原生窗口不决定框选、绘制或撤销的含义。
        // 中断没有可靠的抬手事件，快照必须显式失效，不能等待超时恢复。
        if ( event.type == SDL_EVENT_WINDOW_FOCUS_LOST ||
             event.type == SDL_EVENT_WILL_ENTER_BACKGROUND ||
             event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED )
            cancelMobileTouch();
        // 这里只发布意图；确认后的正常关闭仍沿用既有窗口命令通道。
        if ( event.type == mobileBackEventType() ) {
            Event::GLFWNativeEvent back;
            back.type           = Event::NativeEventType::MOBILE_BACK_REQUEST;
            back.hasStateChange = true;
            Event::EventBus::instance().publish(back);
        }
        if ( ImGui::GetCurrentContext() ) ImGui_ImplSDL3_ProcessEvent(&event);
        // 关闭请求保留到既有未保存工程确认流程处理。
        if ( event.type == SDL_EVENT_QUIT ||
             event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED )
            m_shouldClose = true;
        // 像素尺寸脏位与 Surface 更换分开发布，普通调整尺寸无需替换 VkSurface。
        // 多个事件只覆盖最新状态，Vulkan 资源在下一安全帧边界统一更新。
        if ( event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED )
            m_resized = true;
        // 显示模式变化在 SDL 主线程同步，倍数限帧下一帧立即使用真实刷新率。
        if ( event.type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED ||
             event.type == SDL_EVENT_DID_ENTER_FOREGROUND ) {
            if ( const auto* mode = SDL_GetCurrentDisplayMode(
                     SDL_GetDisplayForWindow(m_window)) ) {
                Config::AppConfig::instance().setDeviceRefreshRate(
                    static_cast<int>(std::lround(mode->refresh_rate)));
            }
        }
        if ( event.type == SDL_EVENT_WILL_ENTER_BACKGROUND )
            m_background = true;
        // 返回前台时系统可能已创建新的 ANativeWindow，即使尺寸相同也不能复用旧
        // Surface。 这里只置位，设备等待与资源销毁不在 SDL
        // 生命周期分发栈中执行。
        if ( event.type == SDL_EVENT_DID_ENTER_FOREGROUND ) {
            m_background     = false;
            m_surfaceChanged = true;
        }
    }
}

/// @brief 读取稳定的主线程关闭标志。
bool NativeWindow::shouldClose() const
{
    return m_shouldClose;
}
/// @brief 允许取消退出后继续使用同一 Activity。
void NativeWindow::setShouldClose(bool close)
{
    m_shouldClose = close;
}
/// @brief 返回当前 SDL 窗口观察句柄，不复制任何资源所有权。
PlatformWindowHandle* NativeWindow::getWindowHandle() const
{
    return m_window;
}
#ifdef MMM_IOS
/// @brief 借用 Metal 视图托管的 CAMetalLayer，供低频表面创建使用。
/// @return 视图未初始化时返回空值。
/// @warning 只在窗口所属主线程调用，不向其他线程发布 UIKit 指针。
/// @details 视图同时保留窗口逻辑尺寸与像素倍率，调用方用 framebuffer
/// 像素建立交换链。
void* NativeWindow::metalLayer() const
{
    return m_metalView ? SDL_Metal_GetLayer(m_metalView) : nullptr;
}
#endif
/// @brief 像素尺寸仅供交换链使用，平台 DPI 由 ImGui 后端单独处理。
void NativeWindow::getFramebufferSize(int& width, int& height) const
{
    // 交换链使用物理像素；UI 逻辑尺寸由 ImGui_ImplSDL3_NewFrame 更新。
    // 创建失败的窗口不会进入可渲染上下文，此处不伪造备用分辨率。
    SDL_GetWindowSizeInPixels(m_window, &width, &height);
}
/// @brief APK 管理应用图标，不在启动或帧循环读取桌面图标文件。
void NativeWindow::reloadWindowIcon() {}
/// @brief Android 应用区域由系统管理，不把桌面窗口矩形应用到手机。
void NativeWindow::resizeAndCenter(int, int) {}
/// @brief 持久化接口报告系统当前分配的区域，不生成桌面屏幕坐标。
void NativeWindow::getWindowPlacement(int& x, int& y, int& width, int& height,
                                      bool& maximized) const
{
    x         = 0;
    y         = 0;
    maximized = true;
    // 配置继续记录逻辑窗口大小；Android 不使用其中的桌面位置恢复窗口。
    // 不把物理分辨率写入用户缩放配置，避免恢复后产生重复 DPI 缩放。
    SDL_GetWindowSize(m_window, &width, &height);
}
/// @brief 读取桌面配置不会改变 Android 原生窗口几何。
void NativeWindow::applyWindowPlacement(int, int, int, int, bool) {}
/// @brief Android 不提供桌面的最大化状态转换。
void NativeWindow::toggleMaximized() {}
/// @brief Activity 窗口始终由系统填充其应用区域。
bool NativeWindow::isWindowMaximized() const
{
    return true;
}
/// @brief 不向 Android 提供桌面边框适配器。
IWindowFrameAdapter* NativeWindow::getWindowFrameAdapter() const
{
    return nullptr;
}
/// @brief Android 的系统栏与安全区由平台管理，不切换桌面窗口模式。
void NativeWindow::ToggleFullscreen() {}
/// @brief 消费尺寸脏位，连续尺寸事件立即更新，不引入固定时间等待。
/// @warning 每帧只读写本线程布尔值，不分配、不加锁。
bool NativeWindow::shouldRecreate() const
{
    // 消费后清空旧状态，后续相同尺寸不会因历史事件永久触发重建。
    // 新尺寸事件仍可在下一次 pollEvents 中立即重新置位。
    bool dirty = m_resized;
    m_resized  = false;
    return dirty;
}
/// @brief 后台、隐藏或最小化窗口不提交 GPU 命令。
bool NativeWindow::isMinimized() const
{
    // 后台标志优先于窗口 flag，避免 Surface
    // 已不可用但隐藏状态尚未同步时取得图像。 查询只发生在 SDL
    // 主线程，不需要原子值或跨线程互斥锁。
    return m_background || !m_window ||
           (SDL_GetWindowFlags(m_window) &
            (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
}
/// @brief Surface 失效由上下文在安全边界处理，事件层只发布通知。
bool NativeWindow::consumeSurfaceChange() const
{
    // 多个恢复事件只需一次重建，失败重试由调用者显式置回脏位。
    // 交换链对象不保存 SDL 生命周期，因此标记保留在窗口边界。
    bool changed     = m_surfaceChanged;
    m_surfaceChanged = false;
    return changed;
}
/// @brief acquire 或 present 遇到 Surface 丢失时不立即退出应用。
void NativeWindow::markSurfaceChanged() const
{
    m_surfaceChanged = true;
}

/// @brief SDL3 的 ImGui PlatformHandle 保存 SDL_WindowID，而不是 SDL_Window
/// 指针。
/// @warning UI 热路径只比较主窗口 ID，不访问文件或业务状态。
bool platformWindowShouldClose(void* handle)
{
    // ImGui 的 SDL3 PlatformHandle 是整数 ID，强制转换成 SDL_Window*
    // 会解引用无效地址。 只接受当前主窗口的 ID；其他句柄不会参与 Android
    // 的退出状态。
    return activeWindow &&
           reinterpret_cast<std::uintptr_t>(handle) ==
               SDL_GetWindowID(activeWindow->getWindowHandle()) &&
           activeWindow->shouldClose();
}
/// @brief 既有项目关闭确认流程通过正确的平台句柄更新同一窗口的退出标志。
void setPlatformWindowShouldClose(void* handle, bool requested)
{
    // 未保存确认窗口可撤销退出，不能将一次 SDL 关闭事件直接变成进程终止。
    // 空句柄或其他窗口 ID 都不改变当前主窗口状态。
    if ( activeWindow && reinterpret_cast<std::uintptr_t>(handle) ==
                             SDL_GetWindowID(activeWindow->getWindowHandle()) )
        activeWindow->setShouldClose(requested);
}
}  // namespace MMM::Graphic
