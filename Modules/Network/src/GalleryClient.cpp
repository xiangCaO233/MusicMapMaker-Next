#include "network/GalleryClient.h"

#include "GalleryTransport.h"

#include "config/StagedFile.h"
#include "config/Utf8Path.h"

#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace MMM::Network
{
namespace
{
/// @brief 已发布资源由可信展览服务确认的长度和摘要。
struct GalleryAssetManifest {
    std::uint64_t m_size;    ///< @brief 原始二进制字节数。
    std::string   m_sha256;  ///< @brief 经过格式检查的 64 位十六进制文本。
};

/// @brief 顺序验证远端分片，比较实际收到的字节和服务端摘要。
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

/// @brief 只接受协议约定的小写十六进制 SHA-256。
[[nodiscard]] bool validGalleryDigest(std::string_view digest);

/// @brief 只调用独占的底层哈希状态，失败不会留下部分匹配结果。
/// @details mbedTLS 上下文由单个下载任务独占，按文件分片逐步更新。
/// 初始失败时所有后续步骤保持失效，无法将空摘要误判为正确结果。
GalleryAssetDigest::GalleryAssetDigest()
{
    // 固定使用 SHA-256；SHA-224 使用同族接口但不能比对服务端清单。
    mbedtls_sha256_init(&m_state);
    m_valid = mbedtls_sha256_starts(&m_state, 0) == 0;
}

/// @brief 哈希正常完成、短读或文件错误均走同一个释放路径。
GalleryAssetDigest::~GalleryAssetDigest()
{
    // 即使 starts 失败，init 已完成，仍应释放上下文。
    mbedtls_sha256_free(&m_state);
}

/// @brief 按接收顺序消费经过 Base64 解码的原始分片。
/// @param bytes 按输出顺序取得的实际数据，不接受派生字符串或元数据。
/// @param size 当前分片有效长度，最后一片可以小于传输块。
bool GalleryAssetDigest::update(const unsigned char* bytes, std::size_t size)
{
    // 前一片校验失败后跳过所有库调用，保留第一次错误。
    m_valid = m_valid && mbedtls_sha256_update(&m_state, bytes, size) == 0;
    return m_valid;
}

/// @brief 将实际接收的内容与发布清单中的摘要逐字节比对。
/// @param expected 服务端完成上传后保存的小写十六进制摘要。
/// @return 只有最终 SHA-256 的全部字节都匹配时才返回真。
/// @note 该摘要是完整性标识，不是会话凭据，比较无需保密时序。
bool GalleryAssetDigest::matches(std::string_view expected)
{
    // 先检查输出格式，再结束库状态，避免读取不足 64 字节的比较串。
    std::array<unsigned char, 32> digest{};
    if ( !m_valid || !validGalleryDigest(expected) ||
         mbedtls_sha256_finish(&m_state, digest.data()) != 0 )
        return false;
    static constexpr std::string_view HEX = "0123456789abcdef";
    // 逐半字节对照现有文本，省去构造独立摘要字符串。
    for ( std::size_t i = 0; i < digest.size(); ++i ) {
        if ( HEX[digest[i] >> 4U] != expected[2U * i] ||
             HEX[digest[i] & 15U] != expected[2U * i + 1U] )
            return false;
    }
    return true;
}

/// @brief 验证固定长度、固定字符表的小写 SHA-256 表示。
/// @details 先验证长度，逐字节比对才可以按固定偏移读取字符。
bool validGalleryDigest(std::string_view digest)
{
    // 直接比较 ASCII 范围，避免区域设置扩展协议所接受的字符。
    return digest.size() == 64 &&
           std::ranges::all_of(digest, [](char character) {
               return (character >= '0' && character <= '9') ||
                      (character >= 'a' && character <= 'f');
           });
}

/// @brief 上下行固定文件片。末片允许不足，只在已收到确认后推进偏移。
/// @details Base64 结果及 JSON 帧开销小于信令层的单帧上限，
/// 队列只保留最后一片的确认。上限需与服务端单片约定同步。
constexpr std::size_t CHUNK_BYTES = 24000;

/// @brief 客户端每个资源的防御性限制，即使远端配置更大也拒绝无限接收。
/// @details 服务端仍可针对谱面或封面设置更低限额，客户端不放松服务器校验。
constexpr std::uint64_t MAX_TRANSFER_BYTES = 256U * 1024U * 1024U;

/// @brief 一整个资源的截止时间 ‒ 进展不能无限延长事务。
/// @details 多次交换共用截止时间；超时后不自行重试发表，避免重复内容。
constexpr auto TRANSFER_TIMEOUT = std::chrono::minutes(12);

/// @brief 借用已解析的字符串，以空串表示字段缺失或类型不符。
/// @param value 已由传输层完成版本校验的对象。
/// @param key 约定的返回字段名。
/// @return 借用源 JSON 的值，须在下一次交换覆盖源对象之前消费。
std::string_view field(const nlohmann::json& value, const char* key)
{
    const auto it = value.find(key);
    return it != value.end() && it->is_string()
               ? std::string_view(it->get_ref<const std::string&>())
               : std::string_view{};
}

/// @brief 只接受真实的无符号 JSON 偏移和长度，避免截断、负数回绕。
/// @param value 服务端的应答，可能缺少业务字段。
/// @param key 待校验的数值字段名。
/// @return 业务偏移或字节数，字段缺失、为浮点数或者为负时返回空值。
std::optional<std::uint64_t> number(const nlohmann::json& value,
                                    const char*           key)
{
    // 不使用隐式 JSON 数值转换。截断的偏移会导致错误的确认位置。
    const auto it = value.find(key);
    if ( it == value.end() || !it->is_number_unsigned() ) return std::nullopt;
    return it->get<std::uint64_t>();
}

/// @brief 以 Base64 包装单片任意二进制数据，不把资源解释成 UTF-8。
/// @param bytes 由调用者持有的一段固定上限输入。
/// @param length 此片实际读取长度，尾块允许小于 CHUNK_BYTES。
/// @return 只含协议接受的字母表，编码失败不会产生部分结果。
std::string encode(const unsigned char* bytes, std::size_t length)
{
    // mbedTLS 为编码末尾额外写入 NUL，返回长度不含终止符。
    // 缓冲容量从已知片长计算，不从远端数据取得。末尾补齐字节由库负责。
    std::string text((length + 2U) / 3U * 4U + 1U, '\0');
    std::size_t encoded = 0;
    if ( mbedtls_base64_encode(reinterpret_cast<unsigned char*>(text.data()),
                               text.size(),
                               &encoded,
                               bytes,
                               length) != 0 )
        return {};
    text.resize(encoded);
    return text;
}
}  // namespace

/// @brief 只发送一份控制请求，禁止在失败后自动重发写操作。
/// @param session 账号入口与只读或写入权限快照。
/// @param request 一个 JSON 操作，由共享握手代码补齐协议版本和凭据。
/// @return 展览业务结果或可供调用方显示的稳定错误码。
/// @warning 网络阻塞只存在于后台任务，界面不应等待此调用。
nlohmann::json requestGallery(const GallerySession& session,
                              nlohmann::json        request)
{
    // 普通请求使用独立短时限，避免列表和评论沿用长时间文件传输上限。
    return Internal::withGallerySocket(
        session,
        std::chrono::seconds(20),
        [&](const Internal::GalleryExchange& exchange) {
            return exchange(std::move(request));
        });
}

/// @brief 顺序读取和上传文件，确认后交付可写入展览的资源元数据。
/// 开始与结束沿用单次握手，顺序分块确认可避免每片重新进行 TLS 认证。
/// 路径检查只用于本地输入，后端仍独立执行资源大小限制和上传配额。
/// @details 本地路径只用于打开用户选中的文件；服务器只收到显示名称和资源类别。
/// @param session 持续到最后确认的入口和已绑定账户设备令牌。
/// @param path 本机由用户选择的资源文件。
/// @param kind 协议资源类别，服务器以此选择大小规则而非磁盘位置。
/// @return 经服务器确认的资产描述，或完整错误对象。
/// @note 上传与展览公开分成两个阶段。上传响应只有引用，普通访客无法拿到草稿。
/// @warning 仅在后台访问文件系统和网络，函数不保留界面对象。
nlohmann::json uploadGalleryAsset(const GallerySession&        session,
                                  const std::filesystem::path& path,
                                  std::string_view             kind)
{
    // 显式检查普通文件，避免把设备、目录或无界管道作为上传输入。
    std::error_code error;
    if ( !std::filesystem::is_regular_file(path, error) )
        return { { "error", "invalid_file" } };
    // 大小在发出握手前验证。文件如果随后变化，读取循环仍受初始范围限制。
    const auto size = std::filesystem::file_size(path, error);
    if ( error || size == 0 || size > MAX_TRANSFER_BYTES )
        return { { "error", "invalid_file_size" } };
    // 固定绝对输入流允许调用者文件名含任意本地字符；传输使用 UTF-8 短名称。
    std::ifstream input(path, std::ios::binary);
    if ( !input ) return { { "error", "file_read_failed" } };
    return Internal::withGallerySocket(
        session,
        TRANSFER_TIMEOUT,
        [&](const Internal::GalleryExchange& exchange) -> nlohmann::json {
            // 创建草稿由服务端分配不透明 ID，本机没有指定后端路径的权限。
            auto reply = exchange({ { "type", "gallery_upload_begin" },
                                    { "kind", kind },
                                    { "size", size } });
            if ( reply.contains("error") ) return reply;
            // ID 每次交易固定。只接纳从零开始的服务端确认，不能跳过本机的前缀。
            const std::string id(field(reply, "assetId"));
            if ( id.empty() || number(reply, "offset") != 0U )
                return { { "error", "invalid_response" } };
            std::array<unsigned char, CHUNK_BYTES> piece{};
            // 顺序上传给服务端固定的前缀，避免并行写入同一个草稿文件。
            // 连接中断后当前事务失效，客户端不延续到另一账户或另一台服务器。
            for ( std::uint64_t offset = 0; offset < size; ) {
                // 用声明长度约束读取量。文件被截短时不提交半份资源。
                const auto length = static_cast<std::size_t>(
                    std::min<std::uint64_t>(piece.size(), size - offset));
                input.read(reinterpret_cast<char*>(piece.data()),
                           static_cast<std::streamsize>(length));
                if ( !input ) return { { "error", "file_read_failed" } };
                const auto encoded = encode(piece.data(), length);
                if ( encoded.empty() )
                    return { { "error", "file_read_failed" } };
                reply = exchange({ { "type", "gallery_upload_chunk" },
                                   { "assetId", id },
                                   { "offset", offset },
                                   { "data", encoded } });
                if ( reply.contains("error") ) return reply;
                // 只确认精确的字节边界，防止错位重传或无限循环。
                offset += length;
                if ( number(reply, "offset") != offset )
                    return { { "error", "invalid_response" } };
            }
            // 文件在开始后增长也算失败。未发表的半成品最终由服务端清理。
            if ( input.peek() != std::char_traits<char>::eof() )
                return { { "error", "file_changed" } };
            // 服务端完成落盘前，不能将临时 ID 当作可发表的资源。
            reply = exchange(
                { { "type", "gallery_upload_finish" }, { "assetId", id } });
            if ( reply.contains("error") ) return reply;
            // 发布清单固定服务端计算的摘要，以便下载客户端验证收到的数据。
            const auto digest = field(reply, "sha256");
            // 发表清单只引用后端已确认的身份及长度，不推测超时前是否完成。
            if ( field(reply, "assetId") != id ||
                 number(reply, "size") != size || !validGalleryDigest(digest) )
                return { { "error", "invalid_response" } };
            // 本机绝对路径从不发给服务。对外只提供与帖内清单匹配的文件名。
            return { { "asset",
                       { { "id", id },
                         { "name", Config::pathToUtf8(path.filename()) },
                         { "kind", kind },
                         { "size", size },
                         { "sha256", digest } } } };
        });
}

namespace
{
/// @brief 下载并验证服务端已发表的资产描述，不把未验证的字节写到用户正式路径。
/// @param exchange 与读取发表摘要相同的连接，过程中不会切换账户或服务器。
/// @param manifest 固定长度和预期 SHA-256；二者都已通过元数据接口校验。
/// @param assetId 只用于请求资源，不能作为本地文件名或数组下标。
/// @param destination 成功时交付完整资源；断线、损坏或短写不会替换既有文件。
/// @note 单个对象通过有界分块流向暂存输出。哈希在写入时计算，不另保留完整缓冲。
nlohmann::json fetchGalleryAsset(const Internal::GalleryExchange& exchange,
                                 const GalleryAssetManifest&      manifest,
                                 std::string_view                 assetId,
                                 const std::filesystem::path&     destination)
{
    // 正式文件在最终校验之后才会创建或替换。既有文件失败时可继续使用。
    Config::StagedOutputFile output(destination, std::ios::binary);
    if ( !output.stream() ) return { { "error", "file_write_failed" } };
    std::array<unsigned char, CHUNK_BYTES> piece{};
    // 直接消费 Base64 解码后的实际数据。服务端元数据字段不参与本地哈希。
    GalleryAssetDigest hash;
    // 各轮消费上一片确认的边界，收尾时用固定 manifest 大小判断结束。
    for ( std::uint64_t offset = 0; offset < manifest.m_size; ) {
        const auto reply = exchange({ { "type", "gallery_asset_chunk" },
                                      { "assetId", assetId },
                                      { "offset", offset } });
        if ( reply.contains("error") ) return reply;
        // 从零到末尾的完整顺序和总长都须与已经读到的发表摘要对应。
        if ( number(reply, "total") != manifest.m_size ||
             number(reply, "offset") != offset )
            return { { "error", "invalid_response" } };
        // 仅接纳确实含有本片数据的回复；缺失字段不交给解码库。
        const auto  encoded = field(reply, "data");
        std::size_t decoded = 0;
        // 末块只能填充剩余字节。前面各块必须填满固定工作区，空块不能推进。
        if ( encoded.empty() ||
             mbedtls_base64_decode(
                 piece.data(),
                 piece.size(),
                 &decoded,
                 reinterpret_cast<const unsigned char*>(encoded.data()),
                 encoded.size()) != 0 ||
             decoded != std::min<std::uint64_t>(piece.size(),
                                                manifest.m_size - offset) ||
             !hash.update(piece.data(), decoded) )
            return { { "error", "invalid_response" } };
        // 写入及哈希完成后才累加偏移。磁盘失败不会变成成功或跳往下一片。
        output.stream().write(reinterpret_cast<const char*>(piece.data()),
                              static_cast<std::streamsize>(decoded));
        if ( !output.stream() ) return { { "error", "file_write_failed" } };
        offset += decoded;
    }
    // 长度足够仍无法证明内容正确。哈希不匹配时，同卷暂存文件被析构回收。
    if ( !hash.matches(manifest.m_sha256) )
        return { { "error", "asset_digest_mismatch" } };
    // 暂存写入正确不代表目标已就绪。提交还可能因同名文件被其他应用锁定而失败。
    if ( !output.commit() ) return { { "error", "file_write_failed" } };
    return { { "downloaded", true } };
}
}  // namespace

/// @brief 下载已发表的展览资产并校验原始数据。
/// @param session 展览服务器和本次私有或公开访问会话。
/// @param assetId 兼容封面列表和详情资产的服务器引用。
/// @param destination 预览或用户下载所需的正式本地路径。
/// @return 完成完整性验证并交付时返回 downloaded，失败时给出稳定错误。
/// @details 固定发表元数据后才逐片获取资源，同一连接负责本次请求。
/// @warning 只由后台文件任务调用。网络及磁盘操作可能阻塞。
/// @note 上传后内容以不可覆写的发布摘要为准；文件更新应产生新的资产引用。
nlohmann::json downloadGalleryAsset(const GallerySession&        session,
                                    std::string_view             assetId,
                                    const std::filesystem::path& destination)
{
    return Internal::withGallerySocket(
        session,
        TRANSFER_TIMEOUT,
        [&](const Internal::GalleryExchange& exchange) -> nlohmann::json {
            const auto reply = exchange(
                { { "type", "gallery_asset_info" }, { "assetId", assetId } });
            if ( reply.contains("error") ) return reply;
            // 先确认服务器允许读取该编号，并固定随后用于核对的发表摘要。
            const auto asset = reply.find("asset");
            if ( asset == reply.end() || !asset->is_object() )
                return { { "error", "invalid_response" } };
            const auto size   = number(*asset, "size");
            const auto digest = field(*asset, "sha256");
            // 摘要必须符合协议格式，预期长度也须落在客户端约束内。
            if ( !size || *size == 0 || *size > MAX_TRANSFER_BYTES ||
                 field(*asset, "id") != assetId || !validGalleryDigest(digest) )
                return { { "error", "invalid_response" } };
            const GalleryAssetManifest manifest{ *size, std::string(digest) };
            // 按清单逐片接收；目标文件只有在收到完整内容后才替换。
            return fetchGalleryAsset(exchange, manifest, assetId, destination);
        });
}
}  // namespace MMM::Network
