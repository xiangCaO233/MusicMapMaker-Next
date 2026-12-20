#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace MMM::Network::CollaborationServer
{
/// @brief 评论图片沿用展览对象后端，接收与公开清单遵循相同的单图字节上限。
inline constexpr std::uint64_t GALLERY_COMMENT_IMAGE_MAX_BYTES =
    8U * 1024U * 1024U;
/// @brief 独立分类使帖子附件不能充当已验证的评论图片。
inline constexpr std::string_view GALLERY_COMMENT_IMAGE_KIND = "comment_image";

/// @brief 展览资源上传暂存、发布校验及分片读取，由展览工作线程独占。
/// @details
/// 物件键与用户文件名无关；帖子或评论提交成功后，调用方才授权公众按键读取。
/// 所有资源共用同一个后端，暂存日志供重启后回收尚未发布的资源。
class GalleryAssetStore
{
public:
    /// @brief 创建尚未打开的资源服务。
    GalleryAssetStore();
    /// @brief 释放进程内上传状态，磁盘上的待回收日志留给下一次启动。
    ~GalleryAssetStore();

    /// @brief 读取冷加载配置并准备本地目录。
    /// @param config 含 spoolPath 和可选 storage 的展览服务配置。
    /// @pre 调用方已完成 libcurl 全局初始化并将其生命周期覆盖本对象。
    /// @return 路径、存储地址及配置类型都合法时返回真。
    [[nodiscard]] bool open(const nlohmann::json& config);

    /// @brief 执行单个已验证会话的上传步骤或已授权资源的公开分片读取。
    /// @param request 版本校验后的请求，含 type 和该步骤的操作参数。
    /// @param user 已认证的账户主键，公开读取可以传零。
    /// @param now 服务端 Unix 时间秒，用于刷新草稿的回收期限。
    /// @warning 必须在独立展览线程执行，完成和读取可能通过网络访问对象存储。
    [[nodiscard]] nlohmann::json handle(const nlohmann::json& request,
                                        std::int64_t user, std::int64_t now);

    /// @brief
    /// 在数据库发表事务开始前核对资源所有权、完整长度和服务端生成的 SHA-256。
    /// @param sha256 待发表清单的完整小写摘要，已通过服务端上传确认。
    [[nodiscard]] bool ready(std::int64_t user, std::string_view id,
                             std::string_view kind, std::uint64_t bytes,
                             std::string_view sha256, std::int64_t now) const;
    /// @brief 确认帖子或评论事务已提交，释放草稿占用并移除暂存日志。
    /// @details 即使清理失败，后续回收也先从数据库确认公开引用。
    void markPublished(std::string_view id);

    /// @brief 为已撤下的正式对象恢复可重试的回收期刊。
    [[nodiscard]] bool queueRemoval(std::string_view id);

    /// @brief 回收超时的草稿和进程重启后遗留的未发布物件。
    /// @param now 当前服务端 Unix 时间秒。
    /// @param isPublished
    /// 查询物件是否有已提交的引用；查询失败时返回空，保留资源供下次判断。
    /// @warning 只在展览工作线程执行，回收中的远端删除有单次超时。
    void collect(std::int64_t now,
                 const std::function<std::optional<bool>(std::string_view)>&
                     isPublished);

private:
    /// @brief 隐藏文件与网络资源类型，避免传播 curl 及容器头文件。
    class Impl;
    /// @brief 进程内草稿和存储后端由唯一持有者同步操作。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::Network::CollaborationServer
