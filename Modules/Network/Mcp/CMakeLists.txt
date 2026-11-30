# 谱面 MCP 协议目标独立于编辑器 UI 和传输。调用者通过当前授权范围提供快照， 协议测试不需要启动编辑器、访问用户目录或打开端口。
add_library(BeatmapMcp STATIC src/Protocol.cpp src/ToolRegistry.cpp)
# 编辑器接入只依赖 include/mcp 下的领域和协议契约。
target_include_directories(BeatmapMcp
                           PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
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
mmm_register_test_case(NAME BeatmapMcpProtocolTest COMMAND
                       BeatmapMcpProtocolTest)
