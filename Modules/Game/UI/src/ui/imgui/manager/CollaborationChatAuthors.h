#pragma once

#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace MMM::Network::Collaboration
{
class CollaborationRoom;
struct CollaborationChatEntry;
}  // namespace MMM::Network::Collaboration

namespace MMM::UI
{
class UIManager;

/// @brief 将聊天消息与经账户服务确认的作者资料关联。
/// @details 聊天仍沿用原有直连协议。账号服务只交换有时限、限定房间的摘要。
class CollaborationChatAuthors
{
public:
    /// @brief 房间持有正文和附件，缓存只借用消息做身份匹配。
    using Message = Network::Collaboration::CollaborationChatEntry;

    /// @brief 头像与可点击账号资料共用同一份公开数据。
    /// @details 这些字段描述已确认的发送者，不作为后续正文的签名。
    struct Author {
        std::string m_id;    ///< @brief 已确认的公开创作者标识。
        std::string m_name;  ///< @brief 当前规范用户名，可能与历史署名不同。
        std::string
            m_avatarDigest;  ///< @brief 公开头像的内容摘要，未设置时为空。
    };

    /// @brief 相邻两条消息是否可共用组首的时间、头像和姓名。
    /// @param previous 同一房间当前历史的上一条；首条传入空指针。
    /// @param current 当前显示的消息，正文和图片仍独立绘制。
    /// @warning 每条消息只比较身份字段，不访问账号服务或复制附件。
    [[nodiscard]] static bool continuesGroup(const Message* previous,
                                             const Message& current);

    /// @brief 在后台提交本机签发与其他消息的作者查询。
    /// @warning UI 每帧只探测任务，哈希和 TLS 交换均由后台处理。
    void update(UIManager&                                       manager,
                const Network::Collaboration::CollaborationRoom& room);
    /// @param manager 提供当前账号与端点。
    /// @param room 提供受理消息的会话，房主转发不改变发送者。
    /// @param sequence 发送方编号，与每台机器各自分配的接收编号不同。
    /// @param text 发送时的原始正文，纯图片消息允许为空。
    /// @param image 原始压缩附件，不能用预览图代替。
    /// @brief 只有本机显式发送且被可靠通道接受的原始内容才能登记作者。
    void attestSentMessage(
        UIManager&                                       manager,
        const Network::Collaboration::CollaborationRoom& room,
        std::uint64_t sequence, std::string_view text,
        const std::vector<std::uint8_t>& image);
    /// @brief 复用本次连接已经确认的公开署名。
    /// @param message 房主转发后仍保留原始的参与者与连接标识。
    /// @param generation 绘制可能早于本帧更新，必须检查当前房间代次。
    /// @return 借用的资料只在下一次更新前有效；未核验时返回空指针。
    /// @warning 每条可见消息调用，不分配字符串或访问磁盘。
    [[nodiscard]] const Author* find(const Message& message,
                                     std::uint64_t  generation) const;

private:
    /// @brief 回归测试只替换网络应答，使用正式的查询选择与缓存逻辑。
    friend struct CollaborationChatAuthorsTestAccess;

    /// @brief 路由槽、参与者、连接和原始署名必须同时匹配。
    /// @details 槽位可能复用，单独的名字也不具备身份含义。
    /// 保存原始署名而非服务返回的新名字，避免账号更名破坏当前连接。
    using Sender =
        std::tuple<std::uint64_t, std::string, std::string, std::string>;

    /// @brief 仅对选入查询的消息保存重试状态。
    /// @details 不能把一次空回执记为整个发送者验证失败，
    /// 后到的消息可能已完成登记，仍应有独立的尝试机会。
    struct Entry {
        /// @brief 持有发送者快照，回执到达时原始消息可能已经从历史淘汰。
        Sender m_sender;
        std::string
            m_fingerprint;  ///< @brief 重试时复用摘要，避免重复复制和哈希图片。
        unsigned m_attempt = 0;    ///< @brief 仅为短时签发与接收竞争安排重试。
        double   m_retryAt = 0.0;  ///< @brief 下一次允许查询此消息的应用时间。
    };
    /// @brief 后台结果只按房间代次隔离后的本地接收序号交付。
    struct Result {
        std::uint64_t m_sequence;  ///< @brief 本机聊天记录序号。
        std::string
               m_fingerprint;  ///< @brief 消息摘要，可为未签发作者的重试复用。
        Author m_author;       ///< @brief 服务确认的公开字段。
    };

    /// @brief 切换房间时一并丢弃旧查询句柄，禁止旧回执写入新房间。
    /// @warning 每帧只比较代次，只有房间变更时清空缓存。
    void syncGeneration(std::uint64_t generation);

    /// @brief 选取本批仍需确认的不同发送者，返回值仅在当前帧借用。
    /// @param messages 按本地接收序号排列的有限历史。
    /// @param now 与查询退避共用的单调时钟。
    [[nodiscard]] std::vector<const Message*> selectQueries(
        const std::vector<Message>& messages, double now);

    /// @brief 将一次有效应答提升为本次发送会话的共享资料。
    /// @param result 后台返回的当前房间结果，失败时仅更新单条消息的退避。
    /// @param now 从收到结果起计算重试间隔。
    void acceptResult(Result result, double now);

    /// @brief 只缓存公开资料，纹理仍由展览、关注和聊天共用。
    /// @details 透明比较允许绘制时以借用的字段元组查找，无需复制名字。
    std::map<Sender, Author, std::less<>> m_confirmed;
    std::map<std::uint64_t, Entry>
        m_entries;  ///< @brief 只维持当前房间的有限聊天历史缓存。
    std::future<std::vector<Result>>
                  m_job;  ///< @brief 当前独立批次，不捕获 UI 对象。
    std::uint64_t m_generation =
        0;                  ///< @brief 房间进出时递增，防止同序号错配身份。
    double m_scanAt = 0.0;  ///< @brief 即使有大量未确认消息也降低请求频率。
};
}  // namespace MMM::UI
