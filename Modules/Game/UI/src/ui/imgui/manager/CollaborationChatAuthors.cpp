#include "CollaborationChatAuthors.h"

#include "config/AppConfig.h"
#include "network/EditorActivityClient.h"
#include "network/GalleryClient.h"
#include "network/collaboration/CollaborationDigest.h"
#include "network/collaboration/CollaborationRoom.h"
#include "runtime/AppThreadPool.h"
#include "ui/UIManager.h"

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <string_view>
#include <utility>

namespace MMM::UI
{
namespace
{
using Json = nlohmann::json;
using Network::Collaboration::CollaborationChatEntry;

/// @brief 后台构造发送和查询共享的摘要，重连和改正文都会改变结果。
/// @param room 当前消息使用的信令房间编号。
/// @param chat 原始发送序号与正文在房主转发时保持一致。
std::string fingerprint(std::string_view              room,
                        const CollaborationChatEntry& chat)
{
    // 固定格式的标识加上长度前缀，保证正文与附图分界不会产生歧义。
    std::string prefix = "mmm.chat.v1|";
    prefix.append(room);
    prefix += "|" + chat.participantId + "|" + chat.senderSession + "|" +
              std::to_string(chat.senderSequence) + "|" +
              std::to_string(chat.text.size()) + "|" + chat.text;
    return Network::Collaboration::collaborationDigest(prefix, chat.image);
}

/// @brief 从可能为空的公开投影读取有类型的字段。
std::string field(const Json& object, const char* key)
{
    const auto value = object.find(key);
    return value != object.end() && value->is_string()
               ? value->get<std::string>()
               : std::string{};
}
}  // namespace

/// @brief 热路径只借用同房间缓存中的公开作者。
const CollaborationChatAuthors::Author* CollaborationChatAuthors::find(
    std::uint64_t sequence) const
{
    const auto it = m_entries.find(sequence);
    return it != m_entries.end() && !it->second.m_author.m_id.empty()
               ? &it->second.m_author
               : nullptr;
}

/// @brief 快照按连接代次隔离，已认证的本机消息与待查询项按小批次发送。
/// @warning 每秒至多派发一个任务。图片只在首次入队拷贝，哈希在后台完成。
void CollaborationChatAuthors::update(
    UIManager& manager, const Network::Collaboration::CollaborationRoom& room)
{
    if ( m_generation != room.chatGeneration() ) {
        // 旧线程持有独立数据和连接，不会用旧房间的身份刷新新的聊天记录。
        *this        = CollaborationChatAuthors{};
        m_generation = room.chatGeneration();
    }
    const auto now = ImGui::GetTime();
    if ( m_job.valid() ) {
        if ( m_job.wait_for(std::chrono::seconds(0)) !=
             std::future_status::ready )
            return;
        constexpr std::array<double, 3> RETRY_DELAYS{ 2.0, 6.0, 15.0 };
        for ( auto& result : m_job.get() ) {
            auto& entry         = m_entries[result.m_sequence];
            entry.m_fingerprint = std::move(result.m_fingerprint);
            entry.m_author      = std::move(result.m_author);
            entry.m_retryAt     = now + RETRY_DELAYS[entry.m_attempt++];
        }
    }
    const auto& messages = room.chatMessages();
    if ( messages.empty() || room.roomId().empty() || now < m_scanAt ) return;
    m_scanAt = now + 1.0;
    // 本地序号随聊天历史递增，按最早实际存在的记录清理缓存。
    m_entries.erase(m_entries.begin(),
                    m_entries.lower_bound(messages.front().sequence));
    const auto  session = manager.creatorGallerySession();
    auto*       pool = Runtime::AppThreadPool::instance().getFileThreadPool();
    const auto& endpoint = room.serverEndpoint();
    // 只有同一个服务端点能解析可点击资料，也不跨服务器传递账户会话。
    if ( !pool || !session || endpoint.address != session->m_host ||
         endpoint.signalingPort != session->m_port ||
         endpoint.useTls != session->m_tls )
        return;
    /// @brief 批次任务消费不可变内容，不依赖当前消息列表或账户状态。
    struct Job {
        CollaborationChatEntry
                    m_message;  ///< @brief 首次计算摘要所需的原始字段。
        std::string m_digest;   ///< @brief 已有时直接复用，不复制附件。
    };
    std::vector<Job> pending;
    // 优先处理较新的可见消息，整个任务保持有界附件内存。
    for ( auto it = messages.rbegin();
          it != messages.rend() && pending.size() < 4;
          ++it ) {
        const auto& message = *it;
        if ( message.senderSession.empty() || message.senderSequence == 0 )
            continue;
        auto& entry = m_entries[message.sequence];
        if ( !entry.m_author.m_id.empty() || entry.m_attempt >= 3 ||
             now < entry.m_retryAt )
            continue;
        if ( entry.m_fingerprint.empty() ) {
            pending.push_back({ message, {} });
        } else {
            CollaborationChatEntry light;
            light.sequence = message.sequence;
            light.creator  = message.creator;
            pending.push_back({ std::move(light), entry.m_fingerprint });
        }
    }
    if ( pending.empty() ) return;
    m_job = pool->enqueue([pending = std::move(pending),
                           endpoint,
                           roomId = room.roomId()]() mutable {
        auto                query = Json::array();
        std::vector<Result> result;
        result.reserve(pending.size());
        for ( auto& item : pending ) {
            if ( item.m_digest.empty() )
                item.m_digest = fingerprint(roomId, item.m_message);
            query.push_back({ { "fingerprint", item.m_digest },
                              { "username", item.m_message.creator } });
            result.push_back(
                { item.m_message.sequence, std::move(item.m_digest), {} });
        }
        const auto reply = Network::requestEditorActivity(
            endpoint.address,
            endpoint.signalingPort,
            endpoint.useTls,
            { { "type", "creator_chat_authors" },
              { "messages", std::move(query) } });
        const auto authors = reply.find("authors");
        if ( authors == reply.end() || !authors->is_array() ||
             authors->size() != result.size() )
            return result;
        for ( std::size_t i = 0; i < result.size(); ++i ) {
            const auto& author = (*authors)[i];
            result[i].m_author = { field(author, "creatorId"),
                                   field(author, "username"),
                                   field(author, "avatarDigest") };
        }
        return result;
    });
}

/// @brief 发送成功后冻结本机输入和可靠通道编号，只上传不可逆摘要。
/// @details 不根据房主回传的正文签发证明，避免对端替本机输入签名。
void CollaborationChatAuthors::attestSentMessage(
    UIManager& manager, const Network::Collaboration::CollaborationRoom& room,
    std::uint64_t sequence, std::string_view text,
    const std::vector<std::uint8_t>& image)
{
    const auto  session = manager.creatorGallerySession();
    auto*       pool = Runtime::AppThreadPool::instance().getFileThreadPool();
    const auto& endpoint = room.serverEndpoint();
    const auto  local    = room.participants().find(room.localPeerId());
    if ( !pool || !session || session->m_token.empty() ||
         room.roomId().empty() || endpoint.address != session->m_host ||
         endpoint.signalingPort != session->m_port ||
         endpoint.useTls != session->m_tls ||
         local == room.participants().end() ||
         local->second.creator !=
             Config::AppConfig::instance().getAccountCreatorForUi() )
        return;
    CollaborationChatEntry sent;
    sent.participantId  = local->second.participantId;
    sent.senderSession  = local->second.sessionId;
    sent.senderSequence = sequence;
    sent.text           = text;
    sent.image          = image;
    (void)pool->enqueue([sent = std::move(sent),
                         endpoint,
                         token  = session->m_token,
                         roomId = room.roomId()] {
        return Network::requestEditorActivity(
            endpoint.address,
            endpoint.signalingPort,
            endpoint.useTls,
            { { "type", "creator_attest_chat" },
              { "token", token },
              { "fingerprints", Json::array({ fingerprint(roomId, sent) }) } });
    });
}
}  // namespace MMM::UI
