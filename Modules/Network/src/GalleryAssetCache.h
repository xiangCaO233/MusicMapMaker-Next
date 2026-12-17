#pragma once

#include <mbedtls/sha256.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace MMM::Network::Internal
{
/// @brief 已发布资源由可信展览服务确认的长度和摘要。
struct GalleryAssetManifest {
    std::uint64_t m_size;      ///< @brief 原始二进制字节数。
    std::string   m_sha256;    ///< @brief 经过格式检查的 64 位十六进制文本。
    bool m_encrypted = false;  ///< @brief 匿名展览的公开变体需要加密缓存。
};

/// @brief 本配置私有的 AES-256 缓存密钥，不进入资源清单或网络请求。
using GalleryCacheKey = std::array<unsigned char, 32>;

/// @brief 使用操作系统的当前用户保护读取缓存密钥。
/// @param path 由缓存层确定的本地密钥文件。链接和非普通文件无效。
/// @param key 成功时写入固定的二进制密钥；失败后调用方不得使用。
/// @warning 文件工作线程在持缓存锁期间调用。
[[nodiscard]] bool loadGalleryCacheKey(const std::filesystem::path& path,
                                       GalleryCacheKey&             key);

/// @brief 排他创建由当前用户保护的全新密钥暂存文件。
/// @param path 缓存锁持有者独占的同卷暂存路径。
/// @param key 已由系统熵源生成的密钥。
/// @warning 文件工作线程调用，成功后由上层同卷重命名发布。
[[nodiscard]] bool writeGalleryCacheKey(const std::filesystem::path& path,
                                        const GalleryCacheKey&       key);

/// @brief 顺序验证原始资源。远端分片和本地文件使用同样的字节序与摘要。
/// @note 调用者先创建、按片推进、最后比较。同一实例只用于一份对象。
/// @warning 校验文件应在后台顺序读写；这里仅保存固定大小的密码库上下文。
class GalleryAssetDigest
{
public:
    /// @brief 初始化 SHA-256 状态，错误会使后续验证失败。
    GalleryAssetDigest();
    /// @brief 释放当前任务独占的哈希上下文。
    ~GalleryAssetDigest();
    GalleryAssetDigest(const GalleryAssetDigest&)            = delete;
    GalleryAssetDigest& operator=(const GalleryAssetDigest&) = delete;
    /// @brief 按写入顺序消费一段数据，底层失败后保持失效。
    bool update(const unsigned char* bytes, std::size_t size);
    /// @brief 结束摘要并按固定小写编码比较，实例在此后不再使用。
    bool matches(std::string_view expected);

private:
    mbedtls_sha256_context m_state;  ///< @brief 单次校验的独占状态。
    bool                   m_valid;  ///< @brief 初始化和之前的各次操作都成功。
};

/// @brief 验证摘要可作为不透明缓存键。拒绝分隔符、大小写混合或特殊路径。
[[nodiscard]] bool validGalleryDigest(std::string_view digest);

/// @brief 仅缓存与公开投影一致的 Base64 字节，与一般资产共用磁盘上限。
/// @warning 仅限后台任务。缺失、损坏和锁竞争都返回空串，由调用方回源。
[[nodiscard]] std::string readAvatarCache(std::string_view digest);
/// @brief 核对完整编码的摘要后落盘，不保存用户名、账号标识或认证字段。
/// @return 摘要有效即成功，缓存写入失败不能影响已收到的头像。
[[nodiscard]] bool verifyAndCacheAvatar(std::string_view digest,
                                        std::string_view encoded);

/// @brief 校验缓存对象并导出到本地目标。返回假时目标文件保持原状。
/// @warning 由文件工作线程调用，命中时只访问本机文件。
[[nodiscard]] bool readGalleryCache(const GalleryAssetManifest&  manifest,
                                    const std::filesystem::path& destination);

/// @brief 容量不足时淘汰旧对象，校验并保存已经成功交付的本地副本。
/// @details 并发写入以操作系统文件锁为边界，不能缓存时不影响本次下载。
/// @warning 只在文件工作线程调用。最多扫描专用缓存目录的一层。
/// @note 同配置的多个进程共用上限，锁竞争时可以放弃这次插入。
/// 后续请求仍可独立读取、验证或从服务端下载。
void storeGalleryCache(const GalleryAssetManifest&  manifest,
                       const std::filesystem::path& source);

/// @brief 同一配置目录的缓存读写凭据，进程退出后由操作系统自动释放。
/// @details 共享读锁保护正在导出的对象；排他写锁负责淘汰和容量。竞争时不等待。
class GalleryCacheLease
{
public:
    /// @brief 无阻塞尝试获取写入资格。
    /// @param exclusive 写入时为真，导出已有对象时允许其他读取者。
    explicit GalleryCacheLease(const std::filesystem::path& path,
                               bool                         exclusive = true);
    /// @brief 释放写入资格；锁文件本身保留，其他进程继续使用同一节点。
    ~GalleryCacheLease();
    GalleryCacheLease(const GalleryCacheLease&)            = delete;
    GalleryCacheLease& operator=(const GalleryCacheLease&) = delete;
    /// @brief 为真时才可淘汰和写入缓存文件。
    [[nodiscard]] bool acquired() const { return m_handle != -1; }

private:
    std::intptr_t m_handle = -1;  ///< @brief 关闭句柄即释放锁；-1 表示未取到。
};
}  // namespace MMM::Network::Internal
