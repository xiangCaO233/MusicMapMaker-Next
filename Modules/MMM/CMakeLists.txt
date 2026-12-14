# 模块构建边界： - MMM 只包含项目自维护的谱面领域模型。 - 格式读写头由 BeatMap 的实现入口统一分派。 - 公共头目录不发布 src
# 下的格式细节。 - JSON target 作为模型序列化的公共依赖。 - Log 与 Event 保持现有传递依赖关系。
#
# 测试资源边界： - tests/data 只保存只读基准夹具。 - 所有生成文件统一写入 test_output。 - 程序化场景不额外创建静态资源夹具。
# - 格式内部测试可单独包含模块 src 目录。 - 业务模块仍只能使用公开 BeatMap 分派入口。
#
# 测试职责分组： - BpmNormalizationTest 固化 BPM 边界语义。 - IMDConsistencyTest 验证二进制区块与模型。 -
# OSUConsistencyTest 覆盖三个代表性 osu! 场景。 - MalodyConsistencyTest 覆盖普通与折线谱面。 -
# MalodyEdgeCaseTest 覆盖程序化边界组合。 - BoundNoteSoundTest 区分两类音频采样职责。 -
# MapConsistencyTest 验证原生 MMM 承接能力。 - MetadataCompatibilityTest 覆盖新旧元数据。 -
# BeatmapSpeedTransformTest 遍历共享格式资源。 - PackageFileTypesTest 校验打包扩展名规则。
#
# 每个 add_test 使用独立稳定名称，便于按场景筛选。 有输出参数的测试必须显式传入构建树路径。 新增测试继续使用
# mmm_add_test_executable 注册。

# 格式区块比较负责检查磁盘表示。

# 统一模型比较负责检查公共业务语义。

# 程序化探针用于覆盖罕见字段组合。

# 真实资源夹具用于覆盖生产文件解析。

# 每层失败都必须产生非零退出状态。

# 测试日志应明确标识失败所属层级。

# 纯规则测试不声明无用的资源路径。

# 内部格式头只向对应测试目标开放。

# 测试目标复用生产读写器而非测试替身。

# 新增输出文件时必须避免测试间名称冲突。

# MMM 静态库只编译具有独立实现单元的核心模型；各格式读写器以内部头文件形式 由 BeatMap 分派入口包含，避免把格式细节暴露为业务模块的公共链接目标。
add_library(
  MMM STATIC
  src/beatmap/BeatMap.cpp
  src/beatmap/BeatmapSpeedTransform.cpp
  # 时间线读取投影和输出字段由 Lua 与 MCP 共用，领域层无需编辑器依赖。
  src/editor/ChartTimeline.cpp
  # 物件路径与端点字段采用共用编码，Lua 和 MCP 均从同一份查询快照读取。
  src/editor/ChartRead.cpp
  # 两种自动化入口共享有理分拍坐标的参数约定。
  src/editor/ChartNoteTools.cpp
  src/note/Note.cpp
  src/note/Hold.cpp
  src/project/AudioResource.cpp
  # 项目持久化集中实例化 JSON，公开模型头只保留字段与 ADL 声明。
  src/project/Project.cpp
  src/project/ProjectSettings.cpp
  src/timing/Timing.cpp
  # 曲线领域算法共用于原生模型、编辑器和外部格式采样。
  src/timing/TimingInterpolation.cpp
  # 节拍自变量从红线积分反解采样时间，缓存只在低频编辑和载入准备。
  src/timing/TimingBeatAxis.cpp
  # 受限表达式编译与拟合只在编辑或载入执行，播放使用只读缓存。
  src/timing/TimingFunction.cpp
  src/timing/TimingFunctionFit.cpp
  # 可复用时间点组依据目标红线换算偏移，定义与 UI、ECS 身份分离。
  src/timing/TimingTemplate.cpp)

# 公共模型按值包含 Config 覆盖配置，持久化实现也调用其转换函数，必须显式 传播该依赖，不能借助上层 Logic 或 UI 的链接关系取得头文件与符号。
target_include_directories(MMM PUBLIC ${CMAKE_CURRENT_LIST_DIR}/include)
target_link_libraries(MMM PUBLIC Config Log Event 3rd_nlohmann_json)

# 传统 BMS 使用 CP932；Windows 使用系统 Win32 转换，POSIX 使用系统 Iconv。
# 这是平台文字编码接口，不从第三方源码自动构建缺失依赖。
if(NOT WIN32)
  find_package(Iconv REQUIRED)
  target_link_libraries(MMM PRIVATE Iconv::Iconv)
endif()

# 所有测试夹具都从源码目录只读加载，生成文件统一进入构建目录，禁止覆盖基准。
set(TEST_DATA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
set(TEST_OUTPUT_DIR "${CMAKE_BINARY_DIR}/test_output")
file(MAKE_DIRECTORY "${TEST_OUTPUT_DIR}")

# BPM 规范化测试覆盖有限越界值、无穷值和 NaN 回退语义。
mmm_add_test_executable(MMM BpmNormalizationTest tests/BpmNormalizationTest.cpp)
target_link_libraries(BpmNormalizationTest PRIVATE MMM Log)
mmm_register_test_case(NAME Test_BPM_Normalization COMMAND BpmNormalizationTest)

# IMD 测试同时覆盖二进制区块、统一模型和同名前缀资源发现。
mmm_add_test_executable(MMM IMDConsistencyTest tests/IMDConsistencyTest.cpp)
target_link_libraries(IMDConsistencyTest PRIVATE MMM Log)
target_include_directories(IMDConsistencyTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
mmm_register_test_case(
  NAME Test_IMD_Consistency COMMAND IMDConsistencyTest
  "${TEST_DATA_DIR}/[GeneralPolyline]Redemptione.imd"
  "${TEST_OUTPUT_DIR}/Redemptione_export.imd")

# osu! 使用三个代表性夹具覆盖普通谱面、效果 SV 与高密度 BPM/SV 组合。
mmm_add_test_executable(MMM OSUConsistencyTest tests/OSUConsistencyTest.cpp)
target_link_libraries(OSUConsistencyTest PRIVATE MMM Log)
target_include_directories(OSUConsistencyTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
mmm_register_test_case(
  NAME Test_OSU_Consistency_Scandal COMMAND OSUConsistencyTest
  "${TEST_DATA_DIR}/[General]Scandal.osu"
  "${TEST_OUTPUT_DIR}/Scandal_export.osu")
mmm_register_test_case(
  NAME Test_OSU_Consistency_ICanFly COMMAND OSUConsistencyTest
  "${TEST_DATA_DIR}/[Effect SV]I Can Fly In The Universe.osu"
  "${TEST_OUTPUT_DIR}/I_Can_Fly_export.osu")
mmm_register_test_case(
  NAME Test_OSU_Consistency_Mopemope COMMAND OSUConsistencyTest
  "${TEST_DATA_DIR}/[BPM SV(Giant)]Mopemope.osu"
  "${TEST_OUTPUT_DIR}/Mopemope_export.osu")

# Malody 使用普通谱面与折线谱面分别覆盖 JSON 分区和节点连续性。
mmm_add_test_executable(MMM MalodyConsistencyTest
                        tests/MalodyConsistencyTest.cpp)
target_link_libraries(MalodyConsistencyTest PRIVATE MMM Log)
target_include_directories(MalodyConsistencyTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
mmm_register_test_case(
  NAME Test_Malody_Consistency_Unsan COMMAND MalodyConsistencyTest
  "${TEST_DATA_DIR}/[General]Unsan-musho.mc"
  "${TEST_OUTPUT_DIR}/Unsan-musho_export.mc")
mmm_register_test_case(
  NAME Test_Malody_Consistency_Collision COMMAND MalodyConsistencyTest
  "${TEST_DATA_DIR}/[Polyline]Collision.mc"
  "${TEST_OUTPUT_DIR}/Collision_export.mc")

# Malody 边界测试通过程序化夹具覆盖损坏字段和罕见组合，不引入额外资源文件。
mmm_add_test_executable(MMM MalodyEdgeCaseTest tests/MalodyEdgeCaseTest.cpp)
target_link_libraries(MalodyEdgeCaseTest PRIVATE MMM Log)
target_include_directories(MalodyEdgeCaseTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# 预算夹具写入构建目录，大小超限测试不会修改源树谱面。
mmm_register_test_case(NAME Test_Malody_Edge_Case COMMAND MalodyEdgeCaseTest
                       "${TEST_OUTPUT_DIR}/malody_import_budget.mc")

# 密集函数 SV 的采样副本必须保留折线引用，不能把子长条和滑键重复写为顶层物件。 程序化 MMM 夹具只写构建目录，同时覆盖原生重开、文档输出与 MC
# 文件往返。
mmm_add_test_executable(MMM MalodyInterpolationPolylineTest
                        tests/MalodyInterpolationPolylineTest.cpp)
target_link_libraries(MalodyInterpolationPolylineTest PRIVATE MMM Log)
mmm_register_test_case(
  NAME MalodyInterpolationPolylineTest COMMAND MalodyInterpolationPolylineTest
  "${TEST_OUTPUT_DIR}/malody_interpolation_polyline")

# 首拍矩阵独立列出八类条件及零点有无绿线的预期，不复用生产判断公式。

# 正式 MC 写出与回读检查绝对时序，包含不同 BPM、长条两端和局部采样 offset。

# 纯协议测试仅依赖模型模块，真实音频编解码由 Logic 对应集成测试覆盖。

mmm_add_test_executable(MMM MalodyInitialTimingTest
                        tests/MalodyInitialTimingTest.cpp)
target_link_libraries(MalodyInitialTimingTest PRIVATE MMM Log)
mmm_register_test_case(
  NAME MalodyInitialTimingTest COMMAND MalodyInitialTimingTest
  "${TEST_OUTPUT_DIR}/malody_initial_timing")

# 跨格式绑定音效测试区分玩家命中采样和时间线自动采样，并写入独立输出目录。
mmm_add_test_executable(MMM BoundNoteSoundTest tests/BoundNoteSoundTest.cpp)
target_link_libraries(BoundNoteSoundTest PRIVATE MMM Log)
mmm_register_test_case(NAME Test_Bound_Note_Sound COMMAND BoundNoteSoundTest
                       "${TEST_OUTPUT_DIR}/bound_note_sound")

# 原生 MMM 往返测试从两种外部格式导入，验证公共模型能被规范 JSON 完整承接。
mmm_add_test_executable(MMM MapConsistencyTest tests/MapConsistencyTest.cpp)
target_link_libraries(MapConsistencyTest PRIVATE MMM Log)
target_include_directories(MapConsistencyTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
mmm_register_test_case(
  NAME Test_MMM_Consistency_Scandal COMMAND MapConsistencyTest
  "${TEST_DATA_DIR}/[General]Scandal.osu"
  "${TEST_OUTPUT_DIR}/Scandal_export.mmm")
mmm_register_test_case(
  NAME Test_MMM_Consistency_Collision COMMAND MapConsistencyTest
  "${TEST_DATA_DIR}/[Polyline]Collision.mc"
  "${TEST_OUTPUT_DIR}/Collision_export.mmm")

# 元数据兼容测试使用程序化谱面，覆盖 osu! 视频事件与 MMM 新旧格式往返， 因此不需要从 tests/data 增加仅服务字段组合的静态 JSON
# 夹具。
mmm_add_test_executable(MMM MetadataCompatibilityTest
                        tests/MetadataCompatibilityTest.cpp)
target_link_libraries(MetadataCompatibilityTest PRIVATE MMM Config Log)
mmm_register_test_case(
  NAME Test_Metadata_Compatibility COMMAND MetadataCompatibilityTest
  "${TEST_OUTPUT_DIR}/metadata_compatibility")

mmm_add_test_executable(MMM BeatmapSpeedTransformTest
                        tests/BeatmapSpeedTransformTest.cpp)
# 变速覆盖测试遍历共享资源目录，所有派生谱面与音频路径都写入 test_output。
target_link_libraries(BeatmapSpeedTransformTest PRIVATE MMM Log)
mmm_register_test_case(
  NAME Test_Beatmap_Speed_Transform COMMAND BeatmapSpeedTransformTest
  "${MMM_TEST_RESOURCE_DIR}/ma" "${TEST_OUTPUT_DIR}/speed_transform_coverage")

# 打包文件类型测试是纯规则测试，不读取或生成资源文件。
mmm_add_test_executable(MMM PackageFileTypesTest tests/PackageFileTypesTest.cpp)
target_link_libraries(PackageFileTypesTest PRIVATE MMM Log)
mmm_register_test_case(NAME Test_Package_File_Types COMMAND
                       PackageFileTypesTest)

# 数学函数测试覆盖符号语法、闭区间定义域、积分缓存、自由绘制拟合和原生保存。 输出只写构建树，测试不借助用户字体、窗口系统或第三方脚本执行环境。
# 函数测试只在传入的独立构建输出目录保存回环文件，不访问用户配置。
mmm_add_test_executable(MMM TimingFunctionTest tests/TimingFunctionTest.cpp)
target_link_libraries(TimingFunctionTest PRIVATE MMM Log)
mmm_register_test_case(NAME TimingFunctionTest COMMAND TimingFunctionTest
                       "${TEST_OUTPUT_DIR}/timing_function")

# 节拍轴定义和秒域定义共用 MMM target，测试必须链接生产映射实现。 使用独占输出目录避免原生往返与其他格式测试相互覆盖文件。
# 节拍轴测试覆盖实际分拍落点、渐变红线反解、原生保存与倍速语义。 所有写出文件使用测试独占的构建输出目录，不访问用户项目或静态夹具。
mmm_add_test_executable(MMM TimingBeatInterpolationTest
                        tests/TimingBeatInterpolationTest.cpp)
target_link_libraries(TimingBeatInterpolationTest PRIVATE MMM Log)
mmm_register_test_case(
  NAME TimingBeatInterpolationTest COMMAND TimingBeatInterpolationTest
  "${TEST_OUTPUT_DIR}/timing_beat_interpolation")

# 模板测试覆盖任意基准、负分拍、跨 BPM 反解和完整序列化。
mmm_add_test_executable(MMM TimingTemplateTest tests/TimingTemplateTest.cpp)
target_link_libraries(TimingTemplateTest PRIVATE MMM Log)
mmm_register_test_case(NAME TimingTemplateTest COMMAND TimingTemplateTest)

# BMS 暂停回归使用程序化资源，输出只放到构建目录。
mmm_add_test_executable(MMM BmsFormatTest tests/BmsFormatTest.cpp)
target_link_libraries(BmsFormatTest PRIVATE MMM Log Config)
mmm_register_test_case(NAME BmsFormatTest COMMAND BmsFormatTest
                       "${CMAKE_BINARY_DIR}/test_output/bms")
