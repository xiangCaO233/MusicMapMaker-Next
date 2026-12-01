# Modules/Game/CMakeLists.txt Game 聚合公共类型、底层图形、编辑逻辑、UI 和画布实现。 子模块顺序体现依赖层级：UI
# 可以消费 Graphic，但 Graphic 不得反向引用 UI。

# Common 提供跨子模块共享的轻量类型和服务契约。
add_subdirectory("Common")
# Graphic 封装窗口和 Vulkan 底层资源。
add_subdirectory("Graphic")
# Logic 管理会话、ECS 与编辑命令，不依赖高层 UI 绘制结构。
add_subdirectory("Logic")
# UI 通过抽象渲染回调消费 Graphic 与 Logic 服务。
add_subdirectory("UI")
# Canvas 实现具体编辑视口并复用前述基础模块。
add_subdirectory("Canvas")

# 聚合库只编译跨子模块应用服务和主循环，不重复收编子模块源码。
add_library(
  Game STATIC src/CanvasWorkspaceService.cpp src/EditorApplicationService.cpp
              src/GameLoop.cpp src/GlobDefs.cpp)

target_link_libraries(
  Game
  # PUBLIC 依赖构成 Game 对上层 Main 暴露的完整链接闭包。
  PUBLIC Log
         Runtime
         Common
         UI
         Canvas
         Graphic
         Logic
         Audio
         3rd_entt
         3rd_glm
         MMM
         Network
         NetworkCollaboration
  # 启动实现复用 Config 路径服务，公开 Game 头不依赖此服务。
  PRIVATE Config)

# 仅桌面应用启动授权的本机 MCP 实例；Lua 读取路径由 Logic 直接提供。
if(NOT ANDROID)
  # 运行时管理服务启停和连接凭据；Android 不装配 TCP 服务。
  target_sources(Game PRIVATE src/McpRuntime.cpp)
  target_link_libraries(Game PRIVATE BeatmapMcp 3rd_mbedtls)
endif()

# 平台专属系统库保持 PRIVATE 行为；此处 PUBLIC 仅延续现有静态链接闭包需求。
if(WIN32)
  # 宽字符参数由 Shell32 解析。仅编译该平台的适配实现，通用启动流程不包含系统头。 Windows CRT 单独选择 UTF-8
  # 字符代码页，避免把平台 locale 名称暴露给通用代码。
  target_sources(Game PRIVATE src/platform/StartupCommandLinePathWin32.cpp
                              src/platform/StartupLocaleWin32.cpp)
  target_link_libraries(Game PRIVATE shell32)
  # Windows 崩溃诊断路径使用 DbgHelp 符号解析 API。
  target_link_libraries(Game PUBLIC dbghelp)
else()
  # POSIX 参数已经使用原生字节，无需链接额外平台库。 POSIX 按运行库可用数据选择字符 locale，路径仍使用原生字节。
  target_sources(Game PRIVATE src/platform/StartupCommandLinePathPosix.cpp
                              src/platform/StartupLocalePosix.cpp)
endif()

# 公开 include 根仅暴露 Game 门面与应用服务头。
target_include_directories(Game PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(WIN32)
  # 此诊断用例仅依赖系统 API，使用已有 Foundation 测试程序，避免链接 Game 聚合库。
  mmm_add_test_executable(Common CrashDumpStatusTest
                          tests/CrashDumpStatusTest.cpp)
  target_include_directories(CrashDumpStatusTest
                             PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
  # DbgHelp 负责真实转储，Advapi32 为权限用例构造确定拒绝写入的 ACL。
  target_link_libraries(CrashDumpStatusTest PRIVATE dbghelp advapi32)
  # ACL 与转储只在构建目录临时建立，支持无交互原生 Windows 运行。
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/test_output")
  mmm_register_test_case(NAME CrashDumpStatusTest COMMAND CrashDumpStatusTest)
  # 不随开发机目录或用户配置变动，夹具仅使用这次构建的可写路径。
  set_tests_properties(
    CrashDumpStatusTest PROPERTIES WORKING_DIRECTORY
                                   "${CMAKE_BINARY_DIR}/test_output")
endif()
