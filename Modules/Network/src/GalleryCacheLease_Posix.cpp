#include "GalleryAssetCache.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace MMM::Network::Internal
{
/// @brief 使用同一配置目录中的稳定锁文件。进程异常退出也会释放资格。
/// @details 避免跟随锁路径的符号链接。已有进程持锁时，本次下载只跳过缓存写入。
/// @param path 已创建的缓存根下的固定锁文件。
/// @pre 由具备沙盒写权限的后台文件任务调用。
/// @note 只取得缓存维护权限，不能影响无关配置目录或下载。
/// @warning 文件操作可能涉及磁盘，不过锁竞争本身采用非阻塞模式。
GalleryCacheLease::GalleryCacheLease(const std::filesystem::path& path,
                                     bool                         exclusive)
{
    const int fd =
        open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    // 打不开路径时把 m_handle 保持为无效，调用方仍正常交付用户文件。
    if ( fd < 0 ) return;
    // 并行导出可以保持共享锁；淘汰和写入要在没有读者时取得排他资格。
    if ( flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) == 0 )
        m_handle = fd;
    else
        close(fd);
}

/// @brief 关闭唯一文件描述符后由内核释放 flock，不能移除其他进程所用的锁节点。
GalleryCacheLease::~GalleryCacheLease()
{
    // 即使进程被异常结束，内核仍会销毁文件描述符并释放排他锁。
    if ( acquired() ) close(static_cast<int>(m_handle));
}
}  // namespace MMM::Network::Internal
