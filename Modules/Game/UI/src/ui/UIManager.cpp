#include "ui/UIManager.h"

#ifndef MMM_MOBILE
#    include "imgui/audio/StemSeparationJob.h"
#endif
#include "audio/AudioManager.h"
#include "config/AppPaths.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "config/skin/SkinConfig.h"
#include "config/skin/translation/Translation.h"
#include "event/core/EventBus.h"
#include "event/input/translators/ImGuiTranslator.h"
#include "event/input/translators/UniversalCodepoint.h"
#include "event/project/GalleryCanvasAnnotationRequestedEvent.h"
#include "event/project/ProjectEvents.h"
#include "event/ui/GLFWNativeEvent.h"
#include "event/ui/UISettingsTabEvent.h"
#include "event/ui/iwindow/UIWindowKeyEvent.h"
#include "event/ui/iwindow/UIWindowMouseEvent.h"
#include "event/ui/menu/ProjectLoadedEvent.h"
#include "graphic/glfw/window/NativeWindow.h"
#include "graphic/imguivk/VKContext.h"
#include "graphic/imguivk/VKRenderer.h"
#include "imgui/manager/EditorActivityPanel.h"
#include "imgui_internal.h"
#include "log/colorful-log.h"
#include "logic/EditorEngine.h"
#include "mmm/project/Project.h"
#include "network/GalleryClient.h"
#include "network/collaboration/CollaborationRoom.h"
#include "runtime/AppThreadPool.h"
#include "ui/IAuxiliaryWindowView.h"
#include "ui/ICanvasView.h"
#include "ui/ICanvasWorkspaceService.h"
#include "ui/IEditorApplicationService.h"
#include "ui/IParallelUiPreparable.h"
#include "ui/IRenderableView.h"
#include "ui/ITextureLoader.h"
#include "ui/imgui/CanvasTabManager.h"
#include "ui/imgui/ClipboardBridge.h"
#include "ui/imgui/FloatingManagerUI.h"
#include "ui/imgui/MainDockSpaceUI.h"
#ifndef MMM_MOBILE
#    include "ui/ai/EditorAgent.h"
#endif
#include "ui/imgui/ShortcutUtils.h"
#include "ui/imgui/SideBarUI.h"
#include "ui/imgui/audio/AudioSpectrumView.h"
#include "ui/imgui/audio/AudioTrackControllerUI.h"
#include "ui/imgui/audio/AudioWaveformView.h"
#include "ui/imgui/manager/CollaborationView.h"
#include "ui/imgui/manager/CreatorFriendsView.h"
#include "ui/imgui/manager/GalleryInboxView.h"
#include "ui/imgui/manager/GalleryView.h"
#include "ui/imgui/manager/ProjectAudioToolView.h"
#include "ui/imgui/manager/PublicCreatorView.h"
#include "ui/imgui/manager/SettingsView.h"
#include "ui/imgui/markdown/AnnotationImageCache.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"
#include "ui/imgui/menu/actions/tools/BpmMeasurementToolView.h"
#include "ui/imgui/menu/utils/MenuUtil.h"
#include "ui/interaction/EditorActivityInput.h"
#include "ui/interaction/EditorInteraction.h"
#include "ui/layout/CLayWrapperCore.h"
#include "ui/plugin/ToolPluginView.h"
#include "ui/project/ProjectDropRouter.h"
#include "ui/project/ProjectUiLifecycleState.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/walkthrough/WalkthroughService.h"
#include "ui/walkthrough/WalkthroughSpotlight.h"
#include "ui/walkthrough/WelcomeView.h"
#include "ui/workspace/IWorkspacePresentation.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <concurrentqueue.h>
#include <ice/thread/ThreadPool.hpp>
#include <latch>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MMM::UI
{
/// @brief 分别持有视图所有权与工程工作区状态，仅在管理器初始化时分配。
struct UIManager::Impl {
    /// @brief UI 线程注册的视图及其有序索引。
    /// @details 注册表独占视图。能力索引记录同一个视图的名字，
    /// 以便注销时同时收回绘制和纹理入口。
    /// 帧准备和离屏录制缓存只借用视图。回到主线程并等待任务完成后才允许
    /// 遍历后的注销阶段销毁视图。
    struct ViewRegistry {
        /// @brief 所有ui接口
        std::unordered_map<std::string, std::unique_ptr<IUIView>> m_uiviews;

        /// @brief ui接口注册顺序
        std::vector<std::string> m_uiSequence;

        /// @brief 可再渲染ui接口注册顺序
        std::vector<std::string> m_renderableUiSequence;

        /// @brief 主线程筛选的本帧离屏任务，工作线程完成前借用的视图保持有效。
        mutable std::vector<IRenderableView*> m_frameOffscreenRecordViews;

        /// @brief 纹理加载器接口注册顺序
        std::vector<std::string> m_textureLoaderSequence;

        /// @brief 每帧可预先准备 UI 数据的候选视图缓存。
        std::vector<IParallelUiPreparable*> m_uiPrepareCandidates;

        /// @brief 当前帧实际需要执行准备任务的视图缓存。
        std::vector<IParallelUiPreparable*> m_uiPrepareViews;

        /// @brief 当前帧必须在 UI 主线程执行准备的视图缓存。
        std::vector<IParallelUiPreparable*> m_mainThreadUiPrepareViews;

        /// @brief 当前帧允许在线程池执行准备的纯数据视图缓存。
        std::vector<IParallelUiPreparable*> m_parallelUiPrepareViews;

        /// @brief 借用已注册的视图。仅在 UI 线程查找，结果随注销失效。
        /// @warning 帧路径只做一次哈希查找，不分配内存。
        [[nodiscard]] IUIView* find(const std::string& name) const
        {
            const auto entry = m_uiviews.find(name);
            return entry == m_uiviews.end() ? nullptr : entry->second.get();
        }
    };

    /// @brief 接收逻辑线程通知，并由 UI 线程归约和恢复项目工作区。
    /// @details 加载完成事件携带值快照，恢复过程中不用借用逻辑线程的工程。
    /// 加载进度与生命周期分别投递。只有生命周期队列决定活动工程归属。
    struct ProjectWorkspaceCoordinator {
        /// @brief 平台工厂仅在初始化时选择布局策略，不在各视图内判断 Android。
        std::unique_ptr<IWorkspacePresentation> m_workspacePresentation{
            createWorkspacePresentation()
        };
        /// @brief 跨线程投递到 UI 的项目生命周期快照。
        struct ProjectUiLifecycleUpdate {
            /// @brief 本次更新类型。
            ProjectUiLifecycleKind kind{ ProjectUiLifecycleKind::Closed };

            /// @brief 事件对应的项目路径。
            std::filesystem::path projectRoot;

            /// @brief 加载完成时复制的项目工作区。
            ProjectWorkspaceState workspace;

            /// @brief 加载完成时复制的项目音频资源，用于恢复音轨控制器。
            std::vector<AudioResource> audioResources;

            /// @brief 是否包含可用于恢复的项目快照。
            bool hasProjectSnapshot{ false };
        };

        /// @brief 等待 UI 线程应用的新项目工作区快照。
        ProjectWorkspaceState m_pendingProjectWorkspace;
        /// @brief 与待应用工作区一起捕获的项目音频资源快照。
        std::vector<AudioResource> m_pendingProjectAudioResources;
        /// @brief 项目生命周期跨线程更新队列。
        moodycamel::ConcurrentQueue<ProjectUiLifecycleUpdate>
            m_pendingProjectLifecycleUpdates;
        /// @brief 项目加载进度跨线程更新队列。
        moodycamel::ConcurrentQueue<ProjectOpenProgressState>
            m_pendingProjectOpenProgressUpdates;
        /// @brief 项目开始打开事件订阅 ID。
        Event::SubscriptionID m_projectOpenStartedSubId{ 0 };
        /// @brief 项目加载进度事件订阅 ID。
        Event::SubscriptionID m_projectOpenProgressSubId{ 0 };
        /// @brief 项目加载完成事件订阅 ID。
        Event::SubscriptionID m_projectLoadedSubId{ 0 };
        /// @brief 项目关闭完成事件订阅 ID。
        Event::SubscriptionID m_projectClosedSubId{ 0 };
        /// @brief 项目打开失败事件订阅 ID。
        Event::SubscriptionID m_projectOpenFailedSubId{ 0 };
        /// @brief 临时项目保存到正式目录事件订阅 ID。
        Event::SubscriptionID m_temporaryProjectSaveResultSubId{ 0 };
        /// @brief 上一次已应用项目工作区的项目路径。
        std::string m_workspaceProjectPath;

        /// @brief 当前 UI 已确认加载完成的项目根目录。
        std::filesystem::path m_activeProjectRoot;

        /// @brief UI 线程归约后的项目生命周期状态。
        ProjectUiLifecycleState m_projectLifecycleState;

        /// @brief 是否有加载完成后的项目工作区等待应用。
        bool m_projectWorkspaceRestorePending{ false };

        /// @brief UI 线程当前展示的项目加载进度。
        ProjectOpenProgressState m_projectOpenProgress;

        /// @brief 逻辑线程已经发起、但 UI 线程可能尚未消费的项目切换标志。
        /// @warning 写入者为逻辑线程生命周期回调，读取者为 UI 线程；用于阻止
        /// 同一 UI 帧后半段继续读取已关闭项目，必须使用跨线程原子同步。
        std::atomic_bool m_projectTransitionSignal{ false };

        /// @brief 无项目默认工作区是否已经应用。
        bool m_noProjectWorkspaceDefaultApplied{ false };
        /// @brief 下一次允许捕获项目工作区的 ImGui 时间。
        double m_nextWorkspaceCaptureTime{ 0.0 };

        /// @brief 在 UI 线程按到达顺序归约通知并准备待恢复快照。
        /// @warning 每帧消费队列，只移动已有数据，不执行文件 I/O。
        void consumePendingUpdates();
    };

    /// @brief 注册视图在工作区状态及 UI 服务释放之前销毁。
    ViewRegistry m_views;
    /// @brief 队列与恢复状态在管理器整个生命周期内保持稳定。
    ProjectWorkspaceCoordinator m_workspace;

    /// @brief 账号设置和统计窗口的单一 UI 会话；注销视图时释放头像纹理。
    std::unique_ptr<EditorActivityPanel> m_editorActivity;

    /// @brief 原生窗口焦点状态事件订阅 ID。
    Event::SubscriptionID m_nativeWindowFocusSubId{ 0 };
    /// @brief 画布选点打开当前展览侧栏表单的订阅。
    Event::SubscriptionID m_galleryAnnotationSubId{ 0 };
    /// @brief 导航只跨 UI 视图传递稳定标识，不保存会随翻页失效的行指针。
    std::int64_t m_annotationPost = 0;
    /// @brief 批注表收到同帖快照后取走，后一次点击可覆盖未消费的目标。
    std::int64_t m_annotationEntry = 0;
};



namespace
{
/// @brief 主音轨波形窗口的稳定 UIManager 视图名。
///
/// 工作区持久化和动态视图清理都使用该键，不应替换为本地化标题。
constexpr const char* AUDIO_WAVEFORM_VIEW_NAME = "AudioWaveform";

/// @brief 主音轨频谱窗口的稳定 UIManager 视图名。
///
/// 与 AudioSpectrumView 的可见窗口标题相互独立。
constexpr const char* AUDIO_SPECTRUM_VIEW_NAME = "AudioSpectrum";

/// @brief BPM 测量工具窗口的稳定 UIManager 视图名。
///
/// 项目工作区只保存是否打开，不从标题反推身份。
constexpr const char* BPM_MEASUREMENT_TOOL_VIEW_NAME = "BpmMeasurementTool";

/// @brief 项目音频工具窗口的稳定 UIManager 视图名。
///
/// 项目切换时按此键捕获、恢复和清理视图。
constexpr const char* PROJECT_AUDIO_TOOL_VIEW_NAME = "ProjectAudioTool";

/// @brief 独立设置窗口的稳定 UIManager 视图名。
///
/// 设置属于应用级视图，不随项目工作区动态清理。
constexpr const char* SETTINGS_VIEW_NAME = "SettingsWindow";
/// @brief 展览馆的视图注册键，标题随语言变化但键保持不变。
constexpr const char* GALLERY_VIEW_NAME = "Gallery";

/// @brief 独立批注表窗口的稳定 UIManager 视图名。
///
/// 该键用于工作区恢复批注表开关。
constexpr const char* ANNOTATION_TABLE_VIEW_NAME = "AnnotationTableWindow";

/// @brief 主窗口标题栏宿主 ImGui 窗口名。
///
/// 收集原生拖拽阻挡区时排除自身，避免标题栏把全部基础拖拽区域遮掉。
constexpr std::string_view TOP_MENU_BAR_HOST_NAME = "TopMenuBarHost";

/// @brief 判断主窗口当前是否允许播放 UI 交互音效。
/// @param window 主原生窗口观察指针。
/// @return 未最小化或没有绑定窗口时返回 true。
///
/// 无窗口或尚未创建 GLFW handle 的启动阶段允许反馈，由后续音频/UI
/// 状态自行决定是否 实际播放；最小化窗口则禁止无意义交互声。
/// @warning UI 热路径：每帧查询一次 GLFW 窗口标志，只读取平台窗口状态。
bool isInteractionFeedbackAllowed(Graphic::NativeWindow* window)
{
    // 未绑定原生窗口时没有可查询的最小化状态。
    if ( !window || !window->getWindowHandle() ) {
        return true;
    }

#ifdef MMM_MOBILE
    // Android 的后台状态由 SDL 生命周期缓存维护，不访问桌面窗口属性。
    return !window->isMinimized();
#else
    // GLFW_ICONIFIED 为真时窗口不可见，不播放交互反馈。
    return glfwGetWindowAttrib(window->getWindowHandle(), GLFW_ICONIFIED) !=
           GLFW_TRUE;
#endif
}

/// @brief 判断两个拖拽矩形是否相交。
/// @param lhs 第一个矩形。
/// @param rhs 第二个矩形。
/// @return 两个矩形存在正面积交集时返回 true。
///
/// 仅边界接触不视为阻挡；非正面积输入直接拒绝。
bool dragAreasIntersect(const Event::DragArea& lhs, const Event::DragArea& rhs)
{
    // 退化矩形不参与标题栏拖拽几何。
    if ( lhs.w <= 0.0f || lhs.h <= 0.0f || rhs.w <= 0.0f || rhs.h <= 0.0f ) {
        return false;
    }

    // 分离轴条件取反后写成四个严格不等式。
    return lhs.x < rhs.x + rhs.w && lhs.x + lhs.w > rhs.x &&
           lhs.y < rhs.y + rhs.h && lhs.y + lhs.h > rhs.y;
}

/// @brief 判断 ImGui 窗口是否应阻挡主窗口标题栏原生拖拽。
/// @param window 候选 ImGui 窗口。
/// @param viewport 当前主视口。
/// @return 该窗口可阻挡标题栏原生拖拽时返回 true。
///
/// 只考虑主视口中的活动根窗口。子窗口由其根窗口边界覆盖，无鼠标输入窗口不应阻挡
/// 原生拖拽，标题栏宿主自身也必须排除。
bool shouldBlockNativeDragForWindow(const ImGuiWindow&   window,
                                    const ImGuiViewport& viewport)
{
    // 非活动、隐藏或折叠窗口没有可点击内容区域。
    if ( !window.WasActive || window.Hidden || window.Collapsed ) {
        return false;
    }
    // 平台多视口中的独立窗口不属于主原生窗口标题栏坐标系。
    if ( window.Viewport != &viewport ) {
        return false;
    }
    // 子窗口由根窗口处理，无鼠标输入窗口允许事件穿透。
    if ( (window.Flags & ImGuiWindowFlags_ChildWindow) != 0 ||
         (window.Flags & ImGuiWindowFlags_NoMouseInputs) != 0 ) {
        return false;
    }

    // 空名称防御性转换为 string_view，标题栏宿主不阻挡自身。
    const std::string_view name = window.Name ? window.Name : "";
    return name != TOP_MENU_BAR_HOST_NAME;
}

/// @brief 收集遮挡主窗口标题栏原生拖拽区的 ImGui 窗口矩形。
/// @param dragAreas 当前标题栏基础拖拽区域。
/// @return 与基础拖拽区相交且应排除的窗口矩形。
///
/// 返回坐标相对主视口原点，与标题栏 DragArea 事件坐标一致。每个窗口只要命中任一
/// 基础区域就追加一次，避免同一阻挡矩形重复发送。
/// @warning UI 热路径：每帧最多遍历当前 ImGui 根窗口列表；只做几何判断。
std::vector<Event::DragArea> collectNativeDragBlockedAreas(
    const std::vector<Event::DragArea>& dragAreas)
{
    // 无基础拖拽区或 ImGui 尚未初始化时返回空阻挡集合。
    std::vector<Event::DragArea> blockedAreas;
    if ( dragAreas.empty() || !ImGui::GetCurrentContext() ) {
        return blockedAreas;
    }

    // 主视口缺失时无法完成平台坐标换算。
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    if ( !viewport ) {
        return blockedAreas;
    }

    // 最坏按焦点顺序窗口数预留容量，循环内避免反复扩容。
    ImGuiContext& context = *ImGui::GetCurrentContext();
    blockedAreas.reserve(static_cast<size_t>(context.WindowsFocusOrder.Size));
    for ( ImGuiWindow* window : context.WindowsFocusOrder ) {
        // 过滤空指针及不具备阻挡语义的窗口。
        if ( !window || !shouldBlockNativeDragForWindow(*window, *viewport) ) {
            continue;
        }

        // ImGui 窗口矩形从屏幕坐标转换为主视口局部坐标。
        const ImRect    rect    = window->Rect();
        Event::DragArea blocker = {
            rect.Min.x - viewport->Pos.x,
            rect.Min.y - viewport->Pos.y,
            rect.GetWidth(),
            rect.GetHeight(),
        };
        for ( const auto& dragArea : dragAreas ) {
            // 命中任一基础区即可作为整体阻挡矩形提交。
            if ( dragAreasIntersect(blocker, dragArea) ) {
                blockedAreas.push_back(blocker);
                break;
            }
        }
    }
    return blockedAreas;
}

/// @brief 判断视图名是否是项目工作区动态视图。
/// @param name UIManager 中注册的视图名。
/// @return 需要随项目切换清理的动态视图返回 true。
///
/// 音轨控制器通过前缀识别，其余项目工具使用固定键。应用级设置、欢迎页等视图不在
/// 此清单中，切换项目时保持存活。
bool isProjectWorkspaceDynamicView(const std::string& name)
{
    return name.rfind("TrackController_", 0) == 0 ||
           name == AUDIO_WAVEFORM_VIEW_NAME ||
           name == AUDIO_SPECTRUM_VIEW_NAME ||
           name == BPM_MEASUREMENT_TOOL_VIEW_NAME ||
           name == PROJECT_AUDIO_TOOL_VIEW_NAME;
}

/// @brief 查询项目或皮肤中是否仍存在工作区保存的音轨。
/// @param project 当前项目。
/// @param trackId 音轨 ID。
/// @param type 传入工作区保存类型，找到项目资源时会被实际类型覆盖。
/// @param trackName 传入工作区保存名称，找到项目资源时会被实际名称覆盖。
/// @return 音轨存在时返回 true。
///
/// 项目资源优先，并用当前资源类型和 ID 覆盖工作区旧快照。效果音还允许来自皮肤
/// audioPaths；主音轨不能从皮肤音效回退。
bool resolveWorkspaceAudioTrack(
    const std::vector<AudioResource>& audioResources,
    const std::string& trackId, AudioTrackControllerUI::TrackType& type,
    std::string& trackName)
{
    // 项目资源 ID 是工作区恢复的首选稳定标识。
    for ( const auto& resource : audioResources ) {
        if ( resource.m_id == trackId ) {
            // 当前资源类型覆盖持久化快照，兼容项目配置变化。
            type = resource.m_type == AudioTrackType::Main
                       ? AudioTrackControllerUI::TrackType::Main
                       : AudioTrackControllerUI::TrackType::Effect;
            // 项目资源当前使用 ID 作为控制器显示名。
            trackName = resource.m_id;
            return true;
        }
    }

    if ( type == AudioTrackControllerUI::TrackType::Effect ) {
        // 项目未找到的效果音可解析为当前皮肤内置资源。
        auto& skinData = Config::SkinManager::instance().getData();
        if ( skinData.audioPaths.contains(trackId) ) {
            if ( trackName.empty() ) {
                // 旧工作区未保存名称时使用稳定资源 ID。
                trackName = trackId;
            }
            return true;
        }
    }

    return false;
}

/// @brief 判断文本是否拥有指定前缀。
/// @param text 被检查文本。
/// @param prefix 需要匹配的前缀。
/// @return 文本以该前缀开头时返回 true。
///
/// 显式长度检查避免 substr 对短文本产生不必要对象或越界假设。
bool startsWith(std::string_view text, std::string_view prefix)
{
    return text.size() >= prefix.size() &&
           text.substr(0, prefix.size()) == prefix;
}

/// @brief
/// 过滤项目工作区中的多视口平台状态与应用级欢迎页，避免项目覆盖全局窗口。
/// @param iniData 原始 ImGui ini 数据。
/// @return 移除平台 viewport 段和字段后的 ImGui ini 数据。
///
/// 项目只拥有编辑工作区窗口布局，不拥有操作系统平台窗口位置，也不拥有应用级欢迎
/// 页。函数按行保留原始换行与未知字段，仅跳过明确的 section 或 viewport 属性。
std::string sanitizeProjectWorkspaceIni(std::string_view iniData)
{
    // 输出最大不超过输入，提前保留容量避免多次扩容。
    std::string sanitized;
    sanitized.reserve(iniData.size());

    // 标志持续到下一个 section 标题，覆盖整段 Viewport 或 Welcome Window。
    bool   skipViewportSection = false;
    size_t lineStart           = 0;
    while ( lineStart < iniData.size() ) {
        // line 包含原始换行，便于直接追加时保持 ini 文本结构。
        const size_t nextLine = iniData.find('\n', lineStart);
        const size_t lineEnd =
            nextLine == std::string_view::npos ? iniData.size() : nextLine + 1;
        std::string_view line = iniData.substr(lineStart, lineEnd - lineStart);

        // 判断字段时临时移除 CRLF 或 LF，不修改最终保留内容。
        std::string_view lineWithoutEnd = line;
        if ( !lineWithoutEnd.empty() && lineWithoutEnd.back() == '\n' ) {
            lineWithoutEnd.remove_suffix(1);
        }
        if ( !lineWithoutEnd.empty() && lineWithoutEnd.back() == '\r' ) {
            lineWithoutEnd.remove_suffix(1);
        }

        if ( startsWith(lineWithoutEnd, "[Viewport][") ) {
            // 多视口平台段整体由应用和操作系统管理。
            skipViewportSection = true;
        } else if ( startsWith(lineWithoutEnd, "[") ) {
            // 新 section 结束上一跳过状态；欢迎页窗口段单独继续跳过。
            skipViewportSection = startsWith(lineWithoutEnd, "[Window][") &&
                                  lineWithoutEnd.ends_with("###WelcomePage]");
        }

        // 即使普通 Window 段内出现 viewport 字段，也逐项剔除平台绑定信息。
        if ( !skipViewportSection &&
             !startsWith(lineWithoutEnd, "ViewportId=") &&
             !startsWith(lineWithoutEnd, "ViewportPos=") &&
             !startsWith(lineWithoutEnd, "ViewportSize=") &&
             !startsWith(lineWithoutEnd, "ViewportOwned=") ) {
            sanitized.append(line.data(), line.size());
        }

        // 推进到下一原始行，最后无换行行也能正常结束。
        lineStart = lineEnd;
    }

    return sanitized;
}

/// @brief 捕获当前帧可安全传给后台 UI 准备任务的只读快照。
/// @return 当前帧 UI 快照。
///
/// 快照集中读取所有非线程安全 ImGui、皮肤和配置状态。并行准备视图只接收这些值和
/// 稳定字体观察指针，不允许在工作任务中访问全局 UI 单例。
/// @warning UI 热路径：每帧调用，只复制轻量配置和观察指针。
UiFrameSnapshot captureUiFrameSnapshot()
{
    // 配置、皮肤和 ImGui Style 均在当前 UI 帧读取一次。
    auto&       appConfig  = Config::AppConfig::instance();
    const auto& settings   = appConfig.getEditorSettings();
    const auto& aesthetics = settings.aesthetics;
    auto&       skinCfg    = Config::SkinManager::instance();
    const auto& style      = ImGui::GetStyle();

    // DPI 至少为一倍，避免并行测量生成不可交互的极小尺寸。
    UiFrameSnapshot snapshot;
    snapshot.dpiScale = std::max(1.0f, appConfig.getWindowContentScale());
    // Frame 几何来自当前 ImGui 主题和字体状态。
    snapshot.framePadding           = style.FramePadding;
    snapshot.frameHeight            = ImGui::GetFrameHeight();
    snapshot.frameHeightWithSpacing = ImGui::GetFrameHeightWithSpacing();
    // 三类业务字体和 fallback 指针由 SkinManager/ImGui 持有生命周期。
    snapshot.contentFont     = skinCfg.getFont("content");
    snapshot.menuFont        = skinCfg.getFont("menu");
    snapshot.fileManagerFont = skinCfg.getFont("filemanager");
    snapshot.fallbackFont    = ImGui::GetFont();
    snapshot.fontSize        = ImGui::GetFontSize();
    // 翻译版本和字体偏好是布局缓存的重要失效键。
    snapshot.translationVersion = skinCfg.getTranslator().getVersion();
    snapshot.language           = settings.language;
    snapshot.preferredAsciiFont = settings.preferredAsciiFont;
    snapshot.preferredCjkFont   = settings.preferredCjkFont;
    snapshot.fontSizeMultiplier = settings.fontSizeMultiplier;
    snapshot.uiScaleMultiplier  = settings.uiScaleMultiplier;
    // 美学 padding、spacing 与侧栏宽度影响具体视图最小尺寸。
    snapshot.windowPadding      = aesthetics.windowPadding;
    snapshot.itemSpacing        = aesthetics.itemSpacing;
    snapshot.sidebarWidthConfig = skinCfg.getLayoutConfig("side_bar.width");
    return snapshot;
}
}  // namespace

/// @brief 请求下一帧打开应用级欢迎页。
///
/// 只设置边沿标志，实际视图创建和注册在 onUpdateUI 的有效 ImGui 帧中完成。
void UIManager::openWelcome()
{
    m_openWelcome = true;
}
/// @brief 获取 UIManager 持有的引导服务。
/// @return 生命周期与 UIManager 相同的服务引用。
Walkthrough::Service& UIManager::walkthroughService()
{
    return *m_walkthrough;
}
/// @brief 获取当前 UI 管理器独占的演练突出层。
/// @return 仅允许 UI 线程逐帧使用的状态引用。
/// @warning UI 热路径：只解引用稳定 unique_ptr，不进行状态复制。
Walkthrough::Spotlight& UIManager::walkthroughSpotlight()
{
    return *m_walkthroughSpotlight;
}

/// @brief 返回管理器独占的外壳策略，不复制所有权或重新选择平台。
IWorkspacePresentation& UIManager::workspacePresentation()
{
    return *m_impl->m_workspace.m_workspacePresentation;
}

/// @brief 构造 UI 管理器、引导服务、拖放路由并订阅项目生命周期事件。
///
/// 事件回调可能来自非 UI
/// 线程，只构造值更新并写入并发队列，或设置发布/消费明确的
/// 原子标志。视图创建、销毁、工作区恢复和 ImGui 状态加载全部延迟到 UI 帧。
///
/// 欢迎页初始开关来自软件设置；Clay
/// 文本测量桥接在任何布局构建前初始化。自动保存
/// 仅在原生窗口失焦或最小化事件发生时请求，不在事件回调中直接落盘。
UIManager::UIManager() : m_impl(std::make_unique<Impl>())
{
    (void)Interaction::profiles();
    // 在首帧前恢复已保存的创作者会话和本机偏好，采集不依赖设置页或报告可见。
    m_impl->m_editorActivity = std::make_unique<EditorActivityPanel>();


    // 引导进度与页面定义均位于当前配置根，测试可通过隔离配置根保护个人设置。
    m_walkthrough = std::make_unique<Walkthrough::Service>(
        Config::AppPaths::configRootPath() / "walkthrough-progress.json",
        Config::AppPaths::configRootPath() / "walkthroughs");
    // 突出层只保存当前引导和本帧控件几何，不依赖项目或 GPU 资源生命周期。
    m_walkthroughSpotlight = std::make_unique<Walkthrough::Spotlight>();
    // 引导动作通过菜单工具打开项目选择器，不捕获 UIManager 实例。
    m_walkthrough->registerAction("open_folder",
                                  [] { MenuUtil::openProjectFolderPicker(); });
    // 拖放路由由 UIManager 独占并随其销毁。
    m_projectDropRouter = std::make_unique<ProjectDropRouter>();
    // 启动是否显示欢迎页只读取一次，用户可在设置中影响下次启动。
    m_openWelcome = Config::AppConfig::instance()
                        .getEditorSettings()
                        .m_showWelcomeOnStartup;
    // Clay 需要 ImGui 字体测量回调才能计算文本布局。
    CLayWrapperCore::instance().setupClayTextMeasurement();
    // 工具插件视图随应用生存；脚本扫描只在构造和显式重载时发生。
    registerView("ToolPluginView", std::make_unique<ToolPluginView>());
    // 批注内容与任意已打开谱面关联，缓存随 UI 一起创建并在 GPU 停止后回收。
    registerView("AnnotationImages", std::make_unique<AnnotationImageCache>());
    // 登录后即有未读同步，不依赖用户先打开过消息或展览。
    // 视图注册仅建立交付入口，不提前捕获尚未恢复的登录凭据。
    // 计时器按真实登录边沿启动，前台恢复时无需为每个标签单独补轮询。
    registerView(GalleryInboxView::VIEW_NAME,
                 std::make_unique<GalleryInboxView>());
    // 关注窗口隐藏时仍参与登录账号的在线心跳。
    // 关注页消费消息中心交付的关系快照，因此二者必须在同一工作区注册。
    // 移动抽屉和桌面侧栏都只引用这份快照，切换工作区不重置在线状态。
    registerView(CreatorFriendsView::VIEW_NAME,
                 std::make_unique<CreatorFriendsView>());

    // 保存所有订阅 ID，析构时逐项精确注销。
    auto& eventBus = Event::EventBus::instance();
    m_impl->m_workspace.m_projectOpenStartedSubId =
        eventBus.subscribe<Event::ProjectOpenStartedEvent>(
            [this](const Event::ProjectOpenStartedEvent& event) {
                // 发布 transition 信号让同帧其他视图立即停止读取旧项目。
                m_impl->m_workspace.m_projectTransitionSignal.store(
                    true, std::memory_order_release);
                // 具体生命周期转换排队到 UI 线程消费。
                Impl::ProjectWorkspaceCoordinator::ProjectUiLifecycleUpdate
                    update;
                update.kind        = ProjectUiLifecycleKind::OpenStarted;
                update.projectRoot = Config::utf8ToPath(event.m_projectPath);
                m_impl->m_workspace.m_pendingProjectLifecycleUpdates.enqueue(
                    std::move(update));
            });
    m_impl->m_workspace.m_projectOpenProgressSubId =
        eventBus.subscribe<Event::ProjectOpenProgressEvent>(
            [this](const Event::ProjectOpenProgressEvent& event) {
                // 进度事件复制所有文本和值，队列不保留事件引用。
                ProjectOpenProgressState update;
                update.active   = true;
                update.stage    = event.m_stage;
                update.fraction = event.m_fraction;
                update.detail   = event.m_detail;
                m_impl->m_workspace.m_pendingProjectOpenProgressUpdates.enqueue(
                    std::move(update));
            });
    m_impl->m_workspace
        .m_projectLoadedSubId = eventBus.subscribe<Event::ProjectLoadedEvent>(
        [this](const Event::ProjectLoadedEvent& event) {
            // 加载完成更新携带规范化项目根和可选完整 UI 快照。
            Impl::ProjectWorkspaceCoordinator::ProjectUiLifecycleUpdate update;
            update.kind        = ProjectUiLifecycleKind::Opened;
            update.projectRoot = Config::utf8ToPath(event.m_projectPath);

            EditorProjectUiSnapshot snapshot;
            if ( m_editorApplicationService &&
                 m_editorApplicationService->currentProjectUiSnapshot(
                     snapshot) &&
                 snapshot.projectRoot.lexically_normal() ==
                     update.projectRoot.lexically_normal() ) {
                // 只有服务快照与事件根一致时才作为恢复真值。
                update.workspace          = std::move(snapshot.workspace);
                update.audioResources     = std::move(snapshot.audioResources);
                update.hasProjectSnapshot = true;
            }
            m_impl->m_workspace.m_pendingProjectLifecycleUpdates.enqueue(
                std::move(update));
        });
    m_impl->m_workspace
        .m_projectClosedSubId = eventBus.subscribe<Event::ProjectClosedEvent>(
        [this](const Event::ProjectClosedEvent& event) {
            // 关闭事件只排队根路径，当前工作区捕获由 UI 线程按状态处理。
            Impl::ProjectWorkspaceCoordinator::ProjectUiLifecycleUpdate update;
            update.kind        = ProjectUiLifecycleKind::Closed;
            update.projectRoot = event.m_projectPath;
            m_impl->m_workspace.m_pendingProjectLifecycleUpdates.enqueue(
                std::move(update));
        });
    m_impl->m_workspace.m_projectOpenFailedSubId =
        eventBus.subscribe<Event::ProjectOpenFailedEvent>(
            [this](const Event::ProjectOpenFailedEvent& event) {
                // 打开失败会结束 transition
                // 并恢复无项目或旧状态，延迟统一处理。
                Impl::ProjectWorkspaceCoordinator::ProjectUiLifecycleUpdate
                    update;
                update.kind        = ProjectUiLifecycleKind::OpenFailed;
                update.projectRoot = Config::utf8ToPath(event.m_projectPath);
                m_impl->m_workspace.m_pendingProjectLifecycleUpdates.enqueue(
                    std::move(update));
            });
    m_impl->m_workspace.m_temporaryProjectSaveResultSubId =
        eventBus.subscribe<Event::TemporaryProjectSaveResultEvent>(
            [this](const Event::TemporaryProjectSaveResultEvent& event) {
                // 只有保存成功且返回新路径时才切换活动工作区根。
                if ( !event.m_success || event.m_savedProjectPath.empty() ) {
                    return;
                }
                Impl::ProjectWorkspaceCoordinator::ProjectUiLifecycleUpdate
                    update;
                // 临时项目另存后视图状态不变，只更新持久化归属根。
                update.kind = ProjectUiLifecycleKind::RootChanged;
                update.projectRoot =
                    Config::utf8ToPath(event.m_savedProjectPath);
                m_impl->m_workspace.m_pendingProjectLifecycleUpdates.enqueue(
                    std::move(update));
            });
    // 画布或批注表只请求展览的独立编辑弹窗，不改变用户正在看的侧栏。
    // 批注仍由远端保存；项目切换后丢弃旧画布或表格发来的迟到事件。
    m_impl->m_galleryAnnotationSubId =
        eventBus.subscribe<Event::GalleryCanvasAnnotationRequestedEvent>(
            [this](const Event::GalleryCanvasAnnotationRequestedEvent& event) {
                if ( event.m_postId == 0 ||
                     event.m_postId != Logic::EditorEngine::instance()
                                           .currentGalleryPostId() )
                    return;
                if ( auto* gallery = getView<GalleryView>(GALLERY_VIEW_NAME) )
                    gallery->beginAnnotation(
                        event.m_postId, event.m_timeMs, event.m_entryId);
            });
    m_impl->m_nativeWindowFocusSubId =
        eventBus.subscribe<Event::GLFWNativeEvent>(
            [this](const Event::GLFWNativeEvent& event) {
                // 只有明确失焦或最小化事件触发自动保存。
                const bool focusLost =
                    event.type ==
                        Event::NativeEventType::GLFW_WINDOW_FOCUS_CHANGED &&
                    event.hasStateChange && !event.isFocused;
                const bool minimized =
                    event.type == Event::NativeEventType::GLFW_ICONFY_WINDOW;
                if ( !focusLost && !minimized ) return;
                if ( m_editorApplicationService ) {
                    // 服务异步处理保存请求，原生事件回调不做文件 IO。
                    m_editorApplicationService->requestAutoSave(
                        EditorAutoSaveReason::NativeWindowFocusLost);
                }
            });
}

/// @brief 注销全部事件订阅并解除原生文件选择器主窗口绑定。
///
/// 回调均捕获 this，必须在成员析构前移除。订阅 ID
/// 为零表示对应注册未成功或未发生， 逐项检查避免向 EventBus 传入无效 ID。
UIManager::~UIManager()
{
#ifndef MMM_MOBILE
    // 先结束流式请求及录音，避免后台继续访问即将销毁的编辑器服务。
    shutdownEditorAgent();
#endif
    // 先解除外部静态文件选择器对 NativeWindow handle 的观察。
    NativeFileDialog::bindMainWindow(nullptr);
    auto& eventBus = Event::EventBus::instance();
    if ( m_impl->m_workspace.m_projectOpenStartedSubId != 0 ) {
        eventBus.unsubscribe<Event::ProjectOpenStartedEvent>(
            m_impl->m_workspace.m_projectOpenStartedSubId);
    }
    if ( m_impl->m_workspace.m_projectOpenProgressSubId != 0 ) {
        eventBus.unsubscribe<Event::ProjectOpenProgressEvent>(
            m_impl->m_workspace.m_projectOpenProgressSubId);
    }
    if ( m_impl->m_workspace.m_projectLoadedSubId != 0 ) {
        eventBus.unsubscribe<Event::ProjectLoadedEvent>(
            m_impl->m_workspace.m_projectLoadedSubId);
    }
    if ( m_impl->m_workspace.m_projectClosedSubId != 0 ) {
        eventBus.unsubscribe<Event::ProjectClosedEvent>(
            m_impl->m_workspace.m_projectClosedSubId);
    }
    if ( m_impl->m_workspace.m_projectOpenFailedSubId != 0 ) {
        eventBus.unsubscribe<Event::ProjectOpenFailedEvent>(
            m_impl->m_workspace.m_projectOpenFailedSubId);
    }
    if ( m_impl->m_workspace.m_temporaryProjectSaveResultSubId != 0 ) {
        eventBus.unsubscribe<Event::TemporaryProjectSaveResultEvent>(
            m_impl->m_workspace.m_temporaryProjectSaveResultSubId);
    }
    if ( m_impl->m_nativeWindowFocusSubId != 0 ) {
        eventBus.unsubscribe<Event::GLFWNativeEvent>(
            m_impl->m_nativeWindowFocusSubId);
    }
    // 先停止接收画布通知，再销毁响应通知的展览与侧栏视图。
    if ( m_impl->m_galleryAnnotationSubId != 0 )
        eventBus.unsubscribe<Event::GalleryCanvasAnnotationRequestedEvent>(
            m_impl->m_galleryAnnotationSubId);
    // 保持原成员析构顺序，视图的析构可能访问仍存活的编辑器服务。
    m_impl->m_views.m_uiviews.clear();
}

/// @brief 查找视图时只借用注册表仍持有的对象。
/// @warning UI 热路径，只做一次哈希查找。
IUIView* UIManager::findView(const std::string& name) const
{
    return m_impl->m_views.find(name);
}

/// @brief 绑定主原生窗口并同步给原生文件选择器。
/// @param window 非拥有 NativeWindow 指针，可为空以解除绑定。
///
/// UIManager 不管理窗口生命周期；调用方必须在窗口销毁前传入 nullptr
/// 或先销毁管理器。
void UIManager::setNativeWindow(Graphic::NativeWindow* window)
{
    // 保存观察指针供反馈、拖拽区和窗口位置工作区状态使用。
    m_nativeWindow = window;
    // NFD 只需要平台 handle，空窗口对应 nullptr。
    NativeFileDialog::bindMainWindow(window ? window->getWindowHandle()
                                            : nullptr);
}

/// @brief 获取当前绑定的主原生窗口。
/// @return 非拥有指针；尚未绑定时为空。
Graphic::NativeWindow* UIManager::getNativeWindow() const
{
    return m_nativeWindow;
}

/// @brief 绑定当前协作房间观察指针。
/// @param room 由网络层拥有的房间，可为空。
///
/// 视图通过 UIManager 取得房间，但所有权和线程生命周期仍由 Collaboration
/// 服务管理。
void UIManager::setCollaborationRoom(
    Network::Collaboration::CollaborationRoom* room)
{
    m_collaborationRoom = room;
}

/// @brief 缓存侧栏持有的观察指针，热路径无需查找或复制共享所有权。
void UIManager::setCollaborationView(CollaborationView* view)
{
    m_collaborationView = view;
}

/// @brief 来宾只使用已登录账号原先的服务端点，当前网络设置不会重定向邀请。
bool UIManager::joinCreatorInvite(std::string roomId, std::string projectName,
                                  std::string inviteKey)
{
    if ( !m_collaborationView || !isCreatorSignedIn() ) return false;
    const auto session = creatorGallerySession();
    if ( !session || session->m_token.empty() ) return false;
    const auto accepted = m_collaborationView->joinInvitedRoom(
        *this,
        std::move(roomId),
        std::move(projectName),
        std::move(inviteKey),
        { session->m_host, session->m_port, session->m_tls });
    if ( accepted ) {
        if ( auto* layout = getView<FloatingManagerUI>("SideBarManager") )
            layout->restoreSubViewState("title.collaboration_manager", true);
        m_impl->m_workspace.m_workspacePresentation->revealResources();
    }
    return accepted;
}

/// @brief 获取当前协作房间。
/// @return 非拥有房间指针；未连接时为空。
Network::Collaboration::CollaborationRoom*
UIManager::getCollaborationRoom() const
{
    return m_collaborationRoom;
}

/// @brief 获取主窗口的平台边框适配器。
/// @return 窗口和适配器存在时返回非拥有指针，否则为空。
Graphic::IWindowFrameAdapter* UIManager::getWindowFrameAdapter() const
{
    return m_nativeWindow ? m_nativeWindow->getWindowFrameAdapter() : nullptr;
}

/// @brief 查询项目打开或关闭过渡是否仍在进行。
/// @return 跨线程 transition 信号为真时返回 true。
/// @warning UI 热路径：使用 acquire 读取发布状态，不得增加阻塞等待。
bool UIManager::isProjectTransitionInProgress() const
{
    return m_impl->m_workspace.m_projectTransitionSignal.load(
        std::memory_order_acquire);
}

/// @brief 获取 UI 线程最近消费的项目打开进度。
/// @return 仅在下一次生命周期消费前有效的只读引用。
const ProjectOpenProgressState& UIManager::getProjectOpenProgress() const
{
    return m_impl->m_workspace.m_projectOpenProgress;
}

/// @brief 查询 UI 生命周期是否持有活动项目工作区。
/// @return 已完成项目打开且尚未关闭时返回 true。
bool UIManager::hasActiveProjectUiState() const
{
    return m_impl->m_workspace.m_projectLifecycleState.hasActiveProject;
}

/// @brief 查询工作区是否存在真实谱面编辑器标签页。
/// @return 管理器存在且最近工作区快照含真实谱面时返回 true。
/// @warning UI 热路径：只执行一次视图查找和布尔读取。
bool UIManager::hasOpenBeatmapEditor()
{
    const auto* tabs = getView<CanvasTabManager>("CanvasTabManager");
    return tabs && tabs->hasOpenBeatmapCanvas();
}

/// @brief 判断时间线窗口是否正在拖动 Timing 框选区域。
/// @return 时间线正在框选时返回 true。
/// @warning UI 热路径：空格快捷键按下时调用；只读取已注册视图的本地状态。
bool UIManager::isTimelineTimingMarqueeSelecting()
{
    const auto* timeline = getCanvasView("TimelineWindow");
    return timeline && timeline->isTimingMarqueeSelecting();
}

/// @brief 判断时间线窗口是否正在通过抓取工具拖动 Timing。
/// @return 时间线正在拖动 Timing 时返回 true。
/// @warning UI 热路径：空格快捷键按下时调用；只读取已注册视图的本地状态。
bool UIManager::isTimelineTimingDragging()
{
    const auto* timeline = getCanvasView("TimelineWindow");
    return timeline && timeline->isTimingDragging();
}

/// @brief 获取当前 UI 工作区归属的项目根目录。
/// @return UIManager 持有的规范路径引用；无项目时为空。
const std::filesystem::path& UIManager::getActiveProjectRoot() const
{
    return m_impl->m_workspace.m_activeProjectRoot;
}

/// @brief 替换标题栏提供的原生窗口拖拽基础区域。
/// @param areas 主视口局部坐标中的矩形集合。
///
/// 参数按值接收后移动，调用方可在提交后复用原容器；阻挡区在每帧同步时动态计算。
void UIManager::setNativeWindowDragAreas(std::vector<Event::DragArea> areas)
{
    m_nativeWindowDragAreas = std::move(areas);
}

/// @brief 发布当前标题栏拖拽区及其 ImGui 窗口阻挡区。
///
/// 事件消费者据此更新平台命中测试。阻挡区必须每帧根据活动窗口重新收集，基础区则由
/// 顶部菜单布局显式设置。
/// @warning UI 热路径：遍历当前根窗口并发布轻量几何事件，不得做平台阻塞调用。
void UIManager::syncNativeWindowDragAreas()
{
    // 没有原生窗口时没有平台命中测试消费者。
    if ( !m_nativeWindow ) {
        return;
    }

    // 事件携带管理器来源和稳定宿主名，便于平台层区分更新者。
    Event::UpdateDragAreaEvent event;
    event.uiManager    = this;
    event.sourceUiName = std::string(TOP_MENU_BAR_HOST_NAME);
    event.areas        = m_nativeWindowDragAreas;
    // blockedAreas 仅包含与基础拖拽区相交的活动根窗口。
    event.blockedAreas = collectNativeDragBlockedAreas(m_nativeWindowDragAreas);
    Event::EventBus::instance().publish(event);
}

/// @brief 把当前项目视图、ImGui 布局和主窗口位置写入项目工作区对象。
///
/// 仅活动且非过渡项目允许捕获。函数通过应用服务取得可变工作区，视图开关由专用
/// helper 写入，ImGui ini 保留当前完整布局，主窗口 placement 在绑定时一并记录。
/// @warning 低频保存路径：会序列化 ImGui ini 和查询平台窗口，不得逐帧调用。
void UIManager::captureProjectWorkspaceState()
{
    auto& coordinator = m_impl->m_workspace;
    // 过渡中或无项目时不能把临时 UI 状态写入任意项目。
    if ( isProjectTransitionInProgress() ||
         !coordinator.m_projectLifecycleState.hasActiveProject ) {
        return;
    }

    // 应用服务负责项目模型所有权和工作区持久化入口。
    if ( !m_editorApplicationService ) {
        return;
    }
    auto* workspace = m_editorApplicationService->mutableCurrentWorkspace(
        coordinator.m_activeProjectRoot);
    // 根路径不匹配或项目已切换时服务可拒绝返回对象。
    if ( !workspace ) {
        return;
    }
    // 先捕获动态视图及画布开关。
    captureProjectWorkspaceViews(*workspace);

    // 慢速载图时画布可能尚未提交首帧，此时保留磁盘中已保存的完整停靠树。
    const auto* tabs = getView<CanvasTabManager>("CanvasTabManager");
    // 移动外壳保留项目原有桌面布局数据，不能用手机窗口树覆盖它。
    if ( coordinator.m_workspacePresentation->usesDesktopLayout() &&
         (!tabs || !tabs->projectWorkspaceDockRestorePending()) ) {
        size_t      iniSize = 0;
        const char* iniData = ImGui::SaveIniSettingsToMemory(&iniSize);
        if ( iniData && iniSize > 0 ) {
            workspace->m_imguiIniData.assign(iniData, iniSize);
        }
    }

    if ( m_nativeWindow &&
         coordinator.m_workspacePresentation->usesDesktopLayout() ) {
        // 主窗口位置属于项目工作区，但只有绑定原生窗口时才可取得。
        auto& windowState = workspace->m_mainWindow;
        m_nativeWindow->getWindowPlacement(windowState.m_x,
                                           windowState.m_y,
                                           windowState.m_width,
                                           windowState.m_height,
                                           windowState.m_maximized);
        windowState.m_valid = true;
    }
}

/// @brief 打开独立设置窗口，切换到指定标签页并请求中心停靠和聚焦。
/// @param tab 需要激活的设置标签页。
///
/// 视图按稳定键惰性创建；已存在时复用其停靠和表单状态。只有从关闭到打开的边沿
/// 播放弹窗反馈，重复切换标签页不会重复发声。
void UIManager::openSettingsWindow(MMM::Event::SettingsTab tab)
{
    // 先记录原打开状态，视图创建后用于反馈判定。
    auto*      settingsView = getView<SettingsView>(SETTINGS_VIEW_NAME);
    const bool wasOpen      = settingsView && settingsView->isOpen();
    if ( !settingsView ) {
        // 可见标题本地化，注册身份使用固定英文键。
        auto view =
            std::make_unique<SettingsView>(TR("title.settings_manager").data());
        settingsView = view.get();
        registerView(SETTINGS_VIEW_NAME, std::move(view));
    }

    if ( settingsView ) {
        // 打开指定页并请求下一帧中心停靠及键盘焦点。
        settingsView->open(tab);
        settingsView->requestDockToCenter();
        settingsView->requestFocus();
        if ( !wasOpen ) {
            ::MMM::UI::PlayPopupOpenFeedback();
        }
    }
}

/// @brief 惰性创建展览馆，重复点击只聚焦同一个停靠标签。
/// @details 与设置页共用画布区域，不改变谱面和侧栏的当前页签。
void UIManager::openGalleryWindow()
{
    auto& gallery = galleryView();
    if ( !gallery.windowVisible() ) PlayPopupOpenFeedback();
    gallery.open();
}

/// @brief 公开头像、展览入口和消息跳转借用同一组纹理和导航缓存。
GalleryView& UIManager::galleryView()
{
    auto* gallery = getView<GalleryView>(GALLERY_VIEW_NAME);
    if ( !gallery ) {
        auto view = std::make_unique<GalleryView>();
        gallery   = view.get();
        registerView(GALLERY_VIEW_NAME, std::move(view));
    }
    return *gallery;
}

/// @brief 消息入口只在真实的账号登录状态下存在。
void UIManager::openGalleryInbox()
{
    if ( !isCreatorSignedIn() ) return;
    if ( auto* inbox =
             getView<GalleryInboxView>(GalleryInboxView::VIEW_NAME) ) {
        // 重复激活只聚焦原标签。收件提示另有独立送达判定，不随打开操作播放。
        if ( !inbox->windowVisible() ) PlayPopupOpenFeedback();
        inbox->open();
    }
}

/// @brief 桌面侧栏和移动抽屉打开同一个关注列表。
/// @note 关注和取消关注留在资料页完成，打开列表仅刷新心跳和联系人。
void UIManager::openCreatorFriends()
{
    if ( !isCreatorSignedIn() ) return;
    if ( auto* view =
             getView<CreatorFriendsView>(CreatorFriendsView::VIEW_NAME) )
        // 已登录才会暴露关系入口。视图不存在时不启动独立的补偿查询。
        view->open();
}

/// @brief 角标读取 UI 快照，即使没有消息窗口也不阻塞布局。
/// @warning 每帧侧栏调用，只查找稳定视图并取一个整数。
std::int64_t UIManager::galleryUnreadCount()
{
    if ( !isCreatorSignedIn() ) return 0;
    // 窗口隐藏不表示用户已查看消息，计数与标签是否可见无关。
    const auto* inbox = getView<GalleryInboxView>(GalleryInboxView::VIEW_NAME);
    return inbox ? inbox->unread() : 0;
}

namespace
{
/// @brief 将无需交互的数量气泡绘制在前一个入口控件的右上角。
/// @param unread 使用入口对应的账号快照。零值保留原按钮的全部空间。
/// @pre 按钮已提交，期间未插入其它控件或切换窗口。
/// @warning 桌面与移动导航每帧调用，不分配字符串，不增加命中区域。
void drawAccountBadge(std::int64_t unread)
{
    // 计数来自不同的网络协议，非正值一律不绘制。
    if ( unread <= 0 ) return;
    // 角标贴在按钮右上角，超过两位的计数显示为 99+。
    // 导航只需要紧凑的数量提示。完整的未读状态仍由消息页显示。
    // 预留结尾的零字符，绘制列表和文本测量使用完全相同的长度。
    char label[4]{};
    if ( unread > 99 ) {
        label[0] = label[1] = '9';
        label[2]            = '+';
    } else {
        const int tens = static_cast<int>(unread / 10);
        label[0]       = static_cast<char>('0' + (tens ? tens : unread));
        if ( tens ) label[1] = static_cast<char>('0' + unread % 10);
    }
    // 使用按钮的实际屏幕边界，不能以窗口宽度推算。
    // 桌面侧栏可切换为纯图标，移动抽屉则使用整行入口。
    const auto edge = ImGui::GetItemRectMax();
    // 入口本身还要容纳图标与名称。以缩小后的实际数字宽度定位，
    // 避免单条未读消息也覆盖图标主体。字体栈只覆盖气泡，不影响后续提示。
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 0.72F);
    const auto text = ImGui::CalcTextSize(label);
    // 按数字的字高缩放，避免高 DPI 时描边挤占文字空间。
    const float padding = text.y * 0.16F;
    // 侧栏是近方形按钮，利用行间留白让三字符角标避开居中的图标。
    // 移动端宽按钮的右侧已有空白，不需要向相邻行借空间。
    const auto  origin  = ImGui::GetItemRectMin();
    const bool  compact = edge.x - origin.x <= (edge.y - origin.y) * 1.25F;
    const float top     = origin.y - (compact ? text.y * 0.43F : 0.0F);
    // 单个数字也保留圆形轮廓，两位以上才沿水平方向延长。
    const float  width = std::max(text.x, text.y) + 2 * padding;
    const ImVec2 minimum{ edge.x - width, top };
    const ImVec2 maximum{ edge.x, top + text.y + 2 * padding };
    auto*        draw = ImGui::GetWindowDrawList();
    // 使用主题的强调色。根据亮度选择当前主题较有反差的前景，
    // 避免浅色主题下出现白字叠在浅色背景上的情况。
    const auto& accent = ImGui::GetStyleColorVec4(ImGuiCol_TextLink);
    // 只比较同一套皮肤中的相对明暗，不覆盖皮肤提供的透明度。
    const auto brightness = [](const ImVec4& c) {
        return 0.299F * c.x + 0.587F * c.y + 0.114F * c.z;
    };
    const float base     = brightness(accent);
    const auto  contrast = [&](ImGuiCol color) {
        return std::abs(brightness(ImGui::GetStyleColorVec4(color)) - base);
    };
    // 文字色与窗口色一般分居明暗两端。反差相同优先保留文字色。
    const auto ink = contrast(ImGuiCol_Text) >= contrast(ImGuiCol_WindowBg)
                         ? ImGuiCol_Text
                         : ImGuiCol_WindowBg;
    // 直接追加到所在窗口，自动服从停靠区的裁剪与绘制顺序。
    draw->AddRectFilled(minimum,
                        maximum,
                        ImGui::GetColorU32(accent),
                        (maximum.y - minimum.y) * 0.5F);
    draw->AddText({ minimum.x + (width - text.x) * 0.5F, top + padding },
                  ImGui::GetColorU32(ink),
                  label);
    ImGui::PopFont();
}
}  // namespace

/// @brief 桌面侧栏和移动抽屉共享消息未读角标。
/// @warning 只取 UI 缓存。查询消息和确认已读由消息中心负责。
void UIManager::drawGalleryUnreadBadge()
{
    // 写谱邀请通过独立弹窗交接，不计入展览未读消息。
    drawAccountBadge(galleryUnreadCount());
}

/// @brief 将已经确认的消息地址交给展览状态机。
void UIManager::openGalleryComment(std::int64_t post, std::int64_t root,
                                   std::int64_t entry)
{
    galleryView().openComment(post, root, entry);
}

/// @brief 只有目标展览的工程确认加载后才露出讨论内容。
void UIManager::revealGalleryDiscussion()
{
    if ( auto* sidebar = getView<SideBarUI>("SideBarUI") ) {
        // 先消费刚进入展览的可用性边沿，再切回可能已被手动关闭的讨论页。
        sidebar->syncGalleryDiscussion(*this);
        sidebar->setActiveTab(SideBarTab::GalleryDiscussion);
    }
    if ( auto* layout = getView<FloatingManagerUI>("SideBarManager") )
        layout->restoreSubViewState(GALLERY_DISCUSSION_SUB_VIEW_ID, true);
    m_impl->m_workspace.m_workspacePresentation->revealResources();
}

/// @brief 只在展览项目交接完成后打开批注表，避免旧项目误消费新请求。
void UIManager::revealGalleryAnnotation(std::int64_t post, std::int64_t entry)
{
    auto* table = getAuxiliaryWindowView(ANNOTATION_TABLE_VIEW_NAME);
    if ( !table ) return;
    m_impl->m_annotationPost  = post;
    m_impl->m_annotationEntry = entry;
    // 已聚焦时 activateWindow 会切换为关闭，因此始终显式打开。
    // 收到目标后由表格自己设置焦点，不依赖上一帧的可见性。
    table->setWindowOpen(true);
}

/// @brief 仅在表格数据对应这次导航的展览时转交批注标识。
/// @warning UI 线程内的一次性交接，不等待远端刷新。
std::int64_t UIManager::takeGalleryAnnotationTarget(std::int64_t post)
{
    if ( post <= 0 || post != m_impl->m_annotationPost ) return 0;
    return std::exchange(m_impl->m_annotationEntry, 0);
}

/// @brief 公共列表统一采用点击头像或姓名打开详情的动作。
/// @warning 首次创建头像宿主后，可见帧只提交控件和可见资源请求。
void UIManager::drawPublicCreatorIdentity(const std::string& creatorId,
                                          const std::string& digest,
                                          const char* author, float side)
{
    galleryView().drawPublicCreatorIdentity(
        *this, creatorId, digest, author, side);
}

/// @brief 消息中心与讨论区共用同一组评论纹理和放大预览。
/// @warning 可见行按需调用。宿主首次创建后，仅通过注册表借用现有视图。
void UIManager::drawGalleryCommentImages(const std::vector<std::string>& ids)
{
    galleryView().drawPublicCommentImages(*this, ids);
}

/// @brief 将多处公共署名的导航集中到同一个独立标签。
/// @param creatorId 已核验公开身份，匿名或旧服务器可能不提供。
/// @param displayName 公开源上的作者署名，供读取详情时显示。
void UIManager::openPublicCreator(std::string_view creatorId,
                                  std::string_view displayName)
{
    if ( creatorId.empty() ) return;
    auto* view = getView<PublicCreatorView>(PublicCreatorView::VIEW_NAME);
    if ( !view ) {
        // 注册表在当前 update 调用结束后再访问新视图，避免重入来源列表。
        auto created = std::make_unique<PublicCreatorView>();
        view         = created.get();
        registerView(PublicCreatorView::VIEW_NAME, std::move(created));
    }
    // 继续留在当前工程，详情点击不触发临时项目关闭逻辑。
    view->open(*this, creatorId, displayName);
}

/// @brief 以实际加载的只读项目为准，项目切换确认期间不显示新展览讨论。
/// @warning 侧栏每帧调用；不等待项目打开或网络响应。
/// @return 临时展览已打开后为真。旧项目的保存确认不会让新页签提前出现。
/// @details 可用性与鼠标焦点和侧栏绘制顺序无关。
bool UIManager::isGalleryDiscussionAvailable() const
{
    return Logic::EditorEngine::instance().currentGalleryPostId() != 0;
}

/// @brief 借用统一纹理阶段登记的本机批注附件缓存。
/// @return UI 初始化尚未登记视图时返回空。
/// @warning 可见批注按需查询；禁止复制纹理或等待后台任务。
AnnotationImageCache* UIManager::annotationImages()
{
    return getView<AnnotationImageCache>("AnnotationImages");
}

/// @brief 将侧栏绘制委托给持有展览请求与草稿状态的视图。
/// @warning 不创建额外窗口或注册新网络任务。
/// @pre 已进入侧栏容器，视图只使用当前可见区域。
void UIManager::drawGalleryDiscussion()
{
    if ( auto* gallery = getView<GalleryView>(GALLERY_VIEW_NAME) )
        gallery->drawDiscussion();
}

/// @brief 批注表不会直接读取账号资料或单独持有网络任务。
/// @warning UI 热路径，只查现有视图，不创建或打开浏览器。
bool UIManager::drawGalleryAnnotationCreator(std::int64_t post,
                                             std::int64_t entry, float side,
                                             bool detail)
{
    auto* gallery = getView<GalleryView>(GALLERY_VIEW_NAME);
    return gallery && gallery->drawAnnotationCreator(post, entry, side, detail);
}

/// @brief 转交气泡操作，展览关闭后不再接收旧画布的输入。
/// @warning 可见卡片每帧调用，只做注册表查询。
void UIManager::drawGalleryAnnotationActions(std::int64_t post,
                                             std::int64_t entry, float width)
{
    // 不通过 galleryView() 延迟创建视图，避免画布晚到一帧重新打开目录。
    if ( auto* gallery = getView<GalleryView>(GALLERY_VIEW_NAME) )
        gallery->drawAnnotationActions(post, entry, width);
}

/// @brief 让画布和批注表复用当前展览的已授权附件纹理。
/// @warning 每帧按既有视图名查找；不创建视图或发起下载。
const IMarkdownImages* UIManager::galleryAnnotationImages()
{
    return getView<GalleryView>(GALLERY_VIEW_NAME);
}

/// @brief 登录状态使用会话签发者，访客使用全局协作配置读取公开展览。
/// @details 把入口和令牌一起冻结，改变协作设置不会把账号令牌送给另一主机。
std::optional<Network::GallerySession> UIManager::creatorGallerySession() const
{
    if ( m_impl->m_editorActivity ) {
        // 消息与联系人可共用该服务快照，后台任务不再跨线程读取设置。
        // 登录有效时优先使用发放凭据时的地址、端口与传输协议。
        if ( auto session = m_impl->m_editorActivity->gallerySession() )
            return session;
    }
    const auto& server =
        Config::AppConfig::instance().getEditorSettings().collaborationServer;
    if ( server.address.empty() || server.signalingPort == 0 )
        return std::nullopt;
    // 匿名回退只供允许访客的操作，个人提醒在启动时还会检查令牌非空。
    return Network::GallerySession{
        server.address, server.signalingPort, server.useTls, {}
    };
}

/// @brief 请求下一次资源准备阶段重载皮肤相关图形资源。
///
/// 多次请求合并为最后一次选择，完成重载后用目录名提示用户。
/// @warning 低频资源重载路径：只记录请求，实际释放和重建在准备阶段执行。
void UIManager::requestSkinResourceReload(const std::string& skinDirectoryName)
{
    m_pendingSkinDirectory = skinDirectoryName;
}

/// @brief 为新打开的音轨控制器选择默认 Dock 节点。
/// @return 目标 Dock 节点 ID；无法解析时返回 0。
///
/// 优先使用活动非占位画布的 Dock，活动项无效时按工作区顺序寻找首个有效画布，
/// 最后回退主 DockSpace 中心节点。
ImGuiID UIManager::resolveAudioControllerDockId()
{
    // 没有画布工作区服务时无法枚举候选。
    auto* workspace = getCanvasWorkspaceService();
    if ( !workspace ) {
        return 0;
    }
    // fillEntries 返回轻量工作区顺序快照。
    std::vector<CanvasWorkspaceEntry> entries;
    workspace->fillEntries(entries);

    /// 把工作区条目解析为有效 Canvas Dock ID。
    auto resolveEntryDockId = [this](const CanvasWorkspaceEntry& entry) {
        // Logo 占位项没有实际画布窗口。
        if ( entry.isLogoPlaceholder ) {
            return static_cast<ImGuiID>(0);
        }

        // cameraId 也是 UIManager 中 Canvas 视图的注册键。
        auto* canvas = getCanvasView(entry.cameraId);
        if ( !canvas ) {
            return static_cast<ImGuiID>(0);
        }
        return canvas->getDockId();
    };

    // 活动条目最符合用户当前上下文，优先尝试。
    const int32_t activeIndex = workspace->getActiveEntryIndex();
    if ( activeIndex >= 0 &&
         activeIndex < static_cast<int32_t>(entries.size()) ) {
        ImGuiID activeDockId =
            resolveEntryDockId(entries[static_cast<size_t>(activeIndex)]);
        if ( activeDockId != 0 ) {
            return activeDockId;
        }
    }

    // 活动项不可用时按持久化顺序寻找首个真实画布。
    for ( const auto& entry : entries ) {
        ImGuiID dockId = resolveEntryDockId(entry);
        if ( dockId != 0 ) {
            return dockId;
        }
    }

    // 尚无任何画布时使用主 DockSpace 中心节点。
    return MainDockSpaceUI::getCenterDockId();
}

/// @brief 打开音轨控制器并默认停靠到谱面画布标签组。
/// @param trackId 音轨标识符。
/// @param trackName 音轨显示名称。
/// @param type 音轨类型。
///
/// 效果音在打开控制器前请求应用服务确保运行时音轨已加载。视图按 trackId
/// 派生的稳定 键去重，已有控制器只重新请求停靠和焦点。
void UIManager::openAudioTrackController(const std::string& trackId,
                                         const std::string& trackName,
                                         AudioTrackControllerUI::TrackType type)
{
    if ( type == AudioTrackControllerUI::TrackType::Effect ) {
        // 项目或皮肤效果音由应用服务解析并加载，失败不阻止窗口展示。
        if ( m_editorApplicationService ) {
            (void)m_editorApplicationService->ensureEffectAudioTrackLoaded(
                trackId);
        }
    }

    // makeViewName 对 trackId 加统一前缀，供工作区动态视图识别。
    std::string viewName   = AudioTrackControllerUI::makeViewName(trackId);
    auto*       controller = getView<AudioTrackControllerUI>(viewName);
    if ( !controller ) {
        // 空显示名回退稳定 ID，避免无标题窗口。
        auto view = std::make_unique<AudioTrackControllerUI>(
            trackId, trackName.empty() ? trackId : trackName, type);
        controller = view.get();
        registerView(viewName, std::move(view));
    }

    if ( controller ) {
        // Dock 请求与 Focus 请求由控制器在其下一次 update 消费。
        controller->requestDockTo(resolveAudioControllerDockId());
        controller->requestFocus();
    }
}

/// @brief 在 UI 线程发布或释放已校验的访客音频资源包。
/// @warning 低频资源事件调用，共享所有权延长缓存目录寿命；逐帧查询只借用指针。
void UIManager::setCollaborationAudioProject(
    std::shared_ptr<const Project> project)
{
    // 与本机项目独立保存，避免资源浏览意外开启工程编辑或保存入口。
    m_collaborationAudioProject = std::move(project);
}

/// @brief 获取音轨浏览使用的只读项目数据源。
/// @warning UI 每帧查询，只借用已发布资源，不复制 shared_ptr 或获取会话互斥锁。
const Project* UIManager::getAudioProject() const
{
    // 已认证的访客资源包包含映射后的缓存路径；不能回退为房主原始路径。
    if ( m_collaborationAudioProject ) return m_collaborationAudioProject.get();
    return Logic::EditorEngine::instance().getCurrentProject();
}

/// @brief 访客音轨始终只读，即使房主授予全部谱面变更权限。
/// @warning UI 每帧查询，只检查角色与 UI 线程资源所有权，不检查会话变更权限。
bool UIManager::isAudioReadOnly() const
{
    // 缓存包存在时包括断线收尾帧；入房尚未收到资源时也阻止本机音轨写操作。
    // 展览可以播放所有公开音频。涉及文件或资源映射的控件沿用只读门禁。
    return Logic::EditorEngine::instance().currentGalleryPostId() != 0 ||
           m_collaborationAudioProject ||
           (m_collaborationRoom && m_collaborationRoom->isActive() &&
            !m_collaborationRoom->isHost());
}

/// @brief 打开或聚焦当前项目的音频资源布局工具。
///
/// 过渡中或无项目时拒绝打开。视图惰性创建，打开状态通过应用服务立即标记并请求保存，
/// 使项目工作区恢复能够保留该工具。
void UIManager::openProjectAudioTool()
{
    // 专业模式是所有打开来源的共同门禁，包括菜单、工作区与外部工具请求。
    if ( !Config::AppConfig::instance().getEditorSettings().professionalMode )
        return;
    // 工具依赖活动项目资源，不能在无项目或切换窗口中使用。
    if ( !hasActiveProjectUiState() || isProjectTransitionInProgress() ) {
        return;
    }

    // 稳定注册键用于工作区捕获和恢复。
    auto* tool = getView<ProjectAudioToolView>(PROJECT_AUDIO_TOOL_VIEW_NAME);
    const bool wasOpen = tool && tool->isOpen();
    if ( !tool ) {
        // 可见标题来自翻译，所有权交给 UIManager。
        auto view = std::make_unique<ProjectAudioToolView>(
            TR("title.project_audio_tool").data());
        tool = view.get();
        registerView(PROJECT_AUDIO_TOOL_VIEW_NAME, std::move(view));
    }
    // 防御注册失败；正常路径总能取得实例。
    if ( !tool ) return;

    // 设置打开、请求焦点并通知项目模型持久化状态。
    tool->setOpen(true);
    tool->requestFocus();
    if ( m_editorApplicationService ) {
        m_editorApplicationService->markProjectAudioToolOpenAndSave();
    }
    if ( !wasOpen ) {
        ::MMM::UI::PlayPopupOpenFeedback();
    }
}

/// @brief 在专业模式关闭边沿收起项目音频工具并清除持久放置选择。
/// @details 只修改工具状态，不改谱面采样、资源或音频播放计划。
/// 模式来自软件配置，不依赖活动会话锁，也不复制会话共享所有权。
/// 工作区内存先清除，后续正常保存沿用原有项目持久化流程。
/// 关闭视图由本帧正常清理阶段销毁，不在遍历视图更新中删除。
/// @warning UI 热路径常态只有一个布尔比较；关闭边沿才访问工具与项目。
void UIManager::synchronizeProfessionalEditingMode()
{
    const bool enabled =
        Config::AppConfig::instance().getEditorSettings().professionalMode;
    if ( enabled == m_lastProfessionalEditingMode ) return;
    m_lastProfessionalEditingMode = enabled;
    if ( enabled ) return;
    // 旧工具可能在关闭后仍持有选择；关闭之前显式撤销它的放置状态。
    if ( auto* tool =
             getView<ProjectAudioToolView>(PROJECT_AUDIO_TOOL_VIEW_NAME) ) {
        tool->disableProfessionalEditing();
    }
    // 即使工具尚未恢复，也不能把旧工作区的采样选择带入下一次开启。
    if ( auto* project = Logic::EditorEngine::instance().getCurrentProject() ) {
        project->m_settings.m_workspace.m_projectAudioToolSelectedResourceId
            .clear();
        project->m_settings.m_workspace.m_projectAudioToolOpen = false;
    }
}

/// @brief 重新加载当前已打开控制器引用的项目音效。
///
/// 只扫描 TrackController 前缀视图并过滤效果音类型。主音轨由独立 BGM
/// 生命周期管理， 未打开的效果音无需因皮肤重载提前解码。
/// @warning 低频皮肤重载路径：每个已打开音效控制器最多触发一次单文件
/// 解码，禁止放入每帧 UI 更新。
void UIManager::reloadOpenEffectAudioTracks()
{
    // 注册表拥有所有动态控制器，名称前缀先做低成本过滤。
    for ( const auto& [name, view] : m_impl->m_views.m_uiviews ) {
        if ( name.rfind("TrackController_", 0) != 0 || !view ) {
            continue;
        }

        // getActualInstance 处理可能的视图包装层，再按运行时类型使用。
        auto* controller =
            static_cast<AudioTrackControllerUI*>(view->getActualInstance());
        // 非效果控制器不参与此重载路径。
        if ( !controller || controller->getTrackType() !=
                                AudioTrackControllerUI::TrackType::Effect ) {
            continue;
        }
        // 服务根据当前项目或皮肤重新解析同一稳定 ID。
        if ( m_editorApplicationService ) {
            (void)m_editorApplicationService->ensureEffectAudioTrackLoaded(
                controller->getTrackId());
        }
    }
}

/// @brief 在无活动项目时恢复侧栏默认文件浏览器工作区。
///
/// 同时同步 SideBarUI 选中枚举和 FloatingManagerUI
/// 子视图显隐，避免标题栏状态与实际 浮动内容不一致。
void UIManager::applyNoProjectDefaultWorkspace()
{
    if ( auto* sideBar = getView<SideBarUI>("SideBarUI") ) {
        sideBar->setActiveTab(SideBarTab::FileExplorer);
    }
    if ( auto* sideBarManager = getView<FloatingManagerUI>("SideBarManager") ) {
        sideBarManager->restoreSubViewState(
            TabToSubViewId(SideBarTab::FileExplorer), true);
    }
}

/// @brief 在 UI 线程消费项目进度与生命周期并发队列。
///
/// 先合并所有进度更新，再按到达顺序归约生命周期状态。Opened 准备待恢复工作区，
/// Closed/OpenFailed 清理活动根，RootChanged 只迁移同一活动工作区归属。
/// @warning UI 热路径：每帧调用；队列消费只做值移动，不直接执行项目 IO。
void UIManager::Impl::ProjectWorkspaceCoordinator::consumePendingUpdates()
{
    // 进度事件可能高频到达，循环消费到当前队列为空。
    ProjectOpenProgressState progressUpdate;
    while ( m_pendingProjectOpenProgressUpdates.try_dequeue(progressUpdate) ) {
        applyProjectOpenProgress(m_projectOpenProgress,
                                 progressUpdate.stage,
                                 progressUpdate.fraction,
                                 std::move(progressUpdate.detail));
    }

    // 生命周期事件必须保持队列顺序以正确归约状态机。
    ProjectUiLifecycleUpdate update;
    while ( m_pendingProjectLifecycleUpdates.try_dequeue(update) ) {
        // 纯状态转换由 reduce helper 集中定义。
        m_projectLifecycleState =
            reduceProjectUiLifecycleState(m_projectLifecycleState, update.kind);

        switch ( update.kind ) {
        case ProjectUiLifecycleKind::OpenStarted: {
            // 进度详情优先显示项目根末级目录，空时回退完整路径。
            auto detailPath = update.projectRoot.filename();
            if ( detailPath.empty() ) {
                detailPath = update.projectRoot;
            }
            beginProjectOpenProgress(m_projectOpenProgress,
                                     Config::pathToUtf8(detailPath));
            break;
        }
        case ProjectUiLifecycleKind::Opened:
            // 活动根与可选工作区快照在同一事件中切换。
            m_activeProjectRoot                = std::move(update.projectRoot);
            m_noProjectWorkspaceDefaultApplied = false;
            m_pendingProjectWorkspace          = ProjectWorkspaceState{};
            m_pendingProjectAudioResources.clear();
            if ( update.hasProjectSnapshot ) {
                // 快照值移动到 UI 待恢复槽，下一阶段再操作视图。
                m_pendingProjectWorkspace = std::move(update.workspace);
                m_pendingProjectAudioResources =
                    std::move(update.audioResources);
            }
            // 完成进度并 release 发布过渡结束。
            m_projectWorkspaceRestorePending = true;
            finishProjectOpenProgress(m_projectOpenProgress);
            m_projectTransitionSignal.store(false, std::memory_order_release);
            break;
        case ProjectUiLifecycleKind::Closed:
        case ProjectUiLifecycleKind::OpenFailed:
            if ( !m_projectLifecycleState.hasActiveProject ) {
                // 状态机确认无活动项目后才清理根和待恢复数据。
                m_activeProjectRoot.clear();
                m_projectWorkspaceRestorePending = false;
                m_pendingProjectAudioResources.clear();
            }
            if ( update.kind == ProjectUiLifecycleKind::OpenFailed ) {
                // 失败明确结束进度和过渡；普通 Closed 可能属于切换中间态。
                finishProjectOpenProgress(m_projectOpenProgress);
                m_projectTransitionSignal.store(false,
                                                std::memory_order_release);
            }
            break;
        case ProjectUiLifecycleKind::RootChanged:
            // 临时项目另存只在当前确有活动项目时更新根。
            if ( m_projectLifecycleState.hasActiveProject &&
                 !update.projectRoot.empty() ) {
                m_activeProjectRoot = std::move(update.projectRoot);
                m_workspaceProjectPath =
                    Config::pathToUtf8(m_activeProjectRoot);
            }
            break;
        }
    }
}

/// @brief 根据生命周期状态恢复、清理或周期捕获项目工作区。
///
/// 过渡期间完全暂停工作区操作。无项目状态只应用一次默认侧栏；新项目打开时先清理
/// 旧动态视图、加载经过清洗的 ImGui ini、应用主窗口位置，再恢复视图开关。
///
/// 恢复后延迟半秒首次捕获，正常活动项目每两秒更新内存工作区快照。计时使用 ImGui
/// 时间且不阻塞线程，最终落盘由项目保存流程负责。
/// @warning UI 热路径：每帧调用；完整捕获只在低频计时分支发生。
void UIManager::syncProjectWorkspaceState()
{
    auto& coordinator = m_impl->m_workspace;
    // 切换期间旧新项目归属未稳定，不清理也不写入工作区。
    if ( isProjectTransitionInProgress() ) {
        return;
    }

    if ( shouldApplyNoProjectWorkspace(coordinator.m_projectLifecycleState) ) {
        // 离开项目后先销毁所有项目动态工具。
        if ( !coordinator.m_workspaceProjectPath.empty() ) {
            clearProjectWorkspaceViews();
        }
        coordinator.m_workspaceProjectPath.clear();
        // 默认侧栏只应用一次，保留用户在无项目状态下后续手动操作。
        if ( !coordinator.m_noProjectWorkspaceDefaultApplied ) {
            applyNoProjectDefaultWorkspace();
            coordinator.m_noProjectWorkspaceDefaultApplied = true;
        }
        return;
    }

    coordinator.m_noProjectWorkspaceDefaultApplied = false;
    if ( coordinator.m_projectWorkspaceRestorePending ) {
        // 新根成为当前工作区身份，旧动态视图在恢复前全部清理。
        coordinator.m_workspaceProjectPath =
            Config::pathToUtf8(coordinator.m_activeProjectRoot);
        clearProjectWorkspaceViews();

        const auto& workspace = coordinator.m_pendingProjectWorkspace;
        if ( coordinator.m_workspacePresentation->usesDesktopLayout() &&
             !workspace.m_imguiIniData.empty() ) {
            // 过滤平台多视口和欢迎页后才交给 ImGui 加载。
            std::string sanitizedIni =
                sanitizeProjectWorkspaceIni(workspace.m_imguiIniData);
            if ( !sanitizedIni.empty() ) {
                // 欢迎页先释放对旧 Dock 节点的假设。
                if ( auto* welcome = getView<WelcomeView>("Welcome") )
                    welcome->prepareForDockLayoutChange();
                ImGui::LoadIniSettingsFromMemory(sanitizedIni.data(),
                                                 sanitizedIni.size());
                // 标记主 DockSpace 已接收项目布局，避免默认布局覆盖。
                MainDockSpaceUI::markProjectWorkspaceLayoutLoaded();
            }
        }

        // 画布可能在加载布局后下一帧才首次 Begin；以实际成功恢复的会话
        // 核对原节点，避免缺失谱面或显式打开单谱面阻止后续布局捕获。
        if ( auto* tabs = getView<CanvasTabManager>("CanvasTabManager");
             tabs &&
             coordinator.m_workspacePresentation->usesDesktopLayout() ) {
            std::vector<CanvasWorkspaceEntry> entries;
            if ( auto* canvasWorkspace = getCanvasWorkspaceService() ) {
                canvasWorkspace->fillEntries(entries);
            }
            tabs->prepareProjectWorkspaceDockRestore(workspace, entries);
        }

        if ( m_nativeWindow && workspace.m_mainWindow.m_valid &&
             coordinator.m_workspacePresentation->usesDesktopLayout() ) {
            // 只有有效 placement 且窗口已绑定时恢复平台窗口几何。
            const auto& windowState = workspace.m_mainWindow;
            m_nativeWindow->applyWindowPlacement(windowState.m_x,
                                                 windowState.m_y,
                                                 windowState.m_width,
                                                 windowState.m_height,
                                                 windowState.m_maximized);
        }

        // 视图恢复在布局和窗口位置之后执行，使新窗口能找到目标 Dock。
        restoreProjectWorkspaceViews(
            workspace, coordinator.m_pendingProjectAudioResources);

        // 延迟首次捕获，给新注册视图至少一个完整布局帧。
        coordinator.m_nextWorkspaceCaptureTime       = ImGui::GetTime() + 0.5;
        coordinator.m_projectWorkspaceRestorePending = false;
        coordinator.m_pendingProjectAudioResources.clear();
    }

    // 活动项目按非阻塞时间门槛周期捕获工作区。
    double now = ImGui::GetTime();
    if ( now >= coordinator.m_nextWorkspaceCaptureTime ) {
        captureProjectWorkspaceState();
        coordinator.m_nextWorkspaceCaptureTime = now + 2.0;
    }
}

/// @brief 把当前打开的项目相关视图状态写入工作区值对象。
/// @param workspace 接收视图开关、控制器和侧栏状态的项目工作区。
///
/// 函数先清零所有受管理字段，再按 UI 注册顺序收集打开视图，保证已经关闭或注销的
/// 窗口不会残留在旧快照中。Canvas 辅助窗口与侧栏通过各自能力接口读取。
void UIManager::captureProjectWorkspaceViews(ProjectWorkspaceState& workspace)
{
    // 重建音轨控制器数组，并为所有单例工具建立关闭基线。
    workspace.m_audioControllers.clear();
    workspace.m_audioWaveformOpen      = false;
    workspace.m_audioSpectrumOpen      = false;
    workspace.m_bpmMeasurementToolOpen = false;
    workspace.m_projectAudioToolOpen   = false;
    workspace.m_bpmMeasurementAudioTrackId.clear();
    workspace.m_timingPointsTableOpen  = false;
    workspace.m_annotationTableOpen    = false;
    workspace.m_overlapCheckOpen       = false;
    workspace.m_metadataEditorOpen     = false;
    workspace.m_noteMetadataEditorOpen = false;

    // m_impl->m_views.m_uiSequence 提供确定的视图捕获顺序。
    for ( const auto& name : m_impl->m_views.m_uiSequence ) {
        auto viewIt = m_impl->m_views.m_uiviews.find(name);
        // 已注销或关闭视图不写入工作区。
        if ( viewIt == m_impl->m_views.m_uiviews.end() ||
             !viewIt->second->isOpen() ) {
            continue;
        }

        if ( name.rfind("TrackController_", 0) == 0 ) {
            // 控制器保存稳定音轨 ID、显示名和可序列化类型名。
            auto* controller = getView<AudioTrackControllerUI>(name);
            if ( !controller ) {
                continue;
            }

            // 状态按值追加，恢复时会再次验证资源是否仍存在。
            ProjectWorkspaceAudioControllerState controllerState;
            controllerState.m_trackId   = controller->getTrackId();
            controllerState.m_trackName = controller->getTrackName();
            controllerState.m_trackType =
                AudioTrackControllerUI::trackTypeToWorkspaceName(
                    controller->getTrackType());
            workspace.m_audioControllers.push_back(controllerState);
            continue;
        }

        if ( name == AUDIO_WAVEFORM_VIEW_NAME ) {
            // 单例分析视图只需保存打开布尔值。
            workspace.m_audioWaveformOpen = true;
        } else if ( name == AUDIO_SPECTRUM_VIEW_NAME ) {
            workspace.m_audioSpectrumOpen = true;
        } else if ( name == BPM_MEASUREMENT_TOOL_VIEW_NAME ) {
            // BPM 工具额外保存当前选择的音频资源 ID。
            auto* tool = getView<BpmMeasurementToolView>(name);
            if ( tool ) {
                workspace.m_bpmMeasurementToolOpen = true;
                workspace.m_bpmMeasurementAudioTrackId =
                    tool->getSelectedAudioTrackId();
            }
        } else if ( name == PROJECT_AUDIO_TOOL_VIEW_NAME ) {
            workspace.m_projectAudioToolOpen = true;
        }
    }

    // 时间点表属于 Timeline Canvas 内部辅助窗口，不在 UIManager 注册表中。
    if ( auto* timeline = getCanvasView("TimelineWindow") ) {
        workspace.m_timingPointsTableOpen = timeline->isTimingPointsTableOpen();
    }
    // 批注表通过通用 AuxiliaryWindow 能力保存打开状态。
    if ( auto* annotationTable =
             getAuxiliaryWindowView(ANNOTATION_TABLE_VIEW_NAME) ) {
        workspace.m_annotationTableOpen = annotationTable->isWindowOpen();
    }

    // 侧栏隐藏时序列化 None，否则把当前子视图 ID 转为稳定工作区名称。
    if ( auto* sideBarManager = getView<FloatingManagerUI>("SideBarManager") ) {
        SideBarTab activeTab = SideBarTab::None;
        if ( sideBarManager->isVisible() ) {
            activeTab = SubViewIdToTab(sideBarManager->getCurrentSubViewId());
        }
        workspace.m_sidebarActiveTab =
            SideBarUI::workspaceNameFromTab(activeTab);
    }
}

/// @brief 根据项目工作区重新创建动态视图并恢复辅助窗口状态。
/// @param workspace 待恢复的项目工作区快照。
/// @param audioResources 当前项目音频资源列表。
///
/// 每个音轨控制器恢复前重新解析当前项目或皮肤资源，跳过已经删除的 ID。所有单例
/// 工具按稳定键去重，Canvas 内部表格通过能力接口更新。
void UIManager::restoreProjectWorkspaceViews(
    const ProjectWorkspaceState&      workspace,
    const std::vector<AudioResource>& audioResources)
{
    // 展览侧栏由会话边沿选择。临时工作区恢复可能稍晚于该边沿，不能把已
    // 选择的讨论页覆盖为文件管理器，也不能覆盖用户刚切换的内容。
    if ( !isGalleryDiscussionAvailable() ) {
        const auto tab =
            SideBarUI::workspaceNameToTab(workspace.m_sidebarActiveTab);
        if ( auto* sideBar = getView<SideBarUI>("SideBarUI") )
            sideBar->setActiveTab(tab);
        if ( auto* manager = getView<FloatingManagerUI>("SideBarManager") ) {
            manager->restoreSubViewState(
                tab == SideBarTab::None ? std::string{} : TabToSubViewId(tab),
                tab != SideBarTab::None);
        }
    }

    for ( const auto& controllerState : workspace.m_audioControllers ) {
        // 空 ID 无法形成稳定控制器注册键。
        if ( controllerState.m_trackId.empty() ) {
            continue;
        }

        // 类型和名称从快照恢复，随后允许当前资源覆盖陈旧值。
        auto trackType = AudioTrackControllerUI::workspaceNameToTrackType(
            controllerState.m_trackType);
        std::string trackName = controllerState.m_trackName.empty()
                                    ? controllerState.m_trackId
                                    : controllerState.m_trackName;
        if ( !resolveWorkspaceAudioTrack(audioResources,
                                         controllerState.m_trackId,
                                         trackType,
                                         trackName) ) {
            // 当前项目和皮肤都不存在的资源不恢复窗口。
            continue;
        }
        if ( trackType == AudioTrackControllerUI::TrackType::Effect ) {
            // 效果音控制器创建前请求运行时加载对应音轨。
            if ( m_editorApplicationService ) {
                (void)m_editorApplicationService->ensureEffectAudioTrackLoaded(
                    controllerState.m_trackId);
            }
        }

        // 已由其他恢复路径注册的控制器保持现有实例。
        std::string viewName =
            AudioTrackControllerUI::makeViewName(controllerState.m_trackId);
        if ( getView<AudioTrackControllerUI>(viewName) ) {
            continue;
        }

        // 新控制器所有权交给 UIManager，首次 update 将建立窗口。
        registerView(viewName,
                     std::make_unique<AudioTrackControllerUI>(
                         controllerState.m_trackId, trackName, trackType));
    }

    if ( workspace.m_audioWaveformOpen &&
         !getView<AudioWaveformView>(AUDIO_WAVEFORM_VIEW_NAME) ) {
        // 波形单例以当前翻译标题重建。
        registerView(AUDIO_WAVEFORM_VIEW_NAME,
                     std::make_unique<AudioWaveformView>(
                         TR("ui.audio_manager.waveform_title").data()));
    }

    if ( workspace.m_audioSpectrumOpen &&
         !getView<AudioSpectrumView>(AUDIO_SPECTRUM_VIEW_NAME) ) {
        // 频谱单例由自身首次打开时准备分析缓存。
        registerView(AUDIO_SPECTRUM_VIEW_NAME,
                     std::make_unique<AudioSpectrumView>(
                         TR("ui.audio_manager.spectrum_title").data()));
    }

    if ( workspace.m_bpmMeasurementToolOpen ) {
        // BPM 工具可复用已存在实例，再恢复其音轨选择。
        auto* bpmTool =
            getView<BpmMeasurementToolView>(BPM_MEASUREMENT_TOOL_VIEW_NAME);
        if ( !bpmTool ) {
            auto toolView = std::make_unique<BpmMeasurementToolView>(
                TR("ui.tools.bpm_measure").data());
            bpmTool = toolView.get();
            registerView(BPM_MEASUREMENT_TOOL_VIEW_NAME, std::move(toolView));
        }
        if ( bpmTool ) {
            bpmTool->openWithAudioTrack(workspace.m_bpmMeasurementAudioTrackId);
        }
    }

    if ( Config::AppConfig::instance().getEditorSettings().professionalMode &&
         workspace.m_projectAudioToolOpen &&
         !getView<ProjectAudioToolView>(PROJECT_AUDIO_TOOL_VIEW_NAME) ) {
        // 项目音频工具按单例键恢复。
        registerView(PROJECT_AUDIO_TOOL_VIEW_NAME,
                     std::make_unique<ProjectAudioToolView>(
                         TR("title.project_audio_tool").data()));
    }

    // 恢复 Canvas 内部与独立辅助窗口开关。
    if ( auto* timeline = getCanvasView("TimelineWindow") ) {
        timeline->setTimingPointsTableOpen(workspace.m_timingPointsTableOpen);
    }
    if ( auto* annotationTable =
             getAuxiliaryWindowView(ANNOTATION_TABLE_VIEW_NAME) ) {
        annotationTable->setWindowOpen(workspace.m_annotationTableOpen);
    }
}

/// @brief 注销所有随项目工作区生命周期变化的动态视图。
///
/// 先收集名称再逐项注销，避免遍历 m_impl->m_views.m_uiSequence
/// 时修改同一容器。应用级视图和固定 Canvas 不受影响。
void UIManager::clearProjectWorkspaceViews()
{
    // 临时数组只包含当前注册顺序中的动态名称。
    std::vector<std::string> dynamicViews;
    for ( const auto& name : m_impl->m_views.m_uiSequence ) {
        if ( isProjectWorkspaceDynamicView(name) ) {
            dynamicViews.push_back(name);
        }
    }

    // unregister 会同步更新三个序列并等待必要 GPU 生命周期。
    for ( const auto& name : dynamicViews ) {
        unregisterView(name);
    }
}

/// @brief 注入 Game 组合根提供的画布工作区服务。
/// @param service 新服务唯一所有权，可为空以移除能力。
///
/// 注入发生在 UI 更新前，UIManager 负责后续生命周期。
void UIManager::setCanvasWorkspaceService(
    std::unique_ptr<ICanvasWorkspaceService> service)
{
    m_canvasWorkspaceService = std::move(service);
}

/// @brief 获取已注入画布工作区服务的观察指针。
/// @return 服务存在时返回非拥有指针，否则为空。
ICanvasWorkspaceService* UIManager::getCanvasWorkspaceService() const
{
    return m_canvasWorkspaceService.get();
}

/// @brief 注入 Game 组合根提供的编辑器应用服务。
/// @param service 新服务唯一所有权，可为空。
///
/// 服务桥接项目模型、音频加载、自动保存和 FPS 发布，避免 UIManager
/// 依赖应用实现。
void UIManager::setEditorApplicationService(
    std::unique_ptr<IEditorApplicationService> service)
{
    m_editorApplicationService = std::move(service);
}

/// @brief 获取已注入编辑器应用服务的观察指针。
/// @return 服务存在时返回非拥有指针，否则为空。
IEditorApplicationService* UIManager::getEditorApplicationService() const
{
    return m_editorApplicationService.get();
}

/// @brief 按注册名查询画布能力观察指针。
/// @param name UIManager 稳定视图名。
/// @return 视图存在且实现 Canvas 能力时返回非拥有指针，否则为空。
/// @warning UI 热路径：只查询本地注册表并调用能力访问器。
ICanvasView* UIManager::getCanvasView(const std::string& name) const
{
    const auto it = m_impl->m_views.m_uiviews.find(name);
    return it == m_impl->m_views.m_uiviews.end() ? nullptr
                                                 : it->second->asCanvasView();
}

/// @brief 按注册名查询独立窗口能力观察指针。
/// @param name UIManager 稳定视图名。
/// @return 视图存在且实现辅助窗口能力时返回非拥有指针，否则为空。
/// @warning UI 热路径：只查询本地注册表并调用能力访问器。
IAuxiliaryWindowView* UIManager::getAuxiliaryWindowView(
    const std::string& name) const
{
    const auto it = m_impl->m_views.m_uiviews.find(name);
    return it == m_impl->m_views.m_uiviews.end()
               ? nullptr
               : it->second->asAuxiliaryWindowView();
}

/// @brief 注册视图并接管其唯一所有权。
/// @param name 视图稳定注册名。
/// @param view 待接管的非空视图。
///
/// 注册顺序决定更新和工作区捕获顺序；可渲染能力与纹理加载能力分别加入专用序列。
/// 同名注册会替换 map 所有权但仍追加序列，因此调用方必须先检查去重。
void UIManager::registerView(const std::string&       name,
                             std::unique_ptr<IUIView> view)
{
    // 通用序列包含所有视图并保持注册顺序。
    m_impl->m_views.m_uiSequence.push_back(name);

    if ( view->renderable() ) {
        // 可渲染视图参与离屏命令任务枚举。
        m_impl->m_views.m_renderableUiSequence.push_back(name);
        XINFO("Registered Renderable [{}] UIView", name);
    } else {
        XINFO("Registered General [{}] UIView", name);
    }

    // 纹理加载能力独立于 renderable 标志查询。
    auto textureLoader = view->asTextureLoader();
    if ( textureLoader ) {
        m_impl->m_views.m_textureLoaderSequence.push_back(name);
    }

    // 最后移动所有权到注册表，前面能力检查期间对象仍由参数持有。
    m_impl->m_views.m_uiviews[name] = std::move(view);
}

/// @brief 注销并安全销毁一个视图。
/// @param name 待注销的稳定注册名。
///
/// 若视图拥有 GPU 资源，销毁前执行必要等待；无论 map
/// 是否存在都清理三个名称序列， 使重复注销保持幂等。
void UIManager::unregisterView(const std::string& name)
{
    /// @brief 即将被注销的视图迭代器。
    auto viewIt = m_impl->m_views.m_uiviews.find(name);
    if ( viewIt != m_impl->m_views.m_uiviews.end() ) {
        waitForGpuBeforeDestroyView(*viewIt->second);
        m_impl->m_views.m_uiviews.erase(viewIt);
    }
    std::erase(m_impl->m_views.m_uiSequence, name);
    std::erase(m_impl->m_views.m_renderableUiSequence, name);
    std::erase(m_impl->m_views.m_textureLoaderSequence, name);
    XINFO("Unregistered [{}] UIView", name);
}

/// @brief 等待必要 GPU 使用后销毁全部已注册视图。
///
/// 用于应用整体关闭；当前实现只清空所有权 map，管理器随后整体销毁其他序列。
void UIManager::clearAllViews()
{
    // 退出阶段 Vulkan 仍有效，帐号头像和视图纹理按同一生命周期释放。
    // 之后即使仍有联系人请求返回，也只能写入旧登录的回执。
    // 不能让网络任务借用正在释放的账号面板。
    m_impl->m_editorActivity.reset();
    /// @brief 当前仍注册在 UIManager 内的视图条目。
    for ( auto& entry : m_impl->m_views.m_uiviews ) {
        waitForGpuBeforeDestroyView(*entry.second);
    }
    m_impl->m_views.m_uiviews.clear();
}

/// @brief 为全部能力视图准备离屏帧缓冲和纹理资源。
/// @param physicalDevice Vulkan 物理设备。
/// @param logicalDevice Vulkan 逻辑设备。
/// @param swapchain 当前交换链。
/// @param cmdPool 资源上传命令池。
/// @param queue 资源上传队列。
///
/// 皮肤强制重载与普通脏资源更新互斥：强制路径等待设备空闲并重建全部相关资源后
/// 返回；普通路径只处理各视图自己的 need 标志。项目过渡期间跳过动态视图。
/// @warning 热路径：每帧渲染准备阶段执行；重建和纹理重载只能由低频脏位触发。
/// 皮肤热切换分支会调用 waitIdle，只能由设置页切换皮肤触发。
void UIManager::onPrepareResources(vk::PhysicalDevice&   physicalDevice,
                                   vk::Device&           logicalDevice,
                                   Graphic::VKSwapchain& swapchain,
                                   vk::CommandPool& cmdPool, vk::Queue& queue)
{
    // 头像状态只来自已完成任务。旧图清理与新图上传都集中到资源准备边界。
    if ( m_impl->m_editorActivity &&
         m_impl->m_editorActivity->needsAvatarUpload() )
        m_impl->m_editorActivity->uploadAvatar(
            physicalDevice, logicalDevice, cmdPool, queue);
    // 项目过渡期间保留请求，等动态视图稳定后才消费并更新图形资源。
    if ( !m_pendingSkinDirectory.empty() && !isProjectTransitionInProgress() ) {
        auto skinDirectoryName = std::exchange(m_pendingSkinDirectory, {});
        // 强制资源替换前确保 GPU 不再引用旧纹理与 framebuffer。
        (void)logicalDevice.waitIdle();
        // 先刷新渲染器共享皮肤纹理。
        if ( auto context = Graphic::VKContext::get() ) {
            context->get().getRenderer().reloadSkinTextures();
        }

        for ( const auto& name : m_impl->m_views.m_renderableUiSequence ) {
            // 项目动态视图在过渡中保持旧资源直到生命周期稳定。
            if ( isProjectTransitionInProgress() &&
                 isProjectWorkspaceDynamicView(name) ) {
                continue;
            }
            auto renderableView =
                m_impl->m_views.m_uiviews[name]->asRenderableView();
            if ( renderableView ) {
                // 失效 shader 缓存后立即重建离屏目标。
                renderableView->requestSkinResourceReload();
                renderableView->reCreateFrameBuffer(
                    physicalDevice, logicalDevice, swapchain, cmdPool, queue);
            }
        }

        for ( const auto& name : m_impl->m_views.m_textureLoaderSequence ) {
            if ( isProjectTransitionInProgress() &&
                 isProjectWorkspaceDynamicView(name) ) {
                continue;
            }
            auto textureLoader =
                m_impl->m_views.m_uiviews[name]->asTextureLoader();
            if ( textureLoader ) {
                // 强制调用 reload；needReload 查询用于让实现更新内部状态契约。
                textureLoader->reloadTextures(
                    physicalDevice, logicalDevice, cmdPool, queue);
                (void)textureLoader->needReload();
            }
        }
        // 资源准备阶段可能耗时。到此才启动通知计时，让用户能读到完整提示。
        if ( auto context = Graphic::VKContext::get() ) {
            context->get().showCenterNotification("皮肤已切换: " +
                                                  skinDirectoryName);
        }
        // 强制路径已覆盖普通脏检查，本帧直接结束。
        return;
    }

    // 普通路径只重建明确标记的离屏帧缓冲。
    for ( const auto& name : m_impl->m_views.m_renderableUiSequence ) {
        if ( isProjectTransitionInProgress() &&
             isProjectWorkspaceDynamicView(name) ) {
            continue;
        }
        auto renderableView =
            m_impl->m_views.m_uiviews[name]->asRenderableView();
        if ( renderableView && renderableView->needReCreateFrameBuffer() ) {
            renderableView->reCreateFrameBuffer(
                physicalDevice, logicalDevice, swapchain, cmdPool, queue);
        }
    }

    // 普通路径只调用报告需要重载的纹理能力视图。
    for ( const auto& name : m_impl->m_views.m_textureLoaderSequence ) {
        if ( isProjectTransitionInProgress() &&
             isProjectWorkspaceDynamicView(name) ) {
            continue;
        }
        auto textureLoader = m_impl->m_views.m_uiviews[name]->asTextureLoader();
        if ( textureLoader && textureLoader->needReload() ) {
            textureLoader->reloadTextures(
                physicalDevice, logicalDevice, cmdPool, queue);
        }
    }
}

/// @brief 驱动一帧全局 UI 生命周期、数据准备和视图更新。
///
/// 每帧先推进不抢焦点的保存进度气泡，再依次消费项目事件、同步工作区、清理关闭
/// 视图、派发输入和剪贴板，并为实现
/// IParallelUiPreparable
/// 的视图准备纯数据缓存。声明主线程要求的字体测量串行执行，
/// 其余多个任务可使用应用线程池并以 latch 在视图更新前汇合。
///
/// 视图按本帧开始时的注册数量更新；update
/// 中新注册的视图延迟到下一帧，避免序列扩容 使当前遍历失效。欢迎页也等待
/// CanvasTabManager 真正初始化画布后再创建。
/// @warning 热路径：每帧 ImGui 更新阶段执行；禁止在此加入文件系统扫描、完整 ECS
/// 遍历或完整排序。
void UIManager::onUpdateUI()
{
#ifndef MMM_MOBILE
    // 模型响应和编辑回执独立于停靠标签的可见性，隐藏窗口不打断请求。
    // 更新只合并后台已完成的数据，其余帧仍能继续处理编辑器输入。
    updateEditorAgent();
#endif
    // 只采集本次 UI 帧的显式编辑。窗口之间切换不会主动补时或重置时间锚点。
    EditorActivity::beginFrame(m_impl->m_editorActivity &&
                               m_impl->m_editorActivity->isTracking() &&
                               !ImGui::GetIO().AppFocusLost);
    auto& views = m_impl->m_views;
    // 平台策略只在帧边界绑定；触摸归属必须先于画布原始事件转换确定。
    const WorkspaceFrameScope workspaceFrame(
        *m_impl->m_workspace.m_workspacePresentation);
    m_impl->m_workspace.m_workspacePresentation->beginFrame(*this);
    // 帧作用域为新方案提供真实 UI 服务，不延长窗口或会话生命周期。
    // 释放帧先交给旧控制器完成收尾，下一安全帧才允许替换方案。
    const Interaction::UiFrameScope interactionFrame(this);
    // 上一帧释放已处理且本帧没有控件占用时，才在全应用切换操作解释。
    // 弹窗、录制和拖放仍持有输入所有权，不能把半次操作交给另一方案。
    // 仅在实际请求切换时扫描固定键表，按住快捷键时也必须保留旧方案。
    // 常态帧没有这次扫描，移动端的独立手势另由方案自身 guard 报告。
    const auto& requestedProfile = Config::AppConfig::instance()
                                       .getEditorSettings()
                                       .m_interactionProfileId;
    bool        keyboardReleased = true;
    if ( requestedProfile != Interaction::activeProfile().id() ) {
        for ( int key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_NamedKey_END;
              ++key ) {
            if ( ImGui::IsKeyDown(static_cast<ImGuiKey>(key)) ) {
                keyboardReleased = false;
                break;
            }
        }
    }
    Interaction::synchronizeProfile(
        Config::AppConfig::instance()
            .getEditorSettings()
            .m_interactionProfileId,
        keyboardReleased && !ImGui::GetIO().WantTextInput &&
            !ImGui::IsAnyMouseDown() && !ImGui::IsAnyItemActive() &&
            !ImGui::IsPopupOpen(
                nullptr,
                ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
            !ImGui::GetDragDropPayload() &&
            !ShortcutUtils::isShortcutRecordingActive());

    // 系统选择器返回只消费已完成的短结果，工程复制不在本 UI 帧执行。
    NativeFileDialog::pollAsyncDialogs();
    // 控件矩形属于单帧即时布局，任何视图开始提交前先清除旧坐标。
    m_walkthroughSpotlight->beginFrame();
    // 引导服务先推进页面与动作状态。
    m_walkthrough->update();
    // 拖放命令只入队到逻辑线程，不因后台保存进度阻塞当前 ImGui 帧。
    m_projectDropRouter->update(true, this);
    if ( auto* dock = getView<MainDockSpaceUI>("MainDockSpaceUI") ) {
        // 进度与结果共用非交互气泡；绘制不会切换 ImGui 导航或 Dock 标签。
        dock->updateSaveFeedback();
    }
    if ( m_editorApplicationService ) {
        // FPS 只发布当前 ImGui 平滑帧率值，不做额外统计。
        m_editorApplicationService->publishRenderFps(ImGui::GetIO().Framerate);
    }
    // 最小化时禁用反馈；可见窗口恢复正常全局鼠标反馈处理。
    SetInteractionFeedbackEnabled(isInteractionFeedbackAllowed(m_nativeWindow));
    ProcessGlobalMouseFeedback();

    m_impl->m_workspace.consumePendingUpdates();
    // 常态帧只比较总开关；实际收起视图与清理选择只在关闭边沿执行。
    synchronizeProfessionalEditingMode();
    syncProjectWorkspaceState();

    // 先收集关闭视图名称，避免遍历注册表时直接 erase。
    std::vector<std::string> toRemove;
    for ( auto& [name, view] : views.m_uiviews ) {
        if ( !view->isOpen() ) {
            toRemove.push_back(name);
        }
    }

    for ( const auto& name : toRemove ) {
        /// @brief 当前待销毁视图的迭代器。
        auto viewIt = views.m_uiviews.find(name);
        if ( viewIt != views.m_uiviews.end() ) {
            // GPU 能力视图销毁前确保资源不再被飞行命令使用。
            waitForGpuBeforeDestroyView(*viewIt->second);
            views.m_uiviews.erase(viewIt);
        }
        std::erase(views.m_uiSequence, name);
        // 同时从纹理加载器和可渲染序列中移除。
        std::erase(views.m_renderableUiSequence, name);
        std::erase(views.m_textureLoaderSequence, name);
    }

    // 全局 ImGui 输入事件每帧只转换和发布一次。
    DispatchGlobalUIEvents();
    ClipboardBridge::publishPendingEditorClipboard();

    // 预先准备视图数据；字体测量留在主线程，纯数据任务才进入线程池。
    // 四个容器复用容量，分别保存候选、总需准备、主线程与并行分组。
    views.m_uiPrepareCandidates.clear();
    views.m_uiPrepareViews.clear();
    views.m_mainThreadUiPrepareViews.clear();
    views.m_parallelUiPrepareViews.clear();
    views.m_uiPrepareCandidates.reserve(views.m_uiSequence.size());
    for ( const auto& name : views.m_uiSequence ) {
        // 过渡中跳过侧栏管理器和所有项目动态视图。
        if ( isProjectTransitionInProgress() &&
             (name == "SideBarManager" ||
              isProjectWorkspaceDynamicView(name)) ) {
            continue;
        }
        // 序列与 map 若暂时不同步则跳过陈旧名称。
        auto it = views.m_uiviews.find(name);
        if ( it == views.m_uiviews.end() ) {
            continue;
        }

        // 能力接口避免 UIManager 知道具体视图类型。
        IParallelUiPreparable* preparable =
            it->second->asParallelUiPreparable();
        if ( preparable ) {
            views.m_uiPrepareCandidates.push_back(preparable);
        }
    }

    if ( !views.m_uiPrepareCandidates.empty() ) {
        // 一份不可变快照共享给本帧全部准备任务。
        UiFrameSnapshot snapshot = captureUiFrameSnapshot();
        // 分析窗口读取主画布时间与视野；标签隐藏时也须推进其读取快照。
        // 在并行准备之前发布需求，不能让分析窗口自行回收画布正在使用的快照。
        if ( getView<IUIView>("AudioSpectrum") ||
             getView<IUIView>("AudioWaveform") ) {
            snapshot.audioAnalysisCameraId =
                Logic::EditorEngine::instance().getActiveCameraId();
        }
        views.m_uiPrepareViews.reserve(views.m_uiPrepareCandidates.size());
        views.m_mainThreadUiPrepareViews.reserve(
            views.m_uiPrepareCandidates.size());
        views.m_parallelUiPrepareViews.reserve(
            views.m_uiPrepareCandidates.size());
        for ( IParallelUiPreparable* preparable :
              views.m_uiPrepareCandidates ) {
            // 只把缓存未命中的视图加入实际工作集合。
            if ( preparable->needsParallelUiPrepare(snapshot) ) {
                views.m_uiPrepareViews.push_back(preparable);
                if ( preparable->requiresMainThreadUiPrepare() ) {
                    // 可能触发字体 Atlas 写入的测量必须串行。
                    views.m_mainThreadUiPrepareViews.push_back(preparable);
                } else {
                    // 明确只处理纯数据的视图允许并发。
                    views.m_parallelUiPrepareViews.push_back(preparable);
                }
            }
        }

        // ImGui 1.92 的文本测量可能按需烘焙字形并写入共享 FontAtlas；
        // 声明主线程约束的视图必须先串行准备，禁止与线程池任务并发访问字体状态。
        for ( IParallelUiPreparable* preparable :
              views.m_mainThreadUiPrepareViews ) {
            preparable->prepareUiFrameData(snapshot);
        }

        auto* appThreadPool = MMM::Runtime::AppThreadPool::instance().get();
        if ( appThreadPool && views.m_parallelUiPrepareViews.size() > 1 ) {
            // 只有多个纯数据任务时才值得进入线程池。
            std::latch prepareLatch(static_cast<std::ptrdiff_t>(
                views.m_parallelUiPrepareViews.size()));
            for ( IParallelUiPreparable* preparable :
                  views.m_parallelUiPrepareViews ) {
                appThreadPool->enqueue_void(
                    [preparable, &snapshot, &prepareLatch]() {
                        // snapshot 与 latch 生命周期延续到下方 wait 返回。
                        preparable->prepareUiFrameData(snapshot);
                        prepareLatch.count_down();
                    });
            }
            // UI 线程等待准备结束后才允许视图消费结果；等待范围仅纯 CPU
            // 短任务。
            prepareLatch.wait();
        } else {
            // 无线程池或只有一个任务时直接串行，避免调度开销。
            for ( IParallelUiPreparable* preparable :
                  views.m_parallelUiPrepareViews ) {
                preparable->prepareUiFrameData(snapshot);
            }
        }
        // 所有准备完成后按同一总集合顺序切换缓存。
        for ( IParallelUiPreparable* preparable : views.m_uiPrepareViews ) {
            preparable->swapPreparedUiFrameData();
        }
    }

    // 按注册顺序更新本帧开始前已存在的 UI。
    // update() 过程中可能注册新视图，使用索引和名称副本避免迭代器失效。
    const size_t initialViewCount = views.m_uiSequence.size();
    for ( size_t i = 0; i < initialViewCount && i < views.m_uiSequence.size();
          ++i ) {
        const std::string name = views.m_uiSequence[i];
        // 工具插件在 UIManager 构造时注册，早于主 DockSpace。
        // ImGui 要求先提交 DockSpace 再提交可停靠窗口；因此工具窗口
        // 必须等本轮普通视图（包括主停靠区）全部绘制完成后再提交。
        // 两个账号标签在普通布局后有固定的交付顺序。这里跳过它们，
        // 防止同一帧重复消费回执，或在默认停靠节点就绪前创建窗口。
        if ( name == "ToolPluginView" || name == GalleryInboxView::VIEW_NAME ||
             name == CreatorFriendsView::VIEW_NAME )
            continue;
        auto it = views.m_uiviews.find(name);
        if ( it == views.m_uiviews.end() ) {
            // 先前视图更新可能注销后续名称，查找失败时跳过。
            continue;
        }

        // 视图内部提交 ImGui 控件及必要画笔数据。
        if ( m_impl->m_workspace.m_workspacePresentation->updatesView(name) )
            it->second->update(this);
    }

    // 消息服务先注册用于未读同步，但要在主 DockSpace 提交后绘制标签。
    if ( auto* inbox = getView<GalleryInboxView>(GalleryInboxView::VIEW_NAME) )
        // 先处理登录边沿，让关注页在首次登录帧即可取得交付入口。
        inbox->update(this);
    if ( auto* friendsView =
             getView<CreatorFriendsView>(CreatorFriendsView::VIEW_NAME) )
        // 关注关系和房间握手不依赖标签可见性，在移动抽屉收起后也要推进。
        // 不能沿用普通视图的可见性过滤，否则关掉标签会中断心跳和邀请交接。
        friendsView->update(this);
    // 本地项目关闭期间即使切换侧栏，仍持续推进已经确认过的访客加入。
    if ( m_collaborationView ) {
        // 邀请应答可能在上面的关注更新中触发交接。
        // 由协作视图继续处理工程切换，避免在社交视图里重复加入。
        m_collaborationView->advancePendingGuestJoin(this);
        m_collaborationView->updateChatAuthors(*this);
    }

#ifndef MMM_MOBILE
    // 控制器提交作业后统一在主视口绘制；浮动控制器是否可见不影响任务进度。
    renderStemSeparationProgress(
        Config::AppConfig::instance().getWindowContentScale());
#endif

    // 这里仍处于同一 ImGui 帧，插件列表和主编辑区节点均已创建。
    // 用户可把工具窗口拖到画布、时间线或其他窗口，而非只能拖到插件列表。
    // 视图可能在本轮被注销；只从注册表查询当前存活实例。
    if ( m_impl->m_workspace.m_workspacePresentation->updatesView(
             "ToolPluginView") )
        if ( auto* tools = getView<ToolPluginView>("ToolPluginView") )
            tools->update(this);

    // 主画布由 CanvasTabManager 在 update 中注册，欢迎页必须排在它之后。
    // 逻辑会话可能迟到，保留打开请求直到画布确实存在，不靠固定延时猜测就绪。
    if ( m_openWelcome ) {
        // CanvasTabManager 是判断编辑画布是否完成初始化的具体宿主。
        const auto* tabs = getView<CanvasTabManager>("CanvasTabManager");
        if ( !m_canvasWorkspaceService ||
             (tabs && tabs->hasInitializedCanvas()) ) {
            if ( !getView<MarkdownImageCache>("WalkthroughImages") )
                // 欢迎页 Markdown 图片缓存按稳定键惰性注册。
                registerView("WalkthroughImages",
                             std::make_unique<MarkdownImageCache>());
            if ( auto* view = getView<WelcomeView>("Welcome") )
                // 已存在欢迎页时切回主页。
                view->showHome();
            else
                // 不存在时创建，首次 update 在下一帧发生。
                registerView("Welcome", std::make_unique<WelcomeView>());
            // 新注册视图下一帧才更新，编辑器先创建窗口，欢迎页随后请求选中。
            m_openWelcome = false;
        }
    }

    if ( auto* sideBarManager = getView<FloatingManagerUI>("SideBarManager") ) {
        // DockSpace 完成后恢复侧栏 resize 鼠标状态。
        sideBarManager->restoreDockResizeMouseAfterDockSpace();
    }

    // 抽屉与遮罩最后组合，不能把移动端布局混入桌面视图的更新函数。
    m_impl->m_workspace.m_workspacePresentation->endFrame(*this);
    // 所有控件完成目标上报后再绘制突出层，亮区使用本帧最终布局坐标。
    m_walkthroughSpotlight->render(
        Config::AppConfig::instance().getWindowContentScale(),
        TR("ui.walkthrough.spotlight_acknowledge").data(),
        TR("ui.walkthrough.previous_step").data(),
        getView<MarkdownImageCache>("WalkthroughImages"));

    // 先封闭本帧输入，避免周报、登录与异步网络应答被当作谱面操作。
    const bool editorOperation = EditorActivity::finishFrame();
    if ( m_impl->m_editorActivity ) {
        if ( editorOperation ) m_impl->m_editorActivity->recordOperation();
        m_impl->m_editorActivity->update();
    }
    // 帧末跟踪根窗口焦点并同步平台标题栏命中区域。
    trackImGuiFocusForAutoSave();
    syncNativeWindowDragAreas();
}

/// @brief 为状态栏提供共享的创作者会话状态。
/// @warning 每帧只读取本线程状态，不初始化会话或发起请求。
bool UIManager::isCreatorSignedIn() const
{
    // 账号面板销毁后直接视为访客，不能使用缓存的用户名推断权限。
    return m_impl->m_editorActivity && m_impl->m_editorActivity->isSignedIn();
}

/// @brief 向状态栏提供当前账号本地当天的已确认创作时长。
/// @warning 只借用已创建的面板状态，不初始化会话或请求数据。
std::optional<int> UIManager::todayCreationSeconds() const
{
    return m_impl->m_editorActivity ? m_impl->m_editorActivity->todaySeconds()
                                    : std::nullopt;
}

/// @brief 在创作者设置正文内显示账号区域与登录后的统计。
/// @warning 每帧绘制不等待网络，第一次访问会创建短期表单状态。
void UIManager::drawEditorAccountSettings()
{
    if ( !m_impl->m_editorActivity )
        m_impl->m_editorActivity = std::make_unique<EditorActivityPanel>();
    m_impl->m_editorActivity->drawAccountSettings();
}

/// @brief 绘制现有账号的工作区头像，激活后打开创作者资料。
/// @param side 本次布局分配给头像按钮的边长。
/// @warning 每帧复用 UI 线程独占的头像资源，只有激活时请求切页。
void UIManager::drawEditorAccountAvatar(float side)
{
    // 保留同一份头像纹理。只有实际激活才走设置的停靠与聚焦入口。
    if ( m_impl->m_editorActivity &&
         m_impl->m_editorActivity->drawAvatar(side) )
        openSettingsWindow(Event::SettingsTab::Account);
}

/// @brief 提供后台导出可安全借用的创作者头像像素。
/// @note 账号面板尚未初始化时返回空，不因打开导出对话框创建或登录账号。
std::shared_ptr<const ImagePixels> UIManager::creatorAvatarFor(
    std::string_view author) const
{
    if ( !m_impl->m_editorActivity ) return {};
    return m_impl->m_editorActivity->avatarFor(author);
}

/// @brief 检测 ImGui 根窗口焦点转移并提交低频自动保存事件。
///
/// 只记录导航窗口的 RootWindow ID，使同一停靠树内子窗口切换不会被误判成离开
/// 编辑区域。首次调用仅建立基线；旧根窗口非零且 ID 发生变化时才请求自动保存。
/// @warning 热路径：每帧末尾调用，只允许读取 ImGui 状态和发布轻量保存请求。
void UIManager::trackImGuiFocusForAutoSave()
{
    // 零值表示当前没有可跟踪的 ImGui 导航窗口。
    ImGuiID focusedRootId = 0;
    if ( ImGuiWindow* focused = ImGui::GetCurrentContext()->NavWindow ) {
        // 使用根窗口消除 Dock 节点内部焦点切换产生的噪声。
        ImGuiWindow* root = focused->RootWindow;
        if ( root ) focusedRootId = root->ID;
    }

    if ( !m_imGuiFocusTrackingInitialized ) {
        // 初始化帧不代表发生焦点丢失，只保存当前状态。
        m_lastFocusedImGuiRootId        = focusedRootId;
        m_imGuiFocusTrackingInitialized = true;
        return;
    }
    if ( m_lastFocusedImGuiRootId != 0 &&
         focusedRootId != m_lastFocusedImGuiRootId ) {
        if ( m_editorApplicationService ) {
            // 服务自行合并和落盘，渲染线程只提交原因标记。
            m_editorApplicationService->requestAutoSave(
                EditorAutoSaveReason::ImGuiWindowFocusLost);
        }
    }
    // 无论是否触发保存，都推进下一帧比较基线。
    m_lastFocusedImGuiRootId = focusedRootId;
}

/// @brief 串行录制当前帧全部离屏渲染任务。
/// @param cmd 本批任务共用的主命令缓冲。
/// @param frameIndex 当前并发帧索引。
///
/// 该入口保留给单命令缓冲调用方；并行渲染器可通过任务数量和单任务入口自行拆分。
/// @warning
/// 热路径：每帧命令录制阶段执行；只允许遍历可渲染视图序列并委托录制命令。
void UIManager::onRecordOffscreen(vk::CommandBuffer& cmd, uint32_t frameIndex)
{
    // 在循环前完成可见性筛选，录制期间保持任务索引不变。
    const uint32_t taskCount = getOffscreenRecordTaskCount();
    for ( uint32_t taskIndex = 0; taskIndex < taskCount; ++taskIndex ) {
        onRecordOffscreenTask(cmd, frameIndex, taskIndex);
    }
}

/// @brief 获取当前帧可并行录制的离屏视图数量。
/// @return 当前帧需要录制离屏命令的视图数量。
///
/// 返回值只在本轮任务枚举期间有效；注册或注销视图后调用方必须重新查询。
/// 数量使用 uint32_t 与渲染任务调度接口保持一致。
/// 按注册顺序保留任务，串行和并行录制使用同一套索引映射。
/// @warning 渲染热路径：主线程在派发前筛选一次，复用任务列表的容量。
uint32_t UIManager::getOffscreenRecordTaskCount() const
{
    m_impl->m_views.m_frameOffscreenRecordViews.clear();
    const bool transitioning = isProjectTransitionInProgress();
    for ( const auto& name : m_impl->m_views.m_renderableUiSequence ) {
        // 会话过渡时避开仍可能引用即将释放的项目资源的视图。
        if ( transitioning && isProjectWorkspaceDynamicView(name) ) continue;
        const auto it = m_impl->m_views.m_uiviews.find(name);
        if ( it == m_impl->m_views.m_uiviews.end() ) continue;

        // 先过滤隐藏和无需重绘的视图，避免为它们调度空命令缓冲。
        auto* view = it->second->asRenderableView();
        if ( view && view->shouldRecordOffscreen() ) {
            m_impl->m_views.m_frameOffscreenRecordViews.push_back(view);
        }
    }
    return static_cast<uint32_t>(
        m_impl->m_views.m_frameOffscreenRecordViews.size());
}

/// @brief 录制指定可渲染视图的离屏命令。
/// @param cmd 当前任务独占的命令缓冲。
/// @param frameIndex 当前并发帧索引。
/// @param taskIndex 当前帧离屏任务序列索引。
/// @warning 渲染热路径：可能在渲染线程池中执行，只能读取 UIManager
/// 的稳定任务序列并录制对应视图。
void UIManager::onRecordOffscreenTask(vk::CommandBuffer& cmd,
                                      uint32_t frameIndex, uint32_t taskIndex)
{
    if ( taskIndex < m_impl->m_views.m_frameOffscreenRecordViews.size() ) {
        // 每个任务只录制自己的离屏目标，不提交队列或等待 GPU。
        m_impl->m_views.m_frameOffscreenRecordViews[taskIndex]->recordCmds(
            cmd, frameIndex);
    }
}

/// @brief 将本帧 ImGui 捕获状态转换为项目统一输入事件。
///
/// 鼠标事件归属悬停窗口，键盘事件归属导航焦点窗口。函数只发布 ImGui 已捕获或
/// 明确应交给编辑器的输入，防止原始平台事件被各视图重复转换。
///
/// 鼠标移动保留屏幕坐标与本帧增量，滚轮把水平和垂直分量合并为单个事件；按钮
/// 事件携带翻译后的按钮、修饰键和当前位置。键盘扫描只覆盖 ImGui NamedKey，
/// 按下边沿允许重复以支持连续操作，释放边沿不解析 Unicode codepoint。
/// @warning 热路径：每帧调用一次；NamedKey 扫描为固定范围，不得加入动态排序、
/// 文件访问或阻塞操作。
void UIManager::DispatchGlobalUIEvents()
{
    // ImGuiIO 是本帧捕获意图和输入边沿的唯一事实来源。
    ImGuiIO& io = ImGui::GetIO();

    // 分别记录焦点和悬停窗口，避免键盘、鼠标事件被错误归到同一来源。
    std::string focusedWindowName = "";
    std::string hoveredWindowName = "";

    if ( ImGuiWindow* focused = ImGui::GetCurrentContext()->NavWindow ) {
        // Name 包含 ImGui 稳定标识，可供订阅者识别来源视图。
        focusedWindowName = focused->Name;
    }
    if ( ImGuiWindow* hovered = ImGui::GetCurrentContext()->HoveredWindow ) {
        hoveredWindowName = hovered->Name;
    }

    // 只有 ImGui 请求捕获鼠标时才发布带窗口来源的项目事件。
    if ( io.WantCaptureMouse ) {
        // 静止帧不制造零位移事件，减少事件总线噪声。
        if ( io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f ) {
            // 事件对象只在栈上构造，由 EventBus 在 publish 调用内同步分发。
            Event::UIWindowMouseMoveEvent e;
            e.uiManager = this;
            // 鼠标事件始终归属当前悬停窗口。
            e.sourceUiName = hoveredWindowName;
            e.pos          = { io.MousePos.x, io.MousePos.y };
            e.delta        = { io.MouseDelta.x, io.MouseDelta.y };
            Event::EventBus::instance().publish(e);
        }

        // 水平或垂直任一滚轮非零时才发布一次二维滚动事件。
        if ( io.MouseWheel != 0.0f || io.MouseWheelH != 0.0f ) {
            // 保留 ImGui 的水平在前、垂直在后约定映射到二维 offset。
            Event::UIWindowMouseScrollEvent e;
            e.uiManager    = this;
            e.sourceUiName = hoveredWindowName;
            e.pos          = { io.MousePos.x, io.MousePos.y };
            e.offset       = { io.MouseWheelH, io.MouseWheel };
            Event::EventBus::instance().publish(e);
        }

        // ImGui 当前支持的五个鼠标按钮共享同一种项目事件。
        for ( int i = 0; i < 5; ++i ) {
            bool pressed  = ImGui::IsMouseClicked(i);
            bool released = ImGui::IsMouseReleased(i);
            if ( pressed || released ) {
                // 未发生边沿的按钮不会产生持续按住事件。
                Event::UIWindowMouseButtonEvent e;
                e.uiManager    = this;
                e.sourceUiName = hoveredWindowName;
                e.button       = Event::Translator::ImGui::GetMouseButton(i);
                // 同帧同时出现时按按下边沿优先，保持旧行为确定性。
                e.action = pressed ? Event::Input::Action::Press
                                   : Event::Input::Action::Release;
                e.mods   = Event::Translator::ImGui::GetMods();
                e.pos    = { io.MousePos.x, io.MousePos.y };
                Event::EventBus::instance().publish(e);
            }
        }
    }

    // 文本输入关闭但仍有焦点窗口时，继续派发编辑器快捷键。
    const bool hasFocusedWindow = !focusedWindowName.empty();
    // WantTextInput 时仍由 ImGui 捕获键盘；非文本焦点也保留编辑器快捷键。
    const bool shouldDispatchKeyboard =
        io.WantCaptureKeyboard || (hasFocusedWindow && !io.WantTextInput);
    if ( shouldDispatchKeyboard ) {
        // NamedKey 是固定枚举区间，覆盖导航键、功能键与常见键盘按键。
        for ( int i = ImGuiKey_NamedKey_BEGIN; i < ImGuiKey_NamedKey_END;
              ++i ) {
            ImGuiKey key = static_cast<ImGuiKey>(i);

            // true 允许 ImGui 根据其重复节奏产生持续按键边沿。
            bool pressed  = ImGui::IsKeyPressed(key, true);
            bool released = ImGui::IsKeyReleased(key);

            if ( pressed || released ) {
                Event::UIWindowKeyPressEvent e;
                e.uiManager = this;
                // 键盘事件归属导航焦点窗口，而不是鼠标悬停窗口。
                e.sourceUiName = focusedWindowName;

                e.key = Event::Translator::ImGui::GetKey(key);
                // 同一帧两种边沿并存时沿用按下优先的确定规则。
                e.action   = pressed ? Event::Input::Action::Press
                                     : Event::Input::Action::Release;
                e.mods     = Event::Translator::ImGui::GetMods();
                e.scancode = 0;

                if ( e.action != Event::Input::Action::Release ) {
                    // 仅按下和重复事件解析字符，释放事件没有字符语义。
                    // Translator
                    // 结合修饰键解析布局相关字符，物理扫描码保持未提供。
                    e.codepoint =
                        Event::Translator::ResolveCodepoint(e.key, e.mods);
                } else {
                    // 零值明确表示该事件不携带文本输入。
                    e.codepoint = 0;
                }

                // 所有视图通过同一事件总线接收，避免直接互相调用。
                Event::EventBus::instance().publish(e);
            }
        }
    }
}

/// @brief 在销毁可能持有 Vulkan 资源的视图前等待 GPU 完成在途命令。
/// @param view 即将移除所有权的视图。
///
/// 普通纯 ImGui 视图可立即销毁；离屏渲染或纹理加载视图可能仍被提交中的命令缓冲
/// 引用，因此必须取得全局 Vulkan 上下文并等待设备空闲。
/// @warning 不可中断操作：可能调用
/// vkDeviceWaitIdle；只能在视图销毁低频路径执行。
void UIManager::waitForGpuBeforeDestroyView(IUIView& view)
{
    /// @brief 目标视图是否持有可能被命令缓冲引用的 Vulkan 资源。
    bool ownsGpuResources = view.renderable() || view.asTextureLoader();
    if ( !ownsGpuResources ) {
        // 没有 GPU 能力的视图只持有 CPU/ImGui 状态。
        return;
    }

    /// @brief 当前 Vulkan 上下文查询结果。
    auto contextResult = Graphic::VKContext::get();
    if ( !contextResult ) {
        // 上下文已拆除时无法等待；记录原因并允许关闭流程继续。
        XWARN("UIManager: skip GPU idle wait before destroying [{}]: {}",
              view.m_name,
              contextResult.error());
        return;
    }

    // 低频销毁边界统一等待，防止纹理或 framebuffer 提前释放。
    (void)contextResult->get().getLogicalDevice().waitIdle();
}

}  // namespace MMM::UI
