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
#include <mutex>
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

/// @brief 使用与账户服务同样的 SHA-256 查询现有设备令牌，明文只存在于当前请求。
/// @param token 只在当前请求生命周期内借用的设备凭据。
/// @return 与已有 session.digest 字段相同的固定 64 字符格式。
/// @note 不把摘要当作公开展览标识，也不把令牌传给对象存储。
std::string tokenDigest(std::string_view token)
{
    constexpr std::string_view    hex = "0123456789abcdef";
    std::array<unsigned char, 32> digest{};
    if ( mbedtls_sha256(reinterpret_cast<const unsigned char*>(token.data()),
                        token.size(),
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
                m_accounts.sessionUser(tokenDigest(token), now, false);
            if ( !owner ) return { { "error", owner.error() } };
            user = *owner;
        }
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
        // 发布校验待提交清单；评论和批注不携带资源，也不打开后端文件。
        if ( action == "gallery_publish" ) {
            if ( user == 0 ) return { { "error", "unauthorized" } };
            const auto assets = input.find("assets");
            if ( assets == input.end() || !assets->is_array() ||
                 assets->empty() || assets->size() > 64 )
                return { { "error", "invalid_assets" } };
            // 先验证全部资源已上传且属于调用者，再在一个数据库事务中公开帖子。
            // 资源只在展览线程操作，检查和提交之间不存在另一个请求回收对象。
            // 显示文件名只在元数据事务使用，存储匹配以不透明
            // ID、类别和长度为准。
            // 只要有一项未完成，整帖仍不可见，其他完成的资源由草稿回收机制处理。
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
            // SQLite 把帖子及所有引用一起提交，提交成功后才释放暂存额度。
            auto result = m_metadata.handle(
                input, user, m_accounts.accountName(user), now);
            if ( !result.contains("error") ) {
                // 即使进程在此处中断，回收器也以已发布数据库为准。
                for ( const auto& asset : *assets )
                    m_assets.markPublished(field(asset, "id"));
            }
            return result;
        }
        // 读取及匿名切换都由存储层结合账户 ID 与规范名称确定归属。
        // 访客没有所有者标记，已匿名条目的公开作者字段始终为空。
        return m_metadata.handle(
            input, user, user != 0 ? m_accounts.accountName(user) : "", now);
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
