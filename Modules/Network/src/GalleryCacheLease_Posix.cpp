#include "GalleryAssetCache.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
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

/// @brief 只从本用户私有的普通文件恢复固定长度的设备缓存密钥。
/// @param path 当前配置对象目录内的稳定路径。
/// @param key 成功时承接完整密钥，调用者负责结束后清零。
/// @details 路径类型和权限由实际打开的描述符验证，避免符号链接被调包。
/// @warning 文件任务持有共享或排他缓存锁；设备及管道不能阻塞该入口。
bool loadGalleryCacheKey(const std::filesystem::path& path,
                         GalleryCacheKey&             key)
{
    // O_NONBLOCK 防止意外 FIFO 等待写端，普通文件读取不受影响。
    const int file =
        open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if ( file < 0 ) return false;
    struct stat status{};
    // 硬链接、宽松权限和其他账号拥有的文件均不得提供秘密字节。
    const bool valid  = fstat(file, &status) == 0 && S_ISREG(status.st_mode) &&
                        status.st_nlink == 1 && status.st_uid == geteuid() &&
                        (status.st_mode & (S_IRWXG | S_IRWXO)) == 0 &&
                        status.st_size == static_cast<off_t>(key.size());
    const bool loaded = valid && read(file, key.data(), key.size()) ==
                                     static_cast<ssize_t>(key.size());
    close(file);
    return loaded;
}

/// @brief 创建私有的密钥暂存文件，提交前不使其成为活动设备密钥。
/// @param path 由排他锁保护且尚不存在的同卷暂存路径。
/// @param key 当前任务已生成且固定长度的随机主密钥。
/// @details 在创建文件的同时决定权限，无读取权限的其他用户无法看到中间状态。
bool writeGalleryCacheKey(const std::filesystem::path& path,
                          const GalleryCacheKey&       key)
{
    const int file = open(path.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                          S_IRUSR | S_IWUSR);
    if ( file < 0 ) return false;
    // 短写或 close 失败都由上层丢弃，不把不完整记录重命名为正式密钥。
    const bool written =
        write(file, key.data(), key.size()) == static_cast<ssize_t>(key.size());
    const bool closed = close(file) == 0;
    return written && closed;
}
}  // namespace MMM::Network::Internal
