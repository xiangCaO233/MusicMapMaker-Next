# Modules/Game/Canvas/CMakeLists.txt 平台工厂采用互斥源文件，避免靠预处理宏隐藏平台实现。
# 公共控制器头不暴露手势模型，私有包含根不作为 PUBLIC 传播。 CPU 测试编译移动生产策略，专用调用同样获得编译检查。
# 手势测试观察正式命令，不能只用私有标志判断选区未变。 测试不要求图形设备，手机和平板触摸验收另外执行。

# cmake-format: off
# 维护约定：
# - 触摸策略公开声明只存在于模块私有目录，不传播到其他业务头。
# - 桌面策略独立链接，保留原有即时起笔和修饰键交互。
# - 测试显式构造移动实现，不替换桌面生产工厂。
# - Canvas 是业务 UI 模块，不向 Graphic 反向暴露 Brush、DrawCmd 等高层结构；新增渲染协作继续通过既有抽象回调完成。
# - Basic2DCanvas 与 TimelineCanvas 的交互、渲染和弹窗实现保持分文件登记，避免单个翻译单元继续扩大。
# - PreviewCanvas 复用逻辑快照但拥有独立视口，依赖调整时不能把预览生命周期重新绑定到主画布窗口显隐。
# - AnnotationTableWindow 拥有独立数据缓存，不应因为表格测试方便而重新依赖 TimelineCanvas 的窗口或快照消费状态。
# - BackgroundVideoPlayer 按需启用独立解码线程，空白画布不占用共享线程池。
# - 所有纯计算测试使用 mmm_add_test_executable 登记对象目标，配置隔离仍按原用例划分。
# - 测试只链接其直接依赖，禁止为了省略 target_link_libraries 而统一链接完整 Canvas，防止传递依赖掩盖头文件问题。
# - 新增测试必须同时调用 mmm_register_test_case，保持每条 CTest 用例独立进程运行。
# - Canvas 测试与其它模块共享有限数量的套件程序，但用例名仍能单独筛选。
# - 测试入口统一分派，不应绕过对象目标直接新增独立测试可执行文件。
# - 资源与输出参数仍由本模块逐项指定，不能因合并程序而共享可写夹具目录。
# - 保持轻量用例只链接所需组件，避免套件归并掩盖头文件依赖缺失。
# - 本模块没有自动 glob；新增、重命名或拆分源文件时必须显式同步 add_library 清单，便于评审确认职责边界。
# - include 目录作为 PUBLIC 接口导出，src 下的私有实现不得被其它模块通过相对路径直接包含。
# - 测试目标的 include 根保持与业务调用方一致，禁止使用当前文件相对路径绕过 canvas/... 的公开包含约定。
# - 第三方 target 只使用项目统一别名，不能在此硬编码库文件路径、平台后缀或预编译目录布局。
# cmake-format: on

# Canvas 静态库同时承载主画布、预览、时间线和两个独立表格窗口。 源文件按数据/辅助窗口、主画布、预览和 Timeline 职责排列，新增实现应放入
# 对应分组附近，避免只依赖 IDE 自动收集而漏入其它生成器。
add_library(
  Canvas STATIC
  src/AnnotationTableData.cpp
  src/AnnotationExport.cpp
  src/AnnotationTableWindow.cpp
  src/AuxiliaryWindowUi.cpp
  src/BackgroundVideoPlayer.cpp
  src/Basic2DCanvas.cpp
  # 游玩界面复用主画布纹理，不创建第二个谱面会话。
  src/Basic2DCanvas_MobilePlay.cpp
  # 相机布局采用 UI 辅助几何并复用主画布最终纹理，不增加离屏资源所有者。
  src/CameraLayoutEditor.cpp
  # 编辑练习的快照核对与目标投影单独编译，减轻主画布更新文件的职责。
  src/Basic2DCanvas_WalkthroughEditing.cpp
  src/Basic2DCanvas_Interaction.cpp
  # 右键候选验证和菜单绘制单独维护，避免主画布输入路由继续膨胀。
  src/Basic2DCanvas_ContextMenu.cpp
  # 批注菜单只管理 UI 身份和编辑器缓冲，独立于画布绘制与谱面命令实现。
  src/Basic2DCanvas_AnnotationMenu.cpp
  src/Basic2DCanvas_Rendering.cpp
  src/MarqueeAutoScroll.cpp
  src/PreviewCanvas.cpp
  src/TimelineCanvas.cpp
  src/TimelineCanvas_Interaction.cpp
  # 时间点右键菜单复用时间线本地选择、命令和吸附，不借用主画布动作。
  src/TimelineCanvas_ContextMenu.cpp
  # 插值段落编辑与原函数预览独立维护，不在 UI 中展开导出事件。
  src/TimelineCanvas_Interpolation.cpp
  # 模板库和整组放置窗口独立编译，不把个人配置 IO 放入画布更新。
  src/TimelineCanvas_Templates.cpp
  # 函数排版与手绘拟合独立于时间点采样，避免编辑窗口每帧重新解析。
  src/TimelineCanvas_FunctionEditor.cpp
  src/TimingFormula.cpp
  # 插值预览按像素保留峰谷，缓存重建与每帧几何投影分离。
  src/TimingInterpolationPreview.cpp
  # 贝塞尔拖拽和工具选项映射可独立测试，不依赖画布会话或图形后端。
  src/TimingInterpolationControls.cpp
  src/TimelineCanvas_Popups.cpp)

# 公共控制器只链接中立桥；平台私有头与实现由目标选择，不向公开包含目录传播。
target_sources(
  Canvas
  PRIVATE src/presentation/TimelineInteractionPresentation.cpp
          src/presentation/CanvasInteractionPresentation.cpp
          # 安卓接入鼠标后复用经典与纯鼠标解释器，不复制右键菜单。
          src/presentation/desktop/DesktopCanvasInteractionPresentation.cpp)
target_include_directories(Canvas PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(MMM_MOBILE)
  # 安卓工厂根据当前操作方案选择触控仲裁或共用的桌面指针解释器。
  target_sources(
    Canvas
    PRIVATE src/presentation/mobile/MobilePreviewInteractionPresentation.cpp
            src/presentation/mobile/MobileAnnotationTablePresentation.cpp
            src/presentation/mobile/MobileTimelineInteractionPresentation.cpp
            src/presentation/mobile/MobileCanvasInteractionPresentation.cpp
            src/presentation/mobile/MobileCanvasFactory.cpp)
else()
  # 桌面保持原有即时鼠标输入与标准菜单，工厂符号只有一个实现。
  target_sources(Canvas
                 PRIVATE src/presentation/desktop/DesktopCanvasFactory.cpp)
endif()

# PUBLIC 依赖构成 Canvas 公开头的传递接口；业务实现需要的新依赖应优先检查 能否保持 PRIVATE，避免继续扩大下游翻译单元的包含和链接范围。
target_link_libraries(
  Canvas
  PUBLIC Log
         Common
         Config
         UI
         Graphic
         Logic
         Runtime
         NetworkCollaboration
         3rd_glm
         3rd_entt)
target_link_libraries(Canvas PRIVATE 3rd_miniz)
# 仅公开本模块 include 根目录，调用方统一使用 canvas/... 路径包含头文件。
target_include_directories(Canvas PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# 协作视野投影是无图形依赖的纯计算，覆盖缺少 ScrollSegment 时的锚点映射。 目标刻意不链接 Canvas，保证头内算法没有意外依赖渲染器或 UI
# 单例。
mmm_add_test_executable(Canvas CollaborationViewportProjectionTest
                        tests/CollaborationViewportProjectionTest.cpp)
target_include_directories(CollaborationViewportProjectionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
# 相机覆盖层测试显式复用场景矩阵与数学头，不引入 Canvas、GPU 或 UI 单例。
target_link_libraries(CollaborationViewportProjectionTest PRIVATE Common
                                                                  3rd_glm)
mmm_register_test_case(NAME CollaborationViewportProjectionTest COMMAND
                       CollaborationViewportProjectionTest)

# 密度栏坐标映射为无图形依赖的纯函数，测试目标无需链接完整 Canvas。
# 测试还覆盖颜色渐变与拖动发布状态，保持为轻量头文件级目标；若实现迁出头文件，应只链接新增的轻量纯逻辑目标。
mmm_add_test_executable(Canvas PreviewDensityInteractionTest
                        tests/PreviewDensityInteractionTest.cpp)
target_include_directories(PreviewDensityInteractionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME PreviewDensityInteractionTest COMMAND
                       PreviewDensityInteractionTest)

# 背景视频时钟是无图形依赖的纯计算，单独覆盖暂停、倍速与开始偏移。 解码线程与 FFmpeg 不参与此目标，时钟换算回归可快速独立执行，也不会要求 CI
# 提供可解码视频资源。
mmm_add_test_executable(Canvas BackgroundVideoTimingTest
                        tests/BackgroundVideoTimingTest.cpp)
target_include_directories(BackgroundVideoTimingTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME BackgroundVideoTimingTest COMMAND
                       BackgroundVideoTimingTest)

# 布局编辑使用无图形依赖的纯计算，覆盖轨道、判定线和可选组件。 Common 提供组件几何 helper，Config 提供布局 DTO 与 JSON
# 往返实现。 不链接 Canvas 可验证编辑算法仍能在无图形设备环境中运行。
mmm_add_test_executable(Canvas LayoutEditingTest tests/LayoutEditingTest.cpp)
target_include_directories(LayoutEditingTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(LayoutEditingTest PRIVATE Common Config)
mmm_register_test_case(NAME LayoutEditingTest COMMAND LayoutEditingTest)

# 布局触控回归进入真实 ImGui 窗口与生产布局处理器，覆盖宽命中、终点和取消。 独立 CTest 配置根隔离生产保存；不创建
# Vulkan、音频设备或修改用户工作区。
mmm_add_test_executable(Canvas MobileLayoutEditingTest
                        tests/MobileLayoutEditingTest.cpp)
target_link_libraries(MobileLayoutEditingTest PRIVATE Canvas)
mmm_register_test_case(NAME MobileLayoutEditingTest COMMAND
                       MobileLayoutEditingTest)

# 画布标签测试覆盖标题格式与隐藏主画布的实际快照消费。 显式链接 Canvas 以验证无 GPU 的准备/交换入口，不以复制可见性判断代替生产路径。
mmm_add_test_executable(Canvas CanvasTabTitleTest tests/CanvasTabTitleTest.cpp)
target_include_directories(CanvasTabTitleTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
# 不初始化 Vulkan：Canvas 构造仅建立控制器，资源由运行时延后创建。 名称、脏标志和空谱面经真实快照池发布，覆盖标签未激活时的消费调度。
target_link_libraries(CanvasTabTitleTest PRIVATE Canvas)
mmm_register_test_case(NAME CanvasTabTitleTest COMMAND CanvasTabTitleTest)

# 摄像机实验使用纯数学测试，不需要启动 Vulkan 或窗口。 覆盖零角兼容、边界倾角和裁剪投影，避免观察功能改变二维数据。 Common 提供裁剪
# DTO，GLM 提供矩阵运算；不依赖业务画布实例。 此测试不检查运行时皮肤或输入拾取；倾斜后的鼠标编辑在原型中禁用。
mmm_add_test_executable(Canvas PlanarObservationCameraTest
                        tests/PlanarObservationCameraTest.cpp)
target_include_directories(PlanarObservationCameraTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
# 显式引入数学依赖，保证测试不会依赖 Canvas 的传递头文件。
target_link_libraries(PlanarObservationCameraTest PRIVATE Common Config 3rd_glm)
mmm_register_test_case(NAME PlanarObservationCameraTest COMMAND
                       PlanarObservationCameraTest)

# 自由相机测试同时验证旧投影迁移、配置边界与真实 ImGui 预览窗口生命周期。 不创建 Vulkan
# 设备；预览只测试窗口存在性，数学部分检查最终成像的坐标。
mmm_add_test_executable(Canvas CameraLayoutEditorTest
                        tests/CameraLayoutEditorTest.cpp)
target_link_libraries(CameraLayoutEditorTest PRIVATE Canvas)
mmm_register_test_case(NAME CameraLayoutEditorTest COMMAND
                       CameraLayoutEditorTest)

# 欢迎占位页可见性测试覆盖无谱面时隐藏状态与悬浮检视内容。 可见性 helper 归属 UI，显式链接 UI
# 避免依赖其它测试的传递链接顺序，并固定占位页与真实谱面的信息边界。
mmm_add_test_executable(Canvas CanvasContentVisibilityTest
                        tests/CanvasContentVisibilityTest.cpp)
target_include_directories(CanvasContentVisibilityTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(CanvasContentVisibilityTest PRIVATE UI)
mmm_register_test_case(NAME CanvasContentVisibilityTest COMMAND
                       CanvasContentVisibilityTest)

# 未聚焦画布测试使用真实 ImGui 双窗口，覆盖只读检视与相机目标隔离。 不初始化 Vulkan 或音频设备，避免将渲染硬件要求引入悬浮回归。
mmm_add_test_executable(Canvas CanvasReadOnlyHoverTest
                        tests/CanvasReadOnlyHoverTest.cpp)
# 直接链接生产实现，不能以复制检视判断逻辑替代真实入口。
target_link_libraries(CanvasReadOnlyHoverTest PRIVATE Canvas)
mmm_register_test_case(NAME CanvasReadOnlyHoverTest COMMAND
                       CanvasReadOnlyHoverTest)

# 此用例无文件输出，悬浮状态通过事件捕获与内存窗口检查验证。

# 批注区阻挡手势测试覆盖拖入浮层后继续按住及在浮层内释放的收尾行为。 Common 提供 EditTool 枚举，测试本身不创建画布或 ImGui
# 输入状态，全部手势组合在编译期求值。
mmm_add_test_executable(Canvas CanvasBlockedGestureTest
                        tests/CanvasBlockedGestureTest.cpp)
target_include_directories(CanvasBlockedGestureTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(CanvasBlockedGestureTest PRIVATE Common)
mmm_register_test_case(NAME CanvasBlockedGestureTest COMMAND
                       CanvasBlockedGestureTest)

# Timeline Timing 悬浮提示使用纯映射，独立覆盖界面术语与数值单位。 MMM 提供 TimingEffect 定义，目标不需要链接完整
# TimelineCanvas。
mmm_add_test_executable(Canvas TimelineTimingTooltipTest
                        tests/TimelineTimingTooltipTest.cpp)
target_include_directories(TimelineTimingTooltipTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(TimelineTimingTooltipTest PRIVATE MMM)
mmm_register_test_case(NAME TimelineTimingTooltipTest COMMAND
                       TimelineTimingTooltipTest)

# 时间点表格分拍拟合使用纯数值计算，覆盖最高 1920 分母的保存边界。 独立链接 MMM 的分拍模型，使精度回归不受编辑器会话初始化影响，也不读取活动谱面
# Timing 缓存。
mmm_add_test_executable(Canvas TimingTableFractionTest
                        tests/TimingTableFractionTest.cpp)
target_include_directories(TimingTableFractionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(TimingTableFractionTest PRIVATE MMM)
mmm_register_test_case(NAME TimingTableFractionTest COMMAND
                       TimingTableFractionTest)

# 批注表拍号分列测试复用公共时间格式换算，覆盖单 BPM、跨 BPM 与缺少计时点。 目标只链接 UI 以取得轻量格式化接口，不创建 ImGui 上下文或完整
# Canvas 窗口。
mmm_add_test_executable(Canvas AnnotationTableBeatPositionTest
                        tests/AnnotationTableBeatPositionTest.cpp)
target_include_directories(AnnotationTableBeatPositionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(AnnotationTableBeatPositionTest PRIVATE UI)
mmm_register_test_case(NAME AnnotationTableBeatPositionTest COMMAND
                       AnnotationTableBeatPositionTest)

# 批注导出测试直接编译纯文件服务，验证三种格式和时间、拍号定位。 测试文件仅落在构建树 test_output，不读取用户配置或活动谱面。 测试目标显式链接
# miniz，避免借用 Canvas 传递依赖掩盖直接使用。 该测试不加载批注表窗口，因此不会创建 Vulkan、ImGui 或谱面会话。
# 生产与测试分别编译同一导出源，测试可独立验证文件服务逻辑。 输出目录通过编译定义固定在构建树，运行时不接受用户目录。 CTest 用例与现有 Canvas
# 套件共进程入口、独立进程执行。
#
# 测试同时读取 ZIP 中的实际 XML 成员；仅检查输出文件是否存在，无法发现 Office 部件缺失或正文转义错误。 生产端与测试端都使用统一的
# UTF-8 内容模型，避免文件格式分支各自拼接目标描述。
mmm_add_test_executable(Canvas AnnotationExportTest
                        tests/AnnotationExportTest.cpp src/AnnotationExport.cpp)
target_include_directories(AnnotationExportTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(AnnotationExportTest PRIVATE UI 3rd_miniz)
target_compile_definitions(
  AnnotationExportTest
  PRIVATE
    MMM_ANNOTATION_EXPORT_TEST_OUTPUT="${CMAKE_BINARY_DIR}/test_output/annotation_export"
)
mmm_register_test_case(NAME AnnotationExportTest COMMAND AnnotationExportTest)

# 物件拖拽边缘自动平移使用纯数值计算，覆盖速度和两侧轨道区域边界。 Logic 提供轨道投影，3rd_glm
# 提供二维位移值类型；不需要真实输入设备或窗口尺寸查询。
mmm_add_test_executable(Canvas ObjectDragAutoPanTest
                        tests/ObjectDragAutoPanTest.cpp)
target_include_directories(ObjectDragAutoPanTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ObjectDragAutoPanTest PRIVATE Logic 3rd_glm)
mmm_register_test_case(NAME ObjectDragAutoPanTest COMMAND ObjectDragAutoPanTest)

# 创作长条目标直接选择真实拍线，测试附近时间、异轨约束和反向滚动。 只链接快照值类型所需 Common，不构造图形窗口或运行完整编辑器。
# 测试使用非零首拍和乱序候选，确保后续重构仍保留输入几何的精确值。
mmm_add_test_executable(Canvas ComposeHoldTargetTest
                        tests/ComposeHoldTargetTest.cpp)
target_include_directories(ComposeHoldTargetTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ComposeHoldTargetTest PRIVATE Common)
mmm_register_test_case(NAME ComposeHoldTargetTest COMMAND ComposeHoldTargetTest)

# 创作编辑验收只使用逻辑快照的固定值字段；不启动图形窗口或访问个人配置。 覆盖拖动部位、正式几何、折线合并及替换根实体后的身份续接。
mmm_add_test_executable(Canvas ComposeEditProgressTest
                        tests/ComposeEditProgressTest.cpp)
# 编辑事务验证与画布投影分离，避免测试依赖窗口和 Vulkan 实例。 测试覆盖几何变化、对象身份以及错误工具或错误部件的提交事件。
target_include_directories(ComposeEditProgressTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ComposeEditProgressTest PRIVATE Common)
mmm_register_test_case(NAME ComposeEditProgressTest COMMAND
                       ComposeEditProgressTest)

# 主画布悬浮层选择使用纯候选去重，覆盖同一物件的多个相交命中框。 Common 与 entt 只提供对象种类和实体值，测试不构造 ECS 注册表，也不依赖当前
# Session。
mmm_add_test_executable(Canvas HoverLayerSelectionTest
                        tests/HoverLayerSelectionTest.cpp)
target_include_directories(HoverLayerSelectionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(HoverLayerSelectionTest PRIVATE Common 3rd_entt)
mmm_register_test_case(NAME HoverLayerSelectionTest COMMAND
                       HoverLayerSelectionTest)

# 批注目标提示只在详情卡片悬浮时解析，覆盖时间戳、折线子物件与自动采样。 Logic 提供轨道投影，Common 提供渲染命中框，entt 提供实体标识。
# 保持独立目标可防止提示解析意外访问活动 Session 或完整画布状态。
mmm_add_test_executable(Canvas AnnotationTargetHintTest
                        tests/AnnotationTargetHintTest.cpp)
target_include_directories(AnnotationTargetHintTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(AnnotationTargetHintTest PRIVATE Logic Common 3rd_entt)
mmm_register_test_case(NAME AnnotationTargetHintTest COMMAND
                       AnnotationTargetHintTest)

# 批注详情卡片布局是无图形依赖的纯计算，覆盖拥挤标记的避让与边界约束。 测试只包含 inline 布局 helper，不链接 ImGui 或 Canvas
# 静态库。
mmm_add_test_executable(Canvas AnnotationDetailLayoutTest
                        tests/AnnotationDetailLayoutTest.cpp)
target_include_directories(AnnotationDetailLayoutTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME AnnotationDetailLayoutTest COMMAND
                       AnnotationDetailLayoutTest)

# Timeline 独立表格快照状态是无图形依赖的纯状态机，覆盖菜单打开后的异步等待。 实例令牌使用整数模拟，确保测试不需要创建真实 BeatMap
# 或渲染快照。
mmm_add_test_executable(Canvas TimelineTableSnapshotStateTest
                        tests/TimelineTableSnapshotStateTest.cpp)
target_include_directories(TimelineTableSnapshotStateTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME TimelineTableSnapshotStateTest COMMAND
                       TimelineTableSnapshotStateTest)

# Timeline 独立表格窗口状态覆盖重复菜单激活与跨显示器位置恢复。 通用辅助窗口几何全部在头内，测试不依赖平台窗口后端或
# imgui.ini，因此可验证离屏恢复而无需创建真实显示器。
mmm_add_test_executable(Canvas TimelineTableWindowStateTest
                        tests/TimelineTableWindowStateTest.cpp)
target_include_directories(TimelineTableWindowStateTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME TimelineTableWindowStateTest COMMAND
                       TimelineTableWindowStateTest)

# Timeline 快照唤醒状态仅覆盖主 Timeline 与自身时间点表格。 批注表拥有独立数据源，不加入该状态，测试固定这一模块解耦边界，防止再次出现隐藏
# Timeline 后批注表无法打开的问题。
mmm_add_test_executable(Canvas TimelineAuxiliaryWindowStateTest
                        tests/TimelineAuxiliaryWindowStateTest.cpp)
target_include_directories(TimelineAuxiliaryWindowStateTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
mmm_register_test_case(NAME TimelineAuxiliaryWindowStateTest COMMAND
                       TimelineAuxiliaryWindowStateTest)

# 数学排版测试直接编译绘制实现，避免引入会话、音频或 Vulkan 后端。 表达式树来自 MMM 的编译结果，上下限和分式必须经过真实 ImGui 绘制。
# 图集在测试内构建且不写入磁盘，CI 不需要可用的显示器或图形设备。 与领域数值测试分开登记，渲染成功不能代替函数计算正确。
# 同时直接编译插值预览实现，覆盖长区间高频曲线、真实采样落点和缩放缓存。
mmm_add_test_executable(
  Canvas TimingFormulaTest tests/TimingFormulaTest.cpp src/TimingFormula.cpp
  src/TimingInterpolationPreview.cpp)
target_include_directories(TimingFormulaTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(TimingFormulaTest PRIVATE MMM Log 3rd_imgui)

# 控制点测试直接发送 ImGui 鼠标输入，并通过 Config 根验证工具选项往返。 仅编译独立控件实现，不为交互回归加载会话、音频或 Vulkan 设备。
mmm_add_test_executable(
  Canvas TimingInterpolationControlsTest
  tests/TimingInterpolationControlsTest.cpp src/TimingInterpolationControls.cpp)
target_include_directories(TimingInterpolationControlsTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(TimingInterpolationControlsTest PRIVATE UI Config MMM Log
                                                              3rd_imgui)
# 独立登记用例，鼠标输入夹具不写用户配置和 imgui.ini。
mmm_register_test_case(NAME TimingInterpolationControlsTest COMMAND
                       TimingInterpolationControlsTest)
# 使用分发包中的实际数学字体检查缺字，禁止测试仅靠默认问号回退通过。
mmm_register_test_case(
  NAME
  TimingFormulaTest
  COMMAND
  TimingFormulaTest
  "${CMAKE_SOURCE_DIR}/assets/skins/mmm-default/resources/font/NotoSansMath-Regular.ttf"
)

# STOP 回归通过真实 ImGui 鼠标边沿驱动画笔入口，不能只验证格式能力表。 测试直接调用 TimelineCanvas 私有交互入口，Canvas
# 是其直接链接依赖。
mmm_add_test_executable(Canvas TimelineStopCreationTest
                        tests/TimelineStopCreationTest.cpp)
target_link_libraries(TimelineStopCreationTest PRIVATE Canvas)
mmm_register_test_case(NAME TimelineStopCreationTest COMMAND
                       TimelineStopCreationTest)

# 用真实鼠标菜单验证 Timing 选区、批量命令与吸附锚点，避免误走音符剪贴板。
mmm_add_test_executable(Canvas TimingContextMenuTest
                        tests/TimingContextMenuTest.cpp)
target_link_libraries(TimingContextMenuTest PRIVATE Canvas)
mmm_register_test_case(NAME TimingContextMenuTest COMMAND TimingContextMenuTest)

# 新方案通过真实主画布控制器接管输入，不能只验证接口替身的返回值。 用例同时验证独占命令出口、坐标投影和释放后切回经典方案。
mmm_add_test_executable(Canvas EditorInteractionSurfaceTest
                        tests/EditorInteractionSurfaceTest.cpp)
target_link_libraries(EditorInteractionSurfaceTest PRIVATE Canvas)
mmm_register_test_case(NAME EditorInteractionSurfaceTest COMMAND
                       EditorInteractionSurfaceTest)

# Timing 表格通过真实 CPU ImGui 帧验证行选择、过滤全选和经典修饰键隔离。 用例链接 Canvas 本体，避免只测独立集合 helper
# 而遗漏控件绑定与释放顺序。
mmm_add_test_executable(Canvas TimingTableMouseSelectionTest
                        tests/TimingTableMouseSelectionTest.cpp)
target_link_libraries(TimingTableMouseSelectionTest PRIVATE Canvas)
# 表格触点回归借用套件已编译的移动生产呈现，不重复定义工厂。
target_include_directories(TimingTableMouseSelectionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
mmm_register_test_case(NAME TimingTableMouseSelectionTest COMMAND
                       TimingTableMouseSelectionTest)

# 批注菜单只在点击编辑时准备缓冲，真实 ImGui 回归覆盖只读、播放与重载失效。 独立登记便于排查输入归属，不依赖 GPU、音频后端或操作系统剪贴板。 -
# 夹具仅构造进程内快照与字体，禁止向源码测试资源目录写出配置。
mmm_add_test_executable(Canvas MouseAnnotationMenuTest
                        tests/MouseAnnotationMenuTest.cpp)
target_link_libraries(MouseAnnotationMenuTest PRIVATE Canvas)
# 整条批注栏测试显式选择移动工厂；实现已由套件链接，不再重复编译。
target_include_directories(MouseAnnotationMenuTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
mmm_register_test_case(NAME MouseAnnotationMenuTest COMMAND
                       MouseAnnotationMenuTest)

# 移动输入意图采用固定时间轴验证，独立于 GPU、Android 后端与设备帧率。
mmm_add_test_executable(Canvas MobileCanvasGestureTest
                        tests/MobileCanvasGestureTest.cpp)
target_include_directories(MobileCanvasGestureTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(MobileCanvasGestureTest PRIVATE Canvas Log 3rd_imgui)
# 桌面回归编译同一触摸策略，防止安卓专用调用在本地验证中被遗漏。
if(NOT MMM_MOBILE)
  target_sources(
    MobileCanvasGestureTest
    PRIVATE src/presentation/mobile/MobileCanvasInteractionPresentation.cpp)
endif()
mmm_register_test_case(NAME MobileCanvasGestureTest COMMAND
                       MobileCanvasGestureTest)

# 单指选择覆盖真实生产解释器的拾取、子部件锁存与快速释放。 桌面用同一个夹具核验双击跳转，确保移动语义不扩散到经典方案。
mmm_add_test_executable(Canvas MobileCanvasSelectionTest
                        tests/MobileCanvasSelectionTest.cpp)
target_include_directories(MobileCanvasSelectionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(MobileCanvasSelectionTest PRIVATE Canvas Log 3rd_imgui)
# 同属 Canvas 测试套件，移动生产策略已由 MobileCanvasGestureTest 编译一次。 不重复加入实现，避免套件链接出现同名工厂符号。
# 单指验证边界： - CPU 用例只观察正式输入派发，不持有用户会话。 - 实际谱面保存与轨道、时间变化仍由设备验收。
mmm_register_test_case(NAME MobileCanvasSelectionTest COMMAND
                       MobileCanvasSelectionTest)

# 单键和长条回归贯通真实触点、移动解释器以及逻辑工具，检查实际几何与历史。 使用内存谱面，不创建 Vulkan 或音频设备，也不写入用户工程与配置。
# 同一套件已编译移动工厂，不重复加入实现文件，防止同名符号重复定义。 桌面对照通过相同工厂的回退路径，确保固定轨道策略不会扩散到桌面方案。
# 真机与模拟器验收仍负责设备事件和布局，CPU 测试专门覆盖帧合并与事务。
mmm_add_test_executable(Canvas MobileCanvasDrawingTest
                        tests/MobileCanvasDrawingTest.cpp)
target_include_directories(MobileCanvasDrawingTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(MobileCanvasDrawingTest PRIVATE Canvas Log 3rd_imgui)
mmm_register_test_case(NAME MobileCanvasDrawingTest COMMAND
                       MobileCanvasDrawingTest)

# 多触点导航直接消费生产跟踪器，使用固定事件时间而非真实设备计时。 测试不初始化 ImGui 或 Vulkan，手机上的布局与注入验收另行执行。
# 私有手势头只暴露给这个测试目标，不成为 Canvas 的公共包含依赖。 真实跟踪器通过 Graphic 链接，防止测试复制输入身份维护算法。
mmm_add_test_executable(Canvas MobileCanvasNavigationTest
                        tests/MobileCanvasNavigationTest.cpp)
target_include_directories(MobileCanvasNavigationTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# 仅链接生产输入和日志实现，不把窗口初始化变成导航测试前提。
target_link_libraries(MobileCanvasNavigationTest PRIVATE Graphic Log)
mmm_register_test_case(NAME MobileCanvasNavigationTest COMMAND
                       MobileCanvasNavigationTest)

# 时间线触控回归使用生产移动解释器，桌面工厂保持原样；安卓不重复编译实现。
mmm_add_test_executable(Canvas MobileTimingInteractionTest
                        tests/MobileTimingInteractionTest.cpp)
target_include_directories(MobileTimingInteractionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(MobileTimingInteractionTest PRIVATE Canvas Log 3rd_imgui)
if(NOT MMM_MOBILE)
  target_sources(
    MobileTimingInteractionTest
    PRIVATE src/presentation/mobile/MobileTimelineInteractionPresentation.cpp)
endif()
mmm_register_test_case(NAME MobileTimingInteractionTest COMMAND
                       MobileTimingInteractionTest)

# 图表触控与页面滚动共用真实 CPU ImGui 帧，独立验证夺笔、取消和双指视野。 通过正式 Canvas
# 目标解析图表辅助，避免套件重复编译同名实现产生重复符号。 夹具只实例化窗口副本，不启动会话或替换桌面平台工厂；原鼠标控件另有阳性回归。
mmm_add_test_executable(Canvas MobileTimingCurveInteractionTest
                        tests/MobileTimingCurveInteractionTest.cpp)
target_include_directories(
  MobileTimingCurveInteractionTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include
                                           ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(MobileTimingCurveInteractionTest PRIVATE Canvas Log
                                                               3rd_imgui)
mmm_register_test_case(NAME MobileTimingCurveInteractionTest COMMAND
                       MobileTimingCurveInteractionTest)

# 该测试只创建 CPU ImGui 上下文，不启动窗口或上传字体纹理。 独立链接生产移动实现，保证桌面构建也能验证触控接管与取消。
# 公共平台工厂没有替换，桌面兼容用例继续采用原默认解释器。 测试数据全部驻留内存，不产生源码资源目录下的输出文件。
# 设备布局与真实后端事件差异另由手机、平板和实体机验收覆盖。 测试套件集成由顶层 helper 完成，不自行选择二进制输出目录。
# 改动菜单或触点协议时，该目标与既有桌面 Timing 测试共同回归。

# cmake-format: off
# Timing 触控测试的职责边界：
# 移动输入解释器使用真实原始触点代际，不替换公共平台工厂。
# Windows 负责确定性状态机及桌面对照，Android 设备负责后端与布局验收。
# 新增源文件只加入自维护 Canvas 目标，不修改第三方依赖的构建定义。
# cmake-format: on

# 批注列表回归采用正式移动呈现与全局滚动仲裁，桌面显式链接移动实现。 数据来自独立内存会话；翻译只读源码字典，不写测试资源或用户配置。
mmm_add_test_executable(Canvas MobileAnnotationTableTest
                        tests/MobileAnnotationTableTest.cpp)
target_include_directories(MobileAnnotationTableTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(MobileAnnotationTableTest PRIVATE Canvas Log 3rd_imgui)
target_compile_definitions(
  MobileAnnotationTableTest
  PRIVATE
    MMM_T08_TRANSLATION="${CMAKE_SOURCE_DIR}/assets/translations/en_us.lua")
if(NOT MMM_MOBILE)
  target_sources(
    MobileAnnotationTableTest
    PRIVATE src/presentation/mobile/MobileAnnotationTablePresentation.cpp)
endif()
mmm_register_test_case(NAME MobileAnnotationTableTest COMMAND
                       MobileAnnotationTableTest)
# 播放权限回归使用真实回调，静音调度及虚拟输出无需系统设备或音频文件。 只对此用例设置驱动，其他使用同一套件入口的测试维持原运行环境。
set_tests_properties(MobileAnnotationTableTest
                     PROPERTIES ENVIRONMENT "SDL_AUDIODRIVER=dummy")

# 本批测试入口只读取源码语言文件，不在测试资源目录生成文件。 移动平台工厂与桌面平台工厂互斥，避免改变宿主生产布局。
# 属性草稿、选择和正式命令分别验证，构建通过不替代设备验收。 CPU 测试无图形及音频设备，设备证据继续集中存入外置工作树。

# 表格私有呈现头只提供给实际消费目标，不能扩大 Canvas 的公开依赖。

# 预览导航回归使用正式移动解释器和播放控制器，不初始化 GPU 或音频设备。 CTest 默认配置根位于
# test_output，导航释放的布局保存不会写个人配置。 测试捕获正式事件再交给真实播放控制器，不以状态机私有布尔值代替结果。
# 主画布横移、时间线倍率和不允许的命令作为交叉窗口污染的对照。
mmm_add_test_executable(Canvas MobilePreviewInteractionTest
                        tests/MobilePreviewInteractionTest.cpp)
target_include_directories(MobilePreviewInteractionTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(MobilePreviewInteractionTest PRIVATE Canvas Log 3rd_imgui)
if(NOT MMM_MOBILE)
  target_sources(
    MobilePreviewInteractionTest
    PRIVATE src/presentation/mobile/MobilePreviewInteractionPresentation.cpp)
endif()
# 注册入口继续使用公共测试包装器，配置和运行输出归入二进制树。 设备验收包只写外置 Android 工作树，不属于此目标源码或测试资源。
# 桌面生产工厂保持空策略；CPU 用例显式链接移动实现作平台对照。 不重复链接另一个同名工厂，避免测试套件发生符号冲突。
mmm_register_test_case(NAME MobilePreviewInteractionTest COMMAND
                       MobilePreviewInteractionTest)
