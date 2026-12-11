#include "GalleryAssetCache.h"

#include "config/AppPaths.h"
#include "config/StagedFile.h"
#include "config/Utf8Path.h"

#include <mbedtls/entropy.h>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <istream>
#include <limits>
#include <ostream>
#include <string>
#include <system_error>
#include <vector>

namespace MMM::Network::Internal
{
namespace
{
namespace Fs = std::filesystem;

/// @brief 每个本机 MMM 配置的持久展览资产硬容量，按对象的实际文件字节数计数。
/// @details 内容按对象的实际磁盘字节计费，加密开销随密文一起预留。
/// 一次原子重命名把计入额度的临时文件变成正式对象，不会同时占两份空间。
/// 密钥和锁只保存固定大小的配置状态，容量算法不会把它们误认作可淘汰资产。
constexpr std::uint64_t CACHE_LIMIT = 512U * 1024U * 1024U;

/// @brief 加密对象按固定分块认证，后台线程只需要少量固定缓冲。
constexpr std::size_t CACHE_BLOCK_BYTES = 32U * 1024U;
/// @brief 每个对象独立随机前缀，随后附加无重复的 32 位块序号构成 GCM Nonce。
/// @details 每次重写都重新生成前缀；相同主密钥、相同资源也不沿用旧 Nonce。
constexpr std::size_t CACHE_NONCE_PREFIX_BYTES = 12U;
/// @brief 为每块保留完整的 128 位 AES-GCM 认证标签。
constexpr std::size_t CACHE_TAG_BYTES = 16U;
/// @brief 区分加密文件版本和同一内容摘要对应的旧普通文件。
constexpr std::array<unsigned char, 8> CACHE_CIPHER_MAGIC{ 'M', 'M', 'M', 'G',
                                                           'C', 'M', '0', '1' };

/// @brief 密钥在单次文件任务中使用，退出作用域前主动清零。
struct CacheKey {
    GalleryCacheKey m_bytes{};  ///< @brief 设备密钥的本次局部副本。

    /// @brief 成功、失败和提前返回均擦除密钥，不依赖普通赋零被编译器保留。
    ~CacheKey() { mbedtls_platform_zeroize(m_bytes.data(), m_bytes.size()); }
};

/// @brief GCM 密钥上下文跨本对象的各块复用，析构时由 mbedTLS 释放。
struct CacheCipher {
    mbedtls_gcm_context m_context;  ///< @brief 仅当前任务读写的密码上下文。

    /// @brief 初始化本次对象的独占 GCM 上下文。
    CacheCipher() { mbedtls_gcm_init(&m_context); }
    /// @brief 释放上下文及其扩展密钥状态。
    ~CacheCipher() { mbedtls_gcm_free(&m_context); }
};

/// @brief 从 mbedTLS 系统熵池取得一个固定长度的密钥或随机前缀。
/// @param bytes 仅在本次后台文件任务使用的非空目标缓冲区。
/// @param size 目标长度，密钥为 32 字节、随机前缀为 12 字节。
/// @return 系统随机源失败时返回假，不使用可预测替代值。
/// @warning 获取系统熵源仅在实际写入加密对象或生成主密钥时执行。
bool randomBytes(unsigned char* bytes, std::size_t size)
{
    // 每次只提取一个小缓冲，熵池由本次任务独占，不在多个线程之间复用。
    mbedtls_entropy_context entropy;
    mbedtls_entropy_init(&entropy);
    const int result = mbedtls_entropy_func(&entropy, bytes, size);
    mbedtls_entropy_free(&entropy);
    return result == 0;
}

/// @brief 基于可信明文长度推导密文和标签的总字节数。
/// @pre 长度非零，且调用方已将其限制在缓存硬容量内。
/// @return 完整缓存对象占用的实际文件字节数。
/// @details 相同计算也用于读前校验，声明的明文长度不会被不可信头部改变。
std::uint64_t encryptedCacheSize(std::uint64_t plainSize)
{
    // 每个分块（包括最后的短块）有独立标签。只有首部包含随机前缀。
    const auto blocks = (plainSize - 1) / CACHE_BLOCK_BYTES + 1;
    return CACHE_CIPHER_MAGIC.size() + CACHE_NONCE_PREFIX_BYTES + plainSize +
           blocks * CACHE_TAG_BYTES;
}

/// @brief 从本配置载入设备密钥，必要时原子创建一个新的私有文件。
/// @param directory 已由缓存锁保护的对象目录。
/// @param key 接收设备密钥的局部副本。
/// @param allowCreate 仅持有排他写锁的调用者可生成或替换本地密钥。
/// @details 存储位置不使用用户账号或服务端摘要，切换登录身份不会丢失缓存能力。
/// 密钥文件独立于内容记录，权限由平台代码在写入前建立。
/// 丢失密钥时只通过重新下载恢复对象，不尝试将密文解释为普通缓存。
bool readOrCreateKey(const Fs::path& directory, CacheKey& key, bool allowCreate)
{
    const auto path = directory / ".key-v1";
    if ( loadGalleryCacheKey(path, key.m_bytes) ) return true;
    // 共享锁下不会修复密钥，避免其他读者与新密钥交错。
    if ( !allowCreate ) return false;

    std::error_code error;
    const auto      status = Fs::symlink_status(path, error);
    // 非普通文件不属于密钥维护。替换损坏的普通密钥后，旧密文只能重新下载。
    if ( error && error != std::errc::no_such_file_or_directory ) return false;
    if ( Fs::exists(status) && !Fs::is_regular_file(status) ) return false;
    if ( !randomBytes(key.m_bytes.data(), key.m_bytes.size()) ) return false;

    const auto staged = directory / ".incoming-key";
    // 只有持锁写入方会接触固定暂存路径。进程异常退出可留下局部文件。
    Fs::remove(staged, error);
    if ( error ) return false;
    // 同卷重命名是正式密钥唯一的发布事件，不留下部分成功的记录。
    if ( writeGalleryCacheKey(staged, key.m_bytes) ) {
        Fs::rename(staged, path, error);
        if ( !error ) return true;
    }
    Fs::remove(staged, error);
    return false;
}

/// @brief 专用目录可独立删除或升级，避免把用户另存或谱面项目文件当作缓存。
/// @return 与当前已有 MMM 配置隔离策略一致的缓存位置。
/// @warning 只能在后台文件任务调用，配置目录查询本身可能创建父目录。
Fs::path cacheDirectory()
{
    return Config::AppPaths::configRootPath() / "gallery-cache" / "objects-v1";
}

/// @brief 只有完整读到已声明的内容并验证摘要才把临时输出交给调用方。
/// @details 使用固定内存分块，不因为远端的音频或缓存文件很大就等量分配。
/// @param source 由本机访问控制和路径约束保护的缓存对象或刚交付文件。
/// @param destination 输出暂存流，失败时调用方必须丢弃它。
/// @param manifest 服务端发表资源时确认的长度与 256 位摘要。
bool copyVerified(const Fs::path& source, std::ostream& destination,
                  const GalleryAssetManifest& manifest)
{
    std::error_code error;
    // 预检大小可快速发现损坏；之后仍验证读取长度，防止读取过程被截短。
    if ( !Fs::is_regular_file(Fs::symlink_status(source, error)) || error ||
         Fs::file_size(source, error) != manifest.m_size || error )
        return false;
    // 使用二进制流，避免平台文本模式改变原始谱面、音频和封面字节。
    std::ifstream input(source, std::ios::binary);
    if ( !input ) return false;
    GalleryAssetDigest                           hash;
    std::array<unsigned char, CACHE_BLOCK_BYTES> piece{};
    // 剩余量从已知清单推导，读取中的增长或截断都不能得到成功摘要。
    for ( auto remaining = manifest.m_size; remaining > 0; ) {
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(piece.size(), remaining));
        // 哈希校验的就是流入目标的字节，而非另一次独立打开所得的副本。
        input.read(reinterpret_cast<char*>(piece.data()),
                   static_cast<std::streamsize>(count));
        if ( !input || !hash.update(piece.data(), count) ) return false;
        destination.write(reinterpret_cast<const char*>(piece.data()),
                          static_cast<std::streamsize>(count));
        if ( !destination ) return false;
        remaining -= count;
    }
    // 额外检查一次 EOF，防止只校验到本机文件预期长度的共同前缀。
    return input.peek() == std::char_traits<char>::eof() && !input.bad() &&
           hash.matches(manifest.m_sha256);
}

/// @brief 读取指定长度的二进制缓存记录，拒绝截断或 I/O 失败。
/// @param input 已定位到记录边界的源流。
/// @param bytes 定长缓冲区；最后一块通过 count 缩短。
/// @param count 记录本次应读出的字节数。
/// @return 已获得完整记录时返回真；调用方不处理短读的部分记录。
bool readBytes(std::istream& input, unsigned char* bytes, std::size_t count)
{
    return static_cast<bool>(input.read(reinterpret_cast<char*>(bytes),
                                        static_cast<std::streamsize>(count)));
}

/// @brief 写入定长缓存记录，保证二进制内容不经字符编码转换。
/// @param output 已定位到记录边界的目标流。
/// @param bytes 待写字节。
/// @param count 本次记录应写入的字节数。
/// @return 目标仍可写时返回真；后续关闭仍需要单独校验。
bool writeBytes(std::ostream& output, const unsigned char* bytes,
                std::size_t count)
{
    return static_cast<bool>(output.write(reinterpret_cast<const char*>(bytes),
                                          static_cast<std::streamsize>(count)));
}

/// @brief 在明文文件和本地认证缓存之间顺序转换，并校验可信清单摘要。
/// @param source 输入路径，由调用方持有同一配置下的缓存锁。
/// @param output 未发布的目标流，任一检查失败都丢弃整个目标。
/// @param manifest 公开变体的固定大小和摘要，不包含私有 Creator。
/// @param key 本配置用于加密缓存的私有设备密钥。
/// @param encrypt 真表示生成持久密文，假表示认证后导出到本次会话。
/// @details 文件头是版本魔数与 96 位随机前缀，分块依次保存等长密文及标签。
/// 每块使用随机前缀和位置派生 Nonce，附加认证数据绑定同一清单摘要。
/// 解密先认证再写入暂存文件，最终明文 SHA-256 仍与服务器清单核对。
/// 相同摘要的明文和密文共用对象名，切换策略时不会保留另一份缓存副本。
/// @warning 固定块限定了文件任务的内存峰值，不应引入随资产大小增长的缓冲。
bool copyEncrypted(const Fs::path& source, std::ostream& output,
                   const GalleryAssetManifest& manifest, const CacheKey& key,
                   bool encrypt)
{
    std::error_code error;
    const auto      expectedSize =
        encrypt ? manifest.m_size : encryptedCacheSize(manifest.m_size);
    // 在打开流前限制输入长度，避免缓存损坏导致超出预留或读到不同文件类型。
    if ( !Fs::is_regular_file(Fs::symlink_status(source, error)) || error ||
         Fs::file_size(source, error) != expectedSize || error )
        return false;
    std::ifstream input(source, std::ios::binary);
    // 先设置一次 AES-256 密钥扩展，避免每块重复初始化密码上下文。
    CacheCipher cipher;
    if ( !input || mbedtls_gcm_setkey(&cipher.m_context,
                                      MBEDTLS_CIPHER_ID_AES,
                                      key.m_bytes.data(),
                                      key.m_bytes.size() * 8U) != 0 )
        return false;
    std::array<unsigned char, CACHE_NONCE_PREFIX_BYTES + 4U> nonce{};
    if ( encrypt ) {
        // 新写入同一摘要仍生成独立随机前缀，绝不从密码或摘要推导 IV。
        if ( !randomBytes(nonce.data(), CACHE_NONCE_PREFIX_BYTES) ||
             !writeBytes(output,
                         CACHE_CIPHER_MAGIC.data(),
                         CACHE_CIPHER_MAGIC.size()) ||
             !writeBytes(output, nonce.data(), CACHE_NONCE_PREFIX_BYTES) )
            return false;
    } else {
        // Magic 固定验证，随机前缀还会参与每个标签的 Nonce 校验。
        auto magic = CACHE_CIPHER_MAGIC;
        if ( !readBytes(input, magic.data(), magic.size()) ||
             magic != CACHE_CIPHER_MAGIC ||
             !readBytes(input, nonce.data(), CACHE_NONCE_PREFIX_BYTES) )
            return false;
    }
    // 磁盘对象被换名也不能让密文记录归到另一条不同的资源清单。
    const auto* aad =
        reinterpret_cast<const unsigned char*>(manifest.m_sha256.data());
    const auto         aadSize = manifest.m_sha256.size();
    GalleryAssetDigest hash;
    std::array<unsigned char, CACHE_BLOCK_BYTES> plain{};
    std::array<unsigned char, CACHE_BLOCK_BYTES> encrypted{};
    std::array<unsigned char, CACHE_TAG_BYTES>   tag{};
    std::uint32_t                                block = 0;
    for ( auto remaining = manifest.m_size; remaining > 0; ++block ) {
        // 容量上限小于 2^32 个分块，序号在同一个对象内不会回绕。
        const auto count = static_cast<std::size_t>(
            std::min<std::uint64_t>(plain.size(), remaining));
        for ( unsigned offset = 0; offset < 4U; ++offset )
            nonce[CACHE_NONCE_PREFIX_BYTES + offset] =
                static_cast<unsigned char>(block >> (8U * (3U - offset)));
        if ( encrypt ) {
            // 清单摘要对明文计算，输出文件中只保存密文与认证标签。
            if ( !readBytes(input, plain.data(), count) ||
                 !hash.update(plain.data(), count) ||
                 mbedtls_gcm_crypt_and_tag(&cipher.m_context,
                                           MBEDTLS_GCM_ENCRYPT,
                                           count,
                                           nonce.data(),
                                           nonce.size(),
                                           aad,
                                           aadSize,
                                           plain.data(),
                                           encrypted.data(),
                                           tag.size(),
                                           tag.data()) != 0 ||
                 !writeBytes(output, encrypted.data(), count) ||
                 !writeBytes(output, tag.data(), tag.size()) )
                return false;
        } else {
            // 重新排序或重复一个合法块也会失败，因为解密使用块的实际位置。
            // 认证失败的块永不进入目的文件；完整文件校验成功后才发布暂存输出。
            if ( !readBytes(input, encrypted.data(), count) ||
                 !readBytes(input, tag.data(), tag.size()) ||
                 mbedtls_gcm_auth_decrypt(&cipher.m_context,
                                          count,
                                          nonce.data(),
                                          nonce.size(),
                                          aad,
                                          aadSize,
                                          tag.data(),
                                          tag.size(),
                                          encrypted.data(),
                                          plain.data()) != 0 ||
                 !hash.update(plain.data(), count) ||
                 !writeBytes(output, plain.data(), count) )
                return false;
        }
        remaining -= count;
    }
    // 加密前如果本机文件被覆盖或增长，仍不得产生有效缓存对象。
    return input.peek() == std::char_traits<char>::eof() && !input.bad() &&
           hash.matches(manifest.m_sha256);
}

/// @brief 仅保留缓存目录内一个符合固定键规则的可计数文件。
struct CacheObject {
    Fs::path           m_path;     ///< @brief 专用目录里允许维护的对象路径。
    std::uint64_t      m_bytes;    ///< @brief 实际文件字节数，参与硬上限计算。
    Fs::file_time_type m_touched;  ///< @brief 最近一次完整验证并导出的时间。
};

/// @brief 在新对象动工前扣足空间，原子发布时不会叠加两份相同文件。
/// @pre 调用方已取得独占写资格，未开始写入本次固定暂存文件。
/// @note 用成功删除的旧数据计入释放量，不按即将删除的文件估算。
/// 对预留失败返回假，保证不会为了缓存跳过上限检查。
/// @return 空间可用且成功读取所有缓存条目时为真。
/// @param directory 只归展览缓存维护的独立路径。
/// @param needed 本次完整资产大小，调用方已验证其不超过硬上限。
/// @details 只有发生写入缺额才排序。普通缓存命中不会枚举目录。
/// 若磁盘无法删除旧对象，保留当前用户文件并跳过缓存。
bool reserveCacheSpace(const Fs::path& directory, std::uint64_t needed)
{
    std::error_code error;
    // 只枚举这一层专用目录，用户另存和预览临时目录不在回收集合。
    Fs::directory_iterator       item(directory, error);
    const Fs::directory_iterator end;
    std::vector<CacheObject>     candidates;
    std::uint64_t                bytes = 0;
    while ( item != end && !error ) {
        // 此目录只允许十六进制对象名计入持久缓存。锁文件不包含资产数据。
        if ( validGalleryDigest(Config::pathToUtf8(item->path().filename())) &&
             Fs::is_regular_file(item->symlink_status(error)) && !error ) {
            const auto size = item->file_size(error);
            if ( error ||
                 size > std::numeric_limits<std::uint64_t>::max() - bytes )
                return false;
            // 最近读取更新 mtime 作为访问记录。对象内容摘要不依赖文件时间。
            const auto touched = item->last_write_time(error);
            if ( error ) return false;
            bytes += size;
            candidates.push_back({ item->path(), size, touched });
        }
        // 无法统计的条目可能实际占用磁盘，不在统计不完整时继续扩容。
        if ( error ) return false;
        item.increment(error);
    }
    if ( error ) return false;
    if ( bytes <= CACHE_LIMIT - needed ) return true;
    // 移除最旧项直到能容纳整件资源；不靠异步清理实现最终一致的限额。
    std::ranges::sort(candidates, {}, &CacheObject::m_touched);
    for ( const auto& entry : candidates ) {
        // 其他进程可能仍打开文件。只有确认回收成功后才向可用空间记账。
        if ( Fs::remove(entry.m_path, error) && !error ) bytes -= entry.m_bytes;
        if ( bytes <= CACHE_LIMIT - needed ) return true;
    }
    return false;
}
}  // namespace

/// @brief 只调用独占的底层哈希状态，失败不会留下部分匹配结果。
/// @details mbedTLS 上下文由单个任务持有，缓存命中与远端下载不共享状态。
/// 初始失败时所有后续步骤保持失效，无法将空摘要误判为正确结果。
GalleryAssetDigest::GalleryAssetDigest()
{
    mbedtls_sha256_init(&m_state);
    m_valid = mbedtls_sha256_starts(&m_state, 0) == 0;
}

/// @brief 哈希正常完成、短读或文件错误均走同一个释放路径。
GalleryAssetDigest::~GalleryAssetDigest()
{
    mbedtls_sha256_free(&m_state);
}

/// @brief 远端分片复用与校验本地文件相同的顺序更新。
/// @param bytes 按输出顺序取得的实际数据，不接受派生字符串或元数据。
/// @param size 当前分片有效长度，最后一片可以小于传输块。
bool GalleryAssetDigest::update(const unsigned char* bytes, std::size_t size)
{
    m_valid = m_valid && mbedtls_sha256_update(&m_state, bytes, size) == 0;
    return m_valid;
}

/// @brief 转为固定格式比对对象摘要，不只比对文件时间或长度。
/// @param expected 服务端完成上传后保存的小写十六进制摘要。
/// @return 只有最终 SHA-256 的全部字节都匹配时才返回真。
/// @note 该摘要是完整性标识，不是会话凭据，比较无需保密时序。
bool GalleryAssetDigest::matches(std::string_view expected)
{
    std::array<unsigned char, 32> digest{};
    if ( !m_valid || !validGalleryDigest(expected) ||
         mbedtls_sha256_finish(&m_state, digest.data()) != 0 )
        return false;
    static constexpr std::string_view HEX = "0123456789abcdef";
    // 逐半字节对照现有文本，不为每次缓存命中分配独立摘要字符串。
    for ( std::size_t i = 0; i < digest.size(); ++i ) {
        if ( HEX[digest[i] >> 4U] != expected[2U * i] ||
             HEX[digest[i] & 15U] != expected[2U * i + 1U] )
            return false;
    }
    return true;
}

/// @brief 可被用作文件名的完整小写 SHA-256。
/// @details 不允许斜杠、点、路径前缀及不兼容的平台大小写。
/// 远端即使返回不合法摘要，客户端也不会用其访问本机任意路径。
bool validGalleryDigest(std::string_view digest)
{
    return digest.size() == 64 &&
           std::ranges::all_of(digest, [](char character) {
               return (character >= '0' && character <= '9') ||
                      (character >= 'a' && character <= 'f');
           });
}

/// @brief 优先将校验过的本地对象作为用户下载或界面预览的字节来源。
/// @param manifest 已发布资源清单，使用内容摘要而不是帖子编号。
/// @param destination 本机预览临时位置或用户选取的下载目的地。
/// @return 文件完全匹配并成功导出时为真；其它情况交给下载入口恢复。
/// @details 缓存条目来自原子发布。运行中的写入、并发淘汰、篡改或坏盘都可能
/// 让当前读取失败，此时不会把未通过验证的数据交付给调用方。
/// 对于标记加密的清单，即使存在旧格式明文，也必须按密文认证才能命中。
/// @warning 后台调用，缓存命中也需要按大小读取本机对象一次。
bool readGalleryCache(const GalleryAssetManifest& manifest,
                      const Fs::path&             destination)
{
    if ( !validGalleryDigest(manifest.m_sha256) || manifest.m_size == 0 ||
         manifest.m_size > CACHE_LIMIT )
        return false;
    const auto      directory = cacheDirectory();
    const auto      source    = directory / manifest.m_sha256;
    std::error_code error;
    if ( !Fs::is_regular_file(Fs::symlink_status(source, error)) ) return false;
    // 读取期间持共享锁。POSIX 若边读边淘汰，已 unlink 的对象仍占用磁盘，
    // 写入方不能将尚未释放的空间提前计入额度。
    const GalleryCacheLease lease(directory / ".writer", false);
    if ( !lease.acquired() ) return false;
    // 使用独立目的文件而不是硬链接，用户后来编辑已保存文件不会修改缓存内容。
    Config::StagedOutputFile output(destination, std::ios::binary);
    if ( !output.stream() ) return false;
    CacheKey   key;
    const bool verified =
        manifest.m_encrypted
            ? readOrCreateKey(directory, key, false) &&
                  copyEncrypted(source, output.stream(), manifest, key, false)
            : copyVerified(source, output.stream(), manifest);
    // 认证错误和坏 SHA-256 不会更新 LRU，损坏对象可以被正常淘汰。
    if ( !verified || !output.commit() ) return false;
    // 最近访问以验证并提交成功为准。更新时间失败不会使有效数据失效。
    Fs::last_write_time(source, Fs::file_time_type::clock::now(), error);
    return true;
}

/// @brief 把已完成的用户目标另存入有容量限制的专用缓存。
/// @param manifest 刚下载的已发表对象元数据，固定长度用于预留。
/// @param source 调用方已提交且可读取的本机文件。
/// @details 单文件暂存名由进程间写锁独占。异常退出留下的暂存文件已经在额度中，
/// 下次有写入需求再回收，不需要在应用启动时扫描磁盘。
/// 匿名展览变体的公开明文只留在调用方会话文件，持久暂存对象也保存密文。
/// @warning 禁止在渲染中获取写资格或做整个目录维护。
void storeGalleryCache(const GalleryAssetManifest& manifest,
                       const Fs::path&             source)
{
    if ( !validGalleryDigest(manifest.m_sha256) || manifest.m_size == 0 ||
         manifest.m_size > CACHE_LIMIT )
        return;
    // 先算入认证标签与文件首部，避免临近上限时忽略加密文件的额外空间。
    const auto size = manifest.m_encrypted ? encryptedCacheSize(manifest.m_size)
                                           : manifest.m_size;
    if ( size > CACHE_LIMIT ) return;
    const auto      directory = cacheDirectory();
    std::error_code error;
    Fs::create_directories(directory, error);
    if ( error ) return;
    // 所有维护任务争用同一个稳定 OS 锁。缓存不争抢网络连接的生命周期。
    const GalleryCacheLease lease(directory / ".writer");
    if ( !lease.acquired() ) return;
    const auto target = directory / manifest.m_sha256;
    const auto staged = directory / ".incoming";
    // 中断时最多留下这一个临时文件。预留下一次空间前先清理它和损坏的旧对象。
    Fs::remove(staged, error);
    if ( error ) return;
    // 当前写入只在读取缓存失败时发生，按内容路径替换本次坏副本。
    // 其他成功的副本和临时预览资源不在此分支的清理范围。
    // 若目标是旧的普通缓存，先删除它以免同时留下两种存储形式。
    Fs::remove(target, error);
    if ( error || !reserveCacheSpace(directory, size) ) return;

    CacheKey key;
    // 密钥无法安全恢复或生成时跳过缓存，调用方已下载的资源仍然可用。
    if ( manifest.m_encrypted && !readOrCreateKey(directory, key, true) )
        return;
    // 未提交对象永远不会被读缓存路径命中。替换时同卷 rename 无需额外磁盘副本。
    std::ofstream output(staged, std::ios::binary | std::ios::trunc);
    // 用户文件可能已被外部改动，写入缓存前仍使用输出内容计算 SHA-256。
    const auto complete =
        output && (manifest.m_encrypted
                       ? copyEncrypted(source, output, manifest, key, true)
                       : copyVerified(source, output, manifest));
    output.close();
    // close 失败时不执行 rename，防止将缓冲中未落盘的尾块标为有效对象。
    // 摘要校验失败的部分密文也须删除，下一次请求仍由下载路径恢复。
    if ( complete && output ) Fs::rename(staged, target, error);
    if ( !complete || !output || error ) Fs::remove(staged, error);
}
}  // namespace MMM::Network::Internal
