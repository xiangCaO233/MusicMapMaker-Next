#include "GalleryAssetCache.h"

#include <windows.h>

namespace MMM::Network::Internal
{
/// @brief 在宽字符串路径的稳定锁文件上尝试操作系统字节范围锁。
/// @details Windows 和 POSIX 两端都允许同名锁文件跨重启存在，锁只绑定活跃句柄。
/// @param path 当前 MMM 配置目录中固定的锁文件，支持非 ASCII 本机用户名。
/// @pre 父目录由后台缓存操作预先创建。
/// @details 不授予共享删除权限，持锁期间其他进程不会重新创建同名文件。
/// @warning 只有文件读写后台任务使用，不能在界面线程等待。
GalleryCacheLease::GalleryCacheLease(const std::filesystem::path& path,
                                     bool                         exclusive)
{
    // 允许其他进程打开同一文件再竞争锁。文件没有载荷，只作为 OS
    // 稳定的同步实体。
    HANDLE file = CreateFileW(path.c_str(),
                              GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr,
                              OPEN_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL,
                              nullptr);
    // 权限不足时放弃本次缓存维护，用户已下载的文件仍然保持可用。
    if ( file == INVALID_HANDLE_VALUE ) return;
    // 锁范围固定为第一字节，零长度锁文件也可以协调，两个进程不会锁到不同区域。
    OVERLAPPED offset{};
    // 非阻塞竞争失败时直接关闭，不会让另一份客户端阻塞本机的资源保存。
    const DWORD flags =
        LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE : 0);
    if ( LockFileEx(file, flags, 0, 1, 0, &offset) )
        m_handle = reinterpret_cast<std::intptr_t>(file);
    else
        CloseHandle(file);
}

/// @brief CloseHandle 同时释放字节范围锁。保留路径防止另一个进程锁在不同节点。
GalleryCacheLease::~GalleryCacheLease()
{
    // 关闭成功取得的独占句柄，不截断也不删除已有路径。
    // 进程强制退出时由内核回收句柄，不会遗留需要手工清理的逻辑锁。
    if ( acquired() ) CloseHandle(reinterpret_cast<HANDLE>(m_handle));
}
}  // namespace MMM::Network::Internal
