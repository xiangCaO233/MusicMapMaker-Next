# Modules/Game/Logic/CMakeLists.txt Logic 固定为业务静态库，依赖库的静态或动态选择由上层依赖配置负责。
# 源文件显式列举，新增实现时需登记到对应职责附近，不能仅创建文件而遗漏编译。 本模块不决定依赖从源码还是预编译包取得；该选择已在顶层完成。 Logic
# 显式声明 STATIC，不能用 BUILD_SHARED_LIBS 推断业务模块本身的产物类型。

add_library(
  Logic STATIC
  # 公开头由编译依赖追踪；这里登记可编译实现，不把测试源加入正式业务库。
  # 会话生命周期、命令分派、播放和交互共享同一逻辑模块，但按实现职责拆分翻译单元。
  src/logic/session/BeatmapSession.cpp
  # 命令入口与帧更新分开编译，避免继续扩张会话主实现。
  src/logic/session/BeatmapSession_Commands.cpp
  src/logic/session/InteractionController.cpp
  # 折线节点离散编辑单独编译，复用公共撤销与橡皮擦断开语义。
  src/logic/session/InteractionController_Polyline.cpp
  src/logic/session/PlaybackController.cpp
  # 预览触控定位与缩放单独实现，复用会话播放和滚速索引。
  src/logic/session/PlaybackController_Preview.cpp
  src/logic/session/ActionController_Editing.cpp
  # 加载和运行期同步都使用 SessionUtils，但分别维护各自低频与热路径约束。
  src/logic/session/SessionUtils_Loading.cpp
  src/logic/session/BeatmapSession_Rendering.cpp
  # 时间点表格在逻辑线程按需投影，独立于相机几何生成和 UI 绘制。
  src/logic/session/BeatmapSession_TimingTable.cpp
  src/logic/session/SessionUtils.cpp
  src/logic/session/ActionController.cpp
  # 音符稳定身份独立于 entt 实体编号，撤销及协作流程共享该实现。
  src/logic/session/NoteIdentity.cpp
  src/logic/session/EditorAction.cpp
  # 自动采样的撤销记录不并入普通音符动作，以保留对象种类边界。
  src/logic/session/SampleAction.cpp
  # 编辑工具由会话调度，不作为独立可执行文件或额外插件目标。
  src/logic/session/tool/GrabTool.cpp
  src/logic/session/tool/MarqueeTool.cpp
  src/logic/session/tool/DrawTool.cpp
  # 剪贴板协议与持久化服务同时供编辑器流程和无界面回归测试使用。
  src/logic/EditorClipboard.cpp
  # 协议编码与剪贴板状态存储拆分，序列化回归可直接调用协议层。
  src/logic/EditorClipboardProtocol.cpp
  src/logic/BeatmapLoadDiagnosticPublisher.cpp
  # 自动备份属于项目数据持久化，不在 UI 目标内直接实现文件写入。
  src/logic/BeatmapBackupService.cpp
  src/logic/ImdPackageExportService.cpp
  # BMS 谱包独立管理首拍平移、音频副本和 ZIP 事务。
  src/logic/BmsPackageExportService.cpp
  # 批量转码及按格式改写谱面引用由后台逻辑服务负责。
  src/logic/AudioBatchExportService.cpp
  # 音频原点对齐是导出模型转换，不要求渲染器介入时间调整。
  src/logic/MczAudioOriginAlignment.cpp
  # 注册表管理会话与渲染同步身份，项目服务管理目录、资源和保存命令。
  src/logic/SessionRegistry.cpp
  src/logic/ChartReadService.cpp
  # Note 提交、拍号定位和回执共用一份编辑器领域服务。
  src/logic/ChartNoteService.cpp
  # 批次计划由显式 MCP 请求产生，复用会话历史原子应用。
  src/logic/ChartEditService.cpp
  # 新建谱面的后台准备逻辑独立于向导窗口和命令路由。
  src/logic/ChartCreationService.cpp
  src/logic/ProjectChartCatalog.cpp
  # 媒体只读服务由 MCP 和 Lua 共用，音频解码独立于目录和元数据投影。
  src/logic/ProjectMediaService.cpp
  src/logic/ProjectAudioRead.cpp
  src/logic/RenderSyncRegistry.cpp
  src/logic/ProjectDirectoryScanner.cpp
  # 目录扫描和目录变更过滤分别登记，不能只链接其中一个替代完整项目刷新。
  src/logic/ProjectDirectoryWatcher.cpp
  src/logic/ProjectStorage.cpp
  # 草稿轨持久化和媒体资源管理各自维护数据入口，共用项目服务层。
  src/logic/ProjectDraftLaneService.cpp
  src/logic/ProjectResourceService.cpp
  src/logic/MalodyPackageCompatibility.cpp
  src/logic/ProjectCommandService.cpp
  src/logic/ProjectController.cpp
  # 后台目录刷新负责扫描与分片写入，应用层只提交已就绪的资源差异。
  src/logic/ProjectController_DirectoryRefresh.cpp
  # EditorEngine 聚合会话调度，其实现留在 Logic，启动程序仅负责装配。
  src/logic/EditorEngine.cpp
  # 导出对话框读取纯值快照，命名与文案不会占用会话临界区。
  src/logic/BeatmapExportPresentation.cpp
  src/logic/BeatmapSettingsSnapshot.cpp
  # 视觉资源改名包含独立的谱面磁盘事务与会话同步，避免扩张调度主文件。
  src/logic/EditorEngine_VisualResource.cpp
  src/logic/VisualResourceRenameService.cpp
  # 谱面设置按真实共享引用选择副本，预检不修改其他格式谱面。
  src/logic/SharedResourceRenameService.cpp
  # 音频时间描述和视觉时钟仍属于编辑逻辑，底层播放能力通过 Audio 依赖获得。
  # 冷切换只在后台准备 PCM，活动结果由编辑逻辑提交。
  # 准备任务的状态由 Logic 持有，复用现有 Runtime 与 Audio 的依赖目标。
  src/logic/audio/CanvasAudioPreparation.cpp
  src/logic/audio/AudioTimelineDescriptor.cpp
  src/logic/audio/PlaybackVisualClock.cpp
  src/logic/PreviewDensity.cpp
  # 分拆的渲染实现共同生成快照几何，不在此引入 Game/UI 的高层界面依赖。
  src/logic/ecs/system/render/NoteRenderSystem.cpp
  src/logic/ecs/system/render/NoteRenderSystem_Layout.cpp
  src/logic/ecs/system/render/NoteRenderSystem_Notes.cpp
  # 普通物件和折线的几何规则分别维护，但最终仍链接为一个渲染系统。
  src/logic/ecs/system/render/NoteRenderSystem_Notes_Types.cpp
  src/logic/ecs/system/render/NoteRenderSystem_Notes_Polyline.cpp
  # 皮肤纹理键到画布 ID 的适配归逻辑层所有，配置模块不依赖画布枚举。
  src/logic/ecs/system/render/SkinTextureScale.cpp
  src/logic/ecs/system/render/AudioObjectLabelRenderer.cpp
  # 独立采样与绑定音效共用标签绘制入口，避免两套文字布局规则分叉。
  src/logic/ecs/system/render/SampleRenderSystem.cpp
  src/logic/ecs/system/render/CanvasComponentRenderSystem.cpp
  src/logic/ecs/system/render/BackgroundRenderSystem.cpp
  # 背景频谱与背景图层分别编译，频谱几何不归入画布文字组件。
  src/logic/ecs/system/render/BackgroundSpectrumRenderSystem.cpp
  # ECS 变换、滚动缓存与命中特效作为同一静态库的一部分参与链接。
  src/logic/ecs/system/NoteTransformSystem.cpp
  src/logic/ecs/system/ScrollCache.cpp
  # osu! 采样规则同时供会话调度和文件收集使用，不依赖 UI。
  src/logic/OsuHitSounds.cpp
  src/logic/ecs/system/HitFXSystem.cpp
  # 双缓冲同步的非内联实现也必须进入库，公开头不替代源文件登记。
  src/logic/BeatmapSyncBuffer.cpp)

# PUBLIC 保留这些依赖对 Logic 使用方的传播，测试不需要重建另一套依赖集合。 3rd_* 使用项目统一目标，预编译与源码来源的差异不应进入本模块。
# 保留 target 依赖才能继承必要包含路径和编译要求，不应替换为手写归档文件路径。 调整 PUBLIC 为 PRIVATE
# 前需检查公开头中使用的类型，不能只以当前实现文件编译通过为依据。
target_link_libraries(
  Logic
  PUBLIC Log
         MMM
         Common
         # 队列、实体和数学类型出现在逻辑接口中，依赖的使用要求向消费者传播。
         3rd_concurrentqueue
         3rd_entt
         3rd_glm
         # 压缩和图片辅助能力通过统一依赖目标接入，不写平台相关库文件路径。
         3rd_miniz
         3rd_libarchive
         3rd_stb
         Audio
         Config
         Runtime)
# 对外公开模块 include 根，使调用方统一使用 logic/... 路径。 src 目录不对消费者公开；跨模块调用应使用 include
# 下的接口，而非引用实现目录。
target_include_directories(Logic PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# 所有测试通过顶层 helper 创建，统一输出目录与测试目标配置。 BUILD_TESTING 关闭时 helper
# 仍保留显式可构建目标，但把它们排除在默认构建之外。 是否能由 CTest 发现还依赖顶层测试启用状态，目标构建成功不等于 CTest 已执行。
# 以下测试链接同一份 Logic，不通过复制业务源文件建立行为可能分叉的测试版本。 测试名称直接引用可执行目标，由 CMake 解析具体构建配置下的程序位置。
# 不硬编码 bin 路径或平台扩展名，保持单配置与多配置生成器的目标寻址一致。

# 顶层 helper 注入公共配置隔离启动代码，防止测试调用正式保存入口时污染个人配置。 每个 CTest
# 用例都有独立配置根；直接运行套件则使用套件自身的隔离根。 配置隔离目录与显式传入的产物目录不同，不能把两者当同一清理范围。

# TestConfigIsolation.cpp 已由顶层注入，各测试不要重复登记该公共启动源文件。

# helper 统一 Debug 与发布配置的套件输出位置，不依赖生成器默认子目录。 shared 预编译运行库按套件部署；支持的 macOS
# 工具链链接限制也由顶层设置。 不应绕过 helper 另建普通 add_executable，否则会丢失运行与隔离约定。

# 多配置目标共用 tests/Suites 输出位置，运行前应先构建需要验证的具体配置。 旧测试目标现在是对象库，仍可单独编译，但完整运行需通过套件分派。

# BUILD_TESTING=OFF 时仍配置目标与依赖，但顶层不开启测试发现；依赖仍须能被 CMake 正常解析。 模块不自行修改
# BUILD_TESTING，也不根据当前机器能否运行测试来删除目标。 配置阶段只登记命令；手动构建后需另行运行程序，cmake --build 不会自动执行
# CTest。

# helper 的第一个 Logic 参数用于套件分组，不会自动链接 Logic 库。 每个对象目标仍须显式声明
# target_link_libraries，不能把分组当作链接依赖。 旧测试目标名必须在整个构建树唯一，分派器以该名称选择实际测试入口。

# mmm_register_test_case 的 NAME 是筛选测试用的名称，COMMAND 指向测试对象目标。 helper
# 根据该目标取得套件程序并传入分派名，不手工猜测二进制绝对路径。 因此合并链接不会丢失细分 CTest 条目或各用例原有的命令行资源参数。
# 套件只分派入口，不能替代各目标对 Logic 与 Log 的直接依赖声明。 有写入行为的测试继续使用构建树输出目录，不能借用共享资源根。
# 测试入口由公共包装器生成，源文件中的 main 不需要批量改名。 若新增测试包含替身符号，应先检查其与同套件真实实现是否冲突。

# 共享资源只读根通过 MMM_TEST_RESOURCE_DIR 传入，允许调用方选用其他谱面资源集。 默认皮肤与翻译不是共享谱面测试数据，不跟随
# MMM_TEST_RESOURCE_DIR 切换。 未传资源参数的目标由测试自身准备夹具，不为整个模块追加统一的资源命令行。

# 自建夹具不等于不用隔离配置，未传资源路径的目标也必须通过相同 helper 创建。
mmm_add_test_executable(Logic EditorClipboardProtocolTest
                        tests/EditorClipboardProtocolTest.cpp)
target_link_libraries(EditorClipboardProtocolTest PRIVATE Logic Log)
mmm_register_test_case(NAME EditorClipboardProtocolTest COMMAND
                       EditorClipboardProtocolTest)

# 长图源覆盖目录关闭谱面、未保存 ECS、草稿过滤和导出权限；夹具只写构建树。 共享 Logic 库保证测试不会绕过正式目录授权或使用另一份快照实现。
mmm_add_test_executable(Logic ChartImageSourceTest
                        tests/ChartImageSourceTest.cpp)
target_link_libraries(ChartImageSourceTest PRIVATE Logic Log)
mmm_register_test_case(NAME ChartImageSourceTest COMMAND ChartImageSourceTest
                       "${CMAKE_BINARY_DIR}/test_output")

# 空选择必须保留内存剪贴板及系统导出槽；直接经过正式复制和剪切命令回归。 独立目标避免协议往返测试替代实际命令路径，资源身份不要求真实音频文件。
mmm_add_test_executable(Logic EmptySelectionClipboardTest
                        tests/EmptySelectionClipboardTest.cpp)
target_link_libraries(EmptySelectionClipboardTest PRIVATE Logic Log)
mmm_register_test_case(NAME EmptySelectionClipboardTest COMMAND
                       EmptySelectionClipboardTest)

# 预览密度与时间线批量元数据分成目标，便于只运行受影响的数据处理回归。
mmm_add_test_executable(Logic PreviewDensityTest tests/PreviewDensityTest.cpp)
# 密度计算单独保留 CTest 名称，可在画布密度回归时快速筛选。
target_link_libraries(PreviewDensityTest PRIVATE Logic Log)
mmm_register_test_case(NAME PreviewDensityTest COMMAND PreviewDensityTest)

mmm_add_test_executable(Logic TimelineBatchMetadataTest
                        tests/TimelineBatchMetadataTest.cpp)
target_link_libraries(TimelineBatchMetadataTest PRIVATE Logic Log)
mmm_register_test_case(NAME TimelineBatchMetadataTest COMMAND
                       TimelineBatchMetadataTest)

mmm_add_test_executable(Logic ProjectCompatibilityTest
                        tests/ProjectCompatibilityTest.cpp)
# 项目兼容只读取测试数据，不与导出测试共享可写路径。
target_link_libraries(ProjectCompatibilityTest PRIVATE Logic Log)
mmm_register_test_case(NAME ProjectCompatibilityTest COMMAND
                       ProjectCompatibilityTest)

# 视觉资源改名测试在构建树创建独立项目，覆盖谱面路径事务和失败保护。 图片与视频共享同一逻辑服务，单一测试入口验证两种资源的不同元数据语义。 测试目录经
# helper 显式传入，不从源码测试资源目录推断可写位置。
mmm_add_test_executable(Logic VisualResourceRenameTest
                        tests/VisualResourceRenameTest.cpp)
target_link_libraries(VisualResourceRenameTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME VisualResourceRenameTest COMMAND VisualResourceRenameTest
  "${CMAKE_BINARY_DIR}/test_output/visual_resource_rename")

# 谱面自动备份测试覆盖原生快照写入、单谱面数量轮转和路径隔离。 可写输出置于构建树，不允许将备份产物写入 tests/data 源资源目录。
mmm_add_test_executable(Logic BeatmapBackupServiceTest
                        tests/BeatmapBackupServiceTest.cpp)
target_link_libraries(BeatmapBackupServiceTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME BeatmapBackupServiceTest COMMAND BeatmapBackupServiceTest
  # 传给程序的是可清理工作区，不是备份读取用的源码资源根。
  "${CMAKE_BINARY_DIR}/test_output/beatmap_backup_service")

# 放置吸附与拍号累计分别验证局部定位和跨 BPM 编号，保留独立失败入口。
mmm_add_test_executable(Logic ObjectPlacementSnapTest
                        tests/ObjectPlacementSnapTest.cpp)
# 放置吸附测试只走计算路径，不依赖窗口或输入设备。
target_link_libraries(ObjectPlacementSnapTest PRIVATE Logic Log)
mmm_register_test_case(NAME ObjectPlacementSnapTest COMMAND
                       ObjectPlacementSnapTest)

# 拍号累计测试覆盖短 BPM 段与整拍边界。
mmm_add_test_executable(Logic BeatIndexTest tests/BeatIndexTest.cpp)
target_link_libraries(BeatIndexTest PRIVATE Logic Log)
mmm_register_test_case(NAME BeatIndexTest COMMAND BeatIndexTest)

# 项目分片存储测试覆盖职责拆分、完整往返和旧单文件迁移。 测试自行准备临时项目结构，这里无需依赖用户的现有项目目录。
mmm_add_test_executable(Logic ProjectStorageTest tests/ProjectStorageTest.cpp)
target_link_libraries(ProjectStorageTest PRIVATE Logic Log)
mmm_register_test_case(NAME ProjectStorageTest COMMAND ProjectStorageTest)

# 临时谱面包测试覆盖旧编码文件名通过 Info-ZIP Unicode Path 恢复为 UTF-8。
# 这里只传入共享资源根供读取，临时解包目录由项目打开流程管理。
mmm_add_test_executable(Logic TemporaryPackageUnicodePathTest
                        tests/TemporaryPackageUnicodePathTest.cpp)
target_link_libraries(TemporaryPackageUnicodePathTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME TemporaryPackageUnicodePathTest # 资源根是运行参数，不用编译期宏固化到测试源码。
  COMMAND TemporaryPackageUnicodePathTest "${MMM_TEST_RESOURCE_DIR}")

# 音频引用测试与波形解码测试分离，当前目标归属于项目资源和引用管理职责。
mmm_add_test_executable(Logic ProjectAudioReferenceTest
                        tests/ProjectAudioReferenceTest.cpp)
target_link_libraries(ProjectAudioReferenceTest PRIVATE Logic Log)
mmm_register_test_case(NAME ProjectAudioReferenceTest COMMAND
                       ProjectAudioReferenceTest)

# Malody 导出模式测试覆盖临时模式覆盖、Key 自动转换与会话元数据恢复。 该目标验证 MC 文件模式选择，不替代下面 IMD 资源包的打包回归。
mmm_add_test_executable(Logic MalodyExportModeTest
                        tests/MalodyExportModeTest.cpp)
target_link_libraries(MalodyExportModeTest PRIVATE Logic Log)
mmm_register_test_case(NAME MalodyExportModeTest COMMAND MalodyExportModeTest)

# 程序化 WAV 的开头为非零 PCM，可精确测量真实另存为生成的前导静音。

# MCZ 用例解包后同时检查谱面和音乐，覆盖可选裁头与强制补头的合并编码。

# CTest 显式传入构建树输出目录，所有生成资源与源谱面、源音频隔离。

mmm_add_test_executable(Logic MalodyInitialAudioExportTest
                        tests/MalodyInitialAudioExportTest.cpp)
target_link_libraries(MalodyInitialAudioExportTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME MalodyInitialAudioExportTest COMMAND MalodyInitialAudioExportTest
  "${CMAKE_BINARY_DIR}/test_output/malody_initial_audio_export")

# MCZ 音频原点对齐测试覆盖正负相位、整数拍前导和安全失败。 相位模型测试不需要在 CTest 命令行传入音频文件。
# 此处验证时间转换，不将模型测试通过解释为音频编解码链路通过。
mmm_add_test_executable(Logic MczAudioOriginAlignmentTest
                        tests/MczAudioOriginAlignmentTest.cpp)
target_link_libraries(MczAudioOriginAlignmentTest PRIVATE Logic Log)
mmm_register_test_case(NAME MczAudioOriginAlignmentTest COMMAND
                       MczAudioOriginAlignmentTest)

mmm_add_test_executable(Logic AudioTimelineDescriptorTest
                        tests/AudioTimelineDescriptorTest.cpp)
target_link_libraries(AudioTimelineDescriptorTest PRIVATE Logic Log)
mmm_register_test_case(NAME AudioTimelineDescriptorTest COMMAND
                       AudioTimelineDescriptorTest)
# 描述层回归与设备播放启动分离，描述测试通过不能代替播放重启测试。

# IMD 资源包测试覆盖同名前缀、时间线拼装 MP3、zip 内容和 IMD 回读。 导出输出使用专用子目录，避免与自动备份测试共享可清理的工作目录。
# 两个输出目录都按 CMAKE_BINARY_DIR 定位，多份构建树不会共用源目录里的可写产物。
mmm_add_test_executable(Logic ImdPackageExportServiceTest
                        tests/ImdPackageExportServiceTest.cpp)
target_link_libraries(ImdPackageExportServiceTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME ImdPackageExportServiceTest COMMAND ImdPackageExportServiceTest
  # 程序在运行前清理此目录，必须保持为该测试独占的输出路径。
  "${CMAKE_BINARY_DIR}/test_output/imd_package_export_service")

mmm_add_test_executable(Logic ProjectDirectoryWatcherTest
                        tests/ProjectDirectoryWatcherTest.cpp)
target_link_libraries(ProjectDirectoryWatcherTest PRIVATE Logic Log)
mmm_register_test_case(NAME ProjectDirectoryWatcherTest COMMAND
                       ProjectDirectoryWatcherTest)

# 播放重启与后续视觉时钟测试独立登记，运输状态与时间推演不互相替代验证。
mmm_add_test_executable(Logic PlaybackRestartTest tests/PlaybackRestartTest.cpp)
target_link_libraries(PlaybackRestartTest PRIVATE Logic Log)
mmm_register_test_case(NAME PlaybackRestartTest COMMAND PlaybackRestartTest)

# Unlimited 空闲门控测试确保暂停时不争抢 Session 锁，实时工作仍保持无限更新。
mmm_add_test_executable(Logic UnlimitedIdleUpdateGateTest
                        tests/UnlimitedIdleUpdateGateTest.cpp)
target_link_libraries(UnlimitedIdleUpdateGateTest PRIVATE Logic Log)
mmm_register_test_case(NAME UnlimitedIdleUpdateGateTest COMMAND
                       UnlimitedIdleUpdateGateTest)

# 连续播放时钟测试覆盖 block 内推演、校准、暂停、Seek、循环与 UI 补间。 视觉时钟单独链接成测试程序，便于与真实音频设备启动故障区分。
mmm_add_test_executable(Logic PlaybackVisualClockTest
                        tests/PlaybackVisualClockTest.cpp)
target_link_libraries(PlaybackVisualClockTest PRIVATE Logic Log)
mmm_register_test_case(NAME PlaybackVisualClockTest COMMAND
                       PlaybackVisualClockTest)

# 主画布相机测试覆盖中键二维平移、逻辑像素投影和 Resize 比例保持。 相机坐标回归单独登记，不要求先启动编辑器窗口才能检查坐标变换。
mmm_add_test_executable(Logic CanvasCameraTest tests/CanvasCameraTest.cpp)
target_link_libraries(CanvasCameraTest PRIVATE Logic Log)
mmm_register_test_case(NAME CanvasCameraTest COMMAND CanvasCameraTest)

# 对比画布以单个 BeatmapSession 验证三份快照、映射与撤销的一致性。 和一般相机测试分开注册，失败可直接定位到重复视口的生命周期。
mmm_add_test_executable(Logic ComparisonCanvasTest
                        tests/ComparisonCanvasTest.cpp)
target_link_libraries(ComparisonCanvasTest PRIVATE Logic Log)
mmm_register_test_case(NAME ComparisonCanvasTest COMMAND ComparisonCanvasTest)

# 背景覆盖层和文字组件各有独立目标，避免只能通过整套界面检查底层几何。 背景测试检查快照生成的 CPU 几何，不代表 GPU 合成或皮肤视觉验收。
mmm_add_test_executable(Logic BackgroundRenderSystemTest
                        tests/BackgroundRenderSystemTest.cpp)
target_link_libraries(BackgroundRenderSystemTest PRIVATE Logic Log)
mmm_register_test_case(NAME BackgroundRenderSystemTest COMMAND
                       BackgroundRenderSystemTest)

mmm_add_test_executable(Logic CanvasComponentRenderSystemTest
                        tests/CanvasComponentRenderSystemTest.cpp)
target_link_libraries(CanvasComponentRenderSystemTest PRIVATE Logic Log)
mmm_register_test_case(NAME CanvasComponentRenderSystemTest COMMAND
                       CanvasComponentRenderSystemTest)

# 自动采样渲染测试确保 BGM 物件复用当前皮肤的 Note 纹理。 玩家绑定采样标签另由下一个目标覆盖，两类对象不共用同一条测试判定。
mmm_add_test_executable(Logic SampleRenderSystemTest
                        tests/SampleRenderSystemTest.cpp)
# 采样渲染直接链接正式 Logic，避免测试内重新实现 BGM 轨道转换。
target_link_libraries(SampleRenderSystemTest PRIVATE Logic Log)
mmm_register_test_case(NAME SampleRenderSystemTest COMMAND
                       SampleRenderSystemTest)

# 玩家物件标签测试确保绑定音效显示只在主画布启用并复用采样标签滚动。 标签目标不传默认皮肤文件参数，不能机械复制下方重叠遮罩测试的启动命令。
mmm_add_test_executable(Logic NoteBoundSampleLabelRenderTest
                        tests/NoteBoundSampleLabelRenderTest.cpp)
target_link_libraries(NoteBoundSampleLabelRenderTest PRIVATE Logic Log)
mmm_register_test_case(NAME NoteBoundSampleLabelRenderTest COMMAND
                       NoteBoundSampleLabelRenderTest)

# 拖动虚影测试确保跨入 BGM 区的单键使用统一轨道投影并避开批注沟槽。
mmm_add_test_executable(Logic NoteDragGhostRenderTest
                        tests/NoteDragGhostRenderTest.cpp)
# 虚影断言覆盖正式快照阶段，不能只凭命令提交结果判断拖拽行为。
target_link_libraries(NoteDragGhostRenderTest PRIVATE Logic Log)
mmm_register_test_case(NAME NoteDragGhostRenderTest COMMAND
                       NoteDragGhostRenderTest)

# 极大 SV 渲染测试确保超长 Hold 在进入 Batcher 前裁剪到画布范围。 独立目标直接检查 CPU 顶点，避免回归结果依赖具体 Vulkan
# 驱动。
mmm_add_test_executable(Logic ExtremeSvHoldRenderTest
                        tests/ExtremeSvHoldRenderTest.cpp)
target_link_libraries(ExtremeSvHoldRenderTest PRIVATE Logic Log)
mmm_register_test_case(NAME ExtremeSvHoldRenderTest COMMAND
                       ExtremeSvHoldRenderTest)

# RMSlide 虚拟载体的横段应沿用前一竖段 HS，而后续竖段重新取值。 独立检查 RMSlide 虚拟载体的 HS
# 归属和最终横段顶点，避免仅测缓存漏掉渲染调用方。
mmm_add_test_executable(Logic PolylineCarrierAnchorTest
                        tests/PolylineCarrierAnchorTest.cpp)
target_link_libraries(PolylineCarrierAnchorTest PRIVATE Logic Log)
mmm_register_test_case(NAME PolylineCarrierAnchorTest COMMAND
                       PolylineCarrierAnchorTest)

# 多选拖动测试确保宽折线不会阻塞以单键为焦点的草稿区虚影更新。
mmm_add_test_executable(Logic GroupedDraftDragPreviewTest
                        tests/GroupedDraftDragPreviewTest.cpp)
target_link_libraries(GroupedDraftDragPreviewTest PRIVATE Logic Log)
mmm_register_test_case(NAME GroupedDraftDragPreviewTest COMMAND
                       GroupedDraftDragPreviewTest)

# 首段头部与身体使用不同拖动语义，覆盖前置连接、后缀相对位置和撤销。 松键前还要生成正式画布快照，防止仅提交结果正确而拖动预览错误。
mmm_add_test_executable(Logic PolylineFirstBodyDragTest
                        tests/PolylineFirstBodyDragTest.cpp)
target_link_libraries(PolylineFirstBodyDragTest PRIVATE Logic Log)
# CTest 直接运行快照回归，防止只构建测试而不执行预览断言。
mmm_register_test_case(NAME PolylineFirstBodyDragTest COMMAND
                       PolylineFirstBodyDragTest)

# 音符渲染测试覆盖草稿物件独立配色与播放中的顶层重叠提示。 显式传入仓库内默认皮肤和翻译路径，避免使用机器上安装资源的不同版本。
# 参数保留引号，源码目录包含空格时仍应作为单个路径传给测试。 这两个位置是只读输入；新增输出参数时应另指向构建树下的 test_output。
# 默认皮肤入口取自源码树，不使用构建同步到个人配置目录后的资源副本。 翻译根与皮肤脚本是两个不同参数，手动执行该测试时也必须完整传入。
mmm_add_test_executable(Logic NoteOverlapMaskRenderTest
                        tests/NoteOverlapMaskRenderTest.cpp)
target_link_libraries(NoteOverlapMaskRenderTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME
  NoteOverlapMaskRenderTest
  COMMAND
  NoteOverlapMaskRenderTest
  # 皮肤入口与翻译根目录保持各自独立参数，不拼接成一个资源路径。
  "${CMAKE_SOURCE_DIR}/assets/skins/mmm-default/skin.lua"
  "${CMAKE_SOURCE_DIR}/assets/translations")

# 交互拾取包围盒测试覆盖独立横纵缩放、中心保持和非法值回退。
mmm_add_test_executable(Logic InteractionHitboxScaleTest
                        tests/InteractionHitboxScaleTest.cpp)
target_link_libraries(InteractionHitboxScaleTest PRIVATE Logic Log)
mmm_register_test_case(NAME InteractionHitboxScaleTest COMMAND
                       InteractionHitboxScaleTest)

# Logo 占位画布测试确保空谱面图标不继承轨道布局裁剪。
mmm_add_test_executable(Logic LogoPlaceholderScissorTest
                        tests/LogoPlaceholderScissorTest.cpp)
# 裁剪回归使用 CPU 图元检查，故无需初始化 Vulkan 设备。
target_link_libraries(LogoPlaceholderScissorTest PRIVATE Logic Log)
mmm_register_test_case(NAME LogoPlaceholderScissorTest COMMAND
                       LogoPlaceholderScissorTest)

# 编辑器级画笔预设继承和会话级鼠标路由在此回归，不要求真实画布窗口。 预设继承通过关闭、重建会话验证，不替代应用重启后的配置持久化测试。
mmm_add_test_executable(Logic BrushPaletteSessionStateTest
                        tests/BrushPaletteSessionStateTest.cpp)
target_link_libraries(BrushPaletteSessionStateTest PRIVATE Logic Log)
# 设置快照回归需要真实目录项，输出独立根留在构建目录，避免触碰项目测试资源。
mmm_register_test_case(
  NAME BrushPaletteSessionStateTest COMMAND BrushPaletteSessionStateTest
  "${CMAKE_BINARY_DIR}/test_output/BrushPaletteSessionStateTest")

# 注册表快照生命周期测试确保关闭会话和替换图集后旧快照可回收。 此目标检查所有权边界，不需要真实图形设备完成一帧渲染。
mmm_add_test_executable(Logic RegistrySnapshotLifetimeTest
                        tests/RegistrySnapshotLifetimeTest.cpp)
# 快照生命周期回归保持单独用例，便于定位所有权释放错误。
target_link_libraries(RegistrySnapshotLifetimeTest PRIVATE Logic Log)
mmm_register_test_case(NAME RegistrySnapshotLifetimeTest COMMAND
                       RegistrySnapshotLifetimeTest)

# 打击音效立体声测试覆盖普通物件固定声像和 Flick 全程线性移动。 此目标显式列出 Audio 链接依赖，以保留测试直接使用音频能力的职责声明。
# Audio 依赖保持 PRIVATE，测试程序不向其他目标导出音频使用要求。 此处只注册测试目标，不在 CMake 配置阶段打开音频设备或执行测试程序。
mmm_add_test_executable(Logic HitEffectStereoTest tests/HitEffectStereoTest.cpp)
target_link_libraries(HitEffectStereoTest PRIVATE Logic Audio Log)
# Hold 视觉测试路径契约： - 从实际内置皮肤加载序列，不依赖用户当前选择。 - 翻译根显式传递，不依赖 CTest 工作目录。 -
# 兼容夹具只写入构建树，不污染源码资源目录。
mmm_register_test_case(
  NAME
  HitEffectStereoTest
  COMMAND
  HitEffectStereoTest
  "${CMAKE_SOURCE_DIR}/assets/skins"
  "${CMAKE_SOURCE_DIR}/assets/translations"
  "${CMAKE_BINARY_DIR}/test_output/hold_effects")

# 滑键模式测试覆盖配置往返、首尾及全范围几何和严格内部节点的独立开关。 只读内置皮肤并生成 CPU 快照，不打开声卡或图形设备，不依赖用户配置。
# 所有期望轨道均由夹具明确指定，草稿、反向和极端偏移独立验证。 新目标沿用公共入口，二进制归入 build/tests/Suites，不散落源码树。
mmm_add_test_executable(Logic FlickHitEffectModeTest
                        tests/FlickHitEffectModeTest.cpp)
# 链接正式事件系统和批处理器，避免复制渲染算法使测试偏离生产路径。
target_link_libraries(FlickHitEffectModeTest PRIVATE Logic Audio Log)
mmm_register_test_case(
  NAME FlickHitEffectModeTest COMMAND FlickHitEffectModeTest
  "${CMAKE_SOURCE_DIR}/assets/skins" "${CMAKE_SOURCE_DIR}/assets/translations")

# 纹理倍率测试直接检查 CPU 顶点、UV 和合批，不要求 Vulkan 窗口或真实音频设备。 临时皮肤只写入构建输出目录；内置皮肤只读，用于核对 RM
# 三类特效的最终尺寸。 配置解析与几何消费分层断言，防止只验证 getter 而遗漏实际绘制尺寸。
# 四套内置皮肤共同验证新增倍率与旧皮肤默认值的兼容，不改变用户皮肤设置。
mmm_add_test_executable(Logic SkinTextureScaleTest
                        tests/SkinTextureScaleTest.cpp)
target_link_libraries(SkinTextureScaleTest PRIVATE Logic Audio Log)
mmm_register_test_case(
  NAME
  SkinTextureScaleTest
  COMMAND
  SkinTextureScaleTest
  "${CMAKE_BINARY_DIR}/test_output/texture_scales"
  "${CMAKE_SOURCE_DIR}/assets/translations"
  "${CMAKE_SOURCE_DIR}/assets/skins")

# 独立边界回归走完整 Note 快照生成，不能用 Batcher 单图元测试代替拾取验证。 夹具同时调整普通键、头部和尾部倍率，检查教程框与实际图元保持一致。
# 离屏中心但仍有可见边缘的端点必须保留，避免只放大贴图而沿用旧剔除范围。 临时 Lua 和测试配置只写入构建树；合成 UV 不需要上传图集或打开窗口。
# 两点折线额外检查连接体厚度，轨道跨度和时间跨度均应保持不变。
mmm_add_test_executable(Logic NoteTextureScaleBoundsTest
                        tests/NoteTextureScaleBoundsTest.cpp)
# 链接正式 Logic 实现，避免测试复制一份渲染算法而绕过生产代码。
target_link_libraries(NoteTextureScaleBoundsTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME NoteTextureScaleBoundsTest COMMAND NoteTextureScaleBoundsTest
  "${CMAKE_BINARY_DIR}/test_output/note_texture_scales"
  "${CMAKE_SOURCE_DIR}/assets/translations")

# 旧 MMM 加载诊断测试覆盖一次载入内的事件生成、去重与空输入行为。
mmm_add_test_executable(Logic BeatmapLoadDiagnosticPublisherTest
                        tests/BeatmapLoadDiagnosticPublisherTest.cpp)
target_link_libraries(BeatmapLoadDiagnosticPublisherTest PRIVATE Logic Log)
mmm_register_test_case(NAME BeatmapLoadDiagnosticPublisherTest COMMAND
                       BeatmapLoadDiagnosticPublisherTest)

# 协作观察者绑定测试确保访客不会把收到的房主快照回传为本地编辑。 两个目标分别覆盖变更来源与打开入口，不将项目切换来源混同为协作编辑来源。
mmm_add_test_executable(Logic BeatmapMutationObserverBindingTest
                        tests/BeatmapMutationObserverBindingTest.cpp)
# 验证用户入口随项目切换请求传递，不受取消或覆盖请求污染。 打开来源是独立测试目标，不能只构建协作观察者测试就认为它也已执行。 两个目标分别链接
# Logic，不因声明位置相邻就形成相互依赖或运行先后关系。
mmm_add_test_executable(Logic ProjectOpenOriginTest
                        tests/ProjectOpenOriginTest.cpp)
target_link_libraries(ProjectOpenOriginTest PRIVATE Logic Log)
mmm_register_test_case(NAME ProjectOpenOriginTest COMMAND ProjectOpenOriginTest)
target_link_libraries(BeatmapMutationObserverBindingTest PRIVATE Logic Log)
mmm_register_test_case(NAME BeatmapMutationObserverBindingTest COMMAND
                       BeatmapMutationObserverBindingTest)

# 插值段落跨领域模型、撤销事务与滚动缓存，使用独立用例覆盖完整存取链路。 临时输出位于构建树，不允许测试覆盖源码谱面或用户项目。 不启动 Vulkan、UI
# 或音频线程，测试仅操作值模型和隔离注册表。 插值段落覆盖数学、整体撤销、范围冲突和外部格式降级。 输出目录由编译定义传入，所有平台使用相同的测试契约。
# 生成的往返文件只进入构建树，不能污染 tests/data。

# 真实格式 writer 参与往返断言，不依赖 UI 运行或 GPU 设备。
mmm_add_test_executable(Logic TimingInterpolationTest
                        tests/TimingInterpolationTest.cpp)
target_link_libraries(TimingInterpolationTest PRIVATE Logic Log)
target_compile_definitions(
  TimingInterpolationTest
  PRIVATE
    MMM_INTERPOLATION_TEST_OUTPUT="${CMAKE_BINARY_DIR}/test_output/timing_interpolation"
)
mmm_register_test_case(NAME TimingInterpolationTest COMMAND
                       TimingInterpolationTest)

# * 归档回归通过生产准备入口，输出仅写构建目录，样本资源只读。
# * 真实 RAR 样本保持 LFS 跟踪，其余容器由测试使用正式链接的库生成。
# * 与 ZIP Unicode 回归分开登记，方便单独诊断容器解码和名称兼容。
mmm_add_test_executable(Logic TemporaryArchivePackageTest
                        tests/TemporaryArchivePackageTest.cpp)
target_link_libraries(TemporaryArchivePackageTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME TemporaryArchivePackageTest COMMAND TemporaryArchivePackageTest
  "${MMM_TEST_RESOURCE_DIR}" "${CMAKE_BINARY_DIR}/test_output")

# 端到端验证 BMS ZIP 的真实音频裁头/补头、轨道拍位及源文件保护。 夹具完全由程序生成，普通 CTest 不依赖用户项目或外部音频设备。
# 手动真实谱面探针复用本测试入口，输出仍限定在构建目录。

mmm_add_test_executable(Logic BmsPackageExportServiceTest
                        tests/BmsPackageExportServiceTest.cpp)
target_link_libraries(BmsPackageExportServiceTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME BmsPackageExportServiceTest COMMAND BmsPackageExportServiceTest
  "${CMAKE_BINARY_DIR}/test_output/bms_package")

# 直接导航通过真实 Session 更新验证缩放锚点和最终配置采纳时序。 不初始化音频设备，也不依赖用户谱面或模拟器的输入速度。
mmm_add_test_executable(Logic CanvasTouchNavigationTest
                        tests/CanvasTouchNavigationTest.cpp)
# 链接真实会话控制器，避免测试公式复制掩盖配置交接错误。
target_link_libraries(CanvasTouchNavigationTest PRIVATE Logic Log)
mmm_register_test_case(NAME CanvasTouchNavigationTest COMMAND
                       CanvasTouchNavigationTest)

# 使用生成的 PCM 和各谱面格式小夹具，验证完整批量转换与音频改链。
mmm_add_test_executable(Logic AudioBatchExportServiceTest
                        tests/AudioBatchExportServiceTest.cpp)
target_link_libraries(AudioBatchExportServiceTest PRIVATE Logic Log)
mmm_register_test_case(
  NAME AudioBatchExportServiceTest COMMAND AudioBatchExportServiceTest
  "${CMAKE_BINARY_DIR}/test_output/audio_batch_export")
