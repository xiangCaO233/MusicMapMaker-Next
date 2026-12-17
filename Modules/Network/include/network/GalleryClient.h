#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::Network
{
/// @brief 一次展览操作固定使用的账号服务入口和凭据。
/// @details 从 UI 线程复制到后台任务。换账号不会让旧任务改用新令牌；
/// 无令牌的快照仍可浏览公开展览和下载已发布资源。
struct GallerySession {
    /// @brief 协作服务配置的主机名，传输层另行设置路径。
    std::string m_host;
    /// @brief 协作监听端口，展览使用独立 WebSocket 路由。
    std::uint16_t m_port = 0;
    /// @brief 公网连接使用平台默认 TLS 证书验证。
    bool m_tls = true;
    /// @brief 用户设备的会话令牌，空值表示公开浏览。
    std::string m_token;
};

/// @brief 资产传输期间可观察的本地阶段，不改变线上协议。
enum class GalleryAssetTransferStage : std::uint8_t {
    /// @brief 摘要已取得，正在校验并复制已有缓存。
    CheckingCache,
    /// @brief 正在传输已经确认可读或可写的文件片。
    Transferring,
    /// @brief 正在核对摘要、提交目标文件或等待服务端完成写入。
    Finalizing,
    /// @brief 完整内容已由缓存交付，未发送任何分片请求。
    Cached
};

/// @brief 一次资源传输的确认边界，仅在运行任务的线程上通知。
/// @param completed 已确认的上传偏移或已成功写入暂存文件的下载偏移。
/// @param total 服务器和本地传输一致使用的文件大小。
/// @param stage 当前阶段，用于区分缓存、传输和最终确认。
/// @warning 进度可以每个文件分片更新，不可从回调同步等待 UI。
using GalleryAssetProgress =
    std::function<void(std::uint64_t completed, std::uint64_t total,
                       GalleryAssetTransferStage stage)>;

/// @brief 请求展览列表、详情或写入一条帖子、批注或回复。
/// @warning 由后台任务调用，生产路径使用同一主机的 /mmm-gallery。
[[nodiscard]] nlohmann::json requestGallery(const GallerySession& session,
                                            nlohmann::json        request);

/// @brief 一条评论的最终选择和对应回执。发送前两个计数均为负。
struct GalleryReaction {
    /// @brief 点击时的展览，切换项目后仍发往原帖。
    std::int64_t m_post;
    /// @brief 同一批中每条评论至多出现一次。
    std::int64_t m_entry;
    /// @brief 赞为 1，踩为 -1，撤销为 0，均为绝对值而非增量。
    std::int64_t m_value;
    /// @brief 服务端确认的赞数，负数表示本项未获有效回执。
    std::int64_t m_likes = -1;
    /// @brief 与赞数来自同一事务的踩数。
    std::int64_t m_dislikes = -1;
};

/// @brief 在同一条连接上逐项同步已合并的选择，保留每项独立的结果。
/// @warning 仅用于后台任务，整批共享一次连接的截止时间。
[[nodiscard]] std::vector<GalleryReaction> setGalleryReactions(
    const GallerySession& session, std::vector<GalleryReaction> batch);

/// @brief 读取公开展览发布者、讨论或批注当前显示的 PNG 头像。
/// @param postId 帖子身份，根据服务端公开投影获取。
/// @param entryId 非匿名条目身份，传零读取发布者。每片都重新检查可见性。
/// @param digest 分页快照所给出的完整编码摘要，用于交叉检查续传。
/// @return 按当前可见摘要复用已验证的头像，未命中才向服务端读取分片。
/// @pre 匿名或已撤回图像的行不得提供曾经可见的旧摘要。
/// @warning 仅后台调用；一次头像复用同一个连接和固定总时限。
[[nodiscard]] std::vector<unsigned char> readGalleryEntryAvatar(
    const GallerySession& session, std::int64_t postId, std::int64_t entryId,
    std::string_view digest);

/// @brief 读取独立公开创作者身份的图像，例如点赞者与消息来源。
/// @details 使用账户公开端点，不读或发送当前设备会话。
/// @param session 只使用服务器地址、端口和传输设置。
/// @param creatorId 由服务端分配的公开账号标识。
/// @param digest 可见投影指定的版本；好友列表没有版本时传空值。
/// @param resolvedDigest 可选输出，返回已验证的最新版本，失败或无头像时清空。
/// @warning 后台调用，校验投影摘要后才交付解码后的 PNG。
[[nodiscard]] std::vector<unsigned char> readPublicCreatorAvatar(
    const GallerySession& session, std::string_view creatorId,
    std::string_view digest, std::string* resolvedDigest = nullptr);

/// @brief 分块上传本地文件，以完整服务端确认返回 {asset:{id,name,kind,size}}。
/// @param kind chart、audio、cover 或 resource，对应服务端配置的存储后端。
/// @param stop 有取消来源的交互传输在连接成功后由用户决定何时终止。
/// @param progress 可选进度通知，只有确认每块写入边界后才累加。
/// @warning 文件和连接由后台任务独占，失败时由服务器回收未发布数据。
[[nodiscard]] nlohmann::json uploadGalleryAsset(
    const GallerySession& session, const std::filesystem::path& path,
    std::string_view kind, const GalleryAssetProgress& progress = {},
    std::stop_token stop = {});

/// @brief 仅按本页公开的封面摘要读取已验证的压缩图像，不触发网络请求。
/// @return 无摘要、损坏或超出预览预算时返回空，调用方仍可走普通资产下载。
/// @warning 仅限后台解码线程，不能用于读取匿名谱面变体。
[[nodiscard]] std::vector<unsigned char> readCachedGalleryCover(
    std::string_view digest);

/// @brief 将已发布的资源下载至用户选择的目的地。
/// @param expectedDigest 封面等已知版本的预览须与目录快照一致，普通下载留空。
/// @param stop 有取消来源的交互传输在连接成功后由用户决定何时终止。
/// @param progress 可选进度通知，缓存命中与网络读取可区分。
/// @return 成功返回 {downloaded:true}；失败不替换已有文件。
/// @warning 后台 I/O；只消耗固定大小的分块和同卷暂存文件。
[[nodiscard]] nlohmann::json downloadGalleryAsset(
    const GallerySession& session, std::string_view assetId,
    const std::filesystem::path& destination,
    const GalleryAssetProgress& progress = {}, std::stop_token stop = {},
    std::string_view expectedDigest = {});
}  // namespace MMM::Network
