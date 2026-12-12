# Modules/Main/CMakeLists.txt 主程序目标按平台选择可执行文件外壳，业务源码与依赖集合保持一致。

# Android 复用 Main 启动与退出流程，只改变操作系统要求的原生入口类型。 SDLActivity 通过共享库符号寻找
# SDL_main，不能打包桌面 ELF 可执行文件。 Java 外壳不参与业务逻辑和帧循环。
if(ANDROID)
  # SDLActivity 加载原生共享入口，桌面仍使用下面原有 executable 分支。
  add_library(MusicMapMaker-Next SHARED src/main.cpp src/AndroidBootstrap.cpp)
  target_link_libraries(MusicMapMaker-Next PRIVATE 3rd_sdl3)
  set_target_properties(MusicMapMaker-Next PROPERTIES OUTPUT_NAME main)
  # JNI 入口来自主目标对象，静态依赖无需导出符号供其他共享模块替换。 隐藏归档导出也保证 AArch64 汇编对内部表的直接寻址可在共享库内绑定。
  target_link_options(MusicMapMaker-Next PRIVATE "-Wl,--exclude-libs,ALL")
elseif(IOS)
  # SDL 启动 UIKit 事件循环；模拟器与真机使用同一应用标识和资源布局。 系统中文字体在真机上可能无法以文件形式读取，冷启动用随包字体补齐字形。
  # iOS 应用束为扁平布局，CMake 将 Resources 中的字体与许可证复制到可执行文件旁。
  set(MMM_IOS_BOOTSTRAP_FONT
      "${CMAKE_SOURCE_DIR}/assets/skins/mmm-default/resources/font/NotoSansMonoCJKsc-Regular.otf"
  )
  set(MMM_IOS_BOOTSTRAP_FONT_LICENSE
      "${CMAKE_SOURCE_DIR}/packaging/ios/licenses/NotoSansCJK-OFL.txt")
  # 这里复用资源树中的原始 OpenType 文件。若 Git LFS 尚未下载字体，构建系统仍能复制
  # 指针文本，但真机冷启动会失去中文字形；在生成应用束前校验文件头以阻止这种产物。
  file(
    READ "${MMM_IOS_BOOTSTRAP_FONT}" MMM_IOS_BOOTSTRAP_FONT_MAGIC
    LIMIT 4
    HEX)
  if(NOT MMM_IOS_BOOTSTRAP_FONT_MAGIC STREQUAL "4f54544f")
    message(FATAL_ERROR "The iOS startup font is missing. Run git lfs pull.")
  endif()
  # 字体与其许可证跟随应用束签名。启动字体由本地可执行文件位置定位，因此资源名 保持上游文件名，在首次下载或损坏资源包恢复阶段也能使用。
  # 完整资源仍由启动同步恢复到用户沙盒；应用束只保存冷启动必需的字体， 运行时皮肤设定读取的还是普通资源目录，修改皮肤无需重新签署应用。
  set_source_files_properties(
    "${MMM_IOS_BOOTSTRAP_FONT}" "${MMM_IOS_BOOTSTRAP_FONT_LICENSE}"
    PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")

  # iOS 使用同一张不透明的母图，交由 actool 生成资源目录和设备所需的图标变体。 CMake 的 Ninja 生成器不会自动编译
  # xcassets，需按本次构建的 SDK 显式调用。 母图由 export_app_icons.py 从共用 SVG
  # 导出，构建应用时无需额外的图片工具。
  set(MMM_IOS_ASSET_CATALOG "${CMAKE_SOURCE_DIR}/packaging/ios/Assets.xcassets")

  # 脚本传入 SDK 的绝对路径，直接调用 CMake 时也可以使用 SDK 名。 两种写法只匹配模拟器字样，避免绑定 Xcode 的安装目录或 SDK
  # 版本号。
  string(TOLOWER "${CMAKE_OSX_SYSROOT}" MMM_IOS_SYSROOT_LOWER)
  set(MMM_IOS_ASSET_SDK iphoneos)
  if(MMM_IOS_SYSROOT_LOWER MATCHES "iphonesimulator")
    set(MMM_IOS_ASSET_SDK iphonesimulator)
  endif()
  set(MMM_IOS_ICON_OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/ios-icons")
  # 先编译到目标自己的构建目录，由 CMake 复制，不直接写入可能已经签名的应用束。 两个 PNG 是系统在 Info.plist
  # 中查找的主图标。Assets.car 同时保存其他尺寸和商店图标。 文件名需对应 iOS 模板的 CFBundleIconFiles，设备变体由
  # UIKit 按后缀选择。
  set(MMM_IOS_ICON_RESOURCES
      "${MMM_IOS_ICON_OUTPUT}/Assets.car"
      "${MMM_IOS_ICON_OUTPUT}/AppIcon60x60@2x.png"
      "${MMM_IOS_ICON_OUTPUT}/AppIcon76x76@2x~ipad.png")
  # 只依赖图标目录中的实际输入。产物留在构建树，由资源复制规则纳入应用束，再由外部签名。 actool 需要部分 plist 才能输出 AppIcon
  # 的元数据，验证时可与应用束模板核对。 部分 plist 不随应用分发，主 plist 仍由 CMake 写入版本、标识和部署下限。
  # 三个资源都声明为输出，缺失任一个变体都能触发重新编译。
  add_custom_command(
    OUTPUT ${MMM_IOS_ICON_RESOURCES}
    BYPRODUCTS "${MMM_IOS_ICON_OUTPUT}/AppIcon.plist"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${MMM_IOS_ICON_OUTPUT}"
    COMMAND
      xcrun --sdk "${MMM_IOS_ASSET_SDK}" actool --compile
      "${MMM_IOS_ICON_OUTPUT}" --platform "${MMM_IOS_ASSET_SDK}"
      --minimum-deployment-target "${CMAKE_OSX_DEPLOYMENT_TARGET}"
      --target-device iphone --target-device ipad --app-icon AppIcon
      --output-partial-info-plist "${MMM_IOS_ICON_OUTPUT}/AppIcon.plist"
      "${MMM_IOS_ASSET_CATALOG}"
    DEPENDS "${MMM_IOS_ASSET_CATALOG}/Contents.json"
            "${MMM_IOS_ASSET_CATALOG}/AppIcon.appiconset/Contents.json"
            "${MMM_IOS_ASSET_CATALOG}/AppIcon.appiconset/AppIcon.png"
    VERBATIM)
  # iOS 的 Resources 映射到扁平应用束的根目录，UIKit 在这里读取主图标。 SDK
  # 选择在生成时完成，真机与模拟器各用自己的编译目录与资源产物。
  set_source_files_properties(${MMM_IOS_ICON_RESOURCES}
                              PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
  # 资源列为目标输入，替换字体或图标母图后 Ninja 会更新应用束中的副本。
  add_executable(
    MusicMapMaker-Next MACOSX_BUNDLE
    src/main.cpp "${MMM_IOS_BOOTSTRAP_FONT}"
    "${MMM_IOS_BOOTSTRAP_FONT_LICENSE}" ${MMM_IOS_ICON_RESOURCES})
  # SDL 在 QuartzCore 视图上托管 Metal 图层，MoltenVK 需要 IOSurface 支持。 平台框架保持为应用私有依赖，避免把
  # iOS 窗口规则传播到业务模块。
  target_link_libraries(
    MusicMapMaker-Next PRIVATE 3rd_sdl3 "-framework Metal"
                               "-framework QuartzCore" "-framework IOSurface")
  # 固定 App ID 以匹配开发描述文件，构建配置切换不会另建一个数据容器。 应用版本沿用主项目；系统部署下限和支持方向由 iOS 的
  # Info.plist 模板声明。 CMake 的 Ninja 构建只产生应用束；安装前再针对模拟器或具体设备签名，
  # 因此配置阶段可在没有开发者证书的机器上验证整个编译链。
  set_target_properties(
    MusicMapMaker-Next
    PROPERTIES MACOSX_BUNDLE_GUI_IDENTIFIER "top.xiang233.musicmapmaker-next"
               MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
               MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
               MACOSX_BUNDLE_INFO_PLIST
               "${CMAKE_SOURCE_DIR}/packaging/ios/Info.plist.in")
elseif(APPLE)
  # macOS 使用标准 .app 应用束，供 CPack DragNDrop 生成可直接拖入 Applications 的 DMG。 图标作为
  # Resources 内容加入 Bundle，不能仅作为普通源文件链接。
  set(MMM_APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/src/logo.icns")
  # MACOSX_PACKAGE_LOCATION 必须在图标加入目标前设置，生成器才能复制到资源目录。
  set_source_files_properties("${MMM_APP_ICON}"
                              PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
  add_executable(MusicMapMaker-Next MACOSX_BUNDLE src/main.cpp
                                                  "${MMM_APP_ICON}")
  # 版本、标识和 Info.plist 模板集中写入目标属性，供开发构建与 CPack 共用。
  set_target_properties(
    MusicMapMaker-Next
    PROPERTIES MACOSX_BUNDLE_BUNDLE_NAME "MusicMapMaker-Next"
               MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
               MACOSX_BUNDLE_ICON_FILE "logo.icns"
               MACOSX_BUNDLE_GUI_IDENTIFIER "top.xiang233.musicmapmaker-next"
               MACOSX_BUNDLE_INFO_PLIST
               "${CMAKE_SOURCE_DIR}/cmake/MacOSBundleInfo.plist.in"
               MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}")
elseif(WIN32)
  # Windows 资源脚本为可执行文件嵌入应用图标。
  set(ICON_RESOURCE src/icon.rc)
  if(CMAKE_BUILD_TYPE STREQUAL Debug)
    # Debug 保留控制台窗口，便于直接观察启动阶段诊断日志。
    add_executable(MusicMapMaker-Next src/main.cpp ${ICON_RESOURCE})
  else()
    # 发布配置使用 WIN32 子系统，启动时不显示额外控制台窗口。
    add_executable(MusicMapMaker-Next WIN32 src/main.cpp ${ICON_RESOURCE})
  endif()
  if(MSVC)
    # 业务仍实现标准 main，显式入口让 GUI 子系统沿用同一跨平台启动函数。
    set_target_properties(MusicMapMaker-Next PROPERTIES LINK_FLAGS
                                                        "/ENTRY:mainCRTStartup")
  endif()
  # 所有平台分支必须最终创建同名目标，后续公共配置不再判断平台。
else()
  # Linux 使用普通可执行目标，图标由桌面集成包单独安装。
  add_executable(MusicMapMaker-Next src/main.cpp)
  # Wayland 不接受客户端窗口图标，桌面文件名必须匹配 GLFW_WAYLAND_APP_ID。 安装入口与 hicolor 图标同名，X11
  # 同时使用 StartupWMClass 匹配现有窗口类。
  include(GNUInstallDirs)
  # 应用入口进入标准 bin；不在配置或构建期间写入宿主桌面目录。
  install(TARGETS MusicMapMaker-Next
          RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  # SVG 是桌面环境的可缩放主图标，PNG 是不读取 SVG 的环境的兼容回退。 两种格式都由 logo.svg 母版生成，不根据系统主题烘焙不同背景。
  # 组件支持先暂存桌面资源验证，不要求安装主二进制或修改当前桌面设置。 使用相对 GNUInstallDirs 路径，保证用户级 prefix
  # 与打包暂存目录均可重定位。
  install(
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/logo.svg"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps"
    RENAME MusicMapMaker-Next.svg
    COMPONENT DesktopIntegration)
  # PNG 回退保留透明通道，避免桌面面板切换深浅主题后出现固定底色方块。
  install(
    FILES
      "${CMAKE_SOURCE_DIR}/assets/skins/mmm-default/resources/image/logo.png"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/512x512/apps"
    RENAME MusicMapMaker-Next.png
    COMPONENT DesktopIntegration)
  # 桌面注册只发生在显式 install，供发行包或用户级安装使用。
  install(
    FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/MusicMapMaker-Next.desktop"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/applications"
    COMPONENT DesktopIntegration)
endif()

# 本机显式构建应用目标时也先同步默认资源；关闭开关后目标不存在且不产生写入。

# 使用目标存在性判断可让所有关闭该选项的 CI 与交叉构建保持原依赖图。
if(TARGET SyncDefaultConfigAssets)
  # 依赖边只附着在显式应用构建上，不影响单独构建库和测试目标。
  add_dependencies(MusicMapMaker-Next SyncDefaultConfigAssets)
endif()

# GCC 调试信息提取 helper 会自行检查编译器和构建配置。
add_gcc_debug_extract(MusicMapMaker-Next)
# MinGW 与 MSVC 风格调试信息布局由公共 helper 按实际工具链选择。
add_mingw_clang_pdb(MusicMapMaker-Next)
# 真机 TestFlight 的崩溃诊断需要和最终可执行文件 UUID 一致的 dSYM。 Ninja 不会像 Xcode 的 Archive
# 一样自动收集符号，必须在下方 strip 前读取调试映射。
if(IOS
   AND MMM_IOS_ASSET_SDK STREQUAL "iphoneos"
   AND CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
  # ThinLTO 临时对象默认在链接退出时销毁，dsymutil 随后只能生成空的符号包。
  # 仅为真机发布目标保留链接中间文件，不能影响其他平台的链接器参数。
  if(NOT MMM_DISABLE_CLANG_LTO)
    # 使用目标私有路径，避免并行链接的其他应用覆盖同名中间对象。 路径不在应用束内，Xcode 导出时不会把对象文件当成待签名资源。
    target_link_options(
      MusicMapMaker-Next PRIVATE
      "LINKER:-object_path_lto,${CMAKE_CURRENT_BINARY_DIR}/ios-lto")
  endif()
  # 放在应用束外，避免调试信息随安装包分发。模拟器与无调试信息的设备构建不生成。 后处理命令按注册次序执行，后续调整 strip 时需同时核对这个顺序。
  add_custom_command(
    TARGET MusicMapMaker-Next
    POST_BUILD
    COMMAND xcrun dsymutil "$<TARGET_FILE:MusicMapMaker-Next>" -o
            "$<TARGET_BUNDLE_DIR:MusicMapMaker-Next>.dSYM"
    VERBATIM)
endif()
# 仅发布型配置剥离主二进制，外置符号仍由前述 helper 保存。
if(NOT ANDROID)
  # Android 的原始符号保留在原生构建树，APK 裁剪交给 Android 打包工具。
  add_strip_command_for_release(MusicMapMaker-Next)
endif()

# 仅显式开启编译耗时诊断时分析 trace，关闭时连旧 trace 的扫描排序也不执行。
if(MMM_ENABLE_BUILD_TIMING)
  # Python 不可用时跳过报告，不应阻止主程序配置与构建。
  find_package(Python3 QUIET)
  if(Python3_EXECUTABLE)
    # POST_BUILD 只读取构建目录中的 trace，不参与可执行文件内容生成。
    add_custom_command(
      TARGET MusicMapMaker-Next
      POST_BUILD
      COMMAND
        "${Python3_EXECUTABLE}"
        "${CMAKE_SOURCE_DIR}/scripts/analyze_build_times.py"
        "${CMAKE_BINARY_DIR}"
      COMMENT "Analyzing compile times (Top 10 slowest TUs)...")
  endif()
endif()

# 主程序和独立预览使用相同的窗口初始化、启动界面与 Shader。 保持源码私有，正式目标沿用各平台现有的编译和链接参数。
set(MMM_STARTUP_VIEW_SOURCES src/StartupProgressDialog.cpp
                             src/StartupLogoShader.cpp src/StartupWindow.cpp)
target_sources(
  MusicMapMaker-Next PRIVATE src/PGOProfiler.cpp src/PGOProfileCache.cpp
                             ${MMM_STARTUP_VIEW_SOURCES})
# 启动 Logo 与桌面图标使用同一份 SVG。构建期嵌入母版，以便首次同步前离线播放动画。

# 跟踪 SVG 源文件，增量构建也会更新启动遮罩。
set_property(
  DIRECTORY
  APPEND
  PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/logo.svg")
# 先读入原始文本，不能让 configure_file 对 SVG 中的字符执行变量替换。
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/logo.svg" MMM_STARTUP_LOGO_SVG)

# Android 源码构建与各桌面构建一样，必须先取得启动所需的 LFS 对象。 跳过 LFS 拉取时工作树只有指针；构建立即指出需要的对象，避免安装后没有
# Logo。
if(MMM_STARTUP_LOGO_SVG MATCHES "^version https://git-lfs")
  message(
    FATAL_ERROR
      "Missing startup logo SVG. Run git lfs pull --include=Modules/Main/src/logo.svg --exclude=''"
  )
endif()
# 模板用原始字符串保留曲线和透明度，无需专用的字节数组生成程序。

# 生成件放在构建树，不影响其他平台或工具链共用的源码目录。
configure_file(src/StartupLogoSvg.h.in
               "${CMAKE_CURRENT_BINARY_DIR}/generated/StartupLogoSvg.h" @ONLY)
# 私有头和生成的 SVG 文本只服务启动层，不构成安装接口。
target_include_directories(
  MusicMapMaker-Next PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated")

# 人工启动的桌面界面预览使用测试目录隔离配置，不登记为自动用例或安装目标。 Android 需由 SDLActivity
# 提供窗口，不能直接从独立桌面入口启动。
if(NOT MMM_MOBILE)
  # 目标始终可显式构建，包括关闭 BUILD_TESTING 的开发构建树。

  # 共用生成的 SVG 头以保持两个入口的启动画面一致。

  mmm_add_test_executable(
    Main StartupPagePreview STANDALONE tests/StartupPagePreview.cpp
    ${MMM_STARTUP_VIEW_SOURCES})
  target_include_directories(
    StartupPagePreview PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/generated")
  # 直接链接真实的渲染器和按钮反馈入口；模拟进度无需进入 GameLoop。
  target_link_libraries(StartupPagePreview PRIVATE Graphic UI Network
                                                   3rd_lunasvg)
  if(COMMAND prebuilt_copy_runtime_files)
    # 与主程序相同，使用 shared 预编译库时把运行库复制到预览程序目录。
    prebuilt_copy_runtime_files(StartupPagePreview)
  endif()
endif()

# 缓存回归只依赖文件系统，复用 Common 基础测试套件，不新增独立程序。 独立目录和小容量夹具验证边界，禁止触及用户真实临时缓存。
mmm_add_test_executable(Common PGOProfileCacheTest
                        tests/PGOProfileCacheTest.cpp src/PGOProfileCache.cpp)
target_include_directories(PGOProfileCacheTest PRIVATE include)
# 只链接日志以输出断言；容量算法不依赖图形、上传库或真实应用单例。
target_link_libraries(PGOProfileCacheTest PRIVATE Log)
# 输出固定在构建树，测试入口另建唯一子目录以隔离重复运行。
mmm_register_test_case(NAME PGOProfileCacheTest COMMAND PGOProfileCacheTest
                       "${CMAKE_BINARY_DIR}/test_output/PGOProfileCacheTest")

# 主程序是依赖汇聚点；各业务模块之间仍按自身公开 target 传播依赖。 Runtime 必须保留在链接集合中，为启动同步和退出 PGO
# 上传提供共享线程池。 显式链接 LunaSVG，启动层在默认皮肤与业务 UI 加载之前就能解析 SVG。
target_link_libraries(
  MusicMapMaker-Next
  PRIVATE Log
          Config
          Audio
          Game
          Network
          NetworkCollaboration
          Runtime
          3rd_lunasvg)

# 平台运行库复制和 Bundle 修整均在链接依赖完整后执行。

# shared 预编译依赖复制到主程序输出目录，便于直接运行和 ldd/dumpbin 诊断完整动态链路。
if(COMMAND prebuilt_copy_runtime_files)
  # helper 仅在预编译依赖入口定义时存在，源码依赖构建无需复制运行库。
  prebuilt_copy_runtime_files(MusicMapMaker-Next)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  # macOS 开发应用束沿用发布包的 Vulkan 布局和签名。iOS 构建静态 MoltenVK，不解析桌面的动态 ICD 规则。
  include("${CMAKE_SOURCE_DIR}/cmake/macos-development-bundle.cmake")
endif()

if(ANDROID)
  # 记录真实目标路径，打包脚本不根据目录或后缀猜测 SDL3 产物。
  file(
    GENERATE
    OUTPUT "${CMAKE_BINARY_DIR}/android-runtime-libraries.txt"
    CONTENT "$<TARGET_FILE:MusicMapMaker-Next>\n$<TARGET_FILE:SDL3::SDL3>\n")
endif()
