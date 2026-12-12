# Modules/Config/CMakeLists.txt Config 集中维护无需图形上下文即可加载的持久化配置、皮肤和翻译服务。
# 源文件显式列出，新增配置实现时必须同时确认其序列化与测试覆盖归属。 本文件同时集中注册模块测试，便于审查每类配置的兼容性覆盖。

# 模块保持静态库边界，供主程序和轻量测试复用同一套配置实现。 路径转换同时被 Log 与 Config 使用，独立目标禁止反向依赖日志或配置单例。
# 头文件路径保持兼容；平台 SDK 仅在实现中出现，避免向所有使用者传播宏。
add_library(Utf8Path STATIC src/Utf8Path.cpp)
target_include_directories(Utf8Path
                           PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_library(
  Config STATIC
  src/skin/SkinLoader.cpp
  src/skin/SkinPackageService.cpp
  src/skin/TranslationResourceMigration.cpp
  src/skin/translation/Translation.cpp
  src/AppPaths.cpp
  src/AppConfig.cpp
  # 移动外壳标量单独序列化，禁止把像素坐标和平台停靠树写入项目快照。
  src/MobileWorkspaceSettings.cpp
  # 配置快照使用单槽后台写入队列，连续布局编辑不等待磁盘。
  src/ConfigSnapshotWriter.cpp
  # 同卷、独占暂存供配置、谱面和资产的低频发布路径复用。
  src/StagedFile.cpp
  src/AudioPresets.cpp
  # 布局预设独立于项目快照，文件读写与结构校验集中在配置层。
  src/LayoutPresets.cpp
  src/CreatorIdentity.cpp
  src/EditorSettingTypes.cpp
  # 平台默认策略仅在实现中选择，不能向公开配置或 UI 传播条件宏。
  src/EditorPlatformDefaults.cpp
  # 插值工具偏好仅保存源文本和标量，保持 Config 不依赖谱面模型。
  src/TimingInterpolationPreferences.cpp
  src/FontPreferenceValidator.cpp
  src/ColorPaletteFile.cpp
  src/VisualConfig.cpp)
# 所有实现保持在同一目标内，防止测试与主程序链接出不同配置行为。

# 公开 include 根只暴露稳定配置接口，src 下的加载细节不得成为传递依赖。
target_include_directories(Config PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

# 手机测试包可能先于公开资源发布。只嵌入社交界面所需的两份小型缺省词表， 不将整个资源包写入应用，也不改动用户目录里已安装的语言文件。
if(MMM_MOBILE)
  foreach(lang IN ITEMS zh_cn en_us)
    set(dictionary "${CMAKE_SOURCE_DIR}/assets/translations/${lang}.lua")
    # 译文变化时重新生成，增量编译不能继续沿用上一次的按钮文案。
    set_property(
      DIRECTORY
      APPEND
      PROPERTY CMAKE_CONFIGURE_DEPENDS "${dictionary}")
    # 公开主页可从关注、消息和展览进入，因此同时补齐它的字段。 账号表单仍由已发布的语言文件提供，避免意外扩大皮肤可覆盖的键集。
    #
    # 仅接受语言表中纯字符串形式的单行记录，不在配置阶段执行 Lua。
    file(
      STRINGS "${dictionary}" social_rows
      ENCODING UTF-8
      REGEX [=["ui[.](friends[.]|gallery[.]|inbox[.]|creator[.]public_)]=])
    # 语言之间不能共享上轮内容，缺少某个语言时也不能静默回退到另一份字典。
    set(fallback "")
    foreach(row IN LISTS social_rows)
      # 保留标签中的 ### 和 UTF-8 原文，复杂转义必须由运行时语言文件解析。
      if(row MATCHES [=[\["([^"]+)"\] *= *"([^"\\]*)",]=])
        string(APPEND fallback
               "{\"${CMAKE_MATCH_1}\", \"${CMAKE_MATCH_2}\"},\n")
      endif()
    endforeach()
    # 生成空数组既会掩盖字段改名，也会让不支持零长数组的工具链在编译期才失败。 此处只验证回退表存在，完整翻译键对齐仍由语言资源测试负责。
    if(NOT fallback)
      message(FATAL_ERROR "未能提取移动端社交界面译文 ${dictionary}")
    endif()
    # file(GENERATE) 仅在内容变化时更新，未修改译文的配置无需重编翻译单元。 每份文件都仅含初始化列表元素，类型及可见范围由
    # Translation.cpp 决定。
    file(
      GENERATE
      OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/Social_${lang}.inc"
      CONTENT "${fallback}")
  endforeach()
  # 只有内部翻译实现消费生成物，避免让业务模块依赖特定构建目录。
  target_include_directories(Config PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()

# LuaJIT、sol2 和 JSON 属于公开头契约，消费方需继承其包含与链接要求。
target_link_libraries(Config PUBLIC Utf8Path luajit::luajit 3rd_nlohmann_json
                                    3rd_sol2 fmt::fmt Log)
# 配置后台写入器使用标准线程，显式声明线程运行库，避免依赖图形库传递链接。
find_package(Threads REQUIRED)
target_link_libraries(Config PRIVATE Threads::Threads)
# miniz 只在皮肤包实现文件中使用，不向其他模块传播归档库依赖。
target_link_libraries(Config PRIVATE 3rd_miniz)

# 入口开关默认服务本机开发，自动化构建必须通过命令行显式关闭。
if(MMM_SYNC_TRANSLATIONS_AND_DEFAULT_SKIN)
  # 与 AppPaths::baseConfigPath 保持同一优先级，确保构建期和运行期落到相同用户目录。
  # 空值表示尚未找到可安全写入的用户配置基础目录。
  set(_MMM_LOCAL_CONFIG_BASE "")
  if(DEFINED ENV{MMM_CONFIG_ROOT} AND NOT "$ENV{MMM_CONFIG_ROOT}" STREQUAL "")
    # 多客户端或测试环境可显式隔离配置根。 覆盖值本身已是基础根，后续仍统一追加应用目录名。
    set(_MMM_LOCAL_CONFIG_BASE "$ENV{MMM_CONFIG_ROOT}")
  elseif(
    NOT WIN32
    AND DEFINED ENV{XDG_CONFIG_HOME}
    AND NOT "$ENV{XDG_CONFIG_HOME}" STREQUAL "")
    # POSIX 平台优先遵循 XDG 配置根。 XDG_CONFIG_HOME 已包含 .config 语义，禁止再次追加该层。
    set(_MMM_LOCAL_CONFIG_BASE "$ENV{XDG_CONFIG_HOME}")
  elseif(
    WIN32
    AND DEFINED ENV{USERPROFILE}
    AND NOT "$ENV{USERPROFILE}" STREQUAL "")
    # Windows 运行时固定使用用户目录下的 .config。 该布局与跨平台现有用户数据保持一致，不切换到 APPDATA。
    set(_MMM_LOCAL_CONFIG_BASE "$ENV{USERPROFILE}/.config")
  elseif(
    WIN32
    AND DEFINED ENV{HOMEDRIVE}
    AND DEFINED ENV{HOMEPATH}
    AND NOT "$ENV{HOMEDRIVE}$ENV{HOMEPATH}" STREQUAL "")
    # USERPROFILE 缺失时与 AppPaths 一样回退到 HOMEDRIVE/HOMEPATH。
    set(_MMM_LOCAL_CONFIG_BASE "$ENV{HOMEDRIVE}$ENV{HOMEPATH}/.config")
  elseif(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
    # 其他平台使用 HOME/.config 作为最终常规路径。 HOME 仅在专用覆盖和 XDG 均缺失后参与选择。
    set(_MMM_LOCAL_CONFIG_BASE "$ENV{HOME}/.config")
  endif()

  # 仅在完整解析出基础根后注册会写文件的构建目标。
  if(_MMM_LOCAL_CONFIG_BASE)
    # 应用目录名与 AppPaths::configRootPath 的 mmm 后缀保持一致。
    set(_MMM_LOCAL_CONFIG_ROOT "${_MMM_LOCAL_CONFIG_BASE}/mmm")
    # ALL 保证普通本地构建会同步；Main 目标另行依赖以覆盖显式单目标构建。
    add_custom_target(
      SyncDefaultConfigAssets ALL
      COMMAND
        "${CMAKE_COMMAND}"
        # 源根固定指向版本库资源，禁止从已安装目录反向覆盖。
        "-DMMM_SYNC_SOURCE_ASSETS_ROOT=${CMAKE_SOURCE_DIR}/assets"
        # 目标根在配置期冻结，避免构建子进程环境变化导致写错用户。
        "-DMMM_SYNC_DESTINATION_CONFIG_ROOT=${_MMM_LOCAL_CONFIG_ROOT}" -P
        "${CMAKE_SOURCE_DIR}/cmake/SyncDefaultConfigAssets.cmake"
      COMMENT "同步默认翻译与内置皮肤到本机配置目录"
      VERBATIM)
    # IDE 中归入 Config 分组，避免辅助目标混入主程序列表。
    set_property(TARGET SyncDefaultConfigAssets PROPERTY FOLDER "Config")
  else()
    # 无法可靠确定用户目录时跳过写入，禁止退化为污染源码树或构建目录。
    message(WARNING "无法确定本机配置目录，跳过默认翻译与皮肤同步。")
  endif()
endif()

mmm_add_test_executable(Config FontPreferenceValidatorTest
                        tests/FontPreferenceValidatorTest.cpp)
# mmm_add_test_executable 统一测试输出目录和基础编译选项，禁止手写可执行文件布局。 字体偏好验证只依赖公开 Config
# 接口，避免引入 UI 或渲染运行时。
target_link_libraries(FontPreferenceValidatorTest PRIVATE Config)
# 测试不读写个人配置，可直接注册目标程序作为 CTest 命令。
mmm_register_test_case(NAME FontPreferenceValidatorTest COMMAND
                       FontPreferenceValidatorTest)

# Creator 身份测试覆盖持久化、规范化和联机前置校验共同边界。
mmm_add_test_executable(Config CreatorIdentityTest
                        tests/CreatorIdentityTest.cpp)
# 身份逻辑独立成测试目标，避免通过 AppConfig 集成测试掩盖规范化边界。
target_link_libraries(CreatorIdentityTest PRIVATE Config)
# 身份测试使用进程内临时值，不需要额外环境包装器。
mmm_register_test_case(NAME CreatorIdentityTest COMMAND CreatorIdentityTest)

# 本机多客户端测试必须把每个进程的配置和 ImGui 状态隔离到独立目录。
mmm_add_test_executable(Config AppPathsProfileOverrideTest
                        tests/AppPathsProfileOverrideTest.cpp)
# 同一目标注册三种启动方式，用来覆盖显式覆盖、helper 隔离和直接执行。
target_link_libraries(AppPathsProfileOverrideTest PRIVATE Config)
# 显式覆盖场景同时传入期望根目录，验证环境解析和返回路径一致。
mmm_register_test_case(
  NAME
  AppPathsProfileOverrideTest
  COMMAND
  AppPathsProfileOverrideTest
  "${CMAKE_BINARY_DIR}/test_output/collaboration_profile"
  CONFIG_ROOT
  "${CMAKE_BINARY_DIR}/test_output/collaboration_profile")

# 同一只读探针分别验证 CTest 显式覆盖与直接执行套件时的默认配置隔离。 两项用例必须保持不同进程，才能发现继承环境变量导致的隔离失效。
mmm_register_test_case(
  NAME
  TestConfigIsolationTest
  # 公共测试 helper 注入隔离根，此处只给出预期目录。
  COMMAND
  AppPathsProfileOverrideTest
  "${CMAKE_BINARY_DIR}/test_output/config/Config/AppPathsProfileOverrideTest")
# 下一项刻意绕过 CTest 的显式环境变量，验证手动执行也不会触碰个人配置。 绕过目标启动器并清空显式覆盖，确保调试器或手动执行测试也不会使用个人配置。
add_test(
  NAME TestConfigIsolationDirectTest
  # 直接套件路径绕过 helper，验证程序自身仍采用测试构建隔离约定。
  COMMAND
    "${CMAKE_COMMAND}" -E env --unset=MMM_CONFIG_ROOT
    "$<TARGET_FILE:MMMTestSuite_Config>" AppPathsProfileOverrideTest
    "${CMAKE_BINARY_DIR}/test_output/config/Suites/MMMTestSuite_Config")
# 隔离路径差异由两项探针直接断言，不应通过测试执行顺序推断。

# 帧率限制换算测试确保渲染与逻辑循环使用一致的刷新率目标。
mmm_add_test_executable(Config FrameLimitUtilsTest
                        tests/FrameLimitUtilsTest.cpp)
# 帧率工具是头文件接口，独立链接 Config 可同时验证公开 include 完整性。
target_link_libraries(FrameLimitUtilsTest PRIVATE Config)
# 纯换算测试不需要资源或输出目录。
mmm_register_test_case(NAME FrameLimitUtilsTest COMMAND FrameLimitUtilsTest)

# 皮肤主题绑定测试覆盖旧格式、Auto 语义及 IVM 内置皮肤资源约束。
mmm_add_test_executable(Config SkinThemeBindingTest
                        tests/SkinThemeBindingTest.cpp)
# 该目标读取版本库资源但只把临时产物写入构建树。
target_link_libraries(SkinThemeBindingTest PRIVATE Config)
# 依次传入输出根、IVM 皮肤、默认翻译和默认皮肤，避免测试自行猜测源码位置。
mmm_register_test_case(
  NAME
  SkinThemeBindingTest
  COMMAND
  SkinThemeBindingTest
  "${CMAKE_BINARY_DIR}/test_output/skin_theme_binding"
  "${CMAKE_SOURCE_DIR}/assets/skins/ivm/skin.lua"
  "${CMAKE_SOURCE_DIR}/assets/translations"
  "${CMAKE_SOURCE_DIR}/assets/skins/mmm-default/skin.lua")

# MSK 皮肤包测试覆盖安全导入、目录定位、覆盖保护和导出往返。
mmm_add_test_executable(Config SkinPackageServiceTest
                        tests/SkinPackageServiceTest.cpp)
# 归档安全测试使用真实文件系统边界，因此必须获得独占输出子目录。
target_link_libraries(SkinPackageServiceTest PRIVATE Config 3rd_miniz)
# 测试需要 miniz 构造恶意归档夹具，生产服务仍通过 Config 调用。
mmm_register_test_case(
  NAME SkinPackageServiceTest COMMAND SkinPackageServiceTest
  "${CMAKE_BINARY_DIR}/test_output/skin_package_service")

# 调色方案文件测试覆盖独立文件格式、写入和同路径覆盖。
mmm_add_test_executable(Config ColorPaletteFileTest
                        tests/ColorPaletteFileTest.cpp)
# 示例文件验证对外格式兼容，不能复制到源码目录后原地修改。
target_link_libraries(ColorPaletteFileTest PRIVATE Config)
# 示例调色板作为只读输入，所有导出产物写入 test_output。
mmm_register_test_case(
  NAME ColorPaletteFileTest COMMAND ColorPaletteFileTest
  "${CMAKE_BINARY_DIR}/test_output/color_palette_file"
  "${CMAKE_SOURCE_DIR}/docs/plugin/examples/ivm.mmpalette")

# 视觉配置测试覆盖分拍线三态模式、旧布尔开关迁移和自动范围约束。
mmm_add_test_executable(Config VisualConfigTest tests/VisualConfigTest.cpp)
# Log 由序列化失败分支使用，保持为测试目标的显式依赖。
target_link_libraries(VisualConfigTest PRIVATE Config Log)
# 视觉配置测试使用内存 JSON，不触碰用户配置文件。
mmm_register_test_case(NAME VisualConfigTest COMMAND VisualConfigTest)

# 音效配置测试覆盖立体打击音效字段往返和旧版 Flick 开关迁移。
mmm_add_test_executable(Config SfxConfigTest tests/SfxConfigTest.cpp)
target_link_libraries(SfxConfigTest PRIVATE Config Log)
# 音效字段测试同样只验证序列化值语义。
mmm_register_test_case(NAME SfxConfigTest COMMAND SfxConfigTest)

# 协作服务器设置测试覆盖端点持久化、旧配置默认值和非法字段回退。
mmm_add_test_executable(Config CollaborationServerSettingsTest
                        tests/CollaborationServerSettingsTest.cpp)
target_link_libraries(CollaborationServerSettingsTest PRIVATE Config Log)
# 协作服务器测试不启动网络，只校验配置兼容和边界回退。
mmm_register_test_case(NAME CollaborationServerSettingsTest COMMAND
                       CollaborationServerSettingsTest)

# 自动保存配置测试覆盖定时单位、范围约束、事件开关和旧配置默认值。
mmm_add_test_executable(Config AutoSaveConfigTest tests/AutoSaveConfigTest.cpp)
target_link_libraries(AutoSaveConfigTest PRIVATE Config Log)
# 自动保存测试不创建真实项目，避免引入项目存储副作用。
mmm_register_test_case(NAME AutoSaveConfigTest COMMAND AutoSaveConfigTest)

# 工具栏可见性测试覆盖分组字段往返、旧配置默认值和部分配置兼容性。
mmm_add_test_executable(Config ToolbarVisibilityConfigTest
                        tests/ToolbarVisibilityConfigTest.cpp)
target_link_libraries(ToolbarVisibilityConfigTest PRIVATE Config Log)
# 工具栏测试仅覆盖嵌套 JSON，不依赖 ImGui 上下文。
mmm_register_test_case(NAME ToolbarVisibilityConfigTest COMMAND
                       ToolbarVisibilityConfigTest)

# 翻译并发测试覆盖 UI 与逻辑线程同时查找、填充和清空缓存。
mmm_add_test_executable(Config TranslationConcurrencyTest
                        tests/TranslationConcurrencyTest.cpp)
target_link_libraries(TranslationConcurrencyTest PRIVATE Config Log)
# 并发用例自行管理线程和临时语言文件，CTest 只负责进程级隔离。
mmm_register_test_case(NAME TranslationConcurrencyTest COMMAND
                       TranslationConcurrencyTest)

# 皮肤翻译覆写测试覆盖默认字典合并、未知字段及皮肤包路径边界。
mmm_add_test_executable(Config SkinTranslationOverrideTest
                        tests/SkinTranslationOverrideTest.cpp)
target_link_libraries(SkinTranslationOverrideTest PRIVATE Config Log)
# 覆写测试在专用输出根创建最小皮肤，禁止写入同步后的用户 assets。
mmm_register_test_case(
  NAME SkinTranslationOverrideTest COMMAND SkinTranslationOverrideTest
  "${CMAKE_BINARY_DIR}/test_output/skin_translation_override")

# 翻译资源迁移测试覆盖旧版固定路径文件的无条件清理与一次性标记。
mmm_add_test_executable(Config TranslationResourceMigrationTest
                        tests/TranslationResourceMigrationTest.cpp)
target_link_libraries(TranslationResourceMigrationTest PRIVATE Config Log)
# 迁移用例显式获得 test_output 根，只删除其内部构造的旧版文件。
mmm_register_test_case(
  NAME TranslationResourceMigrationTest COMMAND
  TranslationResourceMigrationTest
  "${CMAKE_BINARY_DIR}/test_output/translation_resource_migration")

# 构建期资源同步测试覆盖两套内置皮肤、默认文件增量覆盖、用户扩展以及配置和 ImGui 布局保留。 测试直接运行生产 cmake -P
# 脚本，不依赖默认开启的真实用户目录目标。
add_test(
  NAME DefaultConfigAssetSyncTest
  # 该脚本测试不依赖 Config 二进制，可直接复用生产同步脚本完成黑盒验证。
  COMMAND
    "${CMAKE_COMMAND}"
    "-DMMM_TEST_SYNC_SCRIPT=${CMAKE_SOURCE_DIR}/cmake/SyncDefaultConfigAssets.cmake"
    # 所有测试写入统一 test_output，禁止触碰源码 assets。
    "-DMMM_TEST_OUTPUT_ROOT=${CMAKE_BINARY_DIR}/test_output" -P
    "${CMAKE_SOURCE_DIR}/cmake/tests/DefaultConfigAssetSyncTest.cmake")

# 默认中英文翻译键必须一一对应，避免界面直接回显未翻译的键名。
mmm_add_test_executable(Config DefaultTranslationParityTest
                        tests/DefaultTranslationParityTest.cpp)
# 键集合一致性在资源更新时提供快速失败，避免运行期才发现缺失译文。
target_link_libraries(DefaultTranslationParityTest PRIVATE Config Log)
# 两个默认语言文件均作为只读参数传入，不依赖构建期用户资源同步。
mmm_register_test_case(
  NAME DefaultTranslationParityTest COMMAND DefaultTranslationParityTest
  "${CMAKE_SOURCE_DIR}/assets/translations/zh_cn.lua"
  "${CMAKE_SOURCE_DIR}/assets/translations/en_us.lua")

# 个人音频方案覆盖隔离、旧版迁移及真实配置保存恢复，不访问用户配置。
mmm_add_test_executable(Config AudioPresetsTest tests/AudioPresetsTest.cpp)
target_link_libraries(AudioPresetsTest PRIVATE Config Log)
# 为持久化回归分配专用输出路径，禁止向测试资源目录写入。
mmm_register_test_case(NAME AudioPresetsTest COMMAND AudioPresetsTest
                       "${CMAKE_BINARY_DIR}/test_output/audio_presets")

# 路径头必须同时兼容后续 Windows SDK 声明及调用方的小写 near 函数。
mmm_add_test_executable(Config Utf8PathCompatibilityTest
                        tests/Utf8PathCompatibilityTest.cpp)
target_link_libraries(Utf8PathCompatibilityTest PRIVATE Config)
# Unicode 往返只操作 path 值，Windows 交叉构建同时验证 SDK 包含顺序。
mmm_register_test_case(NAME Utf8PathCompatibilityTest COMMAND
                       Utf8PathCompatibilityTest)

# 布局方案验证所有键数、摄像机姿态、客户端迁移及不可信文件导入边界。
mmm_add_test_executable(Config LayoutPresetsTest tests/LayoutPresetsTest.cpp)
target_link_libraries(LayoutPresetsTest PRIVATE Config Log)
# 只向测试暴露私有快照写入器，以真实完成通知验证后台保存的顺序。
target_include_directories(LayoutPresetsTest
                           PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
# 文件往返输出只写构建目录，不访问用户的配置或源码测试资源。
mmm_register_test_case(NAME LayoutPresetsTest COMMAND LayoutPresetsTest
                       "${CMAKE_BINARY_DIR}/test_output/layout_presets")

# 粘贴锚点与相对时间基准分别持久化，并为旧配置提供兼容默认值。
mmm_add_test_executable(Config PastePositionConfigTest
                        tests/PastePositionConfigTest.cpp)
target_link_libraries(PastePositionConfigTest PRIVATE Config)
mmm_register_test_case(NAME PastePositionConfigTest COMMAND
                       PastePositionConfigTest)

# 移动客户端布局测试使用独立输出目录，覆盖后台保存和重启恢复。 不启动图形后端，持续集成不需要安卓设备即可验证持久化边界。
mmm_add_test_executable(Config MobileWorkspaceSettingsTest
                        tests/MobileWorkspaceSettingsTest.cpp)
target_link_libraries(MobileWorkspaceSettingsTest PRIVATE Config Log)
# 私有写入器只用于测试等待真实后台完成，不成为业务模块公开依赖。
target_include_directories(MobileWorkspaceSettingsTest
                           PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
# 序列化边界、旧配置默认与桌面布局隔离在同一进程独立核验。
mmm_register_test_case(
  NAME MobileWorkspaceSettingsTest COMMAND MobileWorkspaceSettingsTest
  "${CMAKE_BINARY_DIR}/test_output/mobile_workspace")

# 磁吸默认值测试只检查配置兼容，不启动图形、音频或个人项目。 显式关闭和旧版单开关迁移必须独立于平台缺省策略。
mmm_add_test_executable(Config MagnetDefaultsTest tests/MagnetDefaultsTest.cpp)
target_link_libraries(MagnetDefaultsTest PRIVATE Config)
# 同一平台构造与 JSON 缺字段应采用同一个策略，用户显式值优先。
mmm_register_test_case(NAME MagnetDefaultsTest COMMAND MagnetDefaultsTest)
