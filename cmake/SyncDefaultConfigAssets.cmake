cmake_minimum_required(VERSION 3.31)

# 调用方必须显式提供仓库资源根和应用配置根，禁止脚本自行猜测测试目录。 空资源根无法建立默认文件完整性边界，应在任何目录写入前终止。
if(NOT DEFINED MMM_SYNC_SOURCE_ASSETS_ROOT OR MMM_SYNC_SOURCE_ASSETS_ROOT
                                              STREQUAL "")
  message(FATAL_ERROR "MMM_SYNC_SOURCE_ASSETS_ROOT is required.")
endif()
# 空目标根可能把文件落入当前目录，因此单独进行强制校验。
if(NOT DEFINED MMM_SYNC_DESTINATION_CONFIG_ROOT
   OR MMM_SYNC_DESTINATION_CONFIG_ROOT STREQUAL "")
  message(FATAL_ERROR "MMM_SYNC_DESTINATION_CONFIG_ROOT is required.")
endif()

# 翻译源根允许后续自动纳入新增语言文件。
set(_MMM_SOURCE_TRANSLATIONS "${MMM_SYNC_SOURCE_ASSETS_ROOT}/translations")
# 默认皮肤源根包含入口及其字体、音频和图像资源。
set(_MMM_SOURCE_DEFAULT_SKIN "${MMM_SYNC_SOURCE_ASSETS_ROOT}/skins/mmm-default")
# IVM 内置皮肤拥有独立入口和资源树，同时复用 mmm-default 的通用资源。
set(_MMM_SOURCE_IVM_SKIN "${MMM_SYNC_SOURCE_ASSETS_ROOT}/skins/ivm")
# RM 游玩皮肤包含经过矩形适配的物件和原包音效。
set(_MMM_SOURCE_RM_SKIN "${MMM_SYNC_SOURCE_ASSETS_ROOT}/skins/rm")
# 旧版 RM 使用独立目录和图集，不能覆盖新版 RM。
set(_MMM_SOURCE_RM_OLD_SKIN "${MMM_SYNC_SOURCE_ASSETS_ROOT}/skins/rm-old")
# osu! Legacy 仅提供打击音效，显示资源与默认皮肤共享。
set(_MMM_SOURCE_OSU_SKIN "${MMM_SYNC_SOURCE_ASSETS_ROOT}/skins/osu-legacy")
# 目标统一落在 AppPaths 使用的 assets 子目录。
set(_MMM_DESTINATION_ASSETS "${MMM_SYNC_DESTINATION_CONFIG_ROOT}/assets")

# 同步前统一检查翻译、内置皮肤入口和原版音效的署名及授权文件。 原版采样不能脱离来源和许可单独安装，缺件时在写入任何资源之前失败。
foreach(
  _MMM_REQUIRED_FILE
  "${_MMM_SOURCE_TRANSLATIONS}/en_us.lua"
  "${_MMM_SOURCE_TRANSLATIONS}/zh_cn.lua"
  "${_MMM_SOURCE_DEFAULT_SKIN}/skin.lua"
  "${_MMM_SOURCE_IVM_SKIN}/skin.lua"
  "${_MMM_SOURCE_RM_SKIN}/skin.lua"
  "${_MMM_SOURCE_RM_OLD_SKIN}/skin.lua"
  "${_MMM_SOURCE_OSU_SKIN}/skin.lua"
  # LICENCE.md 约束采样，NOTICE.txt 记录具体上游版本，COPYING 适用于布局脚本。
  "${_MMM_SOURCE_OSU_SKIN}/LICENCE.md"
  "${_MMM_SOURCE_OSU_SKIN}/NOTICE.txt"
  "${_MMM_SOURCE_OSU_SKIN}/COPYING")
  # 任一基础入口缺失都说明源码资源不完整，不能继续部分同步。
  if(NOT EXISTS "${_MMM_REQUIRED_FILE}")
    message(
      FATAL_ERROR "Required default asset is missing: ${_MMM_REQUIRED_FILE}")
  endif()
endforeach()

# 增量复制一个受管目录中的普通文件，不删除目标目录内的用户扩展。
function(_mmm_sync_managed_directory SOURCE_ROOT DESTINATION_ROOT)
  # 每次构建重新枚举，使新增翻译或皮肤资源无需重新配置 CMake 即可生效。
  file(
    GLOB_RECURSE _MMM_MANAGED_FILES
    LIST_DIRECTORIES false
    RELATIVE "${SOURCE_ROOT}"
    # 不按后缀筛选，避免遗漏随布局脚本分发的 COPYING。
    "${SOURCE_ROOT}/*")
  # 固定遍历顺序，便于不同平台复现日志和失败位置。
  list(SORT _MMM_MANAGED_FILES)
  # 每个相对路径始终保持在对应受管目标根内。
  foreach(_MMM_RELATIVE_FILE IN LISTS _MMM_MANAGED_FILES)
    get_filename_component(_MMM_RELATIVE_DIRECTORY "${_MMM_RELATIVE_FILE}"
                           DIRECTORY)
    # 逐级创建资源子目录，保留默认皮肤中的字体、音频和图像布局。
    file(MAKE_DIRECTORY "${DESTINATION_ROOT}/${_MMM_RELATIVE_DIRECTORY}")
    # configure_file(COPYONLY) 按内容覆盖变化文件，避免同时间戳的旧文件漏同步。
    configure_file("${SOURCE_ROOT}/${_MMM_RELATIVE_FILE}"
                   "${DESTINATION_ROOT}/${_MMM_RELATIVE_FILE}" COPYONLY)
  endforeach()
  # 不清理目标中的多余文件是保护用户扩展的关键约束。
endfunction()

# 各受管资源根分别增量写入，所有目标都固定在 assets 下；用户配置文件和 ImGui 布局文件不属于同步输入，也不允许成为写入目标。
_mmm_sync_managed_directory("${_MMM_SOURCE_TRANSLATIONS}"
                            "${_MMM_DESTINATION_ASSETS}/translations")
# 默认皮肤独立写入固定名称，避免影响同级自定义皮肤。
_mmm_sync_managed_directory("${_MMM_SOURCE_DEFAULT_SKIN}"
                            "${_MMM_DESTINATION_ASSETS}/skins/mmm-default")
# IVM 内置皮肤同样按完整目录树同步，确保入口、字体和物件纹理同时可用。
_mmm_sync_managed_directory("${_MMM_SOURCE_IVM_SKIN}"
                            "${_MMM_DESTINATION_ASSETS}/skins/ivm")

# RM 只覆盖自身受管文件，不修改用户选择的皮肤或配色方案。 入口和 PNG 必须在同一次构建中同步，避免新的 holdhead 映射引用旧目录。
# 默认公共字体仍放在同级 mmm-default 内，不为 RM 复制第二套字体。
_mmm_sync_managed_directory("${_MMM_SOURCE_RM_SKIN}"
                            "${_MMM_DESTINATION_ASSETS}/skins/rm")

# 旧版组件、动画图集和导出脚本一起增量同步，保留同目录用户扩展。
_mmm_sync_managed_directory("${_MMM_SOURCE_RM_OLD_SKIN}"
                            "${_MMM_DESTINATION_ASSETS}/skins/rm-old")

# 设置页扫描含 skin.lua 的直接子目录，因此这里同步展开的资源树。 独立目录保留与 mmm-default 的相对位置，也不会替换默认打击音。
_mmm_sync_managed_directory("${_MMM_SOURCE_OSU_SKIN}"
                            "${_MMM_DESTINATION_ASSETS}/skins/osu-legacy")

# 演练定义及只读示例源独立分发，用户练习副本和学习进度不属于受管资源。
if(EXISTS "${MMM_SYNC_SOURCE_ASSETS_ROOT}/walkthroughs")
  _mmm_sync_managed_directory("${MMM_SYNC_SOURCE_ASSETS_ROOT}/walkthroughs"
                              "${_MMM_DESTINATION_ASSETS}/walkthroughs")
endif()

# 构建日志明确输出实际目标根，便于排查本机路径选择。
message(STATUS "已同步默认翻译与内置皮肤到 ${MMM_SYNC_DESTINATION_CONFIG_ROOT}")
