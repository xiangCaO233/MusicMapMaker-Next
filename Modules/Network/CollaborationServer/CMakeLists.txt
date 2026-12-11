# 中心信令服务只维护房间目录并转发 WebRTC 协商消息，不承载协作数据。
add_library(NetworkCollaborationServer STATIC
            src/CollaborationSignalingServer.cpp)

# 公共头暴露可嵌入测试的信令服务类。
target_include_directories(NetworkCollaborationServer
                           PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
# libdatachannel 提供 WebSocket，JSON 承载信令帧，Log 记录连接诊断。
target_link_libraries(NetworkCollaborationServer PUBLIC 3rd_libdatachannel
                                                        3rd_nlohmann_json Log)

# 独立部署入口从 JSON 冷加载监听地址、TLS 证书、ICE 服务和可选账户设置。
add_executable(MusicMapMaker-Server src/main.cpp)
# 生成名变更仅作用于部署入口；信令库仍由已有房间和协议测试嵌入。

# 部署入口只依赖本子模块，不链接游戏客户端模块。
target_link_libraries(MusicMapMaker-Server PRIVATE NetworkCollaborationServer)

# 仅 Linux 部署构建启用账户功能，业务目标复用依赖层已经建立的 SQLite 和 curl。 未开启时不访问
# SQLite，信令协议和默认监听行为继续由同一目标提供。
if(MMM_SERVER_ACCOUNTS)
  # 账号功能当前只交付 Linux，避免其他系统选中不存在的服务端依赖包。
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "MMM_SERVER_ACCOUNTS requires the Linux server target")
  endif()
  # 套件还需要单独嵌入信令库；保持账户编译产物与信令测试的边界。 邮件和 SQLite 都是不传播到 Room 客户端的实现细节。
  add_library(
    NetworkServerAccounts STATIC
    src/AccountEndpoint.cpp src/ActivityStore.cpp src/RegistrationMailer.cpp
    src/GalleryEndpoint.cpp src/GalleryStore.cpp src/GalleryAssetStore.cpp)
  # 展览和账户分别持有数据库连接，两者的证书及 curl 生命周期由入口统一管理。
  target_link_libraries(
    NetworkServerAccounts PRIVATE 3rd_sqlite 3rd_curl 3rd_mbedtls
                                  3rd_nlohmann_json Log)
  # 账户配置存在时，未编入功能的服务器拒绝启动，避免悄悄忽略启用请求。 该宏只定义到进程入口，不传播到其他信令调用方。

  target_compile_definitions(MusicMapMaker-Server PRIVATE MMM_SERVER_ACCOUNTS)
  # 入口只在编入账户组件后调用其工厂，旧配置仍走纯信令模式。
  target_link_libraries(MusicMapMaker-Server PRIVATE NetworkServerAccounts)
  # 正式容器不探测测试解释器与证书工具，常规服务运行没有 Python 依赖。
  if(BUILD_TESTING)
    # 探针由本地 SMTP 集成夹具传入账户应答数据，不添加独立可执行文件。
    mmm_add_test_executable(CollaborationServer EditorActivityClientProbe
                            tests/EditorActivityClientProbe.cpp)
    target_link_libraries(EditorActivityClientProbe PRIVATE Network)
    # 使用真实二进制、临时证书和 SMTP 测试收件箱，测试机器无需配置实际发信凭据。
    find_package(Python3 QUIET COMPONENTS Interpreter)
    # 本地证书只在回归期间生成，容器镜像不需要 openssl 命令行工具。
    find_program(MMM_ACTIVITY_TEST_OPENSSL openssl)
    # 集成测试使用临时数据库和 TLS 证书，不使用生产数据库卷。
    if(Python3_Interpreter_FOUND AND MMM_ACTIVITY_TEST_OPENSSL)
      # 仅系统已提供可禁用代理的同步客户端时登记本地集成测试。
      execute_process(
        COMMAND
          "${Python3_EXECUTABLE}" -c
          "import inspect; from websockets.sync.client import connect; assert 'proxy' in inspect.signature(connect).parameters"
        RESULT_VARIABLE MMM_ACTIVITY_TEST_WEBSOCKETS
        OUTPUT_QUIET ERROR_QUIET)
      # 缺少夹具依赖时保留协作回归。可在具备依赖的环境手动运行脚本。
      if(MMM_ACTIVITY_TEST_WEBSOCKETS EQUAL 0)
        # 展览夹具复用同一个账户测试依赖，资源对象后端与客户端都在回环运行。 探针合并到测试套件并以固定入口名被 Python 调用。

        mmm_add_test_executable(CollaborationServer GalleryClientProbe
                                tests/GalleryClientProbe.cpp)
        # 探针直接链接生产客户端，分块协议只维护一份。
        target_link_libraries(GalleryClientProbe PRIVATE Network)
        # 真实资源 probe 合入网络套件，调用时以稳定的测试入口名区分。
        get_target_property(MMM_GALLERY_TEST_SUITE GalleryClientProbe
                            MMM_TEST_SUITE)
        # 仅当账户和展览编入真实服务时注册这项集成回归。
        add_test(
          NAME GalleryIntegrationTest
          COMMAND
            "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/gallery-integration.py"
            "$<TARGET_FILE:MusicMapMaker-Server>"
            "$<TARGET_FILE:${MMM_GALLERY_TEST_SUITE}>"
            "${CMAKE_BINARY_DIR}/test_output")
        # 文件落盘、对象回环和服务器重启均计入这一条回归的超时。
        set_tests_properties(GalleryIntegrationTest PROPERTIES TIMEOUT 90)

        # 周报集成测试维持原有证书、测试探针和独立账户服务路径。

        # 调用现有网络测试套件的探针，共用生产客户端 WSS 实现。
        get_target_property(MMM_ACTIVITY_TEST_SUITE EditorActivityClientProbe
                            MMM_TEST_SUITE)
        # 生成器表达式使脚本启动与当前 CTest 配置匹配的真实服务程序。
        add_test(
          NAME EditorActivityIntegrationTest
          COMMAND
            "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/editor-activity-integration.py"
            "$<TARGET_FILE:MusicMapMaker-Server>"
            "$<TARGET_FILE:${MMM_ACTIVITY_TEST_SUITE}>"
            "${MMM_ACTIVITY_TEST_OPENSSL}")
        # 限制夹具故障时的等待，不让服务或测试邮件阻塞其余任务。
        set_tests_properties(EditorActivityIntegrationTest PROPERTIES TIMEOUT
                                                                      90)
      endif()
    endif()
  endif()
endif()

# 覆盖房间注册、目录广播、访客配对和双向透明信令转发。
mmm_add_test_executable(CollaborationServer CollaborationSignalingServerTest
                        tests/CollaborationSignalingServerTest.cpp)
target_link_libraries(CollaborationSignalingServerTest
                      PRIVATE NetworkCollaborationServer)
# 服务端测试由 CTest 直接运行，无需外部信令服务进程。
mmm_register_test_case(NAME CollaborationSignalingServerTest COMMAND
                       CollaborationSignalingServerTest)
