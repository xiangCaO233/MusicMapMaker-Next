# 上游 Git 镜像只存规范源码；通过上游构建目标生成合并源和公开头。
# 生成器在宿主执行，最终归档仍由 CMake 选定的 Linux 目标编译器生成。
set(_sqlite_source "${CMAKE_CURRENT_SOURCE_DIR}/sqlite")
set(_sqlite_amalgamation "${CMAKE_CURRENT_BINARY_DIR}/sqlite_amalgamation")
# 源码模式缺 gitlink 内容时直接报错，配置不发起下载也不探测系统 SQLite。
if(NOT EXISTS "${_sqlite_source}/configure")
  message(FATAL_ERROR "缺少 SQLite 子模块，请初始化 3rdpty/sources/sqlite")
endif()
# 沿用上游 Makefile 的代码生成规则，即使外层使用 Ninja 也需要宿主 make。
# 两个工具都在构建机运行，交叉目标的 sysroot 不能提供它们。
find_program(
  _sqlite_make
  NAMES gmake make REQUIRED
  NO_CMAKE_FIND_ROOT_PATH)
find_program(
  _sqlite_host_cc
  NAMES cc gcc clang REQUIRED
  NO_CMAKE_FIND_ROOT_PATH)
find_package(Threads REQUIRED)

# 不在 submodule 中写生成文件，各个使用不同编译器或配置的构建树互相独立。
file(MAKE_DIRECTORY "${_sqlite_amalgamation}")
# SQLite 的 configure 会引导自带的生成器，不要求安装 Tcl 开发包。
# 只生成合并源码，无需构建 CLI。manifest.uuid 更新时会重新执行生成步骤。
# configure 会自动包装 ccache；宿主代码生成不借用用户的 ccache 目录。
# 三个产物都登记在一条规则里，使依赖方能在并行构建中等到公开头就绪。
add_custom_command(
  OUTPUT "${_sqlite_amalgamation}/sqlite3.c" "${_sqlite_amalgamation}/sqlite3.h"
         "${_sqlite_amalgamation}/sqlite3ext.h"
  COMMAND "${CMAKE_COMMAND}" -E env "CC=${_sqlite_host_cc}" "CCACHE_DISABLE=1"
          "${_sqlite_source}/configure" --disable-tcl --disable-readline
  COMMAND "${CMAKE_COMMAND}" -E env "CCACHE_DISABLE=1" "${_sqlite_make}" -j1
          sqlite3.c
  COMMAND
    "${CMAKE_COMMAND}" -E copy_if_different "${_sqlite_source}/src/sqlite3ext.h"
    "${_sqlite_amalgamation}/sqlite3ext.h"
  DEPENDS "${_sqlite_source}/configure" "${_sqlite_source}/Makefile.in"
          "${_sqlite_source}/manifest.uuid" "${_sqlite_source}/src/sqlite3ext.h"
  WORKING_DIRECTORY "${_sqlite_amalgamation}"
  COMMENT "生成 SQLite 合并源码和公开头文件"
  VERBATIM)

# 库和头文件由同一生成规则生产，避免使用宿主不同版本的 sqlite3.h。
# Linux 目前交付静态归档，符号与 Debug/RelWithDebInfo 对应，由外层取用。
# 保留位置无关代码，便于从其他共享目标链接此静态依赖。
# 输出名沿用上游惯例，staging 依据外层配置目录选择这份归档。
add_library(3rd_sqlite STATIC "${_sqlite_amalgamation}/sqlite3.c")
set_target_properties(3rd_sqlite PROPERTIES OUTPUT_NAME sqlite3
                                            POSITION_INDEPENDENT_CODE ON)
target_include_directories(3rd_sqlite SYSTEM PUBLIC "${_sqlite_amalgamation}")
# 账号数据库使用 WAL 和互斥锁，不从磁盘加载 SQLite 扩展库。
# 源码和预编译归档继承同一份编译定义，工作线程读写行为一致。
target_compile_definitions(3rd_sqlite PRIVATE SQLITE_THREADSAFE=1
                                              SQLITE_OMIT_LOAD_EXTENSION)
target_link_libraries(3rd_sqlite PUBLIC Threads::Threads)
