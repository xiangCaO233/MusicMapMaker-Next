#pragma once

#include <cstdint>
#include <future>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::Network::Collaboration
{
class CollaborationRoom;
}

namespace MMM::UI
{
class UIManager;

/// @brief 将聊天消息与经账户服务确认的作者资料关联。
/// @details 聊天仍沿用原有直连协议。账号服务只交换有时限、限定房间的摘要。
class CollaborationChatAuthors
{
public:
    /// @brief 头像与可点击账号资料共用同一份公开数据。
    struct Author {
        std::string m_id;    ///< @brief 已确认的公开创作者标识。
        std::string m_name;  ///< @brief 当前规范用户名，可能与历史署名不同。
        std::string
            m_avatarDigest;  ///< @brief 公开头像的内容摘要，未设置时为空。
    };

    /// @brief 在后台提交本机签发与其他消息的作者查询。
    /// @warning UI 每帧只探测任务，哈希和 TLS 交换均由后台处理。
    void update(UIManager&                                       manager,
                const Network::Collaboration::CollaborationRoom& room);
    /// @brief 只有本机显式发送且被可靠通道接受的原始内容才能登记作者。
    void attestSentMessage(
        UIManager&                                       manager,
        const Network::Collaboration::CollaborationRoom& room,
        std::uint64_t sequence, std::string_view text,
        const std::vector<std::uint8_t>& image);
    /// @brief 在当前房间按正常接收序号查找快照，未确认时返回空指针。
    /// @warning 只读 UI 缓存，不触发账号或图片请求。
    [[nodiscard]] const Author* find(std::uint64_t sequence) const;

private:
    /// @brief 单个摘要的本地缓存和有界重试状态。
    struct Entry {
        Author m_author;  ///< @brief 查询成功前保持空值。
        std::string
            m_fingerprint;  ///< @brief 重试时复用摘要，避免重复复制和哈希图片。
        unsigned m_attempt = 0;    ///< @brief 仅为短时签发与接收竞争安排重试。
        double   m_retryAt = 0.0;  ///< @brief 下一次允许查询此消息的应用时间。
    };
    /// @brief 后台结果只按 UUID 隔离后的本地接收序号交付。
    struct Result {
        std::uint64_t m_sequence;  ///< @brief 本机聊天记录序号。
        std::string
               m_fingerprint;  ///< @brief 消息摘要，可为未签发作者的重试复用。
        Author m_author;       ///< @brief 服务确认的公开字段。
    };

    std::map<std::uint64_t, Entry>
        m_entries;  ///< @brief 只维持当前房间的有限聊天历史缓存。
    std::future<std::vector<Result>>
                  m_job;  ///< @brief 当前独立批次，不捕获 UI 对象。
    std::uint64_t m_generation =
        0;                  ///< @brief 房间进出时递增，防止同序号错配身份。
    double m_scanAt = 0.0;  ///< @brief 即使有大量未确认消息也降低请求频率。
};
}  // namespace MMM::UI
