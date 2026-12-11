# 导入 Linux SQLite 静态归档；业务目标名称与源码构建一致。
include("${CMAKE_CURRENT_LIST_DIR}/PrebuiltLayout.cmake")
# 只使用仓库依赖根及已选择的工具链，支持独立环境覆盖预编译根做验证。
prebuilt_init("${CMAKE_CURRENT_LIST_DIR}/../../prebuilts")
prebuilt_include_dir(_sqlite_include_dir sqlite)
# 账号服务只消费公开头。缺头在配置时报告，避免链接到 ABI 不一致的系统 SQLite。
if(NOT EXISTS "${_sqlite_include_dir}/sqlite3.h")
  message(FATAL_ERROR "缺少 SQLite 预编译头文件：${_sqlite_include_dir}/sqlite3.h")
endif()
# 线程互斥来自同一个 Linux 目标环境，静态归档的依赖由接口向调用方传播。
find_package(Threads REQUIRED)

# sqlite3.h 与归档由同一份上游合并源码生成，不探测宿主同名依赖。
add_library(3rd_sqlite STATIC IMPORTED GLOBAL)
# GLOBAL 让后配置的业务模块借用同一个导入目标；引入路径只传播给链接者。
set_target_properties(
  3rd_sqlite PROPERTIES INTERFACE_INCLUDE_DIRECTORIES "${_sqlite_include_dir}"
                        INTERFACE_LINK_LIBRARIES Threads::Threads)

# 每个消费配置独立选择工具链目录，Debug 不借用发布归档。
prebuilt_target_configs(_sqlite_configs)
foreach(_sqlite_config IN LISTS _sqlite_configs)
  # 查找器限定在调用方所选的架构、工具链和实际构建配置目录中。
  prebuilt_find_library(_sqlite_library sqlite "${_sqlite_config}" sqlite3)
  string(TOUPPER "${_sqlite_config}" _sqlite_config_upper)
  set_property(
    TARGET 3rd_sqlite
    APPEND
    PROPERTY IMPORTED_CONFIGURATIONS "${_sqlite_config_upper}")
  # 为 CMake 各消费配置单独记录绝对归档位置，避免全局查找缓存互相覆盖。
  set_property(
    TARGET 3rd_sqlite PROPERTY "IMPORTED_LOCATION_${_sqlite_config_upper}"
                               "${_sqlite_library}")
endforeach()
# 未指定构建配置的单配置生成器也通过项目既定映射选取发布归档。
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
  set_property(TARGET 3rd_sqlite PROPERTY IMPORTED_LOCATION_NOCONFIG
                                          "${_sqlite_library}")
endif()
# 所有启用配置均有确切发布产物后，才让 find_package 报告成功。
# 单配置缺省与显式 Release 复用同一份已核对发布布局。
set(sqlite_FOUND TRUE)
