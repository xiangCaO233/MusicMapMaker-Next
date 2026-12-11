#include "GalleryAssetCache.h"

#include <windows.h>

#include <dpapi.h>

#include <array>
#include <cstring>

namespace MMM::Network::Internal
{
/// @brief 在宽字符串路径的稳定锁文件上尝试操作系统字节范围锁。
/// @details Windows 和 POSIX 两端都允许同名锁文件跨重启存在，锁只绑定活跃句柄。
/// @param path 当前 MMM 配置目录中固定的锁文件，支持非 ASCII 本机用户名。
/// @param exclusive 为真时申请排他锁，否则允许多个读取者共享同一锁。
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
        LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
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

/// @brief 从绑定到本地 Windows 用户的 DPAPI 封装中恢复缓存密钥。
/// @param path 当前配置中的稳定密钥路径。
/// @param key 成功时接收固定长度的明文密钥，调用者负责清零。
/// @details 不依赖共享目录的继承 ACL，其他登录用户无法直接解封。
/// 读取和解封只接受当前用户的 DPAPI 记录，复制目录不等同于复制活跃密钥。
/// 路径类型和大小由打开后的实际句柄确认，磁盘记录不会驱动无界分配。
/// @warning 仅在后台线程调用，并禁止 DPAPI 弹出系统对话框。
/// @return 完整读取、验证并解封后的明文长度等于设备密钥时返回真。
bool loadGalleryCacheKey(const std::filesystem::path& path,
                         GalleryCacheKey&             key)
{
    // 只给读共享标记，防止读取期间有人覆盖文件或在链路中重命名它。
    const HANDLE file = CreateFileW(path.c_str(),
                                    GENERIC_READ,
                                    FILE_SHARE_READ,
                                    nullptr,
                                    OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT,
                                    nullptr);
    if ( file == INVALID_HANDLE_VALUE ) return false;
    // 限制本地封装大小；拒绝重解析路径、目录和可被其他路径覆盖的硬链接。
    // 合法的固定 32 字节密钥经封装后仍在小文件上限内。
    // 从句柄读取文件大小对于无法从路径获取大小的异常文件也能安全失败。
    std::array<unsigned char, 4096> encoded{};
    BY_HANDLE_FILE_INFORMATION      info{};
    DWORD                           actual = 0;
    const bool                      loaded =
        GetFileInformationByHandle(file, &info) &&
        !(info.dwFileAttributes &
          (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        info.nNumberOfLinks == 1 && info.nFileSizeHigh == 0 &&
        info.nFileSizeLow > 0 && info.nFileSizeLow <= encoded.size() &&
        ReadFile(file, encoded.data(), info.nFileSizeLow, &actual, nullptr) &&
        actual == info.nFileSizeLow;
    // 完成文件读之后即关闭，解封服务不持有文件句柄。
    CloseHandle(file);
    if ( !loaded ) return false;

    // 解封成功后仍核对字节数，不能把其他 DPAPI 记录当作缓存主密钥。
    // 传入空提示结构和禁止 UI 标志，恢复不依赖桌面可交互状态。
    DATA_BLOB  input{ actual, encoded.data() };
    DATA_BLOB  plain{};
    const bool valid = CryptUnprotectData(&input,
                                          nullptr,
                                          nullptr,
                                          nullptr,
                                          nullptr,
                                          CRYPTPROTECT_UI_FORBIDDEN,
                                          &plain) &&
                       plain.cbData == key.size();
    if ( valid ) std::memcpy(key.data(), plain.pbData, key.size());
    // 系统返回的明文与本函数调用者持有的密钥是不同的两个缓冲区。
    // 包括长度不符但已解封的输出，也要先擦除再归还给操作系统。
    if ( plain.pbData ) {
        SecureZeroMemory(plain.pbData, plain.cbData);
        LocalFree(plain.pbData);
    }
    return valid;
}

/// @brief 创建只能由当前 Windows 用户解封的密钥暂存文件。
/// @param path 只有持排他缓存锁的后台任务可创建的暂存路径。
/// @param key 当前任务私有的固定长度随机主密钥。
/// @details 在写入磁盘前完成 DPAPI 封装，不通过备用路径保存明文。
/// 省略机器级选项，避免同一计算机上的其他系统用户也能读取缓存密钥。
/// 独占创建与正式提交分开，异常退出的暂存项不会被读端发现。
/// @warning 后台调用可能等待系统密码保护服务，禁止在界面线程执行。
/// @return 系统封装、写入和关闭均成功时返回真。
bool writeGalleryCacheKey(const std::filesystem::path& path,
                          const GalleryCacheKey&       key)
{
    // Win32 签名接收可写指针，封装时只借用输入缓冲。
    // 不保存解封密码或额外熵；当前系统用户凭据提供保护。
    DATA_BLOB input{ static_cast<DWORD>(key.size()),
                     const_cast<unsigned char*>(key.data()) };
    DATA_BLOB encoded{};
    if ( !CryptProtectData(&input,
                           L"MusicMapMaker gallery cache",
                           nullptr,
                           nullptr,
                           nullptr,
                           CRYPTPROTECT_UI_FORBIDDEN,
                           &encoded) )
        return false;
    // CREATE_NEW 防止暂存路径被已有文件或由外部建立的重解析点接管。
    const HANDLE file =
        CreateFileW(path.c_str(),
                    GENERIC_WRITE,
                    0,
                    nullptr,
                    CREATE_NEW,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                    nullptr);
    // 只接受完整写出的封装。调用者在失败时清理这一候选文件。
    DWORD      actual = 0;
    const bool written =
        file != INVALID_HANDLE_VALUE &&
        WriteFile(file, encoded.pbData, encoded.cbData, &actual, nullptr) &&
        actual == encoded.cbData;
    const bool closed = file != INVALID_HANDLE_VALUE && CloseHandle(file);
    // 只有完整关闭的候选可交给持锁调用者发布，其余候选不会成为读入口。
    // 封装缓冲来自操作系统，必须通过 DPAPI 文档指定的 LocalFree 释放。
    LocalFree(encoded.pbData);
    return written && closed;
}
}  // namespace MMM::Network::Internal
