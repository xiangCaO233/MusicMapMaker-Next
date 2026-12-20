#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

struct sqlite3;

namespace MMM::Network::CollaborationServer
{
class GalleryAssetStore;

/// @brief 持久化展览帖、已发布资源清单、时间点批注与楼层回复。
/// @details 实例由展览服务工作线程独占。文件资源正文由存储后端管理，
/// 此处只提交已验证且可读取的资源引用。与账户数据库分开备份和迁移。
class GalleryStore
{
public:
    /// @brief 公开署名背后的帐号查询条件，只供服务内部匹配公开资料。
    /// @details 名称与编号必须同时匹配，避免管理员删号后复用编号造成头像串用。
    struct PublicEntryAuthor {
        std::int64_t m_id;        ///< @brief 发表时记录的内部账号编号。
        std::string  m_username;  ///< @brief 该楼层发表时的公开署名快照。
    };

    /// @brief 打开配置指定的 SQLite 数据库，并验证这是受支持的展览库。
    /// @param database 展览元数据数据库路径。父目录由服务配置准备。
    /// @return 打开并完成模式初始化后返回真；失败时可重新打开。
    [[nodiscard]] bool open(const std::filesystem::path& database);

    /// @brief
    /// 检查评论的图片清单是否为有界数组，避免对象后端为畸形请求查询草稿。
    /// @param images 请求携带的图片引用，每个句柄只能出现一次。
    /// @return 清单形状、大小与类别正确时为真；调用方还须校验上传归属与完整性。
    [[nodiscard]] static bool validCommentImages(const nlohmann::json& images);

    /// @brief 将展览元数据操作分派为有界查询或原子写入。
    /// @param request 已通过外层协议解析的 JSON 对象。
    /// @param user 可信会话确认的账户 ID，零表示访客。
    /// @param names
    /// 由账户库取得的名称，第一项为当前名称，随后为可校验的历史名称。
    /// @details
    /// 新帖和回复固定发送时的名字，作者权限同时匹配账户编号和当时的名称。
    /// @param now 服务端 UTC 秒。客户端提供的时间不能代替它。
    /// @return 经过匿名处理的公开字段与当前查看者的 own 标志，或稳定错误码。
    /// @note 发布帖子或图片评论前，调用方须验证每个上传已结束、实际大小与
    /// SHA-256 正确且属于当前用户。
    /// 已发布资源可由访客查询长度与摘要，未发表对象不会出现在此清单。
    [[nodiscard]] nlohmann::json handle(const nlohmann::json&        request,
                                        std::int64_t                 user,
                                        std::span<const std::string> names,
                                        std::int64_t                 now,
                                        std::string_view creatorId = {});

    /// @brief 只对当前实名显示的楼层解析其署名，匿名楼层没有头像入口。
    /// @param post 目标帖子编号。
    /// @param entry 归属该帖的评论或批注编号，零表示查询展览发布者。
    /// @return 内部头像查询条件；隐藏和不存在统一返回 not_found。
    [[nodiscard]] std::expected<PublicEntryAuthor, std::string_view>
    publicEntryAuthor(std::int64_t post, std::int64_t entry) const;

    /// @brief 查询对象是否已包含在提交成功的展览帖中。
    /// @param id 文件存储分配的公开标识。
    /// @return 已发布为真，明确不存在为假，读取异常为空。空结果不得触发清理。
    [[nodiscard]] std::optional<bool> hasAsset(std::string_view id) const;

    /// @brief 每次例行回收前向资产期刊移交有限数量的已撤下对象。
    void stageRemovals(GalleryAssetStore& assets);

    /// @brief 检查对象当前可向访客公开；原谱仍由 hasAsset 保护免于回收。
    /// @return 未公开或不存在为假，数据库异常为空。
    [[nodiscard]] std::optional<bool> hasPublicAsset(std::string_view id) const;

private:
    /// @brief 在实现文件通过 SQLite 释放连接，避免公开头包含 SQLite C API。
    struct Close {
        /// @brief 关闭非空的数据库连接。
        void operator()(sqlite3* db) const;
    };

    /// @brief 工作线程专用的展览元数据连接。
    std::unique_ptr<sqlite3, Close> m_db;
};
}  // namespace MMM::Network::CollaborationServer
