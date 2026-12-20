#pragma once

#include <imgui.h>

#include "IUIView.h"
#include "event/ui/UpdateDragAreaEvent.h"
#include "graphic/imguivk/IGraphicUserHook.h"
#include "ui/imgui/audio/AudioTrackControllerTypes.h"
#include "ui/project/ProjectOpenProgressState.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace MMM
{
class Project;
struct ProjectWorkspaceState;
struct AudioResource;
}  // namespace MMM

namespace MMM::Graphic
{
class IWindowFrameAdapter;
class NativeWindow;
}  // namespace MMM::Graphic

namespace MMM::Event
{
enum class SettingsTab;
}  // namespace MMM::Event

namespace MMM::Network
{
struct GallerySession;
}

namespace MMM::Network::Collaboration
{
class CollaborationRoom;
}

namespace MMM::UI
{
class CollaborationView;
namespace Walkthrough
{
class Service;
class Spotlight;
}  // namespace Walkthrough
class ProjectDropRouter;
class IWorkspacePresentation;
class ICanvasView;
class IAuxiliaryWindowView;
class ICanvasWorkspaceService;
class IEditorApplicationService;
class IRenderableView;
class ITextureLoader;
class IParallelUiPreparable;
class IMarkdownImages;
class AnnotationImageCache;
class GalleryView;
struct ImagePixels;

class UIManager : public MMM::Graphic::IGraphicUserHook
{
public:
    /// @brief 初始化 UI 管理器并订阅项目生命周期事件。
    UIManager();
    UIManager(UIManager&&)                 = delete;
    UIManager(const UIManager&)            = delete;
    UIManager& operator=(UIManager&&)      = delete;
    UIManager& operator=(const UIManager&) = delete;

    /// @brief 取消项目生命周期订阅并销毁 UI 管理器。
    ~UIManager();
    /// @brief 返回本管理器的平台工作区策略，不转移所有权。
    /// @warning UI 热路径：只读取独占实例，不分配或加锁。
    IWorkspacePresentation& workspacePresentation();
    /// @brief 请求在下一帧打开欢迎页并返回主题目录，不改变启动偏好。
    void openWelcome();
    /// @brief 查询当前工作区是否有已登录的创作者会话。
    /// @warning 状态栏每帧调用，只读已有会话状态，不分配或发起请求。
    [[nodiscard]] bool isCreatorSignedIn() const;
    /// @brief 本地今天的服务端确认创作秒数，未取得报告时为空。
    /// @warning 状态栏每帧调用，只读 UI 线程发布的数值。
    [[nodiscard]] std::optional<int> todayCreationSeconds() const;
    /// @brief 在已有设置区域绘制账号页及登录后的创作统计。
    /// @warning 设置页每帧调用；账号状态只在第一次进入时建立。
    void drawEditorAccountSettings();
    /// @brief 在已登录账号的工作区栏位内绘制头像。
    /// @warning 每帧只借用当前头像资源，不读取文件、创建纹理或发起请求。
    void drawEditorAccountAvatar(float side);
    /// @brief 冻结谱面作者的本机已确认头像，供导出预览与成品共用。
    /// @warning 仅在导出启动时调用，不访问文件、网络或 GPU。
    [[nodiscard]] std::shared_ptr<const ImagePixels> creatorAvatarFor(
        std::string_view author) const;
    /// @brief 打开展览馆并将它定位到编辑器画布的停靠组。
    void openGalleryWindow();
    /// @brief 登录账号在中心停靠区打开消息标签。
    void openGalleryInbox();
    /// @brief 在工作区中心打开关注列表，创作者资料中的关注操作不切换窗口。
    void openCreatorFriends();
    /// @brief 提供两种工作区所用的未读角标，不触发网络轮询。
    [[nodiscard]] std::int64_t galleryUnreadCount();
    /// @brief 在最近绘制的消息入口右上角叠加未读数。
    /// @warning 只写绘制列表，不新增命中区，也不影响按钮布局。
    void drawGalleryUnreadBadge();
    /// @brief 由消息导航至评论；主楼为零时改为定位展览批注。
    void openGalleryComment(std::int64_t post, std::int64_t root,
                            std::int64_t entry);
    /// @brief 在目标展览实际加载后切到讨论，移动端同时打开资源抽屉。
    void revealGalleryDiscussion();
    /// @brief 目标展览已打开，通知批注表在快照就绪后定位到指定条目。
    void revealGalleryAnnotation(std::int64_t post, std::int64_t entry);
    /// @brief 只允许同一展览的批注表领取一次导航目标。
    /// @warning 仅在表格刷新时调用，不读取逻辑线程数据。
    [[nodiscard]] std::int64_t takeGalleryAnnotationTarget(std::int64_t post);
    /// @brief 公共辅助列表复用创作者的头像与姓名按钮。
    /// @warning 只绘制公开投影；没有图像时由资源线程按可见区域加载。
    void drawPublicCreatorIdentity(const std::string& creatorId,
                                   const std::string& digest,
                                   const char* author, float side);
    /// @brief 为消息中心绘制已验证的公开评论配图。
    /// @warning 每帧只借用纹理宿主和当前行的图片键，不读取文件。
    void drawGalleryCommentImages(const std::vector<std::string>& ids);
    /// @brief 打开中心停靠的公开创作者详情标签。
    /// @warning 由明确点击调用，网络读取始终由文件线程执行。
    void openPublicCreator(std::string_view creatorId,
                           std::string_view displayName);
    /// @brief 活动项目为展览会话时，展示专用侧栏页。
    /// @warning 每帧只读活动展览的会话标识。
    [[nodiscard]] bool isGalleryDiscussionAvailable() const;
    /// @brief 在已打开的侧栏区域绘制展览讨论。
    void drawGalleryDiscussion();
    /// @brief 批注表复用展览的公开署名组件及头像缓存。
    /// @warning 可见行路径，只查当前展览的快照；数据未就绪时返回假。
    bool drawGalleryAnnotationCreator(std::int64_t post, std::int64_t entry,
                                      float side, bool detail = false);
    /// @brief 在画布预留的一行内提交展览批注按钮。
    /// @warning 每帧借用已注册视图，禁止创建新窗口。
    void drawGalleryAnnotationActions(std::int64_t post, std::int64_t entry,
                                      float width);
    /// @brief 借用 UI 生命周期持有的本机批注图片缓存。
    /// @warning 只查已注册纹理视图，不发起解码或上传。
    [[nodiscard]] AnnotationImageCache* annotationImages();
    /// @brief 借用活动展览的共享批注附件纹理提供器。
    /// @warning UI 可见路径，只查已注册视图，不复制所有权。
    [[nodiscard]] const IMarkdownImages* galleryAnnotationImages();
    /// @brief 为一次显式展览操作冻结入口与会话，未登录时可匿名读取。
    /// @warning 仅在 UI 线程准备后台任务时调用，不在绘制循环反复复制凭据。
    [[nodiscard]] std::optional<Network::GallerySession>
    creatorGallerySession() const;
    /// @brief 取得不依赖视图开关的演练服务。
    Walkthrough::Service& walkthroughService();
    /// @brief 取得用于任意控件上报屏幕矩形的突出引导层。
    /// @return 生命周期与 UIManager 相同的 UI 线程状态引用。
    /// @warning UI 热路径：只返回独占成员引用，不复制目标或所有权。
    Walkthrough::Spotlight& walkthroughSpotlight();

    /// @brief 注册视图，转交所有权
    void registerView(const std::string& name, std::unique_ptr<IUIView> view);

    /// @brief 注销并销毁视图
    void unregisterView(const std::string& name);

    /// @brief 注入由 Game 组合根实现的画布工作区服务。
    /// @param service 服务唯一所有权；必须在创建画布视图前完成注入。
    void setCanvasWorkspaceService(
        std::unique_ptr<ICanvasWorkspaceService> service);

    /// @brief 获取画布工作区服务观察指针。
    [[nodiscard]] ICanvasWorkspaceService* getCanvasWorkspaceService() const;

    /// @brief 注入由 Game 组合根实现的编辑器应用服务。
    /// @param service 服务唯一所有权；必须在 UI 生命周期事件到来前完成注入。
    void setEditorApplicationService(
        std::unique_ptr<IEditorApplicationService> service);

    /// @brief 获取编辑器应用服务观察指针。
    [[nodiscard]] IEditorApplicationService*
    getEditorApplicationService() const;

    /// @brief 获取已注册视图暴露的画布能力接口。
    /// @param name 视图注册名。
    /// @return 视图存在并实现画布能力时返回观察指针，否则返回 nullptr。
    /// @warning UI 热路径：只查询本地注册表并调用虚拟能力访问器。
    [[nodiscard]] ICanvasView* getCanvasView(const std::string& name) const;

    /// @brief 获取已注册视图暴露的独立窗口能力接口。
    /// @param name 视图注册名。
    /// @return 视图存在并实现独立窗口能力时返回观察指针，否则返回 nullptr。
    /// @warning UI 热路径：只查询本地注册表并调用能力访问器。
    [[nodiscard]] IAuxiliaryWindowView* getAuxiliaryWindowView(
        const std::string& name) const;

    /// @brief 清理所有ui
    void clearAllViews();

    /// @brief 绑定主原生窗口，用于项目工作区保存和恢复窗口位置。
    /// @param window 主原生窗口指针，生命周期由 GameLoop 持有。
    void setNativeWindow(Graphic::NativeWindow* window);

    /// @brief 获取主原生窗口观察指针。
    /// @return 主原生窗口指针；未绑定时返回 nullptr。
    /// @warning UI 热路径：每帧可能读取；只返回观察指针，不复制所有权。
    [[nodiscard]] Graphic::NativeWindow* getNativeWindow() const;

    /// @brief 绑定应用级协作房间观察指针供主画布同步视口状态。
    /// @param room 由 GameLoop 创建并由协作视图共同持有的房间对象。
    void setCollaborationRoom(Network::Collaboration::CollaborationRoom* room);
    /// @brief 绑定由侧栏管理器独占的协作视图，用于从互关邀请入口加入。
    void setCollaborationView(CollaborationView* view);
    /// @brief 用账号签发的私有凭据启动既有访客准备流程。
    [[nodiscard]] bool joinCreatorInvite(std::string roomId,
                                         std::string projectName,
                                         std::string inviteKey);

    /// @brief 获取应用级协作房间观察指针。
    /// @return 已绑定房间；协作功能未初始化时返回 nullptr。
    /// @warning UI 热路径：主画布每帧读取；只返回观察指针，不复制共享所有权。
    [[nodiscard]] Network::Collaboration::CollaborationRoom*
    getCollaborationRoom() const;

    /// @brief 发布访客音轨的只读资源包；空值解除音轨浏览绑定。
    /// @warning 仅在 UI
    /// 线程资源包到达或离房时调用；共享所有权保持缓存目录存活。
    void setCollaborationAudioProject(std::shared_ptr<const Project> project);

    /// @brief 获取音轨浏览数据源，访客资源优先于本机项目。
    /// @return 借用指针仅供本帧使用，不授予项目写入权限。
    /// @warning UI 热路径：只读取 UI
    /// 线程已发布数据，不访问会话长锁或复制所有权。
    [[nodiscard]] const Project* getAudioProject() const;

    /// @brief 判断音轨参数是否只读；谱面可编辑权限不影响此判断。
    /// @warning UI 热路径：只读资源绑定和房间角色，不读取会话可变上下文。
    [[nodiscard]] bool isAudioReadOnly() const;

    /// @brief 获取无原生装饰窗口的平台行为适配器。
    /// @return 平台适配器观察指针；未绑定或当前平台无适配器时返回 nullptr。
    /// @warning UI 热路径：每帧可能读取；只返回观察指针，不复制所有权。
    [[nodiscard]] Graphic::IWindowFrameAdapter* getWindowFrameAdapter() const;

    /// @brief 判断项目是否正在切换，新项目加载完成前保持为 true。
    /// @return 项目切换流程正在执行时返回 true。
    /// @warning UI 热路径：逻辑线程生命周期回调负责写入，UI 和渲染线程
    /// 负责读取；为阻止同帧访问已关闭项目，必须执行一次 acquire 原子读取。
    [[nodiscard]] bool isProjectTransitionInProgress() const;

    /// @brief 获取 UI 线程维护的项目打开进度快照。
    /// @return 当前项目打开进度；只在 active 为 true 时展示。
    /// @warning UI 热路径：返回 UI 线程本地状态引用，不访问逻辑线程或加锁。
    [[nodiscard]] const ProjectOpenProgressState&
    getProjectOpenProgress() const;

    /// @brief 判断 UI 是否持有已加载项目的生命周期快照。
    /// @return 已加载项目仍有效时返回 true。
    /// @warning UI 热路径：只读取 UI 线程维护的本地状态。
    [[nodiscard]] bool hasActiveProjectUiState() const;

    /// @brief 判断 UI 工作区是否已有至少一个真实谱面编辑器标签页。
    /// @return CanvasTabManager 本帧快照中存在非占位会话时返回 true。
    /// @warning UI 热路径：只查询已注册管理器的布尔快照，不扫描逻辑会话。
    [[nodiscard]] bool hasOpenBeatmapEditor();

    /// @brief 判断时间线窗口是否正在拖动 Timing 框选区域。
    /// @return 时间线正在框选时返回 true。
    /// @warning UI 热路径：空格快捷键按下时调用；只读取已注册视图的本地状态。
    [[nodiscard]] bool isTimelineTimingMarqueeSelecting();

    /// @brief 判断时间线窗口是否正在通过抓取工具拖动 Timing。
    /// @return 时间线正在拖动 Timing 时返回 true。
    /// @warning UI 热路径：空格快捷键按下时调用；只读取已注册视图的本地状态。
    [[nodiscard]] bool isTimelineTimingDragging();

    /// @brief 获取 UI 生命周期快照中的当前项目根目录。
    /// @return 当前项目根目录；无项目时为空路径。
    /// @warning UI 热路径：返回 UI 线程本地路径引用，不访问逻辑线程项目。
    [[nodiscard]] const std::filesystem::path& getActiveProjectRoot() const;

    /// @brief 更新主窗口标题栏基础原生拖拽区域。
    /// @param areas 当前标题栏允许原生窗口拖拽的矩形区域。
    /// @warning UI 热路径：每帧由主菜单栏更新，只复制少量矩形。
    void setNativeWindowDragAreas(std::vector<Event::DragArea> areas);

    /// @brief 捕获当前项目工作区 UI 状态到内存中的项目配置。
    void captureProjectWorkspaceState();

    /// @brief 打开独立设置窗口，切换到指定标签页并请求聚焦。
    /// @param tab 需要激活的设置标签页。
    void openSettingsWindow(MMM::Event::SettingsTab tab);

    /// @brief 请求下一次资源准备阶段重载皮肤相关图形资源。
    /// @param skinDirectoryName 已加载皮肤的目录名，重载完成后用于通知。
    /// @warning 低频路径只保存请求，Vulkan 重建在 onPrepareResources 中执行。
    void requestSkinResourceReload(const std::string& skinDirectoryName);

    /// @brief 打开音轨控制器并默认停靠到谱面画布标签组。
    /// @param trackId 音轨标识符。
    /// @param trackName 音轨显示名称。
    /// @param type 音轨类型。
    void openAudioTrackController(const std::string&       trackId,
                                  const std::string&       trackName,
                                  AudioTrackControllerType type);

    /// @brief 打开项目音频工具并聚焦到前台。
    void openProjectAudioTool();

    /// @brief 根据专业编辑总开关收起工具并清除音频放置状态。
    /// @warning 每帧入口只比较缓存值，具体清理仅在关闭边沿发生。
    void synchronizeProfessionalEditingMode();

    /// @brief 重新加载当前已打开控制器引用的项目音效。
    /// @warning 低频皮肤重载路径：每个已打开音效控制器最多触发一次单文件
    /// 解码，禁止放入每帧 UI 更新。
    void reloadOpenEffectAudioTracks();

    /// @brief 泛型获取裸指针 外部不负责销毁
    template<typename T> T* getView(const std::string& name)
    {
        if ( IUIView* raw = findView(name) ) {
            if constexpr ( std::is_same_v<T, IUIView> ) {
                return raw;
            } else {
                // 核心修复：由于项目禁用了 RTTI 且使用了虚继承 (virtual public
                // IUIView)， 编译器禁止从 IUIView* 直接 static_cast 到派生类。
                // 我们通过 getActualInstance() 虚函数获取校正后的指针，
                // 然后通过 void* 桥接进行 static_cast。
                return static_cast<T*>(raw->getActualInstance());
            }
        }
        return nullptr;
    }


    /// @brief 分派所有imgui事件
    void DispatchGlobalUIEvents();

    /// @brief 准备资源
    /// @warning 热路径：渲染循环每帧在 ImGui NewFrame
    /// 前执行；只允许检查脏位，重建/重载必须由低频标志触发。
    void onPrepareResources(vk::PhysicalDevice&   physicalDevice,
                            vk::Device&           logicalDevice,
                            Graphic::VKSwapchain& swapchain,
                            vk::CommandPool&      cmdPool,
                            vk::Queue&            queue) override;

    /// @brief 更新ui
    /// @warning 热路径：渲染循环每帧执行；禁止文件系统访问、完整 ECS
    /// 遍历、完整排序和共享指针所有权复制。
    void onUpdateUI() override;

    /// @brief 录制所有离屏渲染指令
    /// @warning 热路径：每帧命令录制阶段执行；只遍历已注册的可渲染视图序列。
    void onRecordOffscreen(vk::CommandBuffer& cmd,
                           uint32_t           frameIndex) override;

    /// @brief 获取当前帧可并行录制的离屏视图数量。
    /// @return 当前帧需要录制离屏命令的视图数量。
    /// @warning 渲染热路径：每帧派发前筛选一次，录制期间不修改任务序列。
    uint32_t getOffscreenRecordTaskCount() const override;

    /// @brief 录制指定可渲染视图的离屏命令。
    /// @param cmd 当前任务独占的命令缓冲。
    /// @param frameIndex 当前并发帧索引。
    /// @param taskIndex 当前帧离屏任务序列索引。
    /// @warning 渲染热路径：可能在渲染线程池中执行，只能读取 UIManager
    /// 的稳定任务序列并录制对应视图。
    void onRecordOffscreenTask(vk::CommandBuffer& cmd, uint32_t frameIndex,
                               uint32_t taskIndex) override;

private:
    /// @brief 按名称借用 UI 线程注册的视图，注销后指针失效。
    /// @warning UI 热路径只查询注册表，无分配或锁。
    [[nodiscard]] IUIView* findView(const std::string& name) const;
    /// @brief 隔离工作区快照、跨线程队列与事件订阅，只在管理器构造时分配。
    struct Impl;
    /// @brief 多个公开入口共用展览纹理和讨论状态。
    GalleryView& galleryView();
    /// @brief 在所有视图销毁后释放；析构函数先解除事件订阅。
    std::unique_ptr<Impl> m_impl;
    /// @brief 学习状态和事件订阅先于视图构造、后于视图销毁。
    std::unique_ptr<Walkthrough::Service> m_walkthrough;
    /// @brief 当前演练的纯绘制突出层，不创建输入窗口或持有控件对象。
    std::unique_ptr<Walkthrough::Spotlight> m_walkthroughSpotlight;
    /// @brief 主窗口级拖放处理器，不依赖具体窗口是否打开。
    std::unique_ptr<ProjectDropRouter> m_projectDropRouter;
    /// @brief 延迟创建窗口，避免遍历视图时修改视图注册表。
    bool m_openWelcome{ false };
    /// @brief 无项目时应用一次默认侧边栏工作区。
    void applyNoProjectDefaultWorkspace();

    /// @brief 同步当前项目的 ImGui 布局保存和恢复状态。
    /// @warning UI 热路径低频分支：每帧只比较当前项目路径；实际保存 ImGui
    /// ini 和窗口状态按时间间隔触发，禁止在这里写文件。
    void syncProjectWorkspaceState();

    /// @brief 捕获当前项目打开的动态工作区视图。
    /// @param workspace 需要写入的项目工作区状态。
    void captureProjectWorkspaceViews(ProjectWorkspaceState& workspace);

    /// @brief 恢复项目工作区中保存的动态视图。
    /// @param workspace 项目工作区状态。
    void restoreProjectWorkspaceViews(
        const ProjectWorkspaceState&      workspace,
        const std::vector<AudioResource>& audioResources);

    /// @brief 关闭上一个项目遗留的动态工作区视图。
    void clearProjectWorkspaceViews();

    /// @brief 为新打开的音轨控制器选择默认 Dock 节点。
    /// @return 目标 Dock 节点 ID；无法解析时返回 0。
    ImGuiID resolveAudioControllerDockId();

    /// @brief 在销毁可能持有 Vulkan 资源的视图前等待 GPU 完成在途命令。
    /// @param view 即将被销毁的 UI 视图。
    /// @warning 不可中断操作：可能调用
    /// vkDeviceWaitIdle；只能在视图销毁等低频路径执行，严禁放入每帧路径。
    void waitForGpuBeforeDestroyView(IUIView& view);

    /// @brief 将当前帧标题栏原生拖拽区域和 ImGui 遮挡区域同步到底层窗口系统。
    /// @warning UI 热路径：每帧在所有 UI 绘制后执行；只遍历当前 ImGui
    /// 窗口列表并投递少量矩形。
    void syncNativeWindowDragAreas();

    /// @brief 检测 ImGui 根窗口焦点转移并提交低频自动保存事件。
    /// @warning UI 热路径：每帧只比较两个 ImGuiID；事件分支仅设置 Session
    /// 原子位，不执行文件 I/O 或复制谱面数据。
    void trackImGuiFocusForAutoSave();

    /// @brief Game 组合根注入的画布工作区服务。
    std::unique_ptr<ICanvasWorkspaceService> m_canvasWorkspaceService;

    /// @brief Game 组合根注入的编辑器应用服务。
    std::unique_ptr<IEditorApplicationService> m_editorApplicationService;

    /// @brief 主窗口标题栏允许原生拖拽的基础区域。
    std::vector<Event::DragArea> m_nativeWindowDragAreas;

    /// @brief 主原生窗口观察指针，不持有所有权。
    Graphic::NativeWindow* m_nativeWindow{ nullptr };

    /// @brief 应用级协作房间观察指针，生命周期由注册视图持有的 shared_ptr
    /// 保证。
    Network::Collaboration::CollaborationRoom* m_collaborationRoom{ nullptr };
    /// @brief 协作侧栏与 UIManager 在同一工作区生命周期内注册。
    CollaborationView* m_collaborationView = nullptr;

    /// @brief UI 线程持有的访客只读音频资源包，不作为本机项目打开。
    /// @warning 共享所有权仅在接收或释放资源时变化，用于保持缓存文件生命周期。
    std::shared_ptr<const Project> m_collaborationAudioProject;

    /// @brief 上一帧拥有导航焦点的 ImGui 根窗口 ID。
    ImGuiID m_lastFocusedImGuiRootId{ 0 };

    /// @brief 是否已经取得首帧 ImGui 焦点基线。
    bool m_imGuiFocusTrackingInitialized{ false };


    /// @brief 上次应用的专业模式，首次普通编辑帧也必须清除恢复前的旧选择。
    bool m_lastProfessionalEditingMode{ true };

    /// @brief 等待图形重载的皮肤目录名，空值表示没有待处理请求。
    std::string m_pendingSkinDirectory;
};
}  // namespace MMM::UI
