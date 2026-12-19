# GLFW 92dcf4ce 的 Wayland 适配。上游 #2874 对应 8224d975，忽略无关的可执行权限变化。
#
# 指针设备撤销时的动画光标修正独立保存，便于上游分别合入后移除。 公开声明由 stage-prebuilt-headers.sh 同步到共享头包。
#
# 仅用于 Linux 源码构建。预编译消费者无需 patch 工具和第三方子模块。
function(mmm_patch_wayland_glfw)
  # 允许纯 X11 的源码构建不包含 Wayland 翻译单元。
  get_target_property(sources glfw SOURCES)
  if(NOT sources MATCHES "(^|[/;])wl_window[.]c(;|$)")
    return()
  endif()

  # 在构建树生成独立副本，原文件和补丁更新后必须重新应用。 使用临时目录再按内容同步，避免每次配置都导致归档和应用重链接。
  get_target_property(src glfw SOURCE_DIR)
  # patch 必须在主机上运行，交叉编译时不能取目标系统的二进制。
  find_program(MMM_PATCH_TOOL patch REQUIRED NO_CMAKE_FIND_ROOT_PATH)
  set(out "${CMAKE_CURRENT_BINARY_DIR}/mmm-glfw")
  file(MAKE_DIRECTORY "${out}/tmp/src")
  # 配置阶段只复制参与补丁的文件，保持调试信息指向最终编译的副本。
  configure_file("${src}/wl_window.c" "${out}/tmp/src/wl_window.c" COPYONLY)
  foreach(name IN ITEMS toplevel pointer-leave)
    # 禁止模糊匹配，基线变化需要重新核对设备移除顺序和原生句柄接口。
    set(diff "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/${name}.patch")
    set_property(
      DIRECTORY
      APPEND
      PROPERTY CMAKE_CONFIGURE_DEPENDS "${diff}")
    # 补丁若已被上游部分吸收也要停止，不能反向应用或忽略失败。
    execute_process(
      COMMAND "${MMM_PATCH_TOOL}" --batch --forward --fuzz=0 -p1
      WORKING_DIRECTORY "${out}/tmp"
      INPUT_FILE "${diff}" COMMAND_ERROR_IS_FATAL ANY)
  endforeach()
  # 临时文件无需作为额外配置依赖，避免补丁程序刷新时间戳触发重复生成。
  file(COPY_FILE "${out}/tmp/src/wl_window.c" "${out}/wl_window.c"
       ONLY_IF_DIFFERENT)

  # 仅替换目标中的单个翻译单元，保留 GLFW 自己的协议生成、编译选项和链接设置。
  #
  # 源文件属性属于目标的定义目录，仅在父目录设置会使同名符号被编译两次。
  set_source_files_properties("${src}/wl_window.c" TARGET_DIRECTORY glfw
                              PROPERTIES HEADER_FILE_ONLY TRUE)
  target_sources(glfw PRIVATE "${out}/wl_window.c")
  # 原文件所在目录仍需提供内部头，不能公开给其他依赖。
  target_include_directories(glfw PRIVATE "${src}")
endfunction()
