#include "GalleryAssetCache.h"

#include "config/AppPaths.h"
#include "config/StagedFile.h"
#include "config/Utf8Path.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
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

/// @brief 每个本机 MMM 配置的持久展览资产硬容量，按原始文件字节数计数。
/// @details 内容只按对象字节计费，临时文件先预留同样数量，再落盘写入。
/// 一次原子重命名把计入额度的临时文件变成正式对象，不会同时占两份空间。
constexpr std::uint64_t CACHE_LIMIT = 512U * 1024U * 1024U;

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
    GalleryAssetDigest                     hash;
    std::array<unsigned char, 32U * 1024U> piece{};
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
/// @warning 后台调用，缓存命中也需要按大小读取本机对象一次。
bool readGalleryCache(const GalleryAssetManifest& manifest,
                      const Fs::path&             destination)
{
    if ( !validGalleryDigest(manifest.m_sha256) ) return false;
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
    if ( !output.stream() || !copyVerified(source, output.stream(), manifest) ||
         !output.commit() )
        return false;
    // 最近访问以验证并提交成功为准。更新时间失败不会使有效数据失效。
    Fs::last_write_time(source, Fs::file_time_type::clock::now(), error);
    return true;
}

/// @brief 把已完成的用户目标另存入有容量限制的专用缓存。
/// @param manifest 刚下载的已发表对象元数据，固定长度用于预留。
/// @param source 调用方已提交且可读取的本机文件。
/// @details 单文件暂存名由进程间写锁独占。异常退出留下的暂存文件已经在额度中，
/// 下次有写入需求再回收，不需要在应用启动时扫描磁盘。
/// @warning 禁止在渲染中获取写资格或做整个目录维护。
void storeGalleryCache(const GalleryAssetManifest& manifest,
                       const Fs::path&             source)
{
    if ( !validGalleryDigest(manifest.m_sha256) || manifest.m_size == 0 ||
         manifest.m_size > CACHE_LIMIT )
        return;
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
    Fs::remove(target, error);
    if ( error || !reserveCacheSpace(directory, manifest.m_size) ) return;

    // 未提交对象永远不会被读缓存路径命中。替换时同卷 rename 无需额外磁盘副本。
    std::ofstream output(staged, std::ios::binary | std::ios::trunc);
    // 用户文件可能已被外部改动，写入缓存前仍使用输出内容计算 SHA-256。
    const auto complete = output && copyVerified(source, output, manifest);
    output.close();
    // close 失败时不执行 rename，防止将缓冲中未落盘的尾块标为有效对象。
    if ( complete && output ) Fs::rename(staged, target, error);
    if ( !complete || !output || error ) Fs::remove(staged, error);
}
}  // namespace MMM::Network::Internal
