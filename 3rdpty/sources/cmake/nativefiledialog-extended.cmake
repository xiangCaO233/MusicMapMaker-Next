# 手机和平板继续使用统一的 NFD 返回值契约，底层选择器由平台提供。

# Android 的 SAF 结果由 JNI 转发，iOS 结果经 UIKit 和沙盒路径转换。

# 这里只提供公开声明，移动目标不会编译 AppKit 或桌面窗口依赖。

# 上层动作仍能通过同一目标获得 nfd.h，符号由移动平台实现提供。

if(MMM_MOBILE)
  # 兼容目标只提供头文件，因此没有需要发布或加载的 NFD 二进制。

  # 同步入口会报告能力错误，由显式异步入口完成系统授权。
  add_library(3rd_nfd INTERFACE)
  target_include_directories(
    3rd_nfd
    INTERFACE
      "${CMAKE_CURRENT_SOURCE_DIR}/nativefiledialog-extended/src/include")
  return()
endif()
# 桌面仍使用原有 NFD 源码 target，Android 的早退不会改变此路径。 对外别名保持稳定，业务无需按依赖来源判断链接目标。
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/nativefiledialog-extended SYSTEM)
# nfd 作为 shared 预编译包时使用自动导出，保持业务侧 target 名称不变。
if(PROJECT_LINKAGE STREQUAL "shared"
   AND WIN32
   AND TARGET nfd)
  set_target_properties(nfd PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
endif()

add_library(3rd_nfd INTERFACE)
target_link_libraries(3rd_nfd INTERFACE nfd::nfd)
