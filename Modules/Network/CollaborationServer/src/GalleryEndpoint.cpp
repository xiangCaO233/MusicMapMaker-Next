#include "GalleryEndpoint.h"

#include "AccountEndpoint.h"
#include "ActivityStore.h"
#include "GalleryAssetStore.h"
#include "GalleryStore.h"

#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace MMM::Network::CollaborationServer
{
namespace
{
/// @brief 单独限制展览积压，下载和远端对象库延迟不会挤占账户队列。
/// @details
/// 输入帧及序列化回复共用额度。已经离开队列的唯一当前任务至多再占一帧，
/// 不给每个客户端各分配一组独立队列。回收任务不生产待发送的帧。
constexpr std::size_t MAX_GALLERY_FRAMES = 16;

/// @brief 每帧只返回一段头像，给 JSON 元数据和 TLS 记录预留空间。
constexpr std::size_t GALLERY_AVATAR_CHUNK_BYTES = 8U * 1024U;
/// @brief 为账户库中旧数据或人工写入设定独立的头像读取上限。
/// @details 对应账号端允许存储的 120 KiB PNG，加上 Base64 编码开销。
constexpr std::size_t GALLERY_AVATAR_MAX_BYTES = (120U * 1024U + 2) / 3 * 4;

/// @brief 取已经通过 JSON UTF-8 校验的字符串字段。
/// @param input 请求对象或其中一项资源记录；字段不存在视为空值。
/// @param key 固定的协议键名。
/// @return 在源对象存活且未改动时可借用的 UTF-8 文本。
/// @note 不经 C 风格字符串接口读取，来路不明的嵌入 NUL 会保留供字段校验。
std::string_view field(const nlohmann::json& input, const char* key)
{
    const auto it = input.find(key);
    return it != input.end() && it->is_string()
               ? std::string_view(it->get_ref<const std::string&>())
               : std::string_view{};
}

/// @brief 计算会话查询键或公开头像快照的 SHA-256。
/// @param bytes 当前操作使用的完整凭据或头像文本。
/// @return 与账户协议一致的固定 64 字符小写摘要。
/// @note 会话摘要只用于账号库查询，只有已确认公开的头像摘要可对外返回。
std::string sha256Hex(std::string_view bytes)
{
    constexpr std::string_view    hex = "0123456789abcdef";
    std::array<unsigned char, 32> digest{};
    if ( mbedtls_sha256(reinterpret_cast<const unsigned char*>(bytes.data()),
                        bytes.size(),
                        digest.data(),
                        0) != 0 )
        return {};
    // 固定二字符编码确保和账户服务的 SQLite 键一致，不依赖本地化数字格式。
    // 每字节恰好两字符，前置零也参与匹配，不能省略。
    std::string text;
    text.reserve(digest.size() * 2U);
    for ( const auto byte : digest ) {
        text.push_back(hex[byte >> 4U]);
        text.push_back(hex[byte & 15U]);
    }
    return text;
}

/// @brief 读取非负协议整数，在转为有符号值前拒绝超出范围的 JSON 数字。
/// @param input 已解析的展览请求。
/// @param key 缺失时默认为零的字段。显式 null 或小数不使用回退值。
/// @return 有效整数或缺失字段的零值，非法输入为空。
std::optional<std::int64_t> nonnegativeField(const nlohmann::json& input,
                                             const char*           key)
{
    const auto it = input.find(key);
    if ( it == input.end() ) return 0;
    constexpr auto limit =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    // offset 不允许先截断再判断，否则前一个字节位置可能回绕成第一段。
    if ( !it->is_number_integer() ||
         (it->is_number_unsigned() && it->get<std::uint64_t>() > limit) )
        return std::nullopt;
    const auto value = it->get<std::int64_t>();
    return value < 0 ? std::nullopt : std::optional(value);
}

/// @brief 拒绝相对路径或通往账户数据库的别名，仅在低频冷启动验证。
/// @param gallery 单独存放展览与讨论的数据库文件路径。
/// @param accounts 现有账户服务数据库路径。
/// @return 只有两个路径规范化后不指向同一地址时返回真。
/// @details 允许首次启动创建尚不存在的文件，但拒绝通过符号链接绕过分离约束。
bool separateDatabase(std::string_view gallery, std::string_view accounts)
{
    if ( !gallery.starts_with('/') || gallery.contains('\0') ||
         !accounts.starts_with('/') || accounts.contains('\0') )
        return false;
    std::error_code error;
    const auto      galleryFile = std::filesystem::weakly_canonical(
        std::filesystem::path(gallery), error);
    if ( error ) return false;
    const auto accountFile = std::filesystem::weakly_canonical(
        std::filesystem::path(accounts), error);
    // GalleryStore 还校验 SQLite application_id，拒绝指向账号库的硬链接。
    return !error && galleryFile != accountFile;
}

/// @brief 展览线程独占两份 SQLite 连接和对象暂存状态。
/// @details 信令只交换小队列，账户及协作消息不等待对象存储的网络或磁盘 I/O。
class GalleryService final : public AccountEndpoint
{
public:
    /// @brief 全部存储就绪后才开启接收，错误不影响已有账户数据库事务。
    /// @param config 部署者提供的展览存储配置，在工作线程启动前读完。
    /// @param accountConfig 账户已打开的数据库配置，展览只借用其中的路径。
    /// @pre 当前对象没有工作线程；初始化各部分失败时整个展览端点保持不可用。
    /// @note 打开独立 SQLite 连接以隔离语句状态和事务。
    bool start(const nlohmann::json& config,
               const nlohmann::json& accountConfig)
    {
        const auto galleryPath = field(config, "database");
        const auto accounts    = field(accountConfig, "database");
        if ( !separateDatabase(galleryPath, accounts) ||
             !m_metadata.open(std::filesystem::path(galleryPath)) ||
             !m_assets.open(config) ||
             !m_accounts.open(std::string(accounts).c_str()) )
            return false;
        // 所有后端引用在冷加载结束后才发布。运行中不读取配置文件，也不会混合新旧对象库。
        m_worker = std::jthread([this](std::stop_token stop) { run(stop); });
        return true;
    }

    /// @brief 转交一帧给展览线程。积压时保持已有请求与回应的顺序。
    /// @warning 信令循环入口，临界区内只改队列，不做解析或 I/O。
    /// @param frame 已通过路径和消息长度检查的连接代次与请求内容。
    /// @return 超出展览负载上限时报告忙，原协作与账户服务仍可继续接收请求。
    bool submit(AccountFrame frame) override
    {
        std::scoped_lock guard(m_mutex);
        if ( m_requests.size() + m_responses.size() >= MAX_GALLERY_FRAMES )
            return false;
        // 接收和完成队列在同一锁下计数，主线程暂未取走的回应仍占容量。
        m_requests.push_back(std::move(frame));
        m_wake.notify_one();
        return true;
    }

    /// @brief 把已完成的结果移交主循环，不等待任何正在上传的资源。
    /// @warning 信令循环入口，仅交换队列的所有权。
    /// @param ready 空的转移容器。取走以后可在没有队列锁时向网络发送。
    /// @note 回复与原帧共享代次，不在后台线程借用客户端状态。
    void drain(std::deque<AccountFrame>& ready) override
    {
        std::scoped_lock guard(m_mutex);
        ready.swap(m_responses);
    }

private:
    /// @brief 查询公开署名在账户库中仍对应的图像，限制响应准备时的图像大小。
    /// @param author 由楼层可见性检查获得的账号和署名快照。
    /// @return 有效时返回完整 Base64；无账户或历史数据异常时不暴露内部原因。
    [[nodiscard]] std::optional<std::string> publishedAvatar(
        const GalleryStore::PublicEntryAuthor& author) const
    {
        auto avatar =
            m_accounts.avatarForPublishedAuthor(author.m_id, author.m_username);
        // 正式上传会检查长度。读取仍应约束旧库和外部恢复得到的记录。
        if ( avatar && avatar->size() > GALLERY_AVATAR_MAX_BYTES )
            return std::nullopt;
        return avatar;
    }

    /// @brief 为实名发表者附上可公开身份和头像版本；图像正文仍独立分页。
    /// @param response 存储层产生的公开投影，可以是展览列表、详情或讨论条目。
    /// @param post 讨论和批注分页所属展览。展览列表的每行读取自身编号。
    /// @details
    /// 预览与根楼层共用本次请求缓存，不重复读取同一个已核验署名的头像。
    /// @note 这里只追加字段，旧客户端仍可用原署名和头像分片协议。
    /// 内部编号从不进入响应。匿名或账号已删除的署名没有公开身份入口。
    void addCreatorFields(nlohmann::json& response, std::int64_t post) const
    {
        // 顺序保存公开标识和头像摘要，无头像时仍然保留已核验的创作者标识。
        using CreatorFields = std::pair<std::string, std::string>;
        std::map<std::pair<std::int64_t, std::string>, CreatorFields> creators;
        const auto append = [&](nlohmann::json& item,
                                std::int64_t    ownerPost,
                                std::int64_t    entryId) {
            // 作者本人看匿名楼层也走同一分支，不通过附带字段绕过匿名。
            if ( item["anonymous"].get<bool>() ) return;
            const auto author =
                m_metadata.publicEntryAuthor(ownerPost, entryId);
            if ( !author ) return;
            // 名称也参与去重，编号复用后的新作者不能借同页缓存绑定到旧楼层。
            // 缓存不跨请求。账号端可在下次读取前换头像，或删除原有账号。
            const auto [it, inserted] = creators.try_emplace(
                std::pair{ author->m_id, author->m_username });
            // 缓存中的空身份表示归属已经失效。
            // 同页的预览无需为同一个失效署名再次读取账号库。
            auto& [creatorId, avatarDigest] = it->second;
            if ( inserted ) {
                creatorId = m_accounts.publishedCreatorId(author->m_id,
                                                          author->m_username);
                if ( !creatorId.empty() ) {
                    const auto avatar = publishedAvatar(*author);
                    if ( avatar && !avatar->empty() )
                        avatarDigest = sha256Hex(*avatar);
                }
            }
            if ( !creatorId.empty() ) item["creatorId"] = creatorId;
            if ( !avatarDigest.empty() ) item["avatarDigest"] = avatarDigest;
        };
        // 列表和详情都使用发布者的实际身份，不用谱面文件内的谱师文本反查账户。
        if ( auto posts = response.find("posts"); posts != response.end() )
            for ( auto& item : *posts )
                append(item, item["id"].get<std::int64_t>(), 0);
        if ( auto item = response.find("post"); item != response.end() )
            append(*item, (*item)["id"].get<std::int64_t>(), 0);
        // 目录没有讨论页字段，详情正文也不当成楼层浏览。
        const auto entries = response.find("entries");
        if ( entries == response.end() ) return;

        // 回复页将根作为单独对象返回；根列表则为每一根返回有界的缩略投影。
        // 两种模式共用同一份本次请求缓存，避免重复哈希同一个头像。
        const auto appendEntry = [&](nlohmann::json& entry) {
            append(entry, post, entry["id"].get<std::int64_t>());
        };
        if ( const auto root = response.find("root"); root != response.end() )
            appendEntry(*root);
        for ( auto& entry : *entries ) {
            appendEntry(entry);
            if ( const auto previews = entry.find("previews");
                 previews != entry.end() )
                for ( auto& preview : *previews ) appendEntry(preview);
        }
    }

    /// @brief 展开可公开互动身份的当前规范名与头像摘要。
    /// @details 账号删除后不展示新账号替代旧身份。回复若切换为匿名，须在这次
    /// 请求重新检查来源条目的可见性，避免从旧消息恢复被隐藏的公开键。
    void projectInteractionCreators(nlohmann::json& response) const
    {
        const auto creatorFields = [this](std::string_view id) {
            nlohmann::json fields  = nlohmann::json::object();
            const auto     creator = m_accounts.publicCreator(id);
            if ( creator ) {
                fields["creatorId"] = id;
                fields["author"]    = creator->m_username;
                if ( !creator->m_avatarBase64.empty() &&
                     creator->m_avatarBase64.size() <=
                         GALLERY_AVATAR_MAX_BYTES )
                    fields["avatarDigest"] = sha256Hex(creator->m_avatarBase64);
            }
            return fields;
        };
        if ( const auto ids = response.find("creatorIds");
             ids != response.end() ) {
            // 原始索引键只用于分页，响应列表改用账号库仍允许公开的资料。
            nlohmann::json items = nlohmann::json::array();
            for ( const auto& id : *ids ) {
                auto fields = creatorFields(id.get_ref<const std::string&>());
                if ( !fields.empty() ) items.push_back(std::move(fields));
            }
            response.erase(ids);
            response["likers"] = std::move(items);
        }
        if ( const auto items = response.find("notifications");
             items != response.end() ) {
            for ( auto& item : *items ) {
                // 点赞者是主动公开的互动方。匿名回复只保留回复正文和导航位置。
                auto creatorId = item["creatorId"].get<std::string>();
                item.erase("creatorId");
                if ( item["kind"] == "reply" ) {
                    const auto author = m_metadata.publicEntryAuthor(
                        item["postId"].get<std::int64_t>(),
                        item["entryId"].get<std::int64_t>());
                    if ( author )
                        creatorId = m_accounts.publishedCreatorId(
                            author->m_id, author->m_username);
                }
                if ( !creatorId.empty() ) item.update(creatorFields(creatorId));
            }
        }
    }

    /// @brief 查询指定公开楼层作者的头像分片。
    /// @param input 展览请求，楼层编号和所属帖共同限定查询范围。
    /// @param postAvatar 为真时，仅访问展览发布者。匿名帖仍不可查询。
    /// @return 只返回图片分片、总长与完整快照摘要，不携带账号资料。
    /// @note 分片续传时仍验证匿名标记。图像若已更换，旧摘要不能读取后续字节。
    nlohmann::json fetchEntryAvatar(const nlohmann::json& input,
                                    bool                  postAvatar) const
    {
        const auto post     = nonnegativeField(input, "id");
        const auto entry    = postAvatar ? std::optional<std::int64_t>{ 0 }
                                         : nonnegativeField(input, "entryId");
        const auto offset   = nonnegativeField(input, "offset");
        const auto expected = field(input, "avatarDigest");
        if ( !post || *post == 0 || !entry || (!postAvatar && *entry == 0) )
            return { { "error", "invalid_id" } };
        // 首段允许客户先探测当前摘要。续页必须说明调用者持有的是哪一代图像。
        if ( !offset || ((*offset != 0 || input.contains("avatarDigest")) &&
                         expected.size() != 64) )
            return { { "error", "invalid_avatar" } };

        const auto author = m_metadata.publicEntryAuthor(*post, *entry);
        if ( !author ) return { { "error", author.error() } };
        // 只从持久化署名已确认的账号读取，陌生账号不能因为整数编号相同而匹配。
        const auto avatar = publishedAvatar(*author);
        if ( !avatar ) return { { "error", "not_found" } };
        // 先用同一次账号读取计算完整摘要，不能把更新后的头像拼接到旧快照末尾。
        const auto digest = sha256Hex(*avatar);
        if ( digest.empty() ) return { { "error", "service_unavailable" } };
        if ( !expected.empty() && expected != digest )
            return { { "error", "avatar_changed" } };
        // 空图在第一页返回零长度，客户端因此可以立即使用占位头像。
        const auto position = static_cast<std::uint64_t>(*offset);
        if ( position != 0 && position >= avatar->size() )
            return { { "error", "invalid_avatar" } };
        // 串联各页时使用编码文本的字节位置，偏移不按 PNG 解码后的长度解释。
        // 头像字段不会将工作区头像位置和形状等私有界面设置转发给访客。
        return { { "avatarBase64",
                   std::string_view(*avatar).substr(
                       static_cast<std::size_t>(position),
                       GALLERY_AVATAR_CHUNK_BYTES) },
                 { "avatarLength", avatar->size() },
                 { "avatarDigest", digest } };
    }

    /// @brief 在展览线程完成解析和身份验证；访客仅可读取已发布数据。
    /// @param frame 路由器已经将此帧与协作和账户帧分开。
    /// @param now 认证、暂存期限和发表时间一致使用同一个 Unix 时间。
    /// @return 带业务结果或稳定错误码的对象，协议版本由外层批量写入。
    /// @details 没有令牌只代表访客。提供错误令牌不能默默降级为访客，避免覆盖
    /// 界面本应反映的过期会话。
    /// @warning 仅展览工作线程调用。可能检查磁盘、查询数据库或访问远端对象库。
    nlohmann::json runRequest(const AccountFrame& frame, std::int64_t now)
    {
        const auto input = nlohmann::json::parse(frame.m_body, nullptr, false);
        if ( !input.is_object() )
            return { { "error", "unsupported_protocol" } };
        // 比较前校验数值类型，浮点表示不能被当作另一个协议版本。
        const auto version = input.find("version");
        if ( version == input.end() || !version->is_number_integer() ||
             *version != 1 )
            return { { "error", "unsupported_protocol" } };
        // 正文只选择展览动作，无法把连接切换成房间或账户协议。
        const auto action = field(input, "type");
        // 无效的显式令牌不等价于省略，避免把过期会话降级并展示错误的归属。
        const auto   token = field(input, "token");
        std::int64_t user  = 0;
        // 已提供凭据时必须校验会话。只有省略字段才进入访客模式。
        // 访客保持 user=0，不能读取本人过滤视图。
        if ( input.contains("token") ) {
            if ( token.size() != 64 ) return { { "error", "unauthorized" } };
            // 查询真实会话归属，客户端既不能通过匿名标记绕过身份，也不能自报作者。
            const auto owner =
                m_accounts.sessionUser(sha256Hex(token), now, false);
            if ( !owner ) return { { "error", owner.error() } };
            user = *owner;
        }
        if ( action == "gallery_entry_avatar" ||
             action == "gallery_post_avatar" )
            return fetchEntryAvatar(input, action == "gallery_post_avatar");
        // 高频修订轮询已在上面验证令牌，只读取修订号，无需查询作者名称。
        // 访客与已登录用户收到同一修订结果，这里不构造无用的历史名称列表。
        if ( action == "gallery_entry_revision" )
            return m_metadata.handle(input, user, {}, now);
        // 公开浏览只提供写入数据库的引用，不曝光仍处于草稿状态的对象。
        if ( action == "gallery_asset_chunk" ) {
            // 传输层后端只识别对象键，访问控制由已发布元数据约束。
            // 区分确定未发布与数据库异常；两者都不能进入后端的公开下载。
            const auto published =
                m_metadata.hasPublicAsset(field(input, "assetId"));
            if ( !published ) return { { "error", "storage_error" } };
            if ( !*published ) return { { "error", "not_found" } };
            return m_assets.handle(input, user, now);
        }
        // 开始上传先受身份约束，访客不能通过暂存草稿长期占用服务器磁盘。
        if ( action.starts_with("gallery_upload_") ) {
            if ( user == 0 ) return { { "error", "unauthorized" } };
            // 上传身份用会话解析的主键，上传对象的地址和路径由服务端给出。
            return m_assets.handle(input, user, now);
        }
        // 展览帖、评论和批注共用草稿确认边界；仅文字条目不读后端文件。
        const bool publishPost   = action == "gallery_publish";
        const bool publishImages = (action == "gallery_add_comment" ||
                                    action == "gallery_add_annotation") &&
                                   input.contains("images");
        if ( publishPost || publishImages ) {
            // 访客能读已发表图片，但不能把任意尚未领取的草稿变成可读对象。
            if ( user == 0 ) return { { "error", "unauthorized" } };
            const auto assets = input.find(publishPost ? "assets" : "images");
            // 按业务类型检查数量和类别，文本评论则允许省略或传入空图片数组。
            if ( publishPost ) {
                if ( assets == input.end() || !assets->is_array() ||
                     assets->empty() || assets->size() > 64 )
                    return { { "error", "invalid_assets" } };
            } else if ( !GalleryStore::validCommentImages(*assets) ) {
                return { { "error", "invalid_images" } };
            }
            // 先验证全部资源已上传且属于调用者，再在一个数据库事务中公开条目。
            // 附件对象与帖子共享物理后端，但不会被当成打开谱面时的配套资源。
            // 资源只在展览线程操作，评论和帖子校验与提交之间均不会有请求回收对象。
            // 显示文件名只在元数据事务使用，存储匹配以不透明
            // ID、类别和长度为准。
            // 只要有一项未完成，正文与引用均不可见；未用对象由草稿回收机制处理。
            for ( const auto& asset : *assets ) {
                const auto bytes = asset.find("size");
                if ( bytes == asset.end() || !bytes->is_number_unsigned() ||
                     !m_assets.ready(user,
                                     field(asset, "id"),
                                     field(asset, "kind"),
                                     bytes->get<std::uint64_t>(),
                                     field(asset, "sha256"),
                                     now) )
                    return { { "error", "asset_not_ready" } };
            }
            // SQLite 把正文与关联引用一起提交，成功后才释放暂存额度。
            auto result = m_metadata.handle(
                input, user, m_accounts.accountNames(user), now);
            if ( !result.contains("error") ) {
                // 即使进程在此处中断，回收器也以已发布数据库为准。
                // 图片引用也通过同一个存在性检查保留，不能依赖内存中的草稿状态。
                for ( const auto& asset : *assets )
                    m_assets.markPublished(field(asset, "id"));
            }
            return result;
        }
        // 读取及匿名切换都由存储层结合账户 ID 与已核验的历史名称确定归属。
        // 访客没有所有者标记，已匿名条目的公开作者字段始终为空。
        // 删除使用发表时的署名，公开展示则可能已经使用新名称。
        // 因此所有者校验需要保存的名称历史，不能只传公开昵称或 creatorId。
        // 无效会话在上层被拒绝，不把匿名作者显示的空字符串当作访客身份。
        const auto names = m_accounts.accountNames(user);
        // 互动身份由认证会话解析。请求里的身份字段无权代替反应者或消息接收者。
        const auto creatorId =
            !names.empty() && (action == "gallery_set_reaction" ||
                               action == "gallery_entries")
                ? m_accounts.publishedCreatorId(user, names.front())
                : std::string{};
        // 撤展和删除楼层不消费上传草稿；只允许数据库中已发表的引用参与回收。
        // 同一工作线程串行处理写入和巡检，已返回成功的删除不会再被旧清单授权。
        // 上传请求和此处的事务入口互斥，不接受用户自行追加的删除对象列表。
        auto response = m_metadata.handle(input, user, names, now, creatorId);
        // 延续现有分页和修订协议，空列表或错误应答不需要访问账户资料。
        // 能生成 entries 时，存储层已经验证帖编号及请求字段类型。
        // 只为公开署名的读取追加字段。计数、修订号和写入回执不需要重新查找头像。
        // 客户端需要展示头像时再通过独立请求读取图像正文。
        if ( action == "gallery_list" || action == "gallery_get" )
            addCreatorFields(response, 0);
        else if ( action == "gallery_entries" && response.contains("entries") )
            addCreatorFields(response, input["id"].get<std::int64_t>());
        else if ( action == "gallery_likers" ||
                  action == "gallery_notifications" )
            projectInteractionCreators(response);
        return response;
    }

    /// @brief 在后台串行执行同一事务涉及的 SQL 与文件操作。
    /// @details 有空闲时定期回收失败的上传。不在队列锁作用域内访问 SQLite、
    /// curl 或磁盘。停止时优先退出，不继续处理积压。
    /// @param stop 由 jthread 析构发出，同时唤醒阻塞的空队列。
    /// @note 条件等待只属于专用工作线程，不能等待协作循环或编辑器渲染。
    void run(std::stop_token stop)
    {
        std::int64_t nextCollection = 0;
        while ( !stop.stop_requested() ) {
            AccountFrame frame;
            bool         haveFrame = false;
            {
                std::unique_lock guard(m_mutex);
                haveFrame = m_wake.wait_for(
                    guard, stop, std::chrono::minutes(1), [this] {
                        return !m_requests.empty();
                    });
                if ( stop.stop_requested() ) return;
                // 移交待处理帧后先放锁。远端后端响应慢时，入队依然可在常量时间结束。
                if ( haveFrame ) {
                    frame = std::move(m_requests.front());
                    m_requests.pop_front();
                }
            }
            const auto now =
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            if ( now >= nextCollection ) {
                // 重启后首轮清理也依据发布表核对，对已提交资源不发起删除。
                // 已发表对象没有草稿期刊，先把删除事务提交的键交给期刊。
                // 同时覆盖整帖撤下、楼中楼级联、单条批注及其图片，无需从客户端接收路径。
                // 物理回收可能晚于删除回执；此期间资源读取已经过公开清单校验。
                // SQLite 查询失败时保留期刊，不把无法判断误当成无人引用。
                // 外部后端失败时仍由下一轮 collect 重试，不重放用户的删除动作。
                // 移交和扫描必须在队列锁外执行。即便工作线程在写期刊，
                // 信令回调仍然能快速把后续请求排入有界队列。
                m_metadata.stageRemovals(m_assets);
                // 清单有公开与私有两种谱面投影，两者都应阻止文件被误收。
                // 此处不能复用下载入口的 hasPublicAsset，匿名原件也需保留。
                // 单个存储后端的路径构造与鉴权继续由资产层负责。
                // 扫描没有新任务时也要进行，以处理前一次中断后留在磁盘的上传。
                m_assets.collect(now, [this](std::string_view id) {
                    return m_metadata.hasAsset(id);
                });
                // 限制扫描频率，避免浏览和分片上传成为启动清理的触发器。
                nextCollection = now + 60;
            }
            // 空闲唤醒只推进回收，不应向没有任何请求的连接发送结果。
            if ( !haveFrame ) continue;
            auto result       = runRequest(frame, now);
            result["version"] = 1;
            // 回复沿用原始连接的代次，并覆写该帧不再使用的请求内容。
            frame.m_body = result.dump(
                -1, ' ', false, nlohmann::json::error_handler_t::replace);
            // 连线可能已发送 Close；信令主循环用代次丢弃迟到的结果。
            std::scoped_lock guard(m_mutex);
            m_responses.push_back(std::move(frame));
        }
    }

    /// @brief 账户库连接只用于解析会话和读取规范名称。
    ActivityStore m_accounts;
    /// @brief 已发布展览和讨论存储在独立数据库中。
    GalleryStore m_metadata;
    /// @brief 受配置约束的文件对象库，只在展览线程使用。
    GalleryAssetStore m_assets;
    /// @note 成员均由工作线程串行定序，发布和垃圾回收不会跨线程互相抢占。
    /// @brief 保护两条信令交换队列，不允许持锁做 I/O。
    std::mutex m_mutex;
    /// @brief 收到请求时唤醒线程，停止标记还会中断空闲等待。
    std::condition_variable_any m_wake;
    /// @brief 信令主线程生产、展览线程消费的有界队列。
    std::deque<AccountFrame> m_requests;
    /// @brief 展览线程生产的回复等待主循环向过去的连接代次分发。
    std::deque<AccountFrame> m_responses;
    /// @brief 最后声明，析构时先停止并回收线程，再释放队列与两个存储。
    std::jthread m_worker;
};
}  // namespace

/// @brief 启用时校验配置并初始化独立持久化存储。
/// @param config 独立数据库、暂存目录及统一的资产后端。
/// @param accountConfig 已通过账户启动检查的配置。
/// @return 可交由信令路由的后台端点，失败时没有运行中的对象。
/// @warning 只在服务启动阶段同步创建存储。
std::unique_ptr<AccountEndpoint> createGalleryEndpoint(
    const nlohmann::json& config, const nlohmann::json& accountConfig)
{
    auto service = std::make_unique<GalleryService>();
    if ( !service->start(config, accountConfig) ) return {};
    return service;
}
}  // namespace MMM::Network::CollaborationServer
