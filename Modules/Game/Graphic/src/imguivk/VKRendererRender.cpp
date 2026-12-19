#include "config/AppConfig.h"
#include "config/EditorConfig.h"
#include "config/EditorSettings.h"
#include "graphic/CursorManager.h"
#include "graphic/glfw/window/NativeWindow.h"
#include "graphic/imguivk/IGraphicUserHook.h"
#include "graphic/imguivk/VKContext.h"
#include "graphic/imguivk/VKRenderPass.h"
#include "graphic/imguivk/VKRenderer.h"
#include "graphic/imguivk/VKSwapchain.h"
#include "graphic/window/WindowPlatform.h"
#include "imgui.h"
#ifdef MMM_MOBILE
#    include "imgui_impl_sdl3.h"
#else
#    include "imgui_impl_glfw.h"
#endif
#include "imgui_impl_vulkan.h"
#include "log/colorful-log.h"
#include "runtime/AppThreadPool.h"
#ifdef MMM_IOS
#    include <SDL3/SDL_video.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ice/thread/ThreadPool.hpp>
#include <latch>
#include <limits>
#include <vector>

namespace MMM::Graphic
{
namespace
{
/// @brief 渲染性能统计使用的单调时钟。
using RenderProfileClock = std::chrono::steady_clock;

/// @brief 渲染性能统计日志输出间隔。
constexpr auto RENDER_PROFILE_LOG_INTERVAL = std::chrono::seconds(2);

#ifdef _WIN32
/// @brief 限制主线程两次处理窗口消息之间的 Fence 等待预算。
/// 预算覆盖一次典型显示周期，未达到预算便完成的 Fence 会立即放行。
/// 超时只让出事件处理机会，帧槽仍由此前的提交保护。
/// 此值不参与判定设备是否丢失，也不作为丢弃已提交 GPU 工作的依据。
constexpr auto WINDOWS_FRAME_FENCE_TIMEOUT = std::chrono::milliseconds(16);
#endif

/// @brief 单个渲染阶段在统计窗口内的累计耗时。
///
/// 只保存总和与最大值，不记录逐帧样本，令关闭日志时零开销、开启日志时也只有
/// 常量空间。平均值在输出边界用完整帧数现算。
struct RenderStageStat {
    /// @brief 阶段累计耗时，单位为毫秒。
    double totalMs{ 0.0 };

    /// @brief 阶段单帧最大耗时，单位为毫秒。
    double maxMs{ 0.0 };

    /// @brief 追加一次阶段耗时。
    /// @param elapsedMs 本帧该阶段耗时，单位为毫秒。
    /// @warning 渲染热路径：每帧执行，只能做常量时间浮点累加。
    void add(double elapsedMs)
    {
        // 同一阶段每个完整帧只追加一次，因此总和可直接除以窗口帧数。
        totalMs += elapsedMs;
        maxMs = std::max(maxMs, elapsedMs);
    }

    /// @brief 获取统计窗口内的平均耗时。
    /// @param frameCount 统计窗口内累计的完整帧数。
    /// @return 平均耗时，单位为毫秒。
    double average(uint64_t frameCount) const
    {
        // 防御空窗口，避免配置刚开启或重置后产生除零和无意义日志。
        return frameCount == 0 ? 0.0
                               : totalMs / static_cast<double>(frameCount);
    }

    /// @brief 清空阶段统计数据。
    void reset()
    {
        // 统计对象跨帧复用，只清标量，不释放内存或访问系统时钟。
        totalMs = 0.0;
        maxMs   = 0.0;
    }
};

/// @brief 渲染主循环的分阶段累计性能统计。
///
/// 所有字段严格对应 render 中的一对时间点。只有成功走到帧尾的帧才增加
/// frameCount；交换链重建或 acquire 失败的早退不会用不完整时间点污染平均值。
struct RenderProfileAccumulator {
    /// @brief 当前统计窗口的起始时间。
    RenderProfileClock::time_point windowStart{ RenderProfileClock::now() };

    /// @brief 当前统计窗口内累计的完整帧数。
    uint64_t frameCount{ 0 };

    /// @brief 相邻完整帧尾间隔直方图，桶宽 0.1 ms，末桶记录超出量程的间隔。
    std::array<uint64_t, 1001> frameIntervals{};
    /// @brief 最近一次完整帧尾；复位时以新窗口起点为基准。
    RenderProfileClock::time_point previousFrameEnd{ windowStart };

    /// @brief 单帧总耗时统计。
    RenderStageStat total;

    /// @brief 等待和重置 Fence 的耗时统计。
    RenderStageStat fence;

    /// @brief acquireNextImageKHR 的耗时统计。
    RenderStageStat acquire;

    /// @brief GLFW 事件轮询的耗时统计。
    RenderStageStat pollEvents;

    /// @brief ImGui 新帧准备和光标模式同步的耗时统计。
    RenderStageStat newFrame;

    /// @brief 图形钩子资源准备的耗时统计。
    RenderStageStat prepareResources;

    /// @brief UI 更新和 ImGui 绘制列表生成前逻辑的耗时统计。
    RenderStageStat updateUi;

    /// @brief ImGui::Render 的耗时统计。
    RenderStageStat imguiRender;

    /// @brief 命令缓冲开始录制前准备的耗时统计。
    RenderStageStat commandSetup;

    /// @brief 离屏画布命令录制的耗时统计。
    RenderStageStat offscreenRecord;

    /// @brief 主 RenderPass 与 ImGui Vulkan 绘制命令录制的耗时统计。
    RenderStageStat mainRecord;

    /// @brief 图形队列提交的耗时统计。
    RenderStageStat submit;

    /// @brief presentKHR 的耗时统计。
    RenderStageStat present;

    /// @brief ImGui 多视口平台窗口更新和渲染的耗时统计。
    RenderStageStat platformWindows;

    /// @brief 清空统计窗口。
    /// @param nextStart 下一个统计窗口的起始时间。
    void reset(RenderProfileClock::time_point nextStart)
    {
        // 新窗口从调用方给出的同一时间点开始，避免逐字段 reset 期间的时间偏移。
        windowStart      = nextStart;
        frameCount       = 0;
        previousFrameEnd = nextStart;
        frameIntervals.fill(0);
        total.reset();
        fence.reset();
        acquire.reset();
        pollEvents.reset();
        newFrame.reset();
        prepareResources.reset();
        updateUi.reset();
        imguiRender.reset();
        commandSetup.reset();
        offscreenRecord.reset();
        mainRecord.reset();
        submit.reset();
        present.reset();
        platformWindows.reset();
    }

    /// @brief 到达统计间隔后输出一次累计结果。
    ///
    /// 输出拆为总览和两行阶段明细，避免单条日志过长被后端截断。所有平均值共用
    /// frameCount，最大值则保留统计窗口内最慢一帧，便于区分持续负载与偶发尖峰。
    /// 未达到间隔时不执行格式化或日志调用。
    ///
    /// @param now 当前时间。
    /// @warning 渲染热路径：每帧只做时间间隔判断；到达间隔后才写日志。
    void logIfReady(RenderProfileClock::time_point now)
    {
        // 帧尾间隔包含限帧和展示等待，以区别于只统计 render 内部的 total。
        // 复用既有帧尾时间，避免诊断再增加系统读钟。
        const double intervalMs =
            std::chrono::duration<double, std::milli>(now - previousFrameEnd)
                .count();
        previousFrameEnd = now;
        ++frameIntervals[std::min(static_cast<size_t>(intervalMs * 10),
                                  frameIntervals.size() - 1)];
        // steady_clock 不受系统时间校准影响，适合跨多个渲染帧累计间隔。
        const double elapsedSeconds =
            std::chrono::duration<double>(now - windowStart).count();
        const double logIntervalSeconds =
            std::chrono::duration<double>(RENDER_PROFILE_LOG_INTERVAL).count();
        if ( elapsedSeconds < logIntervalSeconds || frameCount == 0 ) {
            return;
        }

        // 极小下限仅防御异常零间隔，不改变正常两秒统计窗口的 FPS。
        const double averageFps = static_cast<double>(frameCount) /
                                  std::max(elapsedSeconds, 0.000001);
        // 最近秩百分位取所在桶的上界。溢出时输出负值，避免把慢帧截成 100 ms。
        uint64_t remaining = frameCount - frameCount / 100;
        size_t   bucket    = 0;
        while ( bucket + 1 < frameIntervals.size() &&
                remaining > frameIntervals[bucket] ) {
            remaining -= frameIntervals[bucket++];
        }
        XINFO("FrameInterval p99_upper_ms={:.1f}",
              bucket + 1 == frameIntervals.size() ? -1.0 : (bucket + 1) * 0.1);
        XINFO(
            "RenderProfile {:.2f}s frames={} fps={:.1f} "
            "total(avg/max)={:.4f}/{:.4f}ms",
            elapsedSeconds,
            frameCount,
            averageFps,
            total.average(frameCount),
            total.maxMs);
        XINFO(
            "RenderStages avg/max ms: fence {:.4f}/{:.4f}, acquire "
            "{:.4f}/{:.4f}, poll {:.4f}/{:.4f}, newFrame {:.4f}/{:.4f}, "
            "prepare {:.4f}/{:.4f}, updateUI {:.4f}/{:.4f}",
            fence.average(frameCount),
            fence.maxMs,
            acquire.average(frameCount),
            acquire.maxMs,
            pollEvents.average(frameCount),
            pollEvents.maxMs,
            newFrame.average(frameCount),
            newFrame.maxMs,
            prepareResources.average(frameCount),
            prepareResources.maxMs,
            updateUi.average(frameCount),
            updateUi.maxMs);
        XINFO(
            "RenderStages avg/max ms: imguiRender {:.4f}/{:.4f}, cmdSetup "
            "{:.4f}/{:.4f}, offscreen {:.4f}/{:.4f}, mainPass {:.4f}/{:.4f}, "
            "submit {:.4f}/{:.4f}, present {:.4f}/{:.4f}, platform "
            "{:.4f}/{:.4f}",
            imguiRender.average(frameCount),
            imguiRender.maxMs,
            commandSetup.average(frameCount),
            commandSetup.maxMs,
            offscreenRecord.average(frameCount),
            offscreenRecord.maxMs,
            mainRecord.average(frameCount),
            mainRecord.maxMs,
            submit.average(frameCount),
            submit.maxMs,
            present.average(frameCount),
            present.maxMs,
            platformWindows.average(frameCount),
            platformWindows.maxMs);

        // 输出完成后从当前帧尾开启下一窗口，当前帧不会重复计入。
        reset(now);
    }
};

/// @brief 计算两个时间点之间的毫秒差。
///
/// 使用 double 毫秒保留亚毫秒阶段精度；时间点均来自同一 steady_clock。
///
/// @param begin 起始时间点。
/// @param end 结束时间点。
/// @return 时间差，单位为毫秒。
double elapsedMilliseconds(RenderProfileClock::time_point begin,
                           RenderProfileClock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

/// @brief 在启用渲染性能日志时读取当前时间点。
/// @param enabled 是否启用渲染性能日志。
/// @return 启用时返回当前时间点，关闭时返回空时间点。
/// @warning 渲染热路径：每个阶段边界调用；关闭日志时不得调用系统时钟。
RenderProfileClock::time_point profileTimePoint(bool enabled)
{
    return enabled ? RenderProfileClock::now()
                   : RenderProfileClock::time_point{};
}

/// @brief 判断当前 ImGui 光标是否应使用原生窗口缩放光标。
///
/// 软件光标适合普通指针，但窗口边缘缩放需要平台光标与原生 hit-test 反馈一致，
/// 因此四种方向缩放光标临时回退 GLFW。
///
/// @param cursor 当前 ImGui 光标类型。
/// @return 是缩放光标时返回 true。
bool isNativeResizeCursor(ImGuiMouseCursor cursor)
{
    return cursor == ImGuiMouseCursor_ResizeNS ||
           cursor == ImGuiMouseCursor_ResizeEW ||
           cursor == ImGuiMouseCursor_ResizeNESW ||
           cursor == ImGuiMouseCursor_ResizeNWSE;
}

#ifndef MMM_MOBILE
constexpr size_t IMGUI_MOUSE_CURSOR_COUNT =
    static_cast<size_t>(ImGuiMouseCursor_COUNT);
/// @brief 按 ImGuiMouseCursor 枚举索引保存惰性创建的 GLFW 光标。
using GlfwStandardCursorCache =
    std::array<GLFWcursor*, IMGUI_MOUSE_CURSOR_COUNT>;

/// @brief 获取由当前 GLFW 生命周期拥有的标准光标缓存。
///
/// 函数局部静态数组只保存非拥有句柄，统一由 releaseGlfwCursorResources 在
/// glfwTerminate 前销毁；渲染器实例销毁重建时无需反复创建系统光标。
///
/// @return 标准光标句柄数组。
/// @warning 渲染热路径：每帧可能访问；不得在此加入分配或 GLFW 调用。
GlfwStandardCursorCache& glfwStandardCursorCache()
{
    static GlfwStandardCursorCache cursors{};
    return cursors;
}

/// @brief 获取对应 ImGui 光标类型的 GLFW 标准光标。
///
/// 有效枚举按需创建一次并缓存在稳定槽位。编译期检测不同 GLFW 版本提供的扩展
/// 光标常量，缺少专用形状时保持 arrow 后备，避免引入版本条件到调用方。
///
/// @param cursor 当前 ImGui 光标类型。
/// @return GLFW 标准光标句柄，不支持时返回 nullptr。
/// @warning 渲染热路径低频分支：首次遇到某个光标类型时创建 GLFW cursor。
GLFWcursor* getGlfwStandardCursor(ImGuiMouseCursor cursor)
{
    auto& cursors = glfwStandardCursorCache();

    // ImGui 的 None 为负值，COUNT 是哨兵；两者都不能作为数组索引。
    if ( cursor < 0 || cursor >= ImGuiMouseCursor_COUNT ) {
        return nullptr;
    }
    if ( cursors[static_cast<size_t>(cursor)] ) {
        return cursors[static_cast<size_t>(cursor)];
    }

    // 所有未显式映射或旧 GLFW 不支持的枚举都安全回退箭头。
    int glfwCursor = GLFW_ARROW_CURSOR;
    switch ( cursor ) {
    case ImGuiMouseCursor_TextInput: glfwCursor = GLFW_IBEAM_CURSOR; break;
    case ImGuiMouseCursor_Hand:
#    if defined(GLFW_POINTING_HAND_CURSOR)
        glfwCursor = GLFW_POINTING_HAND_CURSOR;
#    elif defined(GLFW_HAND_CURSOR)
        glfwCursor = GLFW_HAND_CURSOR;
#    endif
        break;
    case ImGuiMouseCursor_ResizeNS:
#    if defined(GLFW_RESIZE_NS_CURSOR)
        glfwCursor = GLFW_RESIZE_NS_CURSOR;
#    endif
        break;
    case ImGuiMouseCursor_ResizeEW:
#    if defined(GLFW_RESIZE_EW_CURSOR)
        glfwCursor = GLFW_RESIZE_EW_CURSOR;
#    endif
        break;
    case ImGuiMouseCursor_ResizeNESW:
#    if defined(GLFW_RESIZE_NESW_CURSOR)
        glfwCursor = GLFW_RESIZE_NESW_CURSOR;
#    endif
        break;
    case ImGuiMouseCursor_ResizeNWSE:
#    if defined(GLFW_RESIZE_NWSE_CURSOR)
        glfwCursor = GLFW_RESIZE_NWSE_CURSOR;
#    endif
        break;
    case ImGuiMouseCursor_ResizeAll:
#    if defined(GLFW_RESIZE_ALL_CURSOR)
        glfwCursor = GLFW_RESIZE_ALL_CURSOR;
#    endif
        break;
    case ImGuiMouseCursor_NotAllowed:
#    if defined(GLFW_NOT_ALLOWED_CURSOR)
        glfwCursor = GLFW_NOT_ALLOWED_CURSOR;
#    endif
        break;
    default: break;
    }

    // GLFW 创建失败会缓存空值，下帧仍可重试，调用方可接受 nullptr
    // 恢复默认光标。
    cursors[static_cast<size_t>(cursor)] = glfwCreateStandardCursor(glfwCursor);
    return cursors[static_cast<size_t>(cursor)];
}

/// @brief GLFW 主窗口光标状态缓存。
///
/// 缓存只用于抑制每帧重复 glfwSetInputMode/glfwSetCursor；窗口改变时必须同时
/// 失效 mode 与 cursor，不能把旧窗口状态套用到新句柄。
struct GlfwCursorState {
    /// @brief 当前缓存所属窗口。
    GLFWwindow* window{ nullptr };

    /// @brief 当前 GLFW 光标模式。
    int mode{ -1 };

    /// @brief 当前 GLFW 标准光标类型。
    ImGuiMouseCursor cursor{ ImGuiMouseCursor_COUNT };
};

/// @brief GLFW 主窗口可激活状态缓存。
///
/// 只保存上一帧的“聚焦且可见”合成状态，用于检测 false 到 true 的边沿；不负责
/// 持有窗口或改变焦点。
struct MainWindowFocusState {
    /// @brief 当前缓存所属 GLFW 主窗口。
    GLFWwindow* window{ nullptr };

    /// @brief 上一帧主窗口是否拥有焦点且未最小化。
    bool active{ false };
};

/// @brief 获取 GLFW 主窗口光标状态缓存。
/// @return 可修改的光标状态。
/// @warning 渲染热路径：每帧访问；不得在此加入分配或 GLFW 调用。
GlfwCursorState& glfwCursorState()
{
    static GlfwCursorState state;
    return state;
}

/// @brief 获取 GLFW 主窗口焦点状态缓存。
/// @return 可修改的焦点状态。
/// @warning 渲染热路径：每帧访问；不得在此加入分配或 GLFW 调用。
MainWindowFocusState& mainWindowFocusState()
{
    static MainWindowFocusState state;
    return state;
}

/// @brief 对 GLFW 主窗口应用光标模式，并跳过重复状态写入。
///
/// 隐藏模式不设置具体标准光标，并清除缓存枚举；恢复 normal 后即使 ImGui 枚举
/// 与隐藏前相同也会重新绑定句柄。空窗口保持缓存不变，等待有效句柄重新同步。
///
/// @param window GLFW 窗口句柄。
/// @param cursorMode GLFW 光标模式。
/// @param cursor 当前 ImGui 光标类型。
/// @warning 渲染热路径：每帧调用；只有状态变化时才触发 GLFW API。
void applyGlfwCursorMode(GLFWwindow* window, int cursorMode,
                         ImGuiMouseCursor cursor)
{
    auto& state = glfwCursorState();

    if ( !window ) {
        return;
    }

    // 新窗口的真实 GLFW 状态未知，所有缓存字段都回到哨兵值强制首次写入。
    if ( state.window != window ) {
        state.window = window;
        state.mode   = -1;
        state.cursor = ImGuiMouseCursor_COUNT;
    }

    // 输入模式通常跨帧稳定，只有软件/原生光标切换时调用平台 API。
    if ( state.mode != cursorMode ) {
        glfwSetInputMode(window, GLFW_CURSOR, cursorMode);
        state.mode = cursorMode;
    }

    // GLFW 隐藏/禁用模式忽略具体 cursor 句柄，失效枚举供未来 normal 模式重绑。
    if ( cursorMode != GLFW_CURSOR_NORMAL ) {
        state.cursor = ImGuiMouseCursor_COUNT;
        return;
    }

    // 模式已为 normal 时只在 ImGui 请求形状变化后切换标准光标。
    if ( state.cursor != cursor ) {
        glfwSetCursor(window, getGlfwStandardCursor(cursor));
        state.cursor = cursor;
    }
}

/// @brief 隐藏 GLFW 原生光标。
/// @param window GLFW 窗口句柄。
/// @warning 渲染热路径：软件光标模式下每帧调用；内部会过滤重复写入。
void hideNativeCursor(GLFWwindow* window)
{
    applyGlfwCursorMode(window, GLFW_CURSOR_HIDDEN, ImGuiMouseCursor_None);
}

/// @brief 对 GLFW 主窗口应用当前 ImGui 光标。
///
/// ImGui None 或范围外值表示当前不应显示系统指针，统一进入隐藏路径；其余枚举
/// 通过惰性标准光标缓存映射。
///
/// @param window GLFW 窗口句柄。
/// @param cursor 当前 ImGui 光标类型。
/// @warning 渲染热路径：每帧最多一次；内部会过滤重复 GLFW 状态写入。
void applyNativeCursor(GLFWwindow* window, ImGuiMouseCursor cursor)
{
    if ( cursor < 0 || cursor >= ImGuiMouseCursor_COUNT ) {
        hideNativeCursor(window);
        return;
    }

    applyGlfwCursorMode(window, GLFW_CURSOR_NORMAL, cursor);
}

/// @brief 消费主窗口从非激活态到可见聚焦态的激活边沿。
///
/// 首次观察某个窗口时，如果它已经激活，也产生一次边沿以同步整个多视口窗口组。
/// Windows 额外排除 iconified，因为任务栏最小化期间焦点属性可能短暂保持 true。
///
/// @param window GLFW 主窗口句柄。
/// @return 本帧主窗口刚获得焦点且未最小化时返回 true。
/// @warning 渲染热路径：每帧调用；只读取 GLFW 窗口属性和更新静态缓存。
bool consumeMainWindowActivation(GLFWwindow* window)
{
    auto& state = mainWindowFocusState();

    // 空句柄同时清除旧窗口状态，下一次有效窗口会按首次观察处理。
    if ( !window ) {
        state.window = nullptr;
        state.active = false;
        return false;
    }

    const bool focused = glfwGetWindowAttrib(window, GLFW_FOCUSED) == GLFW_TRUE;
    bool       active  = focused;
#    ifdef _WIN32
    // Windows 10 在任务栏最小化期间可能短暂保留焦点，不能把该状态当作恢复边沿。
    active = active && glfwGetWindowAttrib(window, GLFW_ICONIFIED) != GLFW_TRUE;
#    endif
    // 窗口身份改变时没有可比较的上一帧，直接把当前激活态作为初始边沿结果。
    if ( state.window != window ) {
        state.window = window;
        state.active = active;
        return active;
    }

    // 只有非激活到激活的转换触发提窗，持续聚焦不会每帧修改平台 Z 序。
    const bool activated = active && !state.active;
    state.active         = active;
    return activated;
}

#endif
}  // namespace

/// @brief 图形队列失败后交由现有主循环退出和释放资源。
/// @param window 拥有当前交换链的窗口，主循环读取其关闭标志。
/// @param operation 失败的 Vulkan 操作，保留操作名以区分等待、重置和提交。
/// @param result 驱动返回的原始 VkResult，供区分设备丢失与资源不足。
/// @details 失败帧的图像或信号量可能仍与交换链绑定。调用方须立即退出该帧，
/// 由统一退出流程处理工作区保存和 Vulkan 资源释放。
/// @warning 低频错误路径：只记录首个失败结果并设置关闭标志，不再提交或呈现。
void VKRenderer::stopRendering(NativeWindow& window, const char* operation,
                               vk::Result result)
{
    m_renderFailed = true;
    XERROR("Vulkan frame {} failed (VkResult {}); closing the renderer.",
           operation,
           static_cast<int>(result));
    setPlatformWindowShouldClose(window.getWindowHandle(), true);
}

/// @brief 在 GLFW 终止前销毁并清空进程级原生光标缓存。
///
/// 标准光标句柄属于 GLFW 生命周期而非某个 VKRenderer 实例；统一释放后还要清空
/// 窗口、模式和焦点缓存，防止下次初始化比较到已经失效的句柄状态。
/// 该函数不关闭 GLFW，也不处理 ImGui 软件光标纹理，两类资源由各自所有者按更早
/// 的生命周期阶段释放。
///
/// @warning 低频 GLFW 生命周期路径：只能在主线程且 GLFW 仍已初始化时调用。
void VKRenderer::releaseGlfwCursorResources()
{
#ifdef MMM_MOBILE
    // SDL3 管理 Android 输入，本平台不拥有 GLFW 光标资源。
#else

    auto& cursors = glfwStandardCursorCache();
    // 逐槽复位让重复调用保持幂等，也允许部分光标从未成功创建。
    for ( GLFWcursor*& cursor : cursors ) {
        if ( cursor ) {
            glfwDestroyCursor(cursor);
            cursor = nullptr;
        }
    }

    glfwCursorState()      = {};
    mainWindowFocusState() = {};

#endif
}

// clang-format off
/**
 * @brief 推进输入、UI、离屏录制、主交换链提交与多视口呈现的一帧。
 *
 * 帧槽 fence 防止 CPU 覆写仍在执行的主命令缓冲；acquire 成功后才轮询输入并生成
 * ImGui 数据。离屏任务可在独立 command pool 中并行录制，但提交顺序始终位于
 * 主 render pass 之前。present 后轮转并发帧索引，并更新 ImGui 平台窗口。
 *
 * @param window 主窗口及其 framebuffer/事件接口。
 * @param graphicUserHooks 本帧按给定顺序准备资源、更新 UI 和录制离屏任务的观察
 * 指针列表；调用方保证整个函数期间对象存活。
 */
/// @warning 热路径：主线程每帧执行。Windows 的 Fence 超时后先派发窗口消息；
/// Acquire、Present 和其他平台的 Fence 保留既有 Vulkan 同步行为。
/// 禁止在此加入文件系统访问、完整 ECS 遍历、完整排序、异常处理或常态堆分配。
// clang-format on
void VKRenderer::render(NativeWindow&                window,
                        std::span<IGraphicUserHook*> graphicUserHooks)
{
    // 同一渲染器也供启动和退出界面使用。失败后任何调用都不得复用
    // 未消费的 acquire 信号量，或再次等候未绑定 GPU 提交的 Fence。
    if ( m_renderFailed ) return;

    // 统计器跨帧保存固定标量；配置关闭时 profileTimePoint 不读取时钟，所有 add
    // 分支也在帧尾跳过。
    static RenderProfileAccumulator profile;
    static bool                     lastRenderProfileLoggingEnabled = false;
    const bool                      renderProfileLoggingEnabled =
        Config::AppConfig::instance().getEditorSettings().renderProfileLogging;
    // 从关闭切到开启时丢弃旧窗口，避免停用期间的墙钟时间拉低平均 FPS。
    if ( renderProfileLoggingEnabled && !lastRenderProfileLoggingEnabled ) {
        profile.reset(RenderProfileClock::now());
    }
    lastRenderProfileLoggingEnabled = renderProfileLoggingEnabled;
    // 配置关闭时保留旧标量不会产生输出；再次开启会在上方立刻整体 reset。
    const auto frameProfileStart =
        profileTimePoint(renderProfileLoggingEnabled);


#ifdef MMM_MOBILE
    // Android 先推进生命周期，后台期间不等待 GPU 或取得已经失效的 Surface
    // 图像。
    const auto pollStart = profileTimePoint(renderProfileLoggingEnabled);
    window.pollEvents();
    const auto pollEnd = profileTimePoint(renderProfileLoggingEnabled);
    if ( window.isMinimized() ) return;
    // 恢复事件只保证原生窗口可再次使用，不保证旧 Vulkan Surface 仍有效。
    // 同一交换链包装对象保留地址，业务视图无需重建或更换引用。
    // 失败只保留重建请求；本轮不取得图像，也不重置仍已触发的提交 Fence。
    if ( window.consumeSurfaceChange() ) {
        int width = 0, height = 0;
        window.getFramebufferSize(width, height);
        // 系统短暂返回零区域时不销毁已有资源，等待下一轮有效窗口尺寸。
        // 无固定时间等待，SDL 生命周期继续被主循环推进。
        if ( width <= 0 || height <= 0 ) {
            window.markSurfaceChanged();
            return;
        }
        if ( !m_vkContext.restoreAndroidSurface(window, width, height) ) {
            window.markSurfaceChanged();
            return;
        }
        return;
    }
#endif

    // NativeWindow 在尺寸回调中只设置消抖状态；到达安全帧边界后转为交换链脏位。
    if ( window.shouldRecreate() ) {
        m_vkSwapChain.markDirty();
    }

    // 本帧只使用这份脏位快照选择等待范围。超时路径派发的尺寸事件
    // 在下一轮重新读取，不能在尚未等到 GPU 退役时直接执行重建。
    const bool needsRecreate = m_vkSwapChain.needsRecreate();
    const auto fenceStart    = profileTimePoint(renderProfileLoggingEnabled);
#ifdef _WIN32
    // 重建最终会等待设备空闲。尺寸变化时先按同一预算检查所有帧槽，
    // 避免一次超时派发了 resize 后，下一轮进入不可中断的重建等待。
    // 正常帧仍只等待将要复用的槽，保留其他槽与 GPU 的并行度。
    const auto fenceCount =
        needsRecreate ? static_cast<uint32_t>(m_cmdAvailableFences.size()) : 1u;
    const auto* fences = needsRecreate
                             ? m_cmdAvailableFences.data()
                             : &m_cmdAvailableFences[m_currentFrameIndex];
    constexpr uint64_t timeout =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            WINDOWS_FRAME_FENCE_TIMEOUT)
            .count();
#else
    // 其他平台保留先重建交换链、再等待当前帧槽的顺序。
    const auto     fenceCount = needsRecreate ? 0u : 1u;
    const auto*    fences     = &m_cmdAvailableFences[m_currentFrameIndex];
    constexpr auto timeout    = std::numeric_limits<uint64_t>::max();
#endif
    if ( fenceCount != 0 ) {
        const auto waitResult =
            m_vkLogicalDevice.waitForFences(fenceCount, fences, true, timeout);
#ifdef _WIN32
        if ( waitResult == vk::Result::eTimeout ) {
            // 此时尚未 acquire 或重置 Fence。只推进原生输入和窗口生命周期，
            // 下轮仍检查同一帧槽，不能把尚在执行的 GPU 工作当作已完成。
            // 超时是可再次等待的状态，不能按驱动错误每帧写日志。
            window.pollEvents();
            if ( window.shouldClose() ) {
                // 编辑器需要一帧来显示未保存确认。记下原生关闭请求，
                // 以免超时提前结束主循环，跳过现有确认逻辑。
                m_closePendingAfterFenceTimeout = true;
                setPlatformWindowShouldClose(window.getWindowHandle(), false);
            }
            return;
        }
#endif
        if ( waitResult != vk::Result::eSuccess ) {
            stopRendering(window, "vkWaitForFences", waitResult);
            return;
        }
    }
    const auto fenceEnd = profileTimePoint(renderProfileLoggingEnabled);

    // 等待结束后仍应在取图前替换与窗口不匹配的交换链。
    if ( needsRecreate ) {
        int w = 0, h = 0;
        window.getFramebufferSize(w, h);
        // 最小化返回零 framebuffer，保留脏位以便窗口恢复后重建。
        if ( w == 0 || h == 0 ) return;

        triggerRecreate(window);
        return;
    }

    // 在 UI 更新前 acquire 可把 FIFO 垂直同步等待放在帧首；返回时
    // image-available semaphore 会在目标图像真正可写后触发。
    const auto acquireStart = profileTimePoint(renderProfileLoggingEnabled);
    vk::ResultValue<uint32_t> imageResult =
        m_vkLogicalDevice.acquireNextImageKHR(
            m_vkSwapChain.m_swapchain,
            std::numeric_limits<uint64_t>::max(),
            m_imageAvailableSems[m_currentFrameIndex]);
    const auto acquireEnd = profileTimePoint(renderProfileLoggingEnabled);

#ifdef MMM_MOBILE
    // Surface 丢失时 acquire 没有提供有效图像，不能提交或访问 imageIndex。
    // 重建延迟到下一帧先消费平台事件后进行，避免在旧原生窗口上立即重试。
    if ( imageResult.result == vk::Result::eErrorSurfaceLostKHR ) {
        window.markSurfaceChanged();
        return;
    }
#endif
    if ( imageResult.result == vk::Result::eErrorOutOfDateKHR ) {
        // surface 已失配时立即同步重建，当前 acquire 没有可提交图像。
        triggerRecreate(window);
        return;
    } else if ( imageResult.result != vk::Result::eSuccess &&
                imageResult.result != vk::Result::eSuboptimalKHR ) {
        XWARN("acquire ImageKHR failed: {}",
              static_cast<int>(imageResult.result));
        return;
    }

    // eSuboptimalKHR 仍提供合法图像；Android 由真实尺寸与失效事件决定重建，
    // 桌面继续通过 present 结果标记下一轮重建。
    uint32_t imageIndex = imageResult.value;

    // 驱动索引必须落在当前交换链缓存中；越界时不能访问 framebuffer 或
    // semaphore。
    if ( imageIndex >= m_vkSwapChain.m_vkImageBuffers.size() ) {
        XERROR("Invalid image index acquired: {}", imageIndex);
        return;
    }

    // acquire 阻塞解除后再轮询事件，使 UI 使用尽可能接近呈现时刻的输入状态。
#ifndef MMM_MOBILE
    const auto pollStart = profileTimePoint(renderProfileLoggingEnabled);
    // 桌面继续保留 acquire 后采样输入的时序，避免本次 Android 改动影响延迟。
    // Android 已在本帧开头轮询，不能重复把同一平台事件提交给 ImGui。
    window.pollEvents();
    const auto pollEnd = profileTimePoint(renderProfileLoggingEnabled);
#    ifdef _WIN32
    if ( m_closePendingAfterFenceTimeout ) {
        // 已取得图像，接下来的正常 UI 更新可以接管关闭确认。
        m_closePendingAfterFenceTimeout = false;
        setPlatformWindowShouldClose(window.getWindowHandle(), true);
    }
#    endif
#endif

    // 后端顺序先更新 Vulkan/GLFW 状态，再由 ImGui::NewFrame 建立当前 UI 帧。
    const auto newFrameStart = profileTimePoint(renderProfileLoggingEnabled);
    ImGui_ImplVulkan_NewFrame();
#ifdef MMM_MOBILE
    // SDL 后端负责坐标、DPI、鼠标合成和标准输入，不增加编辑手势映射。
    // Vulkan 后端仍使用原有字体图集、纹理与渲染回调。
    ImGui_ImplSDL3_NewFrame();
#else
    ImGui_ImplGlfw_NewFrame();
#endif
    ImGui::NewFrame();

#ifdef MMM_IOS
    // SDL 以逻辑点返回安全区，单位与 ImGui 一致。只调整工作区，
    // Vulkan 的渲染目标仍覆盖整个屏幕。每帧在提交界面前读取窗口缓存，
    // 系统旋转或分屏改变边界后，不把旧的缺口和手势边缘位置带进布局。
    SDL_Rect safeArea{};
    if ( SDL_GetWindowSafeArea(window.getWindowHandle(), &safeArea) &&
         safeArea.w > 0 && safeArea.h > 0 ) {
        auto* viewport = ImGui::GetMainViewport();
        viewport->WorkPos =
            ImVec2(viewport->Pos.x + safeArea.x, viewport->Pos.y + safeArea.y);
        viewport->WorkSize = ImVec2(safeArea.w, safeArea.h);
    }
#endif

    // 每帧借用当前编辑器配置，不复制完整 DTO；软件光标还要求管理器已经初始化。
    auto&      editorCfg = Config::AppConfig::instance().getEditorConfig();
    const bool softwareCursorAvailable =
        m_cursorManager &&
        editorCfg.settings.cursorStyle == Config::CursorStyle::Software;
    if ( softwareCursorAvailable ) {
        // 先让 ImGui 不绘制默认鼠标，稍后 CursorManager 在 UI draw list
        // 中追加皮肤光标。
        ImGui::SetMouseCursor(ImGuiMouseCursor_None);
    }
    const auto newFrameEnd = profileTimePoint(renderProfileLoggingEnabled);

    // 钩子可在 UI 前处理低频脏资源；调用顺序与传入 span
    // 一致，空指针契约由调用方 维护（离屏任务收集处仍防御空项）。
    const auto prepareStart = profileTimePoint(renderProfileLoggingEnabled);
    for ( auto& graphicUserHook : graphicUserHooks ) {
        graphicUserHook->onPrepareResources(m_vkPhysicalDevice,
                                            m_vkLogicalDevice,
                                            m_vkSwapChain,
                                            m_vkCommandPool,
                                            m_LogicDeviceGraphicsQueue);
    }
    const auto prepareEnd = profileTimePoint(renderProfileLoggingEnabled);

    // 所有 UI 钩子先更新 ImGui 控件，再统一追加中央通知和软件光标覆盖层。
    const auto updateUiStart = profileTimePoint(renderProfileLoggingEnabled);
    for ( auto& graphicUserHook : graphicUserHooks ) {
        graphicUserHook->onUpdateUI();
    }

    // 输入法预编辑和通知属于主视口，必须在文本框之后、软件光标之前绘制。
    // 此时业务控件已经处理完输入，覆盖层不能再提交可抢占焦点的控件。
    m_vkContext.drawOverlays();

    // 读取 UI 命中测试最终选择的光标；窗口缩放形状即使软件模式也交给系统绘制。
    const ImGuiMouseCursor currentMouseCursor = ImGui::GetMouseCursor();
    const bool             useNativeResizeCursor =
        softwareCursorAvailable && isNativeResizeCursor(currentMouseCursor);

#ifndef MMM_MOBILE
    if ( useNativeResizeCursor ) {
        // 原生缩放光标与平台非客户区 hit-test 对齐，避免皮肤光标方向滞后。
        applyNativeCursor(window.getWindowHandle(), currentMouseCursor);
    } else if ( softwareCursorAvailable ) {
        // 普通软件光标模式隐藏系统指针，防止一帧出现双光标。
        hideNativeCursor(window.getWindowHandle());
    } else {
        // 软件资源不可用或配置选择系统样式时完整跟随 ImGui 光标枚举。
        applyNativeCursor(window.getWindowHandle(), currentMouseCursor);
    }

#endif
    // Resize 状态不绘制软件光标；其他状态把粒子寿命覆盖和鼠标位置写入 draw
    // list。
    if ( softwareCursorAvailable && !useNativeResizeCursor ) {
        m_cursorManager->UpdateAndDraw(m_cursorSmokeLifeOverride);
    }
    const auto updateUiEnd = profileTimePoint(renderProfileLoggingEnabled);

    const auto imguiRenderStart = profileTimePoint(renderProfileLoggingEnabled);
    // 冻结本帧 UI 并生成随后录入主 render pass 的顶点、索引和命令列表。
    ImGui::Render();
    const auto imguiRenderEnd = profileTimePoint(renderProfileLoggingEnabled);

    // 任务列表跨帧复用容量；每个 hook 把内部任务数量展开为稳定的 hook/index
    // 对。
    m_offscreenRecordTasks.clear();
    for ( auto& graphicUserHook : graphicUserHooks ) {
        if ( !graphicUserHook ) {
            continue;
        }

        // 数量在当前帧收集后视为固定，录制期间 hook 不得改变索引含义。
        const uint32_t taskCount =
            graphicUserHook->getOffscreenRecordTaskCount();
        for ( uint32_t taskIndex = 0; taskIndex < taskCount; ++taskIndex ) {
            m_offscreenRecordTasks.push_back({ graphicUserHook, taskIndex });
        }
    }

    const auto commandSetupStart =
        profileTimePoint(renderProfileLoggingEnabled);

    // fence 已确认该帧槽空闲，现在可重置并重新录制其主 command buffer。
    auto& currentCmdBuffer = m_vkCommandBuffers[m_currentFrameIndex];
    (void)currentCmdBuffer.reset();

    // 主命令缓冲每帧只提交一次，OneTimeSubmit 允许驱动优化内部跟踪。
    vk::CommandBufferBeginInfo commandBufferBeginInfo;
    commandBufferBeginInfo
        // 设置用法
        // 只提交一次,提交完就不用了
        .setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    // 复制创建信息使本帧 extent 在录制过程中稳定，不重复查询交换链成员。
    auto swapchainCreateInfo = m_vkSwapChain.info();
    // 清除值顺序与 render pass 附件契约一致：颜色在索引 0，深度模板在索引 1。
    std::array<vk::ClearValue, 2> clearValues;
    auto                          clearColor = s_clear_color;
    if ( m_vkContext.m_windowResourceMode == VKWindowResourceMode::Bootstrap ) {
        // 透明交换链用全零色；圆角边缘通过预乘 Alpha 与桌面混合。
        // 不支持透明时底色由启动主题提供，避免圆角外露出灰色块。
        const auto bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
        clearColor    = swapchainCreateInfo.compositeAlpha ==
                                vk::CompositeAlphaFlagBitsKHR::eOpaque
                            ? std::array<float, 4>{ bg.x, bg.y, bg.z, 1.0f }
                            : std::array<float, 4>{};
    }
    clearValues[0].setColor(vk::ClearColorValue(clearColor));
    clearValues[1].setDepthStencil({ 1.0f, 0 });

    // 只有线程池存在且任务多于一个时并行；单任务走主缓冲可避免调度与 latch
    // 成本。
    auto* offscreenRecordThreadPool =
        MMM::Runtime::AppThreadPool::instance().get();
    const bool useParallelOffscreenRecord =
        offscreenRecordThreadPool && m_offscreenRecordTasks.size() > 1;
    if ( useParallelOffscreenRecord ) {
        // 槽位只在任务数量达到新高水位时扩容，每个槽拥有独立 command pool。
        ensureOffscreenRecordSlots(m_offscreenRecordTasks.size());
    }

    // 主缓冲可与工作线程中的离屏缓冲并行 begin，因为它们不共享 command pool。
    (void)currentCmdBuffer.begin(commandBufferBeginInfo);
    const auto commandSetupEnd = profileTimePoint(renderProfileLoggingEnabled);

    // recordFrameIndex 同时选择主帧槽和每个离屏槽对应缓冲，生命周期覆盖 latch。
    const auto offscreenStart = profileTimePoint(renderProfileLoggingEnabled);
    const uint32_t recordFrameIndex =
        static_cast<uint32_t>(m_currentFrameIndex);
    if ( useParallelOffscreenRecord ) {
        // latch 计数与已展开任务一一对应，主线程在所有 command buffer end
        // 后继续。
        std::latch offscreenLatch(
            static_cast<std::ptrdiff_t>(m_offscreenRecordTasks.size()));
        for ( size_t taskSlot = 0; taskSlot < m_offscreenRecordTasks.size();
              ++taskSlot ) {
            // 任务描述与 command buffer 句柄按值捕获；只有 latch
            // 以引用跨线程共享。
            const OffscreenRecordTask task = m_offscreenRecordTasks[taskSlot];
            vk::CommandBuffer taskCmd = m_offscreenRecordSlots[taskSlot]
                                            .commandBuffers[recordFrameIndex];
            offscreenRecordThreadPool->enqueue_void(
                [task, taskCmd, recordFrameIndex, &offscreenLatch]() mutable {
                    // 每个工作任务独占槽位 pool/command
                    // buffer，无需在此加互斥锁。
                    (void)taskCmd.reset();
                    vk::CommandBufferBeginInfo taskBeginInfo;
                    taskBeginInfo.setFlags(
                        vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
                    (void)taskCmd.begin(taskBeginInfo);
                    if ( task.hook ) {
                        // hook 只能录制自己的离屏目标，不得开始主交换链 render
                        // pass。
                        task.hook->onRecordOffscreenTask(
                            taskCmd, recordFrameIndex, task.taskIndex);
                    }
                    (void)taskCmd.end();
                    // command buffer 完成 end
                    // 后才通知主线程，可立即纳入提交数组。
                    offscreenLatch.count_down();
                });
        }
        // 固定等待当前帧已提交的有限任务，不用超时窗口猜测命令是否录制完成。
        offscreenLatch.wait();
    } else {
        // 串行路径把离屏 pass 直接录入主缓冲，天然保持任务顺序且无需额外提交。
        for ( const auto& task : m_offscreenRecordTasks ) {
            if ( task.hook ) {
                task.hook->onRecordOffscreenTask(
                    currentCmdBuffer, recordFrameIndex, task.taskIndex);
            }
        }
    }
    const auto offscreenEnd = profileTimePoint(renderProfileLoggingEnabled);

    const auto mainRecordStart = profileTimePoint(renderProfileLoggingEnabled);
    {
        // 主 render area 始终覆盖交换链实际
        // extent，不使用可能已被钳制前的窗口请求值。
        vk::Rect2D renderArea;
        renderArea = { { 0,
                         0,
                         swapchainCreateInfo.imageExtent.width,
                         swapchainCreateInfo.imageExtent.height } };

        // 主 pass 绑定 acquire 返回图像对应的
        // framebuffer，并在开始时应用清除值。
        vk::RenderPassBeginInfo renderPassBeginInfo;
        renderPassBeginInfo.setRenderPass(m_vkRenderPass.getRenderPass())
            .setRenderArea(renderArea)
            .setFramebuffer(
                m_vkSwapChain.m_vkImageBuffers[imageIndex].vk_frameBuffer)
            .setClearValues(clearValues);

        // ImGui 作为主 pass
        // 当前唯一绘制内容写入交换链颜色附件；离屏任务已在此前
        // 完成录制，提交顺序保证其输出可供 UI 纹理采样。
        currentCmdBuffer.beginRenderPass(renderPassBeginInfo, {});
        {
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(),
                                            currentCmdBuffer);
        }
        // endRenderPass 完成附件最终布局转换，随后结束整份主 command buffer。
        currentCmdBuffer.endRenderPass();
    }
    (void)currentCmdBuffer.end();
    const auto mainRecordEnd = profileTimePoint(renderProfileLoggingEnabled);

    // 提交数组跨帧复用容量。并行录制时先按任务顺序加入全部离屏缓冲，最后加入
    // 主缓冲；串行路径的离屏命令已经包含在主缓冲中。
    m_frameSubmitCommandBuffers.clear();
    if ( useParallelOffscreenRecord ) {
        for ( size_t taskSlot = 0; taskSlot < m_offscreenRecordTasks.size();
              ++taskSlot ) {
            m_frameSubmitCommandBuffers.push_back(
                m_offscreenRecordSlots[taskSlot]
                    .commandBuffers[recordFrameIndex]);
        }
    }
    // vector 只保存本帧借用句柄，queue submit 返回后仍可清空；命令资源由各自
    // pool 持有，并由 fence 约束下一次重置时机。
    m_frameSubmitCommandBuffers.push_back(currentCmdBuffer);

    // acquire semaphore 只需阻止交换链颜色附件写入；更早的离屏命令可先执行，
    // 从而与呈现图像等待重叠。数组长度与单个 wait semaphore 一致。
    vk::PipelineStageFlags waitStages[] = {
        vk::PipelineStageFlagBits::eColorAttachmentOutput
    };
    // 一次 queue submit 保留 command buffer 数组顺序，等待 acquire 后在目标图像
    // 写入，并以 imageIndex 对应 semaphore 通知 present。
    vk::SubmitInfo submitInfo;
    submitInfo.setCommandBuffers(m_frameSubmitCommandBuffers)
        .setWaitSemaphores(m_imageAvailableSems[m_currentFrameIndex])
        .setWaitDstStageMask(waitStages)
        .setSignalSemaphores(m_renderFinishedSems[imageIndex]);
    const auto submitStart = profileTimePoint(renderProfileLoggingEnabled);
    // 仅在即将绑定实际提交时重置 Fence，Surface 失效早退不会造成下一帧死锁。
    // 只有完成命令录制且已取得图像，才能把这次提交与当前帧槽绑定。
    const auto fence       = m_cmdAvailableFences[m_currentFrameIndex];
    const auto resetResult = m_vkLogicalDevice.resetFences(fence);
    if ( resetResult != vk::Result::eSuccess ) {
        stopRendering(window, "vkResetFences", resetResult);
        return;
    }
    const auto submitResult =
        m_LogicDeviceGraphicsQueue.submit(submitInfo, fence);
    if ( submitResult != vk::Result::eSuccess ) {
        // 失败的提交可能从未绑定 Fence，也不会发出呈现要等的信号。
        // 已取得的图像和信号量随交换链一起释放，不能直接重试本帧。
        // 保持帧索引不变，使错误日志仍对应实际失败的那次提交。
        stopRendering(window, "vkQueueSubmit", submitResult);
        return;
    }
    const auto submitEnd = profileTimePoint(renderProfileLoggingEnabled);

    // present 绑定本次 acquire 的同一交换链与图像索引，并等待渲染完成
    // semaphore。
    vk::PresentInfoKHR presentInfo;
    presentInfo.setImageIndices(imageIndex)
        .setSwapchains(m_vkSwapChain.m_swapchain)
        .setWaitSemaphores(m_renderFinishedSems[imageIndex]);

    const auto presentStart = profileTimePoint(renderProfileLoggingEnabled);
    vk::Result presentResult =
        m_LogicDevicePresentQueue.presentKHR(presentInfo);
    const auto presentEnd = profileTimePoint(renderProfileLoggingEnabled);

#ifdef MMM_MOBILE
    // present 前已经提交的 GPU 工作仍受原 Fence 保护，恢复路径先等待设备。
    // 不重置帧索引或业务视图，下一轮只替换平台呈现资源。
    if ( presentResult == vk::Result::eErrorSurfaceLostKHR )
        window.markSurfaceChanged();
#endif
    // Android 当前由系统合成旋转，Identity 与 currentTransform
    // 不同时可以持续返回
    // eSuboptimalKHR。该状态仍允许呈现；每帧重建不能消除旋转差异，反而反复等待
    // device idle 和重新分配图像。真实尺寸、Surface 失效与 OutOfDate
    // 仍会触发重建。 桌面保留既有 Suboptimal
    // 重建策略，不改变窗口缩放和多视口路径。
    if ( presentResult == vk::Result::eErrorOutOfDateKHR
#ifndef MMM_MOBILE
         || presentResult == vk::Result::eSuboptimalKHR
#endif
    ) {
        // 当前提交已经完成，延迟到下一帧入口按统一安全路径重建交换链。
        m_vkSwapChain.markDirty();
    } else if ( presentResult != vk::Result::eSuccess &&
                presentResult != vk::Result::eSuboptimalKHR ) {
        XWARN("Present failed: {}", static_cast<int>(presentResult));
    }

    // 只有成功走到提交/呈现后的完整帧才轮转槽位；早退仍保留当前 fence 语义。
    ++m_currentFrameIndex %= MAX_FRAMES_IN_FLIGHT;

    // 平台窗口由 ImGui 后端拥有独立交换链；在主窗口提交后更新，激活边沿还会
    // 恢复整组原生窗口 Z 序。
    const auto platformStart = profileTimePoint(renderProfileLoggingEnabled);
#ifndef MMM_MOBILE
    ImGuiIO&    io               = ImGui::GetIO();
    GLFWwindow* mainWindowHandle = window.getWindowHandle();
    const bool  mainWindowActivated =
        consumeMainWindowActivation(mainWindowHandle);
    if ( io.ConfigFlags & ImGuiConfigFlags_ViewportsEnable ) {
        // UpdatePlatformWindows
        // 先创建、移动或销毁原生视口，随后才能遍历有效句柄。
        ImGui::UpdatePlatformWindows();
        const auto& viewports = ImGui::GetPlatformIO().Viewports;
        if ( mainWindowActivated ) {
            // ImGui 后端只在更新完视口后提供有效的 PlatformHandle。
            std::vector<GLFWwindow*> group;
            group.reserve(static_cast<std::size_t>(viewports.Size));
            for ( const auto* viewport : viewports ) {
                if ( !viewport || !viewport->PlatformHandle ||
                     viewport->PlatformHandle == mainWindowHandle )
                    continue;
                group.push_back(
                    static_cast<GLFWwindow*>(viewport->PlatformHandle));
            }
            // 激活边沿才创建窗口列表，焦点和 Z 序操作由桌面后端执行。
            window.raiseViewportGroup(group);
        }
        if ( window.usesNativeViewportDecoration() ) {
            for ( const auto* viewport : viewports ) {
                if ( viewport && viewport->PlatformHandle )
                    window.refreshNativeViewportDecoration(
                        static_cast<GLFWwindow*>(viewport->PlatformHandle));
            }
        }
        // 由 ImGui GLFW/Vulkan 后端分别录制并呈现所有非主视口。
        ImGui::RenderPlatformWindowsDefault();
    }
#endif
    const auto platformEnd = profileTimePoint(renderProfileLoggingEnabled);
    // 帧总耗时包含多视口平台更新；主交换链 present 与平台窗口 present 分列在
    // present、platformWindows 两个阶段，避免把二者混作同一阻塞点。
    const auto frameProfileEnd = profileTimePoint(renderProfileLoggingEnabled);

    if ( renderProfileLoggingEnabled ) {
        // 仅完整帧在此统一提交所有阶段耗时，保证每个 stat 分母相同。
        ++profile.frameCount;
        profile.total.add(
            elapsedMilliseconds(frameProfileStart, frameProfileEnd));
        profile.fence.add(elapsedMilliseconds(fenceStart, fenceEnd));
        profile.acquire.add(elapsedMilliseconds(acquireStart, acquireEnd));
        profile.pollEvents.add(elapsedMilliseconds(pollStart, pollEnd));
        profile.newFrame.add(elapsedMilliseconds(newFrameStart, newFrameEnd));
        profile.prepareResources.add(
            elapsedMilliseconds(prepareStart, prepareEnd));
        profile.updateUi.add(elapsedMilliseconds(updateUiStart, updateUiEnd));
        profile.imguiRender.add(
            elapsedMilliseconds(imguiRenderStart, imguiRenderEnd));
        profile.commandSetup.add(
            elapsedMilliseconds(commandSetupStart, commandSetupEnd));
        profile.offscreenRecord.add(
            elapsedMilliseconds(offscreenStart, offscreenEnd));
        profile.mainRecord.add(
            elapsedMilliseconds(mainRecordStart, mainRecordEnd));
        profile.submit.add(elapsedMilliseconds(submitStart, submitEnd));
        profile.present.add(elapsedMilliseconds(presentStart, presentEnd));
        profile.platformWindows.add(
            elapsedMilliseconds(platformStart, platformEnd));
        // 两秒窗口到期时才写日志；未到期只保留常量时间累加状态。
        profile.logIfReady(frameProfileEnd);
    }
}

}  // namespace MMM::Graphic
