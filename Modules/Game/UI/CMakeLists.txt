# 内置演练声明嵌入程序，保证安装包缺少外置资源时仍可阅读；自定义主题另行加载。
set_property(
  DIRECTORY
  APPEND
  PROPERTY CMAKE_CONFIGURE_DEPENDS
           "${PROJECT_SOURCE_DIR}/assets/walkthroughs/open-project.json")
file(READ "${PROJECT_SOURCE_DIR}/assets/walkthroughs/open-project.json"
     MMM_BUILTIN_WALKTHROUGH)
# 章节目录与各阶段主题同样嵌入程序；软件个性化无需项目也可独立展示。 修改任一声明时自动重新生成内置资源，防止安装包遗漏新章节内容。
foreach(
  _mmm_walkthrough IN
  ITEMS chapters
        create-project
        create-beatmap
        create-beatmap-template
        editor-overview
        compose-beatmap
        software-personalization
        # 编辑器个性化复用实际画布布局边界，需要随程序一起嵌入。
        editor-personalization)
  # 触屏软件设置没有光标组，使用独立教程声明，不让引导停在不存在的控件。 两端保留相同主题及其余步骤 ID，已有学习进度无需迁移或重置。
  set(_mmm_walkthrough_file
      "${PROJECT_SOURCE_DIR}/assets/walkthroughs/${_mmm_walkthrough}.json")
  if(ANDROID AND _mmm_walkthrough STREQUAL "software-personalization")
    set(_mmm_walkthrough_file
        "${PROJECT_SOURCE_DIR}/assets/walkthroughs/mobile/software-personalization.json"
    )
  endif()
  # 所有主题 JSON 都列为配置依赖，编辑演练内容无需手动重新配置。
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${_mmm_walkthrough_file}")
  # 嵌入当前文件正文，与 WalkthroughService 中的内置注册顺序对应。
  file(READ "${_mmm_walkthrough_file}" MMM_WALKTHROUGH_${_mmm_walkthrough})
endforeach()
configure_file(
  src/ui/walkthrough/BuiltinWalkthrough.h.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/BuiltinWalkthrough.h" @ONLY)

# 内置工具插件随程序嵌入，安装包缺少外部 assets 时仍能打开两个标准工具。 用户 plugins/tools 目录只承载自定义插件，重载不会覆盖其脚本。
# 原始 Lua 文件被列为配置依赖；编辑脚本会自动重新生成内置头文件。 嵌入内容只在 CMake 配置阶段读取，不在应用启动时访问源码目录。
foreach(_mmm_tool IN ITEMS audio beatmap)
  # 每份脚本独立登记配置依赖，避免只更新一个工具时沿用过期嵌入文本。
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${PROJECT_SOURCE_DIR}/assets/plugins/tools/${_mmm_tool}.lua")
  # 脚本内容进入生成头的独立原始字符串，不依赖运行时 assets 路径。
  file(READ "${PROJECT_SOURCE_DIR}/assets/plugins/tools/${_mmm_tool}.lua"
       MMM_TOOL_${_mmm_tool})
endforeach()
configure_file(
  src/ui/plugin/BuiltinToolPlugins.h.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/BuiltinToolPlugins.h" @ONLY)
# 两个工具共享声明式宿主实现，外置工具只需在配置目录新增 Lua 文件。

# 目录资源在配置期编译到二进制，部署时无需额外复制搜索数据文件。 设置搜索只嵌入翻译键、所属行身份和双语别名，不读取或执行隐藏设置页。
# 将目录列为配置依赖，新增设置或修改别名后普通构建也能更新索引资源。 应用运行时不要求 assets 目录存在，搜索不会触发文件系统扫描。

# 搜索资源与翻译键同步维护：新增条件设置仍保留目录条目，以便提示其前置条件。
set_property(
  DIRECTORY
  APPEND
  PROPERTY CMAKE_CONFIGURE_DEPENDS
           "${PROJECT_SOURCE_DIR}/assets/settings/search.json")
file(READ "${PROJECT_SOURCE_DIR}/assets/settings/search.json"
     MMM_SETTINGS_SEARCH)
configure_file(
  src/ui/imgui/manager/BuiltinSettingsSearch.h.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/BuiltinSettingsSearch.h" @ONLY)

# cmake-format: off
# UI 静态库源文件维护规则：
# - 只登记本模块自维护实现，不使用递归 glob 自动收集；
# - 新文件必须显式加入对应职责分组，确保清单可审查；
# - 视图基础与工具实现排在高层管理视图之前；
# - 菜单动作按 edit、file、help、tools、view 分类；
# - 音频、协作和设置的拆分实现保持相邻；
# - 自动生成的演练头仅通过私有生成目录提供。
# cmake-format: on
# 移动控件通过 CPU 绘制几何检查，回归不依赖截图颜色。 测试专用平台源不进入桌面 UI 库，维持生产实现隔离。 安卓 UI
# 库已有移动绘制对象，测试不重复登记定义。
add_library(
  UI STATIC
  # 操作方案拥有输入解释与动作路由，不进入底层渲染模块。
  # 本机编辑输入的帧级标记与控件观察由画布和编辑窗口共用。
  src/ui/interaction/EditorActivityInput.cpp
  src/ui/interaction/EditorInteraction.cpp
  # 主界面动作桥独立编译，纯输入映射不拉入主窗口生命周期。
  src/ui/interaction/EditorInteractionActions.cpp
  # 视图基础接口与演练流程。
  src/ui/IUIView.cpp
  # 公共视图只认识工作区策略，平台工厂在下面按目标系统独立选择。
  src/ui/workspace/WorkspacePresentation.cpp
  src/ui/workspace/MobileWorkspaceModel.cpp
  # 空白触屏滚动独立于业务视图，桌面只在无 GPU 回归中主动创建。
  # 键盘避让与数值精调共用 UI 草稿，不在平台层修改业务属性。
  src/ui/workspace/MobileInputEditor.cpp
  src/ui/workspace/AudioPlotTouch.cpp
  src/ui/workspace/TouchReadPress.cpp
  src/ui/workspace/MobileTouchScroll.cpp
  # 移动停靠树统一标签与内容边界，桌面仅通过无 GPU 测试创建。
  src/ui/workspace/MobileDockLayout.cpp
  # 教学段落目录仅在服务构造时读取资源，运行时按已生成模型推进。
  src/ui/walkthrough/ComposeLessonCatalog.cpp
  src/ui/walkthrough/WalkthroughModel.cpp
  src/ui/walkthrough/WalkthroughService.cpp
  src/ui/walkthrough/WalkthroughSpotlight.cpp
  src/ui/walkthrough/WalkthroughPage.cpp
  src/ui/walkthrough/WelcomeView.cpp
  # 声明式 Lua 工具插件只在加载与用户动作时执行脚本。
  # 普通 UI 帧由 C++ 读取缓存控件，不调用脚本或文件系统。
  src/ui/plugin/ToolPluginView.cpp
  src/ui/plugin/ChartReadLua.cpp
  # 两种自动化入口复用既有 BPM 检测，但不会接管已打开的测量工具。
  src/ui/plugin/ChartCreationAutomation.cpp
  # 媒体只读任务在线程池中执行，Lua 表只在对应虚拟机线程构造。
  src/ui/plugin/ProjectMediaLua.cpp
  # 工程拖放入口和欢迎页打开动作。
  src/ui/project/ProjectDropRouter.cpp
  src/ui/imgui/menu/actions/help/OpenWelcomeAction.cpp
  # UI 生命周期、纹理加载和顶层管理器。
  src/ui/ITextureLoader.cpp
  src/ui/UIManager.cpp
  # 通用绘制画刷及桌面、文件对话框、控件工具。
  src/ui/brush/Brush.cpp
  src/ui/utils/DesktopPathUtils.cpp
  $<$<NOT:$<BOOL:${MMM_MOBILE}>>:${CMAKE_CURRENT_SOURCE_DIR}/src/ui/utils/NativeFileDialog.cpp>
  # 文件列表共用本地时间转换，平台差异只在实现文件内处理。
  src/ui/utils/FileModifiedTime.cpp
  src/ui/utils/TimeFormatUtils.cpp
  # 内置选择器的移动扩展只调整绘制，保留上游目录和结果协议。
  src/ui/utils/MobileFileDialog.cpp
  src/ui/utils/UIWidgetUtils.cpp
  src/ui/utils/VolumeSlider.cpp
  src/ui/imgui/audio/AudioPresetControls.cpp
  # 布局预设与文件对话框独立于相机模式，关闭布局面板仍能结束导入。
  src/ui/imgui/manager/LayoutPresetControls.cpp
  # 账号头像的图像解码与纹理准备独立于统计窗口。
  # 表单只产生动作，账号设置和统计窗口由同一个认证会话处理。
  src/ui/imgui/manager/EditorAccountAvatar.cpp
  src/ui/imgui/manager/EditorAccountForm.cpp
  src/ui/imgui/manager/EditorActivityCalendar.cpp
  # 公开创作者页复用头像纹理阶段，独立于已认证账号表单。
  src/ui/imgui/manager/PublicCreatorView.cpp
  # 消息角标和提醒的生命周期不依赖展览馆窗口是否打开。
  src/ui/imgui/manager/GalleryInboxView.cpp
  src/ui/imgui/manager/CreatorFriendsView.cpp
  # 展览详情管理上传、讨论和只读谱面预览，与工作区设置独立。
  # 封面、头像和评论附件共用有界位图解码。
  src/ui/imgui/manager/GalleryImages.cpp
  # 加载页复用入口谱面的校验结果，字段映射与布局均在客户端完成。
  src/ui/imgui/manager/GalleryChartMetadata.cpp
  src/ui/imgui/manager/GalleryPublishResources.cpp
  # 资产进度快照只依赖现有传输通知，渲染不等待文件线程。
  src/ui/imgui/manager/GalleryTransferProgress.cpp
  src/ui/imgui/manager/GalleryView.cpp
  # 设备令牌使用专用存储，与通用设置和谱面数据隔离。
  src/ui/imgui/manager/EditorAccountSessionStore.cpp
  src/ui/imgui/manager/EditorActivityPanel.cpp
  src/ui/imgui/manager/EditorCloudSettingsSync.cpp
  # 本地持久化出站箱与账号表单分开，网络会话结束后仍保留待传区间。
  src/ui/imgui/manager/EditorActivityOutbox.cpp
  # 主窗口固定区域、停靠布局和浮动管理器。
  src/ui/imgui/MainDockSpaceUI.cpp
  src/ui/imgui/MainDockSpaceUI_MenuBar.cpp
  src/ui/imgui/MainDockSpaceUI_Docking.cpp
  src/ui/imgui/MainDockSpaceUI_StatusBar.cpp
  src/ui/imgui/FloatingManagerUI.cpp
  src/ui/imgui/ShortcutUtils.cpp
  src/ui/imgui/SideBarUI.cpp
  # 跨操作复用的诊断和保存结果反馈。
  src/ui/imgui/feedback/BeatmapLoadDiagnosticFeedback.cpp
  src/ui/imgui/feedback/SaveResultFeedback.cpp
  # 主菜单注册、导航、Markdown 内容与图片缓存。
  src/ui/imgui/menu/MainMenuView.cpp
  src/ui/imgui/menu/MainMenuNavigationController.cpp
  src/ui/imgui/menu/MainMenuRegistry.cpp
  # 本机批注附件只解码有界内嵌数据，并由 UIManager 统一接管纹理回收。
  src/ui/imgui/clipboard/ClipboardImage.cpp
  src/ui/imgui/markdown/AnnotationImageCache.cpp
  src/ui/imgui/markdown/MarkdownRenderer.cpp
  src/ui/imgui/markdown/MarkdownImageCache.cpp
  # 导出与项目文件共用的图片查看器。
  src/ui/image/ImageViewer.cpp
  # 编辑菜单动作：模式切换、剪贴板、元数据和撤销重做。
  src/ui/imgui/menu/actions/edit/BmsEditingToggleAction.cpp
  src/ui/imgui/menu/actions/edit/AddSelectedObjectAnnotationAction.cpp
  src/ui/imgui/menu/actions/edit/CopyAction.cpp
  src/ui/imgui/menu/actions/edit/CutAction.cpp
  src/ui/imgui/menu/actions/edit/EditSelectedObjectVolumeAction.cpp
  src/ui/imgui/menu/actions/edit/MirrorAction.cpp
  src/ui/imgui/menu/actions/edit/MirrorPasteAction.cpp
  src/ui/imgui/menu/actions/edit/MetadataEditorWindowRenderers.cpp
  src/ui/imgui/menu/actions/edit/OpenBeatmapSettingsAction.cpp
  src/ui/imgui/menu/actions/edit/OpenNoteMetadataAction.cpp
  src/ui/imgui/menu/actions/edit/PasteAction.cpp
  src/ui/imgui/menu/actions/edit/PolylineEditingToggleAction.cpp
  src/ui/imgui/menu/actions/edit/ProfessionalModeToggleAction.cpp
  src/ui/imgui/menu/actions/edit/RedoAction.cpp
  src/ui/imgui/menu/actions/edit/SelectAllAction.cpp
  src/ui/imgui/menu/actions/edit/TimelineCanvasMenuActions.cpp
  src/ui/imgui/menu/actions/edit/TogglePlaybackAction.cpp
  src/ui/imgui/menu/actions/edit/UndoAction.cpp
  # 文件菜单动作：工程、谱面、音频与打包保存入口。
  src/ui/imgui/menu/actions/file/CloseProjectAction.cpp
  src/ui/imgui/menu/actions/file/OpenAudioImportAction.cpp
  src/ui/imgui/menu/actions/file/OpenNewBeatmapWizardAction.cpp
  src/ui/imgui/menu/actions/file/OpenNewProjectWizardAction.cpp
  src/ui/imgui/menu/actions/file/OpenProjectAction.cpp
  src/ui/imgui/menu/actions/file/OpenProjectDirectoryAction.cpp
  src/ui/imgui/menu/actions/file/OpenRecentProjectAction.cpp
  src/ui/imgui/menu/actions/file/PackBeatmapAction.cpp
  src/ui/imgui/menu/actions/file/SaveBeatmapAction.cpp
  src/ui/imgui/menu/actions/file/SaveBeatmapAsAction.cpp
  # 长截图独立栅格化正式轨道，菜单只负责快照和保存路径。
  src/ui/imgui/menu/actions/file/ExportBeatmapScreenshotAction.cpp
  src/ui/export/BeatmapLongScreenshot.cpp
  # MCP 与 Lua 共享长图渲染和输出预算，复用文件导出的画布批次。
  src/ui/export/ChartLongImage.cpp
  # 帮助菜单动作：更新检查、帮助路径和关于窗口。
  src/ui/imgui/menu/actions/help/CheckUpdateAction.cpp
  src/ui/imgui/menu/actions/help/OpenHelpPathAction.cpp
  src/ui/imgui/menu/actions/help/ShowAboutAction.cpp
  # 工具菜单动作：节拍分析、导出、插件和诊断窗口。
  src/ui/imgui/menu/actions/tools/AlignSelectedToCommonBeatsAction.cpp
  src/ui/imgui/menu/actions/tools/BpmAutoDetector.cpp
  src/ui/imgui/menu/actions/tools/BpmMeasurementToolView.cpp
  # 用户手工测量历史与撤销重做独立维护，不参与后台分析任务。
  src/ui/imgui/menu/actions/tools/BpmMeasurementToolView_History.cpp
  # 后续段落联动只在明确编辑时计算，保留连续拍位并复用工具撤销事务。
  src/ui/imgui/menu/actions/tools/BpmMeasurementToolView_SegmentFollow.cpp
  # 关联谱面红线导入独立维护，磁盘读取仅发生在明确请求及确认边界。
  src/ui/imgui/menu/actions/tools/BpmMeasurementToolView_Import.cpp
  # 测量标记文件事务与章节编辑保持独立于频谱分析绘制。
  src/ui/imgui/menu/actions/tools/BpmMeasurementToolView_Markers.cpp
  src/ui/imgui/menu/actions/tools/OpenBeatmapSpeedExportAction.cpp
  src/ui/imgui/menu/actions/tools/OpenBpmMeasurementAction.cpp
  src/ui/imgui/menu/actions/tools/OpenDataSourceReplaceWindowAction.cpp
  # 多轨试听负责桌面文件选择与已准备轨道的传输控制。
  src/ui/imgui/menu/actions/tools/OpenPluginListAction.cpp
  src/ui/imgui/menu/actions/tools/ReloadPluginsAction.cpp
  src/ui/imgui/menu/actions/tools/ToggleMetadataEditorWindowAction.cpp
  src/ui/imgui/menu/actions/tools/ToggleOverlapCheckWindowAction.cpp
  # 视图菜单动作：画布附属窗口和工具显示选项。
  src/ui/imgui/menu/actions/view/AnnotationDetailsToggleAction.cpp
  src/ui/imgui/menu/actions/view/FixedToolWindowToggleAction.cpp
  src/ui/imgui/menu/actions/view/ManagerLabelsToggleAction.cpp
  src/ui/imgui/menu/actions/view/PreviewWindowToggleAction.cpp
  src/ui/imgui/menu/actions/view/TimelineWindowToggleAction.cpp
  src/ui/imgui/menu/actions/view/ToolLabelsToggleAction.cpp
  # 菜单项目抽象接口和具体菜单节点。
  src/ui/imgui/menu/interfaces/IMainMenuItem.cpp
  src/ui/imgui/menu/interfaces/IMainMenuItemActionHandler.cpp
  src/ui/imgui/menu/interfaces/IMainMenuToggleItemActionHandler.cpp
  src/ui/imgui/menu/items/MainMenuActionItem.cpp
  src/ui/imgui/menu/items/MainMenuEdit.cpp
  src/ui/imgui/menu/items/MainMenuFile.cpp
  src/ui/imgui/menu/items/MainMenuHelp.cpp
  src/ui/imgui/menu/items/MainMenuItemUtils.cpp
  src/ui/imgui/menu/items/MainMenuRecentProjectsItem.cpp
  src/ui/imgui/menu/items/MainMenuSeparatorItem.cpp
  src/ui/imgui/menu/items/MainMenuToolbarVisibilityItem.cpp
  src/ui/imgui/menu/items/MainMenuTools.cpp
  src/ui/imgui/menu/items/MainMenuToggleItem.cpp
  src/ui/imgui/menu/items/MainMenuViewMenu.cpp
  # 菜单通用工具、状态消息与独立应用弹窗。
  src/ui/imgui/menu/utils/MenuUtil.cpp
  src/ui/imgui/status/StatusMessageService.cpp
  src/ui/imgui/windows/PgoUploadConsentWindow.cpp
  # 资源、谱面、音频、协作、新建流程和设置管理视图。
  src/ui/imgui/manager/FileManagerView.cpp
  src/ui/imgui/manager/FileManagerView_Hierarchy.cpp
  src/ui/imgui/manager/FileManagerView_Interactions.cpp
  src/ui/imgui/manager/SearchView.cpp
  src/ui/imgui/manager/AudioManagerView.cpp
  src/ui/imgui/manager/ProjectAudioToolView.cpp
  # 表格展示独立于方块手势，两个入口共享资源缓存和试听池。
  src/ui/imgui/manager/ProjectAudioToolView_Table.cpp
  src/ui/imgui/manager/BeatMapManagerView.cpp
  src/ui/imgui/manager/CollaborationLogWindow.cpp
  src/ui/imgui/manager/CollaborationRoomCoverImage.cpp
  # 聊天附件的文件读取、图集准备与 GPU 缓存各有独立的使用阶段。
  src/ui/imgui/manager/CollaborationChatMedia.cpp
  src/ui/imgui/manager/CollaborationChatAuthors.cpp
  src/ui/imgui/manager/CollaborationView.cpp
  src/ui/imgui/manager/NewBeatmapWizard.cpp
  # 向导的资源改名只在确认后执行事务，与普通逐帧表单绘制分开维护。
  src/ui/imgui/manager/NewBeatmapWizard_ResourceRename.cpp
  src/ui/imgui/manager/NewProjectWizard.cpp
  src/ui/imgui/manager/SettingsView.cpp
  # 搜索索引与导航分开；索引只处理值数据，原设置页继续应用和保存配置。
  src/ui/imgui/manager/SettingsSearchIndex.cpp
  src/ui/imgui/manager/SettingsView_Search.cpp
  src/ui/imgui/manager/SettingsView_BeatmapTab.cpp
  # 谱面资源导入在设置页布局与会话锁之外驱动文件选择器。
  src/ui/imgui/manager/SettingsView_BeatmapResourceImport.cpp
  src/ui/imgui/manager/SettingsView_CollaborationTab.cpp
  src/ui/imgui/manager/SettingsView_DebugTab.cpp
  src/ui/imgui/manager/SettingsView_EditorTab.cpp
  src/ui/imgui/manager/SettingsView_ProjectTab.cpp
  src/ui/imgui/manager/SettingsView_ShortcutTab.cpp
  src/ui/imgui/manager/SettingsView_SkinPackage.cpp
  src/ui/imgui/manager/SettingsView_SoftwareTab.cpp
  # 本机 MCP 设置只消费组合根发布的连接状态。
  src/ui/imgui/manager/McpConnectionSettings.cpp
  src/ui/imgui/manager/SettingsView_Tabs.cpp
  src/ui/imgui/manager/SettingsView_VisualTab.cpp
  src/ui/imgui/manager/ToolbarView.cpp
  # 移动调色实现独立于桌面布局；公共移动工具入口也由无图形测试链接。
  src/ui/workspace/MobilePaletteControls.cpp
  # 音轨控制、试听控件、波形和频谱视图。
  src/ui/imgui/audio/AudioTrackControllerUI.cpp
  src/ui/imgui/audio/AudioTrackControllerUI_Widgets.cpp
  src/ui/imgui/audio/AudioTrackControllerUI_EQ.cpp
  src/ui/imgui/audio/StemSeparationPanel.cpp
  src/ui/imgui/audio/StemModelCatalog.cpp
  src/ui/imgui/audio/StemResourceSampler.cpp
  src/ui/imgui/audio/StemSeparationJob.cpp
  # 桌面提供 MCP/Lua 声部作业，移动端通过平台条件排除实现。
  src/ui/imgui/audio/StemAutomation.cpp
  src/ui/imgui/audio/ProjectAudioPreviewControls.cpp
  src/ui/imgui/audio/AudioWaveformView.cpp
  src/ui/imgui/audio/WaveformAnalysis.cpp
  src/ui/imgui/audio/AudioSpectrumView.cpp
  # 调试、画布标签和 Clay 布局桥。
  src/ui/imgui/DebugWindowUI.cpp
  src/ui/imgui/CanvasTabManager.cpp
  src/ui/layout/CLayWrapperCore.cpp
  src/ui/layout/box/CLayBox.cpp)

# 创作时间只用于统计，默认关闭基于累计时长的头衔与分级图。 宏仅作用于资料页，关闭时也不把分级图实现编入 UI 库。
option(MMM_ENABLE_CREATOR_PROFICIENCY "Show creator proficiency titles" OFF)
if(MMM_ENABLE_CREATOR_PROFICIENCY)
  # 分级门槛、徽标和折线图只在显式启用时共享此实现。
  target_sources(UI PRIVATE src/ui/imgui/manager/EditorCreationProficiency.cpp)
  # 使用源文件属性，切换开关时无需重新编译同一目标的其他视图。 资料视图的数据布局保持一致，其他编译单元不需要继承该宏。
  set_property(
    SOURCE src/ui/imgui/manager/EditorAccountForm.cpp
    APPEND
    PROPERTY COMPILE_DEFINITIONS MMM_ENABLE_CREATOR_PROFICIENCY)
endif()

# 公共 include 目录导出 UI API；生成头和上层实现细节保持私有。 Logic 与 Audio 私有 include 只服务实现文件，不能泄漏到
# UI 消费者接口。
target_include_directories(
  UI
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated
  PRIVATE ${PROJECT_SOURCE_DIR}/Modules/Game/Logic/include
  PRIVATE ${PROJECT_SOURCE_DIR}/Modules/Audio/include)

# 开发构建允许直接打开仓库里的 CanonRock 示例，发布安装仍优先识别配置资源。 只传目录路径给实现，具体文件身份在启动时由文件系统确认。
# 安装包中源码目录不存在时自然回退到配置资源，不引入另一份运行时拷贝。
target_compile_definitions(
  UI
  PRIVATE
    MMM_CANONROCK_SOURCE_DIRECTORY="${PROJECT_SOURCE_DIR}/assets/walkthroughs/canonrock"
)

# cmake-format: off
# 链接依赖边界：
# - PUBLIC 列表覆盖 UI 公开 API 暴露或消费者必须继承的目标；
# - Graphic 提供底层绘制能力，但 UI 不反向泄漏到 Graphic；
# - ImGui、ImPlot 与 Clay 分别承担控件、图表和布局；
# - stb、NFD 与 ImGuiFileDialog 支持资源和文件选择；
# - concurrentqueue 用于跨线程结果进入 UI；
# - NetworkCollaboration 只服务内部协作管理实现，保持 PRIVATE；
# - 第三方 target 必须与预编译查找脚本导出名称一致。
# cmake-format: on
target_link_libraries(
  UI
  PUBLIC Audio
         Log
         Common
         Logic
         Event
         Config
         MMM
         Runtime
         Graphic
         3rd_glm
         3rd_imgui
         3rd_implot
         3rd_clay
         3rd_stb
         3rd_nfd
         3rd_ImGuiFileDialog
         3rd_lunasvg
         3rd_concurrentqueue
         3rd_entt
         Network
  PRIVATE 3rd_mbedtls)
# 桌面分离在后台启动独立进程；脚本随 UI 编译，安装包也能直接使用。 configure 阶段只读脚本源码，不寻找解释器或下载模型。 用户选定的
# Python 和 MSST 入口由运行时加载，构建机无需安装推理依赖。 显式跟踪 Python 源文件，改动入口时由 Ninja 重配并更新内嵌内容。
# Android 当前没有多文件桌面选择器，也不链接桌面进程启动入口。 SDL 传递参数向量，平台转义集中在该库。
if(NOT MMM_MOBILE)
  set(MMM_STEM_WORKER_PATH
      "${CMAKE_SOURCE_DIR}/scripts/audio/separate_stems.py")
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${MMM_STEM_WORKER_PATH}")
  file(READ "${MMM_STEM_WORKER_PATH}" MMM_STEM_WORKER_SOURCE)
  # 模型部署由窗口显式触发，构建仅嵌入脚本。 两个脚本分开跟踪，部署入口改变时不需要修改分离脚本以触发重配。
  # 部署入口由后台写入临时目录，复用同一版本的分离脚本回收子进程。 成功部署后，模型推理入口保存在选定的模型目录，不依赖生成头位置。
  # 生成头不对业务模块导出，脚本内容只参与桌面声部分离工具的构建。 Windows 与 POSIX 复用同一嵌入文本，部署脚本运行时再选择虚拟环境布局。
  # 模型权重由显式部署步骤取得，不随构建物或生成头分发。
  # cmake-format: off
  set(MMM_STEM_DEPLOY_PATH "${CMAKE_SOURCE_DIR}/scripts/audio/deploy_stem_model.py")
  # cmake-format: on
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${MMM_STEM_DEPLOY_PATH}")
  file(READ "${MMM_STEM_DEPLOY_PATH}" MMM_STEM_DEPLOY_SOURCE)
  configure_file(
    src/ui/imgui/audio/StemSeparationWorker.h.in
    "${CMAKE_CURRENT_BINARY_DIR}/generated/StemSeparationWorker.h" @ONLY)
  target_include_directories(UI PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
  target_link_libraries(UI PRIVATE 3rd_sdl3)
endif()

target_link_libraries(UI PRIVATE NetworkCollaboration luajit::luajit 3rd_sol2
                                 3rd_nlohmann_json)

# 输入框只在粘贴时访问系统剪贴板。各后端保留原始 GIF 和单图文件， 平台依赖均为私有，不能将原生窗口或剪贴板头传播给画布和网络模块。 Windows
# 从全局内存取得有界快照，DIB 转码统一推迟到文件线程。
if(WIN32)
  target_sources(UI PRIVATE src/ui/imgui/clipboard/ClipboardImageWin32.cpp)
  # 全局内存释放仍由系统所有，应用仅打开并复制剪贴板。
  target_link_libraries(UI PRIVATE user32)
elseif(APPLE)
  # Apple 原生对象只在系统读取阶段存活；后台仅传递已复制的图像字节。 UIKit 在下方与移动选择器统一链接，桌面不引入触控接口。
  target_sources(UI PRIVATE src/ui/imgui/clipboard/ClipboardImageApple.mm)
  set_source_files_properties(src/ui/imgui/clipboard/ClipboardImageApple.mm
                              PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  # 系统快照中的 TIFF 等编码由 ImageIO 解码，避免阻塞输入框绘制。
  target_link_libraries(
    UI PRIVATE "-framework ImageIO" "-framework CoreGraphics"
               "-framework Foundation")
  if(NOT IOS)
    # NSPasteboard 仅属于桌面应用，iOS 改从 UIPasteboard 读取。
    target_link_libraries(UI PRIVATE "-framework AppKit")
  endif()
elseif(ANDROID)
  # Android 图片通常是授权的 content URI，保持与桌面文件路径分离。
  target_sources(UI PRIVATE src/ui/imgui/clipboard/ClipboardImageAndroid.cpp)
else()
  # 使用桌面文件选择器已经依赖的 GTK 3；不要求额外安装剪贴板命令行工具。
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(MMM_CLIPBOARD_GTK REQUIRED IMPORTED_TARGET gtk+-3.0)
  target_sources(UI PRIVATE src/ui/imgui/clipboard/ClipboardImageGtk.cpp)
  target_link_libraries(UI PRIVATE PkgConfig::MMM_CLIPBOARD_GTK)
  # X11 下 GLFW 自己保管文本选择区，不能在 GTK 循环中等待同一线程响应。
  find_package(X11 QUIET)
  # 读取连接分配的资源编号范围，避免向可能已经销毁的外部窗口发送请求。 纯 Wayland 环境只使用 GTK 传递图像，不强制引入 Xlib。
  if(TARGET X11::X11_xcb AND TARGET X11::xcb)
    set_source_files_properties(
      src/ui/imgui/clipboard/ClipboardImageGtk.cpp
      PROPERTIES COMPILE_DEFINITIONS MMM_CLIPBOARD_X11)
    target_link_libraries(UI PRIVATE X11::X11 X11::X11_xcb X11::xcb)
  endif()
endif()

# 逐行压缩长截图的 PNG 数据，复用项目的 miniz 依赖。
target_link_libraries(UI PRIVATE 3rd_miniz)

# Windows 系统文件管理器调用 ShellExecuteW，需要显式链接 Shell32。
if(WIN32)
  # 分离期间通过 WDDM 性能计数器观察 GPU，引擎支持由系统动态判断。 Windows 上用 DPAPI 将持久会话绑定到当前系统用户。
  target_link_libraries(UI PRIVATE shell32 pdh crypt32)
endif()

# cmake-format: off
# UI 测试注册约定：
# - 测试均通过 mmm_add_test_executable 创建；
# - 对象目标按依赖归入套件程序，二进制统一输出到构建树 tests/Suites；
# - 每个目标显式列出 include 和链接依赖；
# - CTest 名称继续逐项保留，套件用原目标名分派；
# - MarkdownRendererTest 的浏览器替身必须与真实 UI 实现分组；
# - WelcomeViewTest 链接 Game，独立分组可避免扩展其余 UI 用例的链接闭包；
# - 所有用例仍是独立进程，不共享 ImGui 状态或项目单例；
# - 纯策略测试不链接完整 Game 或 GPU；
# - 需要 ImGui 状态的测试只创建最小上下文；
# - 测试不得写入源码 tests/data。
# cmake-format: on
# BPM 播放路由测试验证工具入口把播放请求送到正确会话。 测试只需要 UI 公开头，由 mmm_add_test_executable 统一设置输出目录。
mmm_add_test_executable(UI BpmPlaybackRoutingTest
                        tests/BpmPlaybackRoutingTest.cpp)
target_include_directories(BpmPlaybackRoutingTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME BpmPlaybackRoutingTest COMMAND
                       BpmPlaybackRoutingTest)

# 四位时间显示在共享无分配时钟和 UI 字符串入口分别验证，纯内存测试不写资源。

# 本组覆盖分钟跨小时累计和极值进位，不依赖窗口、字体或当前个人配置。
mmm_add_test_executable(UI TimeFormatUtilsTest tests/TimeFormatUtilsTest.cpp)
target_link_libraries(TimeFormatUtilsTest PRIVATE UI)
mmm_register_test_case(NAME TimeFormatUtilsTest COMMAND TimeFormatUtilsTest)

# BPM 手工测量历史测试构造最小工具视图，验证拖动合并与切轨清理。
mmm_add_test_executable(UI BpmMeasurementHistoryTest
                        tests/BpmMeasurementHistoryTest.cpp)
target_link_libraries(BpmMeasurementHistoryTest PRIVATE UI)
mmm_register_test_case(NAME BpmMeasurementHistoryTest COMMAND
                       BpmMeasurementHistoryTest)

# 关联导入使用真实项目和原生谱面文件，生成物集中写入构建测试输出目录。
mmm_add_test_executable(UI BpmBeatmapImportTest tests/BpmBeatmapImportTest.cpp)
target_link_libraries(BpmBeatmapImportTest PRIVATE UI)
mmm_register_test_case(NAME BpmBeatmapImportTest COMMAND BpmBeatmapImportTest
                       "${CMAKE_BINARY_DIR}/test_output/BpmBeatmapImportTest")

# 共享媒体改名通过真实设置弹窗与 IMD 夹具验证，副本和项目仅生成于构建树。 原格式关联与当前会话绑定分别断言，不能以测试中的路径赋值代替实际交互。
mmm_add_test_executable(UI SettingsResourceRenameTest
                        tests/SettingsResourceRenameTest.cpp)
target_link_libraries(SettingsResourceRenameTest PRIVATE UI)
# 测试仅读取已有媒体字节，输出仍由命令行构建目录参数隔离。 资源根只对该测试目标可见，不改变生产 UI 或其它测试的路径约定。 生成的
# IMD、媒体副本及项目清单不加入源码测试资源，重复执行使用独立输出子目录。

target_compile_definitions(
  SettingsResourceRenameTest
  PRIVATE "MMM_RESOURCE_DIR=\"${CMAKE_SOURCE_DIR}/assets\"")
mmm_register_test_case(
  NAME SettingsResourceRenameTest COMMAND SettingsResourceRenameTest
  "${CMAKE_BINARY_DIR}/test_output/SettingsResourceRenameTest")

# 空格播放路由测试覆盖活动拖拽交互和控件导航激活隔离。 显式链接 ImGui，以构造路由判定所需的最小输入上下文。
mmm_add_test_executable(UI PlaybackShortcutRoutingTest
                        tests/PlaybackShortcutRoutingTest.cpp)
target_include_directories(PlaybackShortcutRoutingTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
# 同一回归复用正式快捷键实现，覆盖跨实现单元的绑定引用与录制状态。
target_link_libraries(PlaybackShortcutRoutingTest PRIVATE UI 3rd_imgui)
mmm_register_test_case(NAME PlaybackShortcutRoutingTest COMMAND
                       PlaybackShortcutRoutingTest)

# 批注回车必须经过真实模态与会话命令，覆盖两种提交组合及身份和权限门禁。
mmm_add_test_executable(UI AnnotationSubmitTest tests/AnnotationSubmitTest.cpp)
target_link_libraries(AnnotationSubmitTest PRIVATE UI)
mmm_register_test_case(NAME AnnotationSubmitTest COMMAND AnnotationSubmitTest)

# cmake-format: off
# Markdown 测试分层：
# - Parser 只验证块级和行内语法拆分；
# - Renderer 直接编译绘制实现并创建最小 ImGui 帧；
# - ImageCache 默认离线，不依赖实时网络；
# - 相对地址和非法协议必须在缓存边界验证；
# - GIF 覆盖多帧解码与帧选择；
# - 图片测试不创建真实 Vulkan 纹理。
# cmake-format: on
# Markdown 解析器为批注与更新日志共享，覆盖块级和行内语法的稳定拆分。 解析器测试不创建窗口或 GPU，只验证纯文本语法树。
mmm_add_test_executable(UI MarkdownParserTest tests/MarkdownParserTest.cpp)
target_include_directories(MarkdownParserTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME MarkdownParserTest COMMAND MarkdownParserTest)

# Markdown 绘制测试创建最小 ImGui 帧，覆盖测量、流式绘制与矩形裁剪入口。 实现文件直接加入测试目标，隔离完整 UI 静态库的高层依赖。
mmm_add_test_executable(UI MarkdownRendererTest tests/MarkdownRendererTest.cpp
                        src/ui/imgui/markdown/MarkdownRenderer.cpp)
target_include_directories(MarkdownRendererTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(MarkdownRendererTest PRIVATE 3rd_imgui Graphic)
mmm_register_test_case(NAME MarkdownRendererTest COMMAND MarkdownRendererTest)

# cmake-format: off
# 更新通知回归契约：
# - 使用真实 Popup 栈验证已有模态排队，不以布尔镜像替代窗口状态。
# - 关闭后保持静默，用户明确重查仍能产生第二次提示。
# - 显式禁用反馈音，不请求网络或打开真实音频设备。
# cmake-format: on
mmm_add_test_executable(UI DeferredUpdatePopupTest
                        tests/DeferredUpdatePopupTest.cpp)
target_include_directories(DeferredUpdatePopupTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(DeferredUpdatePopupTest PRIVATE UI 3rd_imgui)
mmm_register_test_case(NAME DeferredUpdatePopupTest COMMAND
                       DeferredUpdatePopupTest)

# 下载选线使用真实 ImGui 输入事件，验证两个窗口共用的控件入口。 不请求网络或打开桌面窗口，窄屏与放大字号布局也在同一用例检查。
# 选中结果读取正式网络层的会话选项，不以控件临时下标冒充选线生效。 静音测试不初始化业务音频设备，也不触发任何更新弹窗反馈声。
mmm_add_test_executable(UI DownloadRouteSelectorTest
                        tests/DownloadRouteSelectorTest.cpp)
target_link_libraries(DownloadRouteSelectorTest PRIVATE UI Network 3rd_imgui)
mmm_register_test_case(NAME DownloadRouteSelectorTest COMMAND
                       DownloadRouteSelectorTest)

# 剪贴板测试复用产品的位图转换和 GIF 解码。默认只检查内存数据， 不读取或覆盖运行测试的机器上真实的系统剪贴板。 仅在隔离桌面显式指定
# --native-* 参数时才驱动实际的输入框粘贴。
mmm_add_test_executable(UI ClipboardImageTest tests/ClipboardImageTest.cpp)
target_link_libraries(ClipboardImageTest PRIVATE UI)
mmm_register_test_case(NAME ClipboardImageTest COMMAND ClipboardImageTest)

# 更新图片测试默认离线，覆盖相对地址、非法协议和多帧 GIF 解码。 链接 UI 以复用正式 Markdown 图片缓存实现及其资源边界。
mmm_add_test_executable(UI MarkdownImageCacheTest
                        tests/MarkdownImageCacheTest.cpp)
target_link_libraries(MarkdownImageCacheTest PRIVATE UI)
# 全部操作 GIF 验证打包后的帧解码和较小图集，避免只测内联单像素动画。 资源路径固定在源码目录，测试本身不写入或修改这些只读文件。
target_compile_definitions(
  MarkdownImageCacheTest
  PRIVATE
    MMM_WALKTHROUGH_GIF_DIRECTORY="${PROJECT_SOURCE_DIR}/assets/walkthroughs/canonrock/gifs"
)
# 注册为常规离线用例，避免真实资源测试仅在开发者手动运行时执行。
mmm_register_test_case(NAME MarkdownImageCacheTest COMMAND
                       MarkdownImageCacheTest)

# 内置与用户工具脚本共用加载路径，使用 CTest 隔离配置避免污染个人插件目录。 测试覆盖入口清单、沙箱和错误项展示，不要求创建 Vulkan 图形设备。
mmm_add_test_executable(UI ToolPluginViewTest tests/ToolPluginViewTest.cpp)
target_link_libraries(ToolPluginViewTest PRIVATE UI)
mmm_register_test_case(NAME ToolPluginViewTest COMMAND ToolPluginViewTest)

# 分拍线快捷键测试覆盖最近两个显示模式间的双向切换。 该状态依赖 Config 枚举，测试不需要完整 Game 目标。
mmm_add_test_executable(UI BeatLineDisplayModeHistoryTest
                        tests/BeatLineDisplayModeHistoryTest.cpp)
target_include_directories(BeatLineDisplayModeHistoryTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(BeatLineDisplayModeHistoryTest PRIVATE Config)
mmm_register_test_case(NAME BeatLineDisplayModeHistoryTest COMMAND
                       BeatLineDisplayModeHistoryTest)

# 打包默认选项测试覆盖不同工程状态下的初始选择策略。 策略位于轻量公开头，测试无需额外图形依赖。
mmm_add_test_executable(UI PackageDefaultSelectionTest
                        tests/PackageDefaultSelectionTest.cpp)
target_include_directories(PackageDefaultSelectionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME PackageDefaultSelectionTest COMMAND
                       PackageDefaultSelectionTest)

# cmake-format: off
# 工程 UI 状态测试约定：
# - 默认打包选择保持与工程状态一致；
# - 打开、切换和关闭通过轻量状态对象验证；
# - 加载进度覆盖乱序事件与完成清理；
# - 进度数值必须在 UI 边界钳制；
# - Event 目标提供生产事件定义；
# - 测试不打开真实文件选择器；
# - 运行时使用隔离配置根目录。
# cmake-format: on
# 工程 UI 生命周期测试覆盖打开、切换、关闭过程中的状态迁移。 测试使用 UI 公开状态对象，不启动真实文件选择器。
mmm_add_test_executable(UI ProjectUiLifecycleStateTest
                        tests/ProjectUiLifecycleStateTest.cpp)
target_include_directories(ProjectUiLifecycleStateTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME ProjectUiLifecycleStateTest COMMAND
                       ProjectUiLifecycleStateTest)

# 项目加载进度测试覆盖跨线程事件乱序、数值约束和完成清理。 Event 显式链接确保测试使用与生产代码相同的进度事件定义。
mmm_add_test_executable(UI ProjectOpenProgressStateTest
                        tests/ProjectOpenProgressStateTest.cpp)
target_include_directories(ProjectOpenProgressStateTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ProjectOpenProgressStateTest PRIVATE Event)
mmm_register_test_case(NAME ProjectOpenProgressStateTest COMMAND
                       ProjectOpenProgressStateTest)

# cmake-format: off
# 协作 UI 测试约定：
# - 入口按钮验证选择切换和样式栈平衡；
# - EntryPolicy 验证房主与访客前置条件；
# - 房卡封面使用真实受管图片资源；
# - 封面覆盖居中裁剪和 Base64 往返；
# - 非法、过大和尺寸不符输入必须拒绝；
# - 测试直接复用正式 UI 实现；
# - 资源根目录由测试框架传入。
# cmake-format: on
# 协作入口切换测试覆盖按钮点击改变选中状态时的 ImGui 颜色栈配对。 链接正式 UI 实现以验证反馈按钮包装，而非复制控件逻辑。
mmm_add_test_executable(UI CollaborationSelectableButtonTest
                        tests/CollaborationSelectableButtonTest.cpp)
target_include_directories(CollaborationSelectableButtonTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(CollaborationSelectableButtonTest PRIVATE UI)
mmm_register_test_case(NAME CollaborationSelectableButtonTest COMMAND
                       CollaborationSelectableButtonTest)

# 直接调用聊天作者缓存的查询与回执逻辑，测试期间不连接公网账号服务。 真实消息结构由 NetworkCollaboration 提供，UI
# 对这个依赖只做私有链接。 同名重连与跨房间的缓存隔离均在本地时钟下重放，不等待网络重试。
mmm_add_test_executable(UI CollaborationChatAuthorsTest
                        tests/CollaborationChatAuthorsTest.cpp)
# 复用正式查询调度实现，避免测试代码单独实现一份缓存键。
target_link_libraries(CollaborationChatAuthorsTest PRIVATE UI
                                                           NetworkCollaboration)
mmm_register_test_case(NAME CollaborationChatAuthorsTest COMMAND
                       CollaborationChatAuthorsTest)

# Dock 标签关闭按钮测试覆盖标签悬浮色与固定红色危险高亮。 测试需要 ImGui 内部标签状态，因此同时链接 UI 与 3rd_imgui。
mmm_add_test_executable(UI DockTabCloseHoverTest
                        tests/DockTabCloseHoverTest.cpp)
target_include_directories(DockTabCloseHoverTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(DockTabCloseHoverTest PRIVATE UI 3rd_imgui)
mmm_register_test_case(NAME DockTabCloseHoverTest COMMAND DockTabCloseHoverTest)

# 项目打开时会在已创建的默认 DockSpace 上加载持久化布局，需覆盖现有窗口的归属。
mmm_add_test_executable(UI WorkspaceDockRestoreTest
                        tests/WorkspaceDockRestoreTest.cpp)
target_link_libraries(WorkspaceDockRestoreTest PRIVATE UI 3rd_imgui)
mmm_register_test_case(NAME WorkspaceDockRestoreTest COMMAND
                       WorkspaceDockRestoreTest)

# 保存反馈测试覆盖原生文件选择器或耗时导出后的长帧首次绘制。 长帧场景只推进反馈状态机，不真正执行磁盘写入。
mmm_add_test_executable(UI SaveResultFeedbackTest
                        tests/SaveResultFeedbackTest.cpp)
target_include_directories(SaveResultFeedbackTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(SaveResultFeedbackTest PRIVATE UI)
mmm_register_test_case(NAME SaveResultFeedbackTest COMMAND
                       SaveResultFeedbackTest)

# 协作入口策略测试确保只有房主开启房间要求预先打开项目。 策略测试保持轻量，仅链接日志设施以满足生产接口依赖。
mmm_add_test_executable(UI CollaborationEntryPolicyTest
                        tests/CollaborationEntryPolicyTest.cpp)
target_include_directories(CollaborationEntryPolicyTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(CollaborationEntryPolicyTest PRIVATE Log)
mmm_register_test_case(NAME CollaborationEntryPolicyTest COMMAND
                       CollaborationEntryPolicyTest)

# 访客音轨测试使用真实控制器鼠标交互，验证只读参数区仍可打开频谱与波形。 资源包只在内存中构造，不打开本机工程、音频设备或 Vulkan。
mmm_add_test_executable(UI CollaborationAudioViewTest
                        tests/CollaborationAudioViewTest.cpp)
# 隐藏主画布的播放跟随回归驱动真实 Canvas；显式链接其实现而非只检查时间 helper。
target_link_libraries(CollaborationAudioViewTest PRIVATE UI Canvas 3rd_imgui)
# 复用内置短音效验证同轨调度复用与同路径重解码后的频谱失效。
mmm_register_test_case(
  NAME CollaborationAudioViewTest COMMAND CollaborationAudioViewTest
  "${CMAKE_SOURCE_DIR}/assets/skins/mmm-default/resources/audio/note.wav")

# 波形回归复用正式分析入口，通过可控后台队列使关闭、切轨和参数代次变更发生在确定的阶段。 内存解码器提供可区分的长曲包络，避免测试依赖桌面、音频设备或额外的
# LFS 资源。 通过私有源目录访问任务交付状态，正式 UI 头文件与组件使用方不需要感知测试细节。
mmm_add_test_executable(UI WaveformAnalysisTest tests/WaveformAnalysisTest.cpp)
target_include_directories(WaveformAnalysisTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(WaveformAnalysisTest PRIVATE UI Audio)
mmm_register_test_case(NAME WaveformAnalysisTest COMMAND WaveformAnalysisTest)
# 若关闭或绘制误等待后台，无法从用例内推进屏障；由 CTest 限制失效时的测试耗时。
set_tests_properties(WaveformAnalysisTest PROPERTIES TIMEOUT 30)

# 协作房卡封面测试覆盖真实图片居中缩略、Base64 往返和无效输入拒绝。 测试资源通过 MMM_TEST_RESOURCE_DIR
# 传入，禁止向源码资源目录写输出。
mmm_add_test_executable(UI CollaborationRoomCoverImageTest
                        tests/CollaborationRoomCoverImageTest.cpp)
target_include_directories(CollaborationRoomCoverImageTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(CollaborationRoomCoverImageTest PRIVATE UI)
mmm_register_test_case(
  NAME CollaborationRoomCoverImageTest COMMAND CollaborationRoomCoverImageTest
  "${MMM_TEST_RESOURCE_DIR}/ma/Hai Yorokonde/cover.jpg")

# cmake-format: off
# 项目音频工具测试约定：
# - Layout 验证边缘、中心吸附和滞回；
# - 叠层布局维持最小可见比例；
# - 草稿区扩充后轨道控件行同步增长；
# - Search 覆盖精确、子串和顺序模糊；
# - UTF-8 文件名作为搜索输入验证；
# - 几何测试不创建实际窗口；
# - helper 测试不加载音频文件。
# cmake-format: on
# 项目音频工具布局测试覆盖边缘/中心吸附、滞回和叠层可见比例。 布局算法测试不创建实际窗口，直接验证确定性几何结果。
mmm_add_test_executable(UI ProjectAudioToolLayoutTest
                        tests/ProjectAudioToolLayoutTest.cpp)
target_include_directories(ProjectAudioToolLayoutTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME ProjectAudioToolLayoutTest COMMAND
                       ProjectAudioToolLayoutTest)

# 音效工具轨道布局测试覆盖草稿区自动扩充后控件行同步增加。 草稿轨道数量与布局映射通过纯状态接口验证。
mmm_add_test_executable(UI SoundEffectToolTrackLayoutTest
                        tests/SoundEffectToolTrackLayoutTest.cpp)
target_include_directories(SoundEffectToolTrackLayoutTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME SoundEffectToolTrackLayoutTest COMMAND
                       SoundEffectToolTrackLayoutTest)

# 项目音频工具搜索测试覆盖精确、子串、顺序模糊和 UTF-8 文件名匹配。 搜索测试只包含公开 helper，不依赖项目资源文件。
mmm_add_test_executable(UI ProjectAudioToolSearchTest
                        tests/ProjectAudioToolSearchTest.cpp)
target_include_directories(ProjectAudioToolSearchTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME ProjectAudioToolSearchTest COMMAND
                       ProjectAudioToolSearchTest)

# 设置搜索回归复用正式索引和真实 Clay 设置行，覆盖双语近义词与版本缓存。 无 GPU 界面检查验证折叠展开、准确滚动、主题高亮及三秒后自动消失。
# 默认语言目录只读传入；配置根由测试框架隔离，不访问用户设置。
mmm_add_test_executable(UI SettingsSearchTest tests/SettingsSearchTest.cpp)
target_link_libraries(SettingsSearchTest PRIVATE UI 3rd_imgui)
mmm_register_test_case(NAME SettingsSearchTest COMMAND SettingsSearchTest
                       "${PROJECT_SOURCE_DIR}/assets/translations")

# cmake-format: off
# 欢迎页与演练测试约定：
# - WelcomeView 覆盖启动偏好和响应式排版；
# - 内嵌演练支持进入、返回和进度恢复；
# - Walkthrough 核心测试不链接图形视图；
# - Model 与 Service 直接加入轻量目标；
# - generated 目录提供内嵌声明；
# - 事件队列依赖显式链接；
# - 输出只写构建树 test_output。
# cmake-format: on
# 欢迎页测试覆盖启动偏好、宽窄窗口排版和内嵌演练往返，不创建 GPU。 链接 Game 提供欢迎页完整集成所需的 UI 和业务目标。
mmm_add_test_executable(UI WelcomeViewTest tests/WelcomeViewTest.cpp)
target_link_libraries(WelcomeViewTest PRIVATE Game)
mmm_register_test_case(NAME WelcomeViewTest COMMAND WelcomeViewTest)

# 演练核心测试不链接图形视图，验证窗口关闭时的事件计数与独立进度恢复。 单独编译 Model 与 Service，保持测试不依赖 Vulkan 和 ImGui
# 视图。 生成目录提供内嵌演练头，输出目录参数指向构建树 test_output。
mmm_add_test_executable(
  UI
  WalkthroughTest
  tests/WalkthroughTest.cpp
  src/ui/walkthrough/ComposeLessonCatalog.cpp
  src/ui/walkthrough/WalkthroughModel.cpp
  src/ui/walkthrough/WalkthroughService.cpp)
target_include_directories(
  WalkthroughTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
                          ${CMAKE_CURRENT_BINARY_DIR}/generated)
# 正式示例谱面和隐藏的草稿侧车必须同时随源码分发；测试直接读取只读资产。 此处只传谱面绝对路径，解析器按同目录查找
# .mmm/draft_lanes.json。 不复制侧车到测试输出，否则可能掩盖仓库漏收录的问题。
# 测试与应用共用源码目录宏，避免两套身份判断在本地构建中分叉。
target_compile_definitions(
  WalkthroughTest
  PRIVATE
    MMM_COMPOSE_SAMPLE_FILE="${PROJECT_SOURCE_DIR}/assets/walkthroughs/canonrock/卡农-示例谱面.mmm"
    MMM_CANONROCK_SOURCE_DIRECTORY="${PROJECT_SOURCE_DIR}/assets/walkthroughs/canonrock"
)
# 目录夹具复用正式剪贴板解析器，测试目标需显式链接 Logic。
target_link_libraries(WalkthroughTest PRIVATE Event Logic 3rd_nlohmann_json
                                              3rd_concurrentqueue)
mmm_register_test_case(NAME WalkthroughTest COMMAND WalkthroughTest
                       "${CMAKE_BINARY_DIR}/test_output")

# 突出层测试链接正式 UI 实现，覆盖任意控件矩形、阶段确认和不抢占导航焦点。
mmm_add_test_executable(UI WalkthroughSpotlightTest
                        tests/WalkthroughSpotlightTest.cpp)
target_include_directories(WalkthroughSpotlightTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(WalkthroughSpotlightTest PRIVATE UI 3rd_imgui)
mmm_register_test_case(NAME WalkthroughSpotlightTest COMMAND
                       WalkthroughSpotlightTest)

# cmake-format: off
# 工程资源导入测试约定：
# - 覆盖 UTF-8 路径解析和目标命名；
# - 覆盖已有资源冲突与安全失败；
# - 输入资源保持只读；
# - 生成内容只进入 test_output；
# - 禁止写回 tests/data；
# - 不修改用户最近工程和布局；
# - 新资源继续遵守 Git LFS 规则。
# cmake-format: on
# 工程资源导入测试覆盖路径解析、冲突处理和输出目录约束。 所有生成文件写入构建树 test_output，不污染 tests/data 源资源。
mmm_add_test_executable(UI ProjectResourceImportTest
                        tests/ProjectResourceImportTest.cpp)
# 配套音频标记导入通过正式 Audio 服务校验，测试显式依赖其公开接口。
target_link_libraries(ProjectResourceImportTest PRIVATE Audio)
target_include_directories(ProjectResourceImportTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(
  NAME ProjectResourceImportTest COMMAND ProjectResourceImportTest
  "${CMAKE_BINARY_DIR}/test_output")

# 覆盖项目音频工具滚动、音量和连续重播。测试使用真实视图和 SDL 虚拟音频输出，不初始化 GPU。
# 项目夹具由隔离配置目录和构建树输出承载，不读取用户媒体资源。
mmm_add_test_executable(UI ProjectAudioToolScrollTest
                        tests/ProjectAudioToolScrollTest.cpp)
target_link_libraries(ProjectAudioToolScrollTest PRIVATE UI 3rd_imgui)
mmm_register_test_case(NAME ProjectAudioToolScrollTest COMMAND
                       ProjectAudioToolScrollTest)
# 虚拟后端仅消费测试合成 PCM，不占用用户声卡，也不会在 CI 发出声音。
set_tests_properties(ProjectAudioToolScrollTest
                     PROPERTIES ENVIRONMENT "SDL_AUDIODRIVER=dummy")

# 新建向导资源改名验证真实文件事务、共享图片绑定和音频测量草稿保留。 输出目录明确位于构建树，测试不得创建或清理源码资源目录中的文件。
mmm_add_test_executable(UI NewBeatmapWizardResourceRenameTest
                        tests/NewBeatmapWizardResourceRenameTest.cpp)
# 直接调用生产向导和逻辑事务，不需要 Vulkan、音频输出设备或已有谱面。
target_link_libraries(NewBeatmapWizardResourceRenameTest PRIVATE UI)
mmm_register_test_case(
  NAME NewBeatmapWizardResourceRenameTest COMMAND
  NewBeatmapWizardResourceRenameTest
  "${CMAKE_BINARY_DIR}/test_output/NewBeatmapWizardResourceRenameTest")

# 使用真实无后端 ImGui 控件验证音量四方向键步进与鼠标五点格。
mmm_add_test_executable(UI VolumeSliderTest tests/VolumeSliderTest.cpp)
target_link_libraries(VolumeSliderTest PRIVATE UI)
# 输入事件逐帧注入，测试不访问真实音频设备与用户配置目录。
mmm_register_test_case(NAME VolumeSliderTest COMMAND VolumeSliderTest)

# 拖放测试直接驱动正式路由和事件总线，不创建 GLFW 窗口或图形设备。 最小 ImGui 上下文只提供主视口边界；验证空工作区也能识别 BMS 家族。
mmm_add_test_executable(UI ProjectDropRouterTest
                        tests/ProjectDropRouterTest.cpp)
# 链接正式 UI 库，避免复制生产扩展名白名单而漏测真实入口。
target_link_libraries(ProjectDropRouterTest PRIVATE UI)
mmm_register_test_case(NAME ProjectDropRouterTest COMMAND ProjectDropRouterTest)

# 操作方案测试使用真实 ImGui 输入和事件总线，不创建 Vulkan 或平台窗口。 覆盖旧配置兼容、指针重映射、快捷键语义身份及跨方案动作权限。
mmm_add_test_executable(UI EditorInteractionProfileTest
                        tests/EditorInteractionProfileTest.cpp)
target_link_libraries(EditorInteractionProfileTest PRIVATE UI Config 3rd_imgui)
# 每个用例独立进程，测试方案不会进入生产方案列表或污染其他用例。
mmm_register_test_case(
  NAME EditorInteractionProfileTest COMMAND EditorInteractionProfileTest
  "${PROJECT_SOURCE_DIR}/assets/translations/zh_cn.lua"
  "${PROJECT_SOURCE_DIR}/assets/translations/en_us.lua")

# 纯状态机回归不要求 Android SDK 或 Vulkan；设备端另验收真实层级与触摸。
mmm_add_test_executable(UI MobileWorkspaceModelTest
                        tests/MobileWorkspaceModelTest.cpp)
target_link_libraries(MobileWorkspaceModelTest PRIVATE UI Log)
mmm_register_test_case(NAME MobileWorkspaceModelTest COMMAND
                       MobileWorkspaceModelTest)

# 用真实 ImGui 窗口验证空白滚动与控件输入归属，不创建平台窗口或 Vulkan。
mmm_add_test_executable(UI MobileTouchScrollTest
                        tests/MobileTouchScrollTest.cpp)
target_link_libraries(MobileTouchScrollTest PRIVATE UI Log)
mmm_register_test_case(NAME MobileTouchScrollTest COMMAND MobileTouchScrollTest)

# 使用正式弹层和输入检查三类预设页的屏幕边界、内部滚动与固定关闭入口。 两种生产语言与不同屏幕比例共享测试入口，不初始化平台窗口或音频设备。
mmm_add_test_executable(UI AudioPresetLayoutTest
                        tests/AudioPresetLayoutTest.cpp)
target_link_libraries(AudioPresetLayoutTest PRIVATE UI Log)
mmm_register_test_case(
  NAME AudioPresetLayoutTest COMMAND AudioPresetLayoutTest
  "${PROJECT_SOURCE_DIR}/assets/translations/zh_cn.lua"
  "${PROJECT_SOURCE_DIR}/assets/translations/en_us.lua")

# 真实停靠树回归验证三个分区等高以及辅助窗口显隐后的结构。
mmm_add_test_executable(UI MobileDockLayoutTest tests/MobileDockLayoutTest.cpp)
target_link_libraries(MobileDockLayoutTest PRIVATE UI Log)
mmm_register_test_case(NAME MobileDockLayoutTest COMMAND MobileDockLayoutTest)
# 表格触摸密度回归： - 使用真实选择区与裁剪器，不依赖 GPU 和设备配置。 - 手机和平板密度各自建立隔离上下文，禁止读写用户 ini。 - UI
# 提供生产尺寸策略和反馈控件，Log 负责聚合失败信息。 - 独立测试身份便于与手势滚动及音频面板布局回归共同运行。
mmm_add_test_executable(UI MobileTableLayoutTest
                        tests/MobileTableLayoutTest.cpp)
target_link_libraries(MobileTableLayoutTest PRIVATE UI Log)
mmm_register_test_case(NAME MobileTableLayoutTest COMMAND MobileTableLayoutTest)
# Android 暂不提供桌面文件选择器，兼容层明确报告不支持，不能静默丢失用户文件。
if(MMM_MOBILE)
  target_sources(UI PRIVATE src/ui/utils/MobileNativeFileDialog.cpp)
  if(IOS)
    # 选择器使用 UIKit，公共 UI 接口继续通过异步 C++ 回调交付本地路径。
    target_sources(UI PRIVATE src/ui/utils/IOSFileDialog.mm)
    set_source_files_properties(src/ui/utils/IOSFileDialog.mm
                                PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(UI PRIVATE "-framework UIKit"
                                     "-framework UniformTypeIdentifiers")
  endif()
  # 参数弹层在移动组合根的面板结束后提交，不进入桌面工具栏更新流程。

  # 移动外壳不编译桌面组合根，避免两套布局分支交织在业务视图中。
  target_sources(
    UI
    PRIVATE src/ui/workspace/MobileWorkspacePresentation.cpp
            # 时间线窄栏标签只在移动目标编译，公共画布通过中立策略转发。
            src/ui/workspace/MobileTimelineLabels.cpp
            src/ui/workspace/MobileButton.cpp
            # 参数控件保持独立，播放与轨数仍复用正式命令。 工作台仅提供移动触摸入口，桌面继续使用原工具条和编辑菜单。
            # 抽屉菜单只编译移动入口，业务动作继续复用公共注册表。
            src/ui/workspace/MobileDrawerMenus.cpp
            src/ui/workspace/MobileWorkbench.cpp
            src/ui/workspace/MobilePlaybackControls.cpp)
else()
  # 桌面完整保留原有外壳；公共布局入口只链接唯一的平台工厂。
  target_sources(UI PRIVATE src/ui/workspace/DesktopWorkspacePresentation.cpp
                            src/ui/workspace/DesktopMainWorkspace.cpp)
endif()

# 工具插件直接读取 FFmpeg codec ID，必须显式继承其头文件和首次构建依赖。 不能依赖预编译 ICE
# 恰好传播该目录，源码交叉构建也必须具有同一接口。
target_link_libraries(UI PRIVATE 3rd_ffmpeg)

# 异步选择器共用回调契约，Android 不阻塞 SDL 主循环，桌面沿用原 NFD。
target_sources(UI PRIVATE src/ui/utils/NativeFileDialogAsync.cpp)

# 桌面测试直接编译移动控件，生产桌面 UI 不链接这些平台实现。 安卓目标已经拥有相同对象，避免重复工厂与绘制符号。 -
# 几何用例复用既有测试套件，不另建平台应用入口。
mmm_add_test_executable(UI MobileWidgetGeometryTest
                        tests/MobileWidgetGeometryTest.cpp)
target_link_libraries(MobileWidgetGeometryTest PRIVATE UI Log)
if(NOT MMM_MOBILE)
  target_sources(
    MobileWidgetGeometryTest PRIVATE src/ui/workspace/MobileButton.cpp
                                     src/ui/workspace/MobileTimelineLabels.cpp)
endif()
mmm_register_test_case(NAME MobileWidgetGeometryTest COMMAND
                       MobileWidgetGeometryTest)

# 音频图表与资源行使用真实原始触点、ImGui 页面仲裁和正式播放控制器回归。 测试不创建 GPU 或音频设备，配置与所有运行输出仍由公共包装器隔离。
mmm_add_test_executable(UI MobileAudioNavigationTest
                        tests/MobileAudioNavigationTest.cpp)
target_link_libraries(MobileAudioNavigationTest PRIVATE UI Logic Log)
mmm_register_test_case(NAME MobileAudioNavigationTest COMMAND
                       MobileAudioNavigationTest)

# 写谱时长回归使用模拟操作时刻，覆盖阈值、空闲切段和连续拖动。
mmm_add_test_executable(UI EditorActivityClockTest
                        tests/EditorActivityClockTest.cpp)
# 复用正式 UI 命令出口和输入帧标记，验证同步和手动定位的来源差异。
target_link_libraries(EditorActivityClockTest PRIVATE UI Log)
mmm_register_test_case(NAME EditorActivityClockTest COMMAND
                       EditorActivityClockTest)

# 本机出站箱测试用实际持久化文件模拟重启、换号和服务端确认。
mmm_add_test_executable(UI EditorActivityOutboxTest
                        tests/EditorActivityOutboxTest.cpp)
target_link_libraries(EditorActivityOutboxTest PRIVATE UI Config Log)
mmm_register_test_case(
  NAME EditorActivityOutboxTest COMMAND EditorActivityOutboxTest
  "${CMAKE_BINARY_DIR}/test_output/EditorActivityOutboxTest")

# 音效用例从真实 osu! 文本到发布清单，按可选环境变量验证本地谱面与独立皮肤。 只在构建目录创建测试文件；使用 SDL
# 虚拟设备，防止测试声响传到系统输出。
mmm_add_test_executable(UI OsuHitSoundsTest tests/OsuHitSoundsTest.cpp)
target_link_libraries(OsuHitSoundsTest PRIVATE UI Logic Audio Config Log)
mmm_register_test_case(
  NAME OsuHitSoundsTest COMMAND OsuHitSoundsTest "${CMAKE_SOURCE_DIR}/assets"
  "${CMAKE_BINARY_DIR}/test_output/OsuHitSoundsTest")
set_tests_properties(OsuHitSoundsTest PROPERTIES ENVIRONMENT
                                                 "SDL_AUDIODRIVER=dummy")

# 展览摘要测试使用生产提取和绘制逻辑，在独立 ImGui 上下文验证宽窄布局与匿名约束。
mmm_add_test_executable(UI GalleryChartMetadataTest
                        tests/GalleryChartMetadataTest.cpp)
target_link_libraries(GalleryChartMetadataTest PRIVATE UI Logic Log)

# 使用只读的实际谱面文件复现旧帖加载，不需要连接展览服务或下载音频。
mmm_register_test_case(
  NAME GalleryChartMetadataTest COMMAND GalleryChartMetadataTest
  "${MMM_TEST_RESOURCE_DIR}/ma/Future Downloader/1763795611.mc")

# 参数输入回归使用真实 ImGui、原始触点与平台键盘快照，禁止创建系统音频设备。
mmm_add_test_executable(UI MobileInputEditorTest
                        tests/MobileInputEditorTest.cpp)
target_link_libraries(MobileInputEditorTest PRIVATE UI Logic Log)
mmm_register_test_case(NAME MobileInputEditorTest COMMAND MobileInputEditorTest)

# BMS 触控回归绘制真实选项与公共工厂创建的格式模态，检查高 DPI 正文和底部操作行。 不选择输出路径或启动引擎导出，文件与音频保真由独立服务回归负责。
mmm_add_test_executable(UI BmsTouchDialogTest tests/BmsTouchDialogTest.cpp)
target_link_libraries(BmsTouchDialogTest PRIVATE UI Logic Log)
mmm_register_test_case(NAME BmsTouchDialogTest COMMAND BmsTouchDialogTest)

# 新建工程位置探测测试用同一个文件池验证录入、复核和错误状态。 隔离父目录写入构建树，文件池门闩只存在测试，不需要实际 ImGui 窗口。
mmm_add_test_executable(UI NewProjectLocationTest
                        tests/NewProjectLocationTest.cpp)
target_link_libraries(NewProjectLocationTest PRIVATE UI Logic Runtime)
# CTest 每次使用独立进程及应用文件池，避免共享其它用例的在途查询。
mmm_register_test_case(NAME NewProjectLocationTest COMMAND
                       NewProjectLocationTest)

# 文件选择器回归使用原控件与真实输入队列，验证高键盘下焦点、几何及确认结果。
mmm_add_test_executable(UI MobileFileDialogTest tests/MobileFileDialogTest.cpp)
target_link_libraries(MobileFileDialogTest PRIVATE UI Logic Log)
mmm_register_test_case(NAME MobileFileDialogTest COMMAND MobileFileDialogTest)

# 直接绘制正式音效工具，验证卡片起手滚动与音量／静音操作互斥。
mmm_add_test_executable(UI SoundEffectTouchScrollTest
                        tests/SoundEffectTouchScrollTest.cpp)
target_link_libraries(SoundEffectTouchScrollTest PRIVATE UI Audio Log)
mmm_register_test_case(NAME SoundEffectTouchScrollTest COMMAND
                       SoundEffectTouchScrollTest)

# 复用真实画布批次，以独立解码器检查 PNG 像素、时间裁切与分列。
mmm_add_test_executable(UI BeatmapLongScreenshotTest
                        tests/BeatmapLongScreenshotTest.cpp)
# 链接生产导出器，让测试与应用共用同一组绘制和编码代码。
target_link_libraries(BeatmapLongScreenshotTest PRIVATE UI)

# 从源码目录读取默认皮肤及字库，避免依赖执行机器的已安装字体。 测试仅向构建输出目录写入 PNG，保留可检查的结果。
mmm_register_test_case(
  NAME
  BeatmapLongScreenshotTest
  COMMAND
  BeatmapLongScreenshotTest
  "${CMAKE_SOURCE_DIR}/assets/skins/mmm-default/skin.lua"
  "${CMAKE_SOURCE_DIR}/assets/translations"
  "${CMAKE_BINARY_DIR}/test_output")

# 新谱面向导用例使用真实逻辑发布模型及文件工作池，ImGui 只进行 CPU 侧布局。 测试在构建输出写入每轮独占的夹具目录，不访问项目工作区或运行图形设备。
mmm_add_test_executable(UI NewBeatmapWizardReadModelTest
                        tests/NewBeatmapWizardReadModelTest.cpp)
target_link_libraries(NewBeatmapWizardReadModelTest PRIVATE UI)
mmm_register_test_case(
  NAME NewBeatmapWizardReadModelTest COMMAND NewBeatmapWizardReadModelTest
  "${CMAKE_BINARY_DIR}/test_output/NewBeatmapWizardReadModelTest")

# 智能体窗口和模型设置共享同一实例，关闭视图不销毁进行中的请求。 移动端没有对应的桌面文件选择和订阅进程，暂不挂接桌面视图。
if(NOT MMM_MOBILE)
  target_sources(
    UI
    # 聊天窗口负责交互与请求生命周期，消息和输入栏的自绘布局独立维护。
    PRIVATE src/ui/ai/AgentChatView.cpp
            src/ui/ai/AgentChatWidgets.cpp
            src/ui/ai/AgentSettingsView.cpp
            # 会话存储不属于可导出的项目设置。
            src/ui/ai/EditorAgent.cpp
            src/ui/ai/EditorAgentStore.cpp
            src/ui/ai/EditorAgentTask.cpp
            # 编辑器读取与预览直接调用逻辑层，不引入 MCP 传输。
            src/ui/ai/EditorAgentTools.cpp
            # 文件授权只存在于内置智能体，外部协议不获得系统工具。
            src/ui/ai/AgentFileTools.cpp
            src/ui/ai/AgentSystemTools.cpp
            # 直接通过进程执行器调用可选的 rg，不引入 Shell 或链接时依赖。
            src/ui/ai/AgentRipgrep.cpp
            # 进程执行和音频分析在任务线程完成，项目写入不替换当前工程。
            src/ui/ai/AgentProcess.cpp
            src/ui/ai/AgentAudioAnalysis.cpp
            src/ui/ai/AgentProjectWriter.cpp
            src/ui/ai/VoiceInput.cpp)
  # 只有窗口实现调用模型提供方，公共 UI 状态头不需要其网络依赖。
  target_link_libraries(UI PRIVATE EditorAi)

  # 本地测试直接驱动编辑器的预览和撤销队列，无需云端凭据。
  mmm_add_test_executable(UI EditorAgentTest tests/EditorAgentTest.cpp)
  # 链接正式控制器和领域工具，协议转换另由网络层测试覆盖。
  target_link_libraries(EditorAgentTest PRIVATE UI)
  # 额外传入期望的隔离路径，由测试进程核对环境后才读写本机存档。
  mmm_register_test_case(
    NAME EditorAgentTest COMMAND EditorAgentTest
    "${CMAKE_BINARY_DIR}/test_output/config/UI/EditorAgentTest")
  # 通过原生项目和谱面读取器检查音轨绑定，同时验证已有目标不能被覆盖。
  mmm_add_test_executable(UI AgentProjectWriterTest
                          tests/AgentProjectWriterTest.cpp)
  # 使用 UI 正式建项路径并复用其传递的逻辑层依赖。
  target_link_libraries(AgentProjectWriterTest PRIVATE UI)
  # 建项夹具只清理自己占用的目录，不把共享测试资源用作目标项目。
  mmm_register_test_case(
    NAME AgentProjectWriterTest COMMAND AgentProjectWriterTest
    "${CMAKE_BINARY_DIR}/test_output/AgentProjectWriterTest")
  # 默认测试用缺失的附件触发审批后的提前返回，不会向真实模型提交内容。
  mmm_add_test_executable(UI AgentFileToolsTest tests/AgentFileToolsTest.cpp)
  target_link_libraries(AgentFileToolsTest PRIVATE UI)
  # 额外传入回环网址才会运行真实媒体用例，避免普通构建依赖外部下载器。
  mmm_register_test_case(NAME AgentFileToolsTest COMMAND AgentFileToolsTest
                         "${CMAKE_BINARY_DIR}/test_output")
  # 找到本机 rg 时再验证真实进程。未安装时仍覆盖权限、拒绝和参数校验。 运行时按 PATH 启动；配置阶段只探测是否能执行真实回归，不固化开发机路径。

  find_program(MMM_TEST_RG NAMES rg NO_CACHE)
  # 交叉编译时宿主程序的存在不能说明目标系统可执行它。
  if(MMM_TEST_RG AND NOT CMAKE_CROSSCOMPILING)
    # 搜索夹具独立运行，不让两个并行的用例共享配置目录或临时文件。

    # 复用现有套件入口，--rg 仅创建并读取当前测试的隔离文本夹具。
    mmm_register_test_case(
      NAME
      AgentRipgrepTest
      COMMAND
      AgentFileToolsTest
      CONFIG_ROOT
      "${CMAKE_BINARY_DIR}/test_output/config/UI/AgentRipgrepTest"
      "${CMAKE_BINARY_DIR}/test_output"
      "--rg")
  endif()
endif()
