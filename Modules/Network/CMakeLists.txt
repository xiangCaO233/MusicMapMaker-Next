# Network 主库负责启动资源同步和版本更新检查。
add_library(
  Network STATIC
  src/AssetSyncService.cpp
  src/AssetZipExtraction.cpp
  src/UpdateChecker.cpp
  src/CurlHandle.cpp
  src/DownloadRouting.cpp
  # 账户模块持有通用 WSS 同步收发，资料、统计和展览分别构造自己的请求。
  src/EditorActivityClient.cpp
  # 展览传输将文件 I/O 与账户 WebSocket 的握手复用分开。
  src/GalleryClient.cpp
  # 各平台共享摘要与容量规则，锁实现独立选择。
  src/GalleryAssetCache.cpp)

# 缓存写入竞争由操作系统管理，应用崩溃时不需要删除锁节点。
if(WIN32)
  target_sources(Network PRIVATE src/GalleryCacheLease_Win.cpp)
else()
  # POSIX 实现也用于 Android、iOS 和 macOS 沙盒各自的配置目录。
  target_sources(Network PRIVATE src/GalleryCacheLease_Posix.cpp)
endif()

# 联机写谱作为 Network 的内部子模块，统一承载信令、P2P 传输和房间协议。
add_subdirectory("Collaboration")

# MCP 适配器保留独立链接目标。仅编辑器装配本机工具服务，资源同步无需链接它。
add_subdirectory("Mcp")

# 公网协作目录与信令中继使用独立可执行文件，部署时不依赖游戏 UI。 APK 只携带客户端，手机启动时不创建服务端命令行进程。
# 此分支不裁掉编辑器已有的网络与房间客户端接口。 展览服务与账户服务共享服务端发布目标，移动端仅保留展览客户端。
if(NOT MMM_MOBILE)
  # 服务端独立处理展览存储和协作信令，工程本身的客户端目标不在此处分支。
  add_subdirectory("CollaborationServer")
endif()

# 对消费模块公开网络服务接口，不暴露 src 内部帮助器。 调用方获取展览会话与请求接口，连接应答交换仍保留在库的私有目录。
target_include_directories(Network PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

# 仅实现与更新器测试共享磁盘标记协议，不将更新器路径传播到 Network 消费者。 升级标记只服务于更新子模块，展览协议拥有独立的帧语义。
set(MMM_UPDATE_MARKER_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../Updater")
# Updater 的私有元数据不会成为展览调用方的间接包含目录。
target_include_directories(Network PRIVATE "${MMM_UPDATE_MARKER_INCLUDE}")

# curl、miniz、JSON 与项目基础模块构成公开同步接口依赖。
target_link_libraries(Network PUBLIC 3rd_curl 3rd_miniz 3rd_nlohmann_json
                                     Config Log Event)
# Runtime 负责内部任务调度；资产校验仅在实现中使用 mbedTLS 的分块摘要。 JSON 分片只在实现中调用 mbedTLS
# 处理二进制，不把编码库传播到视图头文件。
target_link_libraries(Network PRIVATE Runtime 3rd_mbedtls)
if(IOS)
  # iOS 通过 SDL 调用系统浏览器，更新器的桌面子进程入口不会编入应用。
  target_link_libraries(Network PRIVATE 3rd_sdl3)
endif()

if(WIN32)
  # 更新替换使用 Shell API；后台选路通过系统 Winsock 解析当前地址。 匿名展览缓存使用 DPAPI 将随机主密钥绑定到当前系统用户。
  target_link_libraries(
    Network
    PUBLIC shell32
    PRIVATE ws2_32 crypt32)
endif()

# 单元测试
mmm_add_test_executable(Network UpdateCheckerTest tests/UpdateCheckerTest.cpp)
if(WIN32 AND NOT MSVC)
  # MinGW 测试嵌入 UTF-8 manifest，避免系统路径按旧代码页解释。
  target_sources(UpdateCheckerTest PRIVATE tests/UpdateCheckerTest.rc)
endif()
target_link_libraries(UpdateCheckerTest PRIVATE Network Log)
target_include_directories(
  UpdateCheckerTest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
                            "${MMM_UPDATE_MARKER_INCLUDE}")

mmm_add_test_executable(Network AssetSyncServiceTest
                        tests/AssetSyncServiceTest.cpp)
# 资源同步测试直接检查 ZIP 产物，需要显式链接 miniz。
target_link_libraries(AssetSyncServiceTest PRIVATE Network Log 3rd_miniz)
target_include_directories(AssetSyncServiceTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# 两个目标均在 CTest 隔离配置环境中运行。
mmm_register_test_case(NAME UpdateCheckerTest COMMAND UpdateCheckerTest)
mmm_register_test_case(NAME AssetSyncServiceTest COMMAND AssetSyncServiceTest)

# 默认检查离线信任边界；设备验收可向同一用例显式传入证书文件和 HTTPS 地址。 不把外网或模拟器可用性作为桌面完整测试的前置条件。
mmm_add_test_executable(Network CurlTrustTest tests/CurlTrustTest.cpp)
target_link_libraries(CurlTrustTest PRIVATE Network Log)
mmm_register_test_case(NAME CurlTrustTest COMMAND CurlTrustTest)

# 共用生产下载器验证取消、文件身份、错误 Range 与中断续传。 入口进入既有 Network 套件，不增加独立测试程序数量。
# 输出路径由构建树传入，不能写入 tests/data。 单项入口可供 CTest 与人工公网验收复用。
mmm_add_test_executable(Network DownloadRoutingTest
                        tests/DownloadRoutingTest.cpp)
target_link_libraries(DownloadRoutingTest PRIVATE Network Log)
mmm_register_test_case(NAME DownloadRoutingTest COMMAND DownloadRoutingTest
                       "${CMAKE_BINARY_DIR}/test_output/download-routing")
# TLS 夹具只监听回环地址；证书和输出均生成于构建树，不访问公网。 Python 驱动已编译的生产下载器，不使用传输实现替身。 OpenSSL
# 只生成临时证书，不链接业务程序或进入安装包。 完整测试开关关闭时不探测这些可选工具。 缺少工具仍能显式运行离线契约测试。 Android
# 不在设备内启动桌面夹具，仍编译同一业务实现。 每个故障场景独立启动进程，避免选路缓存污染后续结果。
if(BUILD_TESTING AND NOT ANDROID)
  # 解释器仅用于桌面测试驱动，不传播为 Network 的公开依赖。
  find_package(Python3 QUIET COMPONENTS Interpreter)
  # 查找命令行证书工具，不改变项目预编译 OpenSSL 的选择。
  find_program(MMM_DOWNLOAD_TEST_OPENSSL openssl)
  # 需要两项工具均存在，才能注册完整本地 TLS 故障夹具。
  if(Python3_Interpreter_FOUND AND MMM_DOWNLOAD_TEST_OPENSSL)
    # 对象测试目标没有独立程序，必须传入所属套件的真实入口。
    get_target_property(MMM_DOWNLOAD_TEST_SUITE DownloadRoutingTest
                        MMM_TEST_SUITE)
    # 生成器表达式保留多配置构建的 Debug 与发布配置路径。
    add_test(
      NAME DownloadRoutingHttpsTest
      COMMAND
        "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/download-routing-https.py"
        "$<TARGET_FILE:${MMM_DOWNLOAD_TEST_SUITE}>"
        "${CMAKE_BINARY_DIR}/test_output/download-routing-https"
        "${MMM_DOWNLOAD_TEST_OPENSSL}")
    # 证书和结果与离线用例分目录，失败时可独立保留请求证据。
  endif()
  # 缺少工具不执行外网替代测试；离线入口仍可单独运行。
endif()

# 智能体使用单独的客户端目标，避免给服务端、更新器增加录音或订阅子进程依赖。 模型列表、流式事件和编辑器工具回调均在本机请求中完成，不启动回环监听。
if(NOT MMM_MOBILE)
  add_library(
    EditorAi STATIC
    src/ai/ApiProtocol.cpp
    src/ai/ApiProvider.cpp
    # 官方客户端的会话协议与 HTTPS 适配器分离，订阅令牌由客户端持有。
    src/ai/Subscription.cpp
    src/ai/SubscriptionClaude.cpp
    src/ai/SubscriptionProtocol.cpp)
  # 应用和离线测试共享网络初始化，子进程管道仅实现需要。
  target_link_libraries(
    EditorAi
    PUBLIC Network
    PRIVATE 3rd_sdl3)
  # 协议回归使用合成的服务端事件，不能读取开发者账号或执行计费请求。
  mmm_add_test_executable(Network AiApiTest tests/AiApiTest.cpp)
  target_link_libraries(AiApiTest PRIVATE EditorAi)
  mmm_register_test_case(NAME AiApiTest COMMAND AiApiTest)
  # 订阅适配独立覆盖会话确认、模型发现和工具调用边界。
  mmm_add_test_executable(Network AiSubscriptionTest
                          tests/AiSubscriptionTest.cpp)
  target_link_libraries(AiSubscriptionTest PRIVATE EditorAi)
  mmm_register_test_case(NAME AiSubscriptionTest COMMAND AiSubscriptionTest)
endif()
