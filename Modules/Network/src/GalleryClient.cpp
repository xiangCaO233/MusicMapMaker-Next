#include "network/GalleryClient.h"

#include "GalleryAssetCache.h"
#include "GalleryTransport.h"

#include "config/StagedFile.h"
#include "config/Utf8Path.h"
#include "network/EditorActivityClient.h"

#include <mbedtls/base64.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace MMM::Network
{
namespace
{
/// @brief 上下行固定文件片。末片允许不足，只在已收到确认后推进偏移。
/// @details Base64 结果及 JSON 帧开销小于信令层的单帧上限，
/// 队列只保留最后一片的确认。上限需与服务端单片约定同步。
constexpr std::size_t CHUNK_BYTES = 24000;

/// @brief 客户端每个资源的防御性限制，即使远端配置更大也拒绝无限接收。
/// @details 服务端仍可针对谱面或封面设置更低限额，客户端不放松服务器校验。
constexpr std::uint64_t MAX_TRANSFER_BYTES = 256U * 1024U * 1024U;

/// @brief 仅供没有取消入口的后台资源请求使用，防止预取长期占用文件线程。
/// @details 多次交换共用截止时间；超时后不自行重试发表，避免重复内容。
constexpr auto BACKGROUND_TRANSFER_TIMEOUT = std::chrono::minutes(12);

/// @brief 公开头像的字节和编码预算，两个来源都以同样的边界解码。
constexpr std::size_t MAX_AVATAR_PNG    = 120U * 1024U;
constexpr std::size_t MAX_AVATAR_BASE64 = (MAX_AVATAR_PNG + 2U) / 3U * 4U;

/// @brief 仅接受已通过缓存层或分片协议校验的完整头像编码。
/// @return 有效 PNG 载荷的原始字节，解码失败不保留任何前缀。
std::vector<unsigned char> decodeAvatar(std::string_view encoded)
{
    if ( encoded.empty() || encoded.size() > MAX_AVATAR_BASE64 ) return {};
    const auto* input = reinterpret_cast<const unsigned char*>(encoded.data());
    std::vector<unsigned char> png(MAX_AVATAR_PNG);
    std::size_t                decoded = 0;
    if ( mbedtls_base64_decode(
             png.data(), png.size(), &decoded, input, encoded.size()) != 0 )
        return {};
    // 下游按有效范围读 PNG 头和像素，不把固定缓冲的填充当成文件末尾。
    png.resize(decoded);
    return png;
}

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

/// @brief 复用展览握手和既有单票协议，无需服务端支持新的批量命令。
/// @details 批次只由调用线程持有。连接中断不重放写请求，已确认项仍然有效。
/// @param session 发起此批操作时冻结的凭据，逐帧由传输层附加。
/// @param batch 按帖子和楼层去重的最终选择，输入计数使用默认的未确认值。
/// @return 原序回填计数，保留每项的发送值以便与界面中更新的选择比较。
/// @warning 仅在文件线程执行，连续操作不得在界面线程等待逐条确认。
std::vector<GalleryReaction> setGalleryReactions(
    const GallerySession& session, std::vector<GalleryReaction> batch)
{
    // 每条评论独立提交，不能用最后一个响应代表整批成功或失败。
    // 连接入口无效时不会进入回调，所有计数保留未确认标记。
    static_cast<void>(Internal::withGallerySocket(
        session,
        std::chrono::seconds(20),
        [&](const Internal::GalleryExchange& exchange) {
            for ( auto& item : batch ) {
                const auto reply =
                    exchange({ { "type", "gallery_set_reaction" },
                               { "id", item.m_post },
                               { "entryId", item.m_entry },
                               { "reaction", item.m_value } });
                // exchange 只为完整的协议应答保留版本号，本地传输错误没有版本。
                // 此时无法保证后续应答与请求一一对应，必须结束整条连接的事务。
                if ( !reply.contains("version") ) break;
                // 部分楼层可能已删除，单项业务错误不能丢掉其余楼层的操作。
                // 检查回显身份与有符号选择，避免把缺失的字段当作一次撤销。
                const auto value    = reply.find("reaction");
                const auto likes    = number(reply, "likes");
                const auto dislikes = number(reply, "dislikes");
                // 线上计数为非负整数，界面要做有符号加减，窄化前先排除越界值。
                // 未确认项不以零代替，避免断线时让已有的赞踩数短暂归零。
                if ( reply.contains("error") ||
                     number(reply, "entryId") !=
                         static_cast<std::uint64_t>(item.m_entry) ||
                     value == reply.end() || !value->is_number_integer() ||
                     *value != item.m_value || !likes || !dislikes ||
                     *likes > INT64_MAX || *dislikes > INT64_MAX )
                    continue;
                // 两个计数同时生效，切换方向时不能只覆盖新选中的一侧。
                item.m_likes    = static_cast<std::int64_t>(*likes);
                item.m_dislikes = static_cast<std::int64_t>(*dislikes);
            }
            return nlohmann::json{};
        }));
    return batch;
}

/// @brief 从所有分片重建一个仍公开的头像，并验证该版本的内容摘要。
/// @details 获取第一片也带列表快照的摘要，头像更新时等待下一页提供新摘要。
/// 服务端重新检查每一次读取，隐藏后的条目不能用旧摘要继续下载。
/// @warning 只在文件线程或专用探针调用。字节上限与账号上传契约一致。
std::vector<unsigned char> readGalleryEntryAvatar(const GallerySession& session,
                                                  std::int64_t          postId,
                                                  std::int64_t          entryId,
                                                  std::string_view      digest)
{
    // 摘要兼作请求版本和显示键，格式错误时不建立网络连接。
    // 零保留给帖子发布者。实际目标的实名公开状态由服务器对每片确认。
    if ( postId <= 0 || entryId < 0 || !Internal::validGalleryDigest(digest) )
        return {};
    // 只按本页明确公开的摘要读取，不保存帖子与创作者的对应关系。
    // 同一头像出现在多个帖子或楼层时，磁盘只保留一份已验证的编码。
    if ( auto cached = Internal::readAvatarCache(digest); !cached.empty() )
        return decodeAvatar(cached);
    // 接收上限与账号 PNG 的上传约定一致，缓冲不随服务端声明任意增长。
    // 续页按 Base64 字节定位，与二进制 PNG 的长度和像素数量均无关。
    constexpr std::size_t SLICE = 8U * 1024U;
    std::string           encoded;
    const auto            complete = Internal::withGallerySocket(
        session,
        std::chrono::seconds(20),
        [&](const Internal::GalleryExchange& exchange) -> nlohmann::json {
            // 整张图只建立一次连接，但服务器仍对每一片独立检查公开状态。
            // 后续响应若由换图或匿名切换拒绝，之前收到的部分不会成为有效头像。
            // 帖子头像沿用楼层的分片长度和摘要校验，只切换目标协议类型。
            std::size_t total = 0;
            do {
                const auto response =
                    exchange({ { "type",
                                 entryId == 0 ? "gallery_post_avatar"
                                              : "gallery_entry_avatar" },
                               { "id", postId },
                               { "entryId", entryId },
                               { "offset", encoded.size() },
                               { "avatarDigest", digest } });
                const auto length = number(response, "avatarLength");
                const auto piece  = field(response, "avatarBase64");
                // 仅在确认整图上限后分配缓冲。摘要变化或重新声明长度时废弃全图。
                if ( !length || *length == 0 || *length > MAX_AVATAR_BASE64 ||
                     *length % 4U != 0 ||
                     field(response, "avatarDigest") != digest )
                    return false;
                if ( total == 0 ) {
                    total = static_cast<std::size_t>(*length);
                    // 首片确认后可预留完整有效长度，后续不会为任意响应扩容。
                    encoded.reserve(total);
                }
                // 确保每次响应精确推进一片协议偏移，避免无进展循环或缺片。
                if ( *length != total ||
                     piece.size() != std::min(SLICE, total - encoded.size()) )
                    return false;
                encoded.append(piece);
            } while ( encoded.size() < total );
            return true;
        });
    // 握手、网络和协议失败都保留空结果，调用方继续绘制等尺寸占位。
    if ( complete != true ) return {};

    // 只有本轮所有片段都取得后才发布。取消、换图和半途匿名都不会留下部分对象。
    if ( !Internal::verifyAndCacheAvatar(digest, encoded) ) return {};
    return decodeAvatar(encoded);
}

/// @brief 针对独立公开身份读取头像，复用账户传输的分片实现。
/// @param session 公开请求只读取端点，不能携带访问者的账号令牌。
/// @param creatorId 关系服务公开的稳定标识，响应中的标识必须与之相等。
/// @return 完整且验证通过的头像数据。失败不交付任何局部分片。
/// @param digest 非空时绑定上游摘要。未携带摘要的好友条目允许查询当前头像。
/// @param resolvedDigest 接收本次验证过的内容摘要，供界面按内容共享纹理。
/// @warning 后台请求，任何响应都不能将调用者导向另一头像版本。
std::vector<unsigned char> readPublicCreatorAvatar(
    const GallerySession& session, std::string_view creatorId,
    std::string_view digest, std::string* resolvedDigest)
{
    // 输出字符串由调用方独占，不能与输入视图共享底层存储。
    // 仅显式请求解析版本时才允许省略摘要。旧调用方传错或缺失版本时仍拒绝。
    // 输出先复位，所有早退分支都不能把上次的图像版本留给下一个账号。
    if ( resolvedDigest ) resolvedDigest->clear();
    // 只有协议规定的公开标识才能参与摘要命中，拒绝昵称和匿名占位文字。
    // 未知身份不能仅凭一个曾经使用的摘要绕过账户端点的参数检查。
    if ( creatorId.size() != 32 ||
         creatorId.find_first_not_of("0123456789abcdef") !=
             std::string_view::npos ||
         (digest.empty() ? !resolvedDigest
                         : !Internal::validGalleryDigest(digest)) )
        return {};
    // 没有摘要的好友行仍须确认现版本，防止把旧头像当作当前账号的资料。
    if ( !digest.empty() ) {
        if ( auto cached = Internal::readAvatarCache(digest);
             !cached.empty() ) {
            auto bytes = decodeAvatar(cached);
            if ( resolvedDigest && !bytes.empty() ) *resolvedDigest = digest;
            return bytes;
        }
    }
    // 不复制设备登录令牌。这类署名本来就是用户选择展示的公开头像。
    const auto reply = requestEditorActivity(
        session.m_host,
        session.m_port,
        session.m_tls,
        { { "type", "public_creator" }, { "creatorId", creatorId } });
    // 公开资料首段必须回显原标识。昵称可以改变，不能用作图像归属依据。
    // 传输层负责核对各分片的版本和总长，此处仍要校验首段和完整内容。
    const auto version = field(reply, "avatarDigest");
    if ( field(reply, "creatorId") != creatorId ||
         !Internal::validGalleryDigest(version) ||
         (!digest.empty() && version != digest) )
        return {};

    // 摘要覆盖拼接完成的 Base64 字符串，不能对 PNG 字节重新计算后比较。
    // 空头像也可能带有合法的空串摘要，不为它建立可复用的纹理键。
    // 账户传输层在交付完整分片前已验证摘要。缺长度的旧应答仍须独立校验。
    // 已验证的版本可直接复用，避免另一次打开并重写同一个文件。
    const auto encoded = field(reply, "avatarBase64");
    if ( !reply.contains("avatarLength") &&
         !Internal::verifyAndCacheAvatar(version, encoded) )
        return {};
    auto bytes = decodeAvatar(encoded);
    if ( resolvedDigest && !bytes.empty() ) *resolvedDigest = version;
    return bytes;
}

/// @brief 顺序读取和上传文件，确认后交付可写入展览的资源元数据。
/// 开始与结束沿用单次握手，顺序分块确认可避免每片重新进行 TLS 认证。
/// 路径检查只用于本地输入，后端仍独立执行资源大小限制和上传配额。
/// @details 本地路径只用于打开用户选中的文件；服务器只收到显示名称和资源类别。
/// @param session 持续到最后确认的入口和已绑定账户设备令牌。
/// @param path 本机由用户选择的资源文件。
/// @param kind 协议资源类别，服务器以此选择大小规则而非磁盘位置。
/// @param progress 由本线程通知已确认的写入边界，空回调不影响传输结果。
/// @return 经服务器确认的资产描述，或完整错误对象。
/// @note 上传与展览公开分成两个阶段。上传响应只有引用，普通访客无法拿到草稿。
/// @warning 仅在后台访问文件系统和网络，函数不保留界面对象。
nlohmann::json uploadGalleryAsset(const GallerySession&        session,
                                  const std::filesystem::path& path,
                                  std::string_view             kind,
                                  const GalleryAssetProgress&  progress,
                                  std::stop_token              stop)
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
    // 调用线程的观察者可以立即显示文件总量。上传开始请求未确认时进度仍为零，
    // 并且不会因源文件已经存在而在打开网络连接前虚增确认字节。
    // 文件长度已就绪，但只有服务端逐块确认后才能增加进度。
    if ( progress ) progress(0, size, GalleryAssetTransferStage::Transferring);
    return Internal::withGallerySocket(
        session,
        BACKGROUND_TRANSFER_TIMEOUT,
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
                // 回调只观察服务端确认的偏移；失败应答不会把已经读取的本机字节算成功。
                if ( progress )
                    progress(
                        offset, size, GalleryAssetTransferStage::Transferring);
            }
            // 文件在开始后增长也算失败。未发表的半成品最终由服务端清理。
            if ( input.peek() != std::char_traits<char>::eof() )
                return { { "error", "file_changed" } };
            // 始终分开报告末片确认与完整对象提交。两者之间后端仍可能校验失败。
            // 服务端完成落盘前，不能将临时 ID 当作可发表的资源。
            if ( progress )
                progress(size, size, GalleryAssetTransferStage::Finalizing);
            reply = exchange(
                { { "type", "gallery_upload_finish" }, { "assetId", id } });
            if ( reply.contains("error") ) return reply;
            // 发布清单固定服务端计算的摘要，以便其他客户端可验证缓存副本。
            const auto digest = field(reply, "sha256");
            // 发表清单只引用后端已确认的身份及长度，不推测超时前是否完成。
            if ( field(reply, "assetId") != id ||
                 number(reply, "size") != size ||
                 !Internal::validGalleryDigest(digest) )
                return { { "error", "invalid_response" } };
            // 本机绝对路径从不发给服务。对外只提供与帖内清单匹配的文件名。
            return { { "asset",
                       { { "id", id },
                         { "name", Config::pathToUtf8(path.filename()) },
                         { "kind", kind },
                         { "size", size },
                         { "sha256", digest } } } };
        },
        stop);
}

namespace
{
/// @brief 下载并验证服务端已发表的资产描述，不把未验证的字节写到用户正式路径。
/// @param exchange 与读取发表摘要相同的连接，过程中不会切换账户或服务器。
/// @param manifest 固定长度和预期 SHA-256；二者都已通过元数据接口校验。
/// @param assetId 只用于请求资源，不能作为本地文件名或数组下标。
/// @param destination 成功时交付完整资源；断线、损坏或短写不会替换既有文件。
/// @param progress 可选观察者，分片写入暂存文件后才推进，不等于正式交付。
/// @note 单个对象通过有界分块流向暂存输出。哈希在写入时计算，不另保留完整缓冲。
nlohmann::json fetchGalleryAsset(const Internal::GalleryExchange&      exchange,
                                 const Internal::GalleryAssetManifest& manifest,
                                 std::string_view                      assetId,
                                 const std::filesystem::path& destination,
                                 const GalleryAssetProgress&  progress,
                                 std::stop_token              stop)
{
    // 正式文件在最终校验之后才会创建或替换。既有文件失败时可继续使用。
    Config::StagedOutputFile output(destination, std::ios::binary);
    if ( !output.stream() ) return { { "error", "file_write_failed" } };
    std::array<unsigned char, CHUNK_BYTES> piece{};
    // 直接消费 Base64 解码后的实际数据。服务端元数据字段不参与本地哈希。
    Internal::GalleryAssetDigest hash;
    // 同一个对象即使本地缓存不存在，也在拿到合法清单之后才显示可信总量。
    if ( progress )
        progress(0, manifest.m_size, GalleryAssetTransferStage::Transferring);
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
        // 发布给 UI 的是已写入暂存文件的数量。校验和重命名仍由后续阶段负责。
        if ( progress )
            progress(offset,
                     manifest.m_size,
                     GalleryAssetTransferStage::Transferring);
    }
    // 长度足够仍无法证明内容正确。哈希不匹配时，同卷暂存文件被析构回收。
    if ( progress )
        progress(manifest.m_size,
                 manifest.m_size,
                 GalleryAssetTransferStage::Finalizing);
    if ( !hash.matches(manifest.m_sha256) )
        return { { "error", "asset_digest_mismatch" } };
    // 再检查暂存文件的关闭和重命名，避免把写入缓存中的内容当作已同步到目标。
    // 暂存写入正确不代表目标已就绪。提交还可能因同名文件被其他应用锁定而失败。
    // 末块已到达时仍可能取消。此时只回收暂存文件，不替换已有目标。
    if ( stop.stop_requested() ) return { { "error", "cancelled" } };
    if ( !output.commit() ) return { { "error", "file_write_failed" } };
    // 缓存由上层在交付成功后维护，不写入用户选定路径内的资源索引。
    return { { "downloaded", true } };
}
}  // namespace

/// @brief 查询已发表资源清单，优先复制本机已验证的资产。
/// @param session 展览服务器和本次私有或公开访问会话。
/// @param assetId 兼容封面列表和详情资产的服务器引用。
/// @param destination 预览或用户下载所需的正式本地路径。
/// @param progress 可选观察者，只在已取得合法摘要或处理分片时通知。
/// @return 完整下载或读取缓存时返回 downloaded；失败时给出稳定错误。
/// @details 只从服务器获取一次短摘要，命中时不产生资源分片请求。
/// 若客户端缓存不可写或已达到限额，仍可交付经过摘要验证的下载。
/// @warning 只由后台文件任务调用。不在渲染路径扫描缓存。
/// @note 上传后内容以不可覆写的发布摘要为准；文件更新应产生新的资产引用。
/// 已验证的缓存可以复用到附带相同内容的其他条目。
nlohmann::json downloadGalleryAsset(const GallerySession&        session,
                                    std::string_view             assetId,
                                    const std::filesystem::path& destination,
                                    const GalleryAssetProgress&  progress,
                                    std::stop_token              stop,
                                    std::string_view             expectedDigest)
{
    return Internal::withGallerySocket(
        session,
        BACKGROUND_TRANSFER_TIMEOUT,
        [&](const Internal::GalleryExchange& exchange) -> nlohmann::json {
            const auto reply = exchange(
                { { "type", "gallery_asset_info" }, { "assetId", assetId } });
            if ( reply.contains("error") ) return reply;
            // 元数据很小，允许先检查服务器是否仍公开此编号，
            // 然后再把原有内容缓存用作预览，不把本机缓存当作授权依据。
            const auto asset = reply.find("asset");
            if ( asset == reply.end() || !asset->is_object() )
                return { { "error", "invalid_response" } };
            const auto size   = number(*asset, "size");
            const auto digest = field(*asset, "sha256");
            // 无效摘要不能被解释为本机路径；预期长度也须落在客户端约束内。
            if (
                !size || *size == 0 || *size > MAX_TRANSFER_BYTES ||
                field(*asset, "id") != assetId ||
                // 未命中后仍要核对清单，不能把另一版本的像素放到当前封面的纹理键下。
                (!expectedDigest.empty() && digest != expectedDigest) ||
                !Internal::validGalleryDigest(digest) )
                return { { "error", "invalid_response" } };
            // 匿名副本的持久对象必须认证加密，命中仍按明文 SHA-256 核对。
            const auto encrypted = asset->find("encryptedCache");
            const Internal::GalleryAssetManifest manifest{
                *size,
                std::string(digest),
                encrypted != asset->end() && encrypted->is_boolean() &&
                    encrypted->get<bool>()
            };
            // 内容键可跨帖子复用，只有 size 和 SHA-256 全部吻合才报告命中。
            // 多窗口并发读取仍会复制到各自的本机目标。
            // 检查缓存与接收网络分片分属两个阶段。复制或摘要验证失败只回到同一对象
            // 的下载流程，不会复用损坏的字节推进进度。
            if ( progress )
                progress(0, *size, GalleryAssetTransferStage::CheckingCache);
            if ( Internal::readGalleryCache(manifest, destination) ) {
                // 本机文件已经校验并交付。检查期间不会先显示为下载完成。
                if ( progress )
                    progress(*size, *size, GalleryAssetTransferStage::Cached);
                return { { "downloaded", true }, { "cached", true } };
            }

            // 缓存缺失和校验失败走相同传输路径，从零报告网络写入偏移。
            auto result = fetchGalleryAsset(
                exchange, manifest, assetId, destination, progress, stop);
            // 用户文件首先成功交付，再尝试把同一内容加入有空间上限的持久缓存。
            if ( !stop.stop_requested() && !result.contains("error") )
                Internal::storeGalleryCache(manifest, destination);
            // 缓存跳过时仍报告交付结果，用户不依赖缓存目录权限才能保存资产。
            return result;
        },
        stop);
}
}  // namespace MMM::Network
