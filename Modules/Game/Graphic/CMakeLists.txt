# Modules/Game/Graphic/CMakeLists.txt

# Graphic 目标封装窗口、Vulkan/ImGui 后端、主题与软件光标。上层模块只通过 include/
# 中的公开接口访问这些能力，不应直接编译本目录实现文件。

# Vulkan loader 和头文件属于图形模块的硬依赖，配置阶段缺失时立即失败，避免把 不完整目标传播给后续业务模块。
find_package(Vulkan REQUIRED)

# 同时验证独立前向声明和完整 SDK 优先的包含顺序，禁止依赖新 SDK 的模块导出宏。 测试仅检查类型，不需要窗口、Vulkan
# 设备或图形模块的运行时初始化。
mmm_add_test_executable(
  Graphic VulkanHandleFwdTest tests/VulkanHandleFwdTest.cpp
  tests/VulkanHandleFwdCompleteFirst.cpp)
target_include_directories(VulkanHandleFwdTest
                           PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(VulkanHandleFwdTest PRIVATE Vulkan::Vulkan)
mmm_register_test_case(NAME VulkanHandleFwdTest COMMAND VulkanHandleFwdTest)

# Font 独立维护系统字体解析与 ASCII 栅格化，并以 Font 目标提供给 Graphic。
add_subdirectory("Font")

# 主静态库按职责列出窗口后端、上下文、内存、离屏渲染和主题实现。显式源文件清单 让平台无关编译单元保持可审查；macOS Objective-C++
# 文件在下方条件分支追加。
#
# Windows 与 X11 适配实现保留在通用清单中，因为源文件会在原生 API 未启用时 编译平台后备分支。Apple 实现要求
# Objective-C++ 编译器，必须只在 APPLE 分支 通过 target_sources 追加，不能进入其他平台的源文件集合。
add_library(
  Graphic STATIC
  # GLFW 生命周期、原生窗口及 Linux/Windows 窗框适配。
  # Vulkan instance、device、诊断和 ImGui 后端初始化。
  src/imguivk/context/VKContext.cpp
  src/imguivk/context/VKContextDiagnostics.cpp
  src/imguivk/context/VKContextDevice.cpp
  src/imguivk/context/VKContextDebugFeats.cpp
  src/imguivk/context/VKContextInfos.cpp
  src/imguivk/context/VKContextImguiImpl.cpp
  # 表情文本在当前图集放置独立字图，复用既有纹理生命周期。
  src/imguivk/EmojiText.cpp
  # GPU 缓冲、离屏目标与固定渲染对象。
  src/imguivk/mem/VKMemBuffer.cpp
  src/imguivk/VKOffScreenRenderer.cpp
  src/imguivk/VKOffScreenRendererRess.cpp
  src/imguivk/VKRenderPass.cpp
  src/imguivk/VKRenderPipeline.cpp
  # 主帧调度、交换链、着色器与纹理资源。
  src/imguivk/VKRenderer.cpp
  src/imguivk/VKRendererRender.cpp
  src/imguivk/VKRendererRess.cpp
  src/imguivk/VKShader.cpp
  src/imguivk/VKSwapchain.cpp
  src/imguivk/VKTexture.cpp
  src/imguivk/VKTextureAtlas.cpp
  # 主题注册、系统外观和软件光标。
  src/theme/ImGuiTheme.cpp
  src/theme/ImGuiThemeRegistry.cpp
  src/system/SystemTheme.cpp
  src/CursorManager.cpp
  # 原始触点快照不引用平台 SDK，桌面回归与安卓事件泵共用同一纯值实现。
  src/mobile/MobileTouchInput.cpp
  # 键盘几何只发布完整值快照，不向 Graphic 引入业务 UI。
  src/mobile/MobileKeyboard.cpp)

# 验证层只影响图形模块的 instance 初始化，不传播为上层模块的编译接口。 关闭时不定义宏，使默认构建跳过 layer 查询与 Debug Utils
# messenger。
if(MMM_ENABLE_VULKAN_VALIDATION_LAYERS)
  target_compile_definitions(Graphic
                             PRIVATE MMM_ENABLE_VULKAN_VALIDATION_LAYERS)
endif()

# include/ 构成模块公共 API；使用 Graphic 的目标需要继承该搜索路径。
target_include_directories(Graphic PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# 这些库均出现在公开头或构成 Graphic 对外行为，因此使用 PUBLIC 传播与源码构建 一致的链接闭包。业务目标无需感知依赖来自源码还是预编译包。
#
# 依赖名称必须与各 Find 模块或源码构建导出的 target 保持一致。新增依赖不能在 此处拼接 prebuilts 路径，SOURCES_BUILD
# 会在模块配置前选择唯一依赖来源。
target_link_libraries(
  Graphic
  PUBLIC Log
         Font
         Event
         Config
         Common
         Runtime
         3rd_glm
         3rd_imgui
         3rd_implot
         3rd_clay
         3rd_stb
         3rd_lunasvg
         3rd_sol2
         luajit::luajit
         Vulkan::Vulkan)

if(WIN32)
  # Win32 窗框使用 DWM 与通用控件 API，注册表主题探测使用 Advapi32。 Shell32
  # 提供更新后首次启动的图标缓存失效通知，避免要求用户重启 Explorer。
  target_link_libraries(Graphic PRIVATE dwmapi comctl32 advapi32 shell32)
  # 用真实的 GLFW 隐藏窗口和 HWND 命中测试覆盖注销后的在途事件。 测试只在 Windows 创建窗口，不初始化 Vulkan 或 OpenGL
  # 渲染设备。
  mmm_add_test_executable(Graphic Win32DragAreaLifetimeTest
                          tests/Win32DragAreaLifetimeTest.cpp)
  target_link_libraries(Win32DragAreaLifetimeTest PRIVATE Graphic)
  mmm_register_test_case(NAME Win32DragAreaLifetimeTest COMMAND
                         Win32DragAreaLifetimeTest)
endif()

# 表情输入经过 ImGui 的原始事件队列与文本回调，在纯内存上下文验证光标和选区。 测试不访问桌面剪贴板，也不要求宿主机提供彩色表情字体或 Vulkan
# 设备。
mmm_add_test_executable(Graphic EmojiTextInputTest tests/EmojiTextInputTest.cpp)
target_link_libraries(EmojiTextInputTest PRIVATE Graphic 3rd_imgui)
mmm_register_test_case(NAME EmojiTextInputTest COMMAND EmojiTextInputTest)

# 主题插件测试覆盖 Lua 解析、内置主题继承以及重载时清除旧实例。 mmm_add_test_executable
# 统一测试二进制位置并注入隔离配置根，避免测试读取或保存 用户的个人配置。
#
# 命令把可写输出目录与只读示例插件分开传入；新增生成物必须继续写入 build， 不能落到 docs/plugin/examples 或其他源码资源目录。
mmm_add_test_executable(Graphic ThemePluginLoaderTest
                        tests/ThemePluginLoaderTest.cpp)
# 测试进程链接真实 Graphic 目标，以覆盖与应用相同的 Lua 和主题注册实现。
target_link_libraries(ThemePluginLoaderTest PRIVATE Graphic)
# CTest 参数顺序属于测试入口契约，调整夹具路径时必须同步测试 main 的解析顺序。
mmm_register_test_case(
  NAME
  ThemePluginLoaderTest
  COMMAND
  ThemePluginLoaderTest
  "${CMAKE_BINARY_DIR}/test_output/theme_plugins"
  "${CMAKE_SOURCE_DIR}/docs/plugin/examples/theme-example.lua"
  "${CMAKE_SOURCE_DIR}/docs/plugin/examples/ivm.lua")

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  # Cocoa 窗框和系统主题查询需要 Objective-C++；这些源不能进入其他平台编译器。
  target_sources(
    Graphic
    PRIVATE src/glfw/adapters/MacOSWindowAdapter.mm
            src/glfw/adapters/MacOSWindowUtils.mm
            src/system/SystemThemeMacOS.mm)
  # AppKit 只服务本目标的原生窗口实现，不作为 Graphic 公共链接接口传播。
  target_link_libraries(Graphic PRIVATE "-framework AppKit")
  # 原生 mouse-down/up 通过 AppKit 派发，覆盖快速移动后关闭浮窗及 Dock 节点。
  # 测试不请求辅助功能授权，不向其他应用发送输入，也不需要 Vulkan 渲染设备。
  mmm_add_test_executable(Graphic MacOSMouseInputTest
                          tests/MacOSMouseInputTest.mm)
  # 包装器默认扩展名为 cpp；本例包含原生事件语法，必须保留 Objective-C++。
  set_source_files_properties(
    "${CMAKE_CURRENT_BINARY_DIR}/MacOSMouseInputTest_TestEntry.cpp"
    PROPERTIES LANGUAGE OBJCXX)
  target_link_libraries(MacOSMouseInputTest PRIVATE Graphic "-framework AppKit")
  mmm_register_test_case(NAME MacOSMouseInputTest COMMAND MacOSMouseInputTest)
endif()

if(UNIX
   AND NOT APPLE
   AND NOT ANDROID)
  # XDG Settings Portal 通过 GIO 提供跨 GNOME、KDE 与 Wayland/X11 的统一亮暗主题通知。 GIO 是
  # Linux 系统主题能力的必需后端，使用导入目标保留 pkg-config 给出的编译 与链接参数，避免手工拆分后遗漏线程或传递依赖。
  # MMM_ENABLE_XDG_PORTAL_THEME 只选择 Graphic 内部实现，不应作为使用者可见的 功能宏传播到上层业务目标。
  find_package(PkgConfig REQUIRED)
  # gio-2.0 导入目标集中携带 include、编译选项和链接库，避免目录级全局污染。
  pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
  # 平台能力宏和 GIO 链接均保持 PRIVATE，公共头不暴露任何 GObject 类型。
  target_compile_definitions(Graphic PRIVATE MMM_ENABLE_XDG_PORTAL_THEME)
  target_link_libraries(Graphic PRIVATE PkgConfig::GIO)

  # GLFW 已管理窗口的显示连接，图形模块只需要额外的客户端协议绑定。
  #
  # X11 环境不强制安装 Wayland 开发包。检测决定是否编译自绘窗框和输入法支持， 实际使用的桌面后端仍由 GLFW 在创建窗口时选择。
  pkg_check_modules(WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
  # 协议包只提供数据文件。通过 pkg-config 定位安装前缀，兼容非标准目录。
  pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
  # 扫描器在构建机执行，不是应用运行时依赖。
  find_program(WAYLAND_SCANNER wayland-scanner)
  # v3 与旧版协议的焦点和提交模型不同，不能用 v1 或 v2 的 XML 替代。
  set(IME_XML
      "${WAYLAND_PROTOCOLS_DIR}/unstable/text-input/text-input-unstable-v3.xml")
  # 窗框只需 xdg-shell 的内联请求，顶层对象及其协议描述仍由 GLFW 管理。
  set(XDG_SHELL_XML "${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml")
  # 指针按钮采用 Linux 的 evdev 编码，其他 Unix 平台不编译该实现。
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux"
     AND WAYLAND_CLIENT_FOUND
     AND WAYLAND_SCANNER
     AND EXISTS "${IME_XML}"
     AND EXISTS "${XDG_SHELL_XML}")
    # 头文件和私有协议描述必须来自同一版本，否则事件表布局可能不一致。 生成文件放在当前构建树，避免不同平台或配置相互覆盖。
    set(IME_PREFIX "${CMAKE_CURRENT_BINARY_DIR}/mmm-text-input-v3")
    # private-code 避免将协议符号导出到同进程中的其他 Wayland 客户端。 XML 更新时同步重建两个输出，不要求手动清理构建目录。
    add_custom_command(
      OUTPUT "${IME_PREFIX}.h" "${IME_PREFIX}.c"
      COMMAND "${WAYLAND_SCANNER}" client-header "${IME_XML}" "${IME_PREFIX}.h"
      COMMAND "${WAYLAND_SCANNER}" private-code "${IME_XML}" "${IME_PREFIX}.c"
      DEPENDS "${IME_XML}"
      VERBATIM)
    # 只生成客户端声明，避免在最终程序中重复定义 GLFW 的 xdg-shell 对象。
    set(XDG_SHELL_HEADER "${CMAKE_CURRENT_BINARY_DIR}/mmm-xdg-shell.h")
    add_custom_command(
      OUTPUT "${XDG_SHELL_HEADER}"
      COMMAND "${WAYLAND_SCANNER}" client-header "${XDG_SHELL_XML}"
              "${XDG_SHELL_HEADER}"
      DEPENDS "${XDG_SHELL_XML}"
      VERBATIM)
    # 协议实现与头文件仅在图形模块内部使用，不向 UI 传播构建依赖。 显式列出生成的头文件，让并行构建先完成扫描，再编译监听器。
    target_sources(
      Graphic
      PRIVATE src/glfw/adapters/WaylandWindowAdapter.cpp "${XDG_SHELL_HEADER}"
              src/glfw/WaylandTextInput.cpp "${IME_PREFIX}.c" "${IME_PREFIX}.h")
    # 生成的头文件与其他使用 xdg-shell 的目标隔离，避免同名声明泄漏。
    target_include_directories(Graphic PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    # GLFW 动态加载的协议库不能为适配器提供直接链接符号。
    target_link_libraries(Graphic PRIVATE PkgConfig::WAYLAND_CLIENT)
    # 宏仅控制实现文件中的工厂调用，不得影响公开窗口类的内存布局。
    target_compile_definitions(Graphic PRIVATE MMM_ENABLE_WAYLAND_CLIENT)

  else()
    # 普通构建兼容不具备协议生成工具的 X11 开发机。
    message(STATUS "缺少 Wayland 客户端开发包、协议或扫描器，使用标准窗框和 GLFW 字符输入")
  endif()

  # X11 仅增强无边框窗口的移动、缩放与形状裁剪；Wayland-only 环境仍可构建并 使用基础 GLFW 窗口，因此这里保持可选查找。 未找到
  # X11 时不定义适配宏，X11WindowAdapter 会编译为 GLFW 后备实现。
  find_package(X11)
  if(X11_FOUND)
    # 宏把原生交互代码限制在已确认头文件和库可用的构建中。
    target_compile_definitions(Graphic PRIVATE MMM_ENABLE_X11_FRAME_INTERACTION)
    target_include_directories(Graphic PRIVATE ${X11_INCLUDE_DIR})
    target_link_libraries(Graphic PRIVATE ${X11_LIBRARIES})
    if(X11_Xext_FOUND)
      # Shape 扩展单独控制圆角裁剪；基础 X11 窗框交互不依赖该可选库。
      target_compile_definitions(Graphic PRIVATE MMM_ENABLE_X11_FRAME_SHAPE)
      target_link_libraries(Graphic PRIVATE ${X11_Xext_LIB})
    endif()
  endif()
endif()

# 窗口系统只在这一边界选择，业务模块继续消费 NativeWindow 与 Graphic。 窗口与平台 ImGui
# 后端必须成对选择，不能让一个进程同时处理两套输入回调。 业务渲染和 Vulkan 资源封装共用原有实现，平台分支只替换窗口边界。 桌面的 frame
# adapter、光标和窗口扩展不进入 APK。
if(MMM_MOBILE)
  # Android 新版系统中文字体采用 CFF2，启动阶段不能依赖尚未下载的皮肤字体。 仅将上游 FreeType loader 编入 Android
  # Graphic，不改第三方源码或桌面预编译包。
  set(MMM_ANDROID_IMGUI_FREETYPE_SOURCE
      "${CMAKE_SOURCE_DIR}/3rdpty/sources/imgui/misc/freetype/imgui_freetype.cpp"
  )
  target_sources(Graphic PRIVATE "${MMM_ANDROID_IMGUI_FREETYPE_SOURCE}")
  # 宏只用于这个可选上游实现；启动字体显式选 loader，正式界面继续原策略。
  set_source_files_properties(
    "${MMM_ANDROID_IMGUI_FREETYPE_SOURCE}"
    PROPERTIES COMPILE_DEFINITIONS IMGUI_ENABLE_FREETYPE
               COMPILE_OPTIONS
               "-fno-profile-instr-generate;-fno-profile-instr-use")
  # 可选上游文件虽然归入业务 Graphic 目标，也不属于本项目 PGO 覆盖范围。 源文件级禁用排在目标选项之后，确保采集和消费样本都只作用于业务实现。
  target_link_libraries(Graphic PRIVATE freetype::freetype)
  target_sources(Graphic PRIVATE src/sdl/MobileNativeWindow.cpp
                                 src/sdl/VKContextSDL.cpp)
  target_link_libraries(Graphic PUBLIC 3rd_sdl3)
else()
  target_sources(
    Graphic
    PRIVATE src/glfw/GLFWCallback.cpp
            src/glfw/NativeWindow.cpp
            src/glfw/adapters/Win32WindowAdapter.cpp
            src/glfw/adapters/X11WindowAdapter.cpp
            src/imguivk/context/VKContextGLFW.cpp)
  target_link_libraries(Graphic PUBLIC 3rd_glfw)
endif()

# 多触点跟踪只消费内存事件，不要求设备、窗口或 GPU。 测试复用生产目标的快照实现，不能另写只用于通过断言的触点跟踪器。
# 覆盖快速多指轻点、稳定身份、取消与容量上限，防止退化成单指误编辑。
mmm_add_test_executable(Graphic MobileTouchInputTest
                        tests/MobileTouchInputTest.cpp)
target_link_libraries(MobileTouchInputTest PRIVATE Graphic Log)
mmm_register_test_case(NAME MobileTouchInputTest COMMAND MobileTouchInputTest)
