# 谱面 MCP 协议目标独立于编辑器 UI 和传输。调用者通过当前授权范围提供快照， 协议测试不需要启动编辑器、访问用户目录或打开端口。
# 桌面与协议测试共用工具装配。各工具单独编译，只有实例装配知道默认工具集合。
add_library(
  BeatmapMcp STATIC
  src/Protocol.cpp
  # 基类仅处理通用工具契约；注册表可独立于谱面类型构建。
  src/Tool.cpp
  src/ToolRegistry.cpp
  # 默认工具由私有装配入口提供，应用和测试不依赖具体类型声明。
  src/tools/BeatmapTools.cpp
  # 上下文字段由两个谱面工具共用，避免输出形状出现漂移。
  src/tools/ChartContextJson.cpp
  src/tools/ChartContextTool.cpp
  src/tools/ChartQueryTool.cpp
  # 时间线和目录分别拥有数据取得方式，不加入分页工具的依赖。
  src/tools/ChartTimelineTool.cpp
  # 共用谱面写入和节拍定位适配器，仅在宿主提供能力时登记。
  src/tools/ChartNoteTool.cpp
  # 创建是独立写工具，由宿主显式注入。
  src/tools/ChartCreateTool.cpp
  src/tools/ProjectChartsTool.cpp
  # 各媒体工具拥有独立发现契约，复用 MCP 二进制内容输出适配。
  src/tools/ProjectMediaTool.cpp
  src/tools/ProjectResourcesTool.cpp
  src/tools/ChartSettingsTool.cpp
  src/tools/AudioStemsTool.cpp
  src/tools/AudioSliceTool.cpp
  src/tools/ChartLongImageTool.cpp
  # 声部目录、任务提交和独立轮询由各自的工具实例提供。
  src/tools/StemAutomationTools.cpp
  # 根和子声部共用缓存发现与切换接口。
  src/tools/StemCacheTool.cpp)
# 编辑器接入只依赖 include/mcp 下的领域和协议契约。
target_include_directories(BeatmapMcp
                           PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
# 工具实现只在适配器内部共享基类头，外部消费者只看到公开服务和协议声明。
target_include_directories(BeatmapMcp PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
# 公共接口只见 JSON 前置声明，具体序列化由实现和测试各自引入。
target_link_libraries(BeatmapMcp PUBLIC 3rd_nlohmann_json MMM)

# 桌面实例接入独立的 TCP 监听和 HTTP/SSE 编码器，协议测试不需要启动监听。
if(NOT ANDROID)
  # 平台适配目标不影响协议核心在 Android 的可编译性。
  target_sources(BeatmapMcp PRIVATE src/LoopbackServer.cpp
                                    src/HttpResponseStream.cpp)
  # Winsock 仅由监听实现使用，业务工具和 Lua 无需包含平台套接字头。
  if(WIN32)
    target_link_libraries(BeatmapMcp PRIVATE ws2_32)
  endif()
endif()

# 协议用例沿用 Network 套件的分派器，避免为小型模块增加完整测试程序。 单个用例仍可用 CTest 的名称筛选，且不需要网络环境。
mmm_add_test_executable(Network BeatmapMcpProtocolTest tests/ProtocolTest.cpp)
target_link_libraries(BeatmapMcpProtocolTest PRIVATE BeatmapMcp)
# 协议用例通过生产工具装配构造目录；私有工具头只对此测试开放。
target_include_directories(BeatmapMcpProtocolTest
                           PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
mmm_register_test_case(NAME BeatmapMcpProtocolTest COMMAND
                       BeatmapMcpProtocolTest)
