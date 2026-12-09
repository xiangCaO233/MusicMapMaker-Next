#include "../imguivk/context/VKContextStartupDiagnostics.h"
#include "graphic/imguivk/VKContext.h"
#include "log/colorful-log.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#ifdef MMM_IOS
#    include <stdlib.h>
#endif

namespace MMM::Graphic
{
/// @brief 移动端使用 SDL3 初始化窗口系统，保留上下文原有的启动顺序。
/// @warning 启动低频路径：加载设备 Vulkan loader，不能在帧循环重复调用。
void VKContext::initGLFW()
{
#ifdef MMM_IOS
    // 在首次查询 Vulkan 前设置 MoltenVK 的默认值，保留启动环境给出的覆盖值。
    // 在 vkEndCommandBuffer 编码 Metal 命令可错开 ProMotion 合成器的取样窗口，
    // 减少播放时重复显示旧帧。交换链仍按原有的 Fence 和信号量顺序提交。
    if ( ::setenv("MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS", "1", 0) != 0 ) {
        XWARN("Failed to configure MoltenVK command buffer prefilling");
    }
    // 启动画面和正式编辑器都是 SDL 窗口。初始化视频前限制两者的方向，
    // 与应用束声明保持一致，系统从竖屏桌面打开时也会切到横屏。
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
    // 只初始化视频引用，不能用全局 SDL_Quit 关闭仍由音频引擎持有的子系统。
    // loader 选择交给 SDL，避免误载桌面 Vulkan loader 或固定厂商驱动路径。
    if ( !SDL_InitSubSystem(SDL_INIT_VIDEO)
#ifndef MMM_IOS
         || !SDL_Vulkan_LoadLibrary(nullptr)
#endif
    ) {
        failInitialization("Failed to initialize SDL3 video: " +
                           std::string(SDL_GetError()));
        return;
    }
    // 诊断仍使用原上下文的收集流程，手机初始化错误可以从同一日志入口定位。
    // 窗口创建在视频子系统成功后由既有 NativeWindow 生命周期完成。
    m_diagnostics->addStartupDiagnostic("Window backend: SDL3");
    m_diagnostics->collectVulkanLoaderDiagnostics();
}
/// @brief 从 SDL 查询真实 Android WSI 扩展，不借用宿主的 X11 或 Wayland 列表。
void VKContext::registerGLFWExtensions()
{
    // SDL 返回扩展名称的借用数组，不能释放或缓存到视频子系统关闭之后。
    // 使用设备实际 WSI 扩展，不按编译宿主推断 surface 平台。
#ifdef MMM_IOS
    // SDL 只负责视图，直接链接的 MoltenVK 提供 Metal WSI 接口。
    // 通用 Surface 扩展与 Metal Surface 共同启用，设备能力仍由上下文统一检查。
    // 静态 MoltenVK 自行枚举设备，实例不依赖桌面 loader 的 portability 扩展。
    // 扩展名称按 Vulkan 公共头与已链接的 Metal 实现建立，避免查询动态 loader。
    m_vkExtensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
    m_vkExtensions.push_back("VK_EXT_metal_surface");
#else
    std::uint32_t      count      = 0;
    const char* const* extensions = SDL_Vulkan_GetInstanceExtensions(&count);
    // 缺少扩展是初始化失败，不能带着空列表继续创建 Vulkan instance。
    // 错误交由现有失败状态收敛，保持构造阶段无异常退出契约。
    if ( !extensions ) {
        failInitialization("Failed to query SDL3 Vulkan extensions.");
        return;
    }
    // 名称存储由 SDL 维护，直到 instance 创建完成前不得关闭视频子系统。
    for ( std::uint32_t i = 0; i < count; ++i )
        m_vkExtensions.push_back(extensions[i]);
#endif
}
/// @brief Vulkan 子资源均已释放后结束 SDL 视频子系统，音频子系统独立管理。
// 释放的是本上下文初始化的视频引用，SDL 音频实例由引擎独立释放。
// Vulkan instance 和 Surface 必须先于这一步销毁，避免回调访问失效窗口。
void VKContext::releaseGLFW()
{
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}
}  // namespace MMM::Graphic
