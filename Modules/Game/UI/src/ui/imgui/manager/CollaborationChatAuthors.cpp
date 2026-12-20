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

#include <algorithm>
#include <chrono>
#include <string_view>
#include <tuple>
#include <utility>

/// @file CollaborationChatAuthors.cpp
/// @brief 将聊天通道中的临时身份关联到账号服务返回的公开署名。
/// @details 聊天协议不随消息附带账号或头像。第一次成功查询以单条消息为凭据，
/// 后续显示以该连接的参与者为单位；头像字节和纹理继续由公共资料视图管理。
/// 这里只建立展示关联，不授予房间权限，也不为未查过的正文生成验证记录。
namespace MMM::UI
{
namespace
{
using Json = nlohmann::json;
using Network::Collaboration::CollaborationChatEntry;

/// @brief 借用接收时的身份快照，房主转发与本地回显使用同一规则。
/// @return 元组只用于即时比较或构造副本，不跨帧持有消息引用。
/// @param message 收到消息时保存的路由信息，不从可能已经变化的成员表反查。
/// @note 房间代次由外层实例隔离。接收序号与发送序号都随发言变化，不能进入键。
auto senderKey(const CollaborationChatEntry& message)
{
    // 槽位可被不同人占用，同一参与者也可以重连。连接标识隔离这两种变化。
    // 原始署名区分大小写，与账号端点解析摘要时采用的名称一致。
    return std::tie(message.peerId,
                    message.participantId,
                    message.senderSession,
                    message.creator);
}

/// @brief 后台构造发送和查询共享的摘要，重连和改正文都会改变结果。
/// @param room 当前消息使用的信令房间编号。
/// @param chat 原始发送序号与正文在房主转发时保持一致。
/// @return 用于登记或查询的消息指纹；不把它用作可跨房间持有的身份。
/// @note 从后台作业调用，附件可能远大于文字，不能放进逐帧绘制路径。
std::string fingerprint(std::string_view              room,
                        const CollaborationChatEntry& chat)
{
    // 固定格式的标识加上长度前缀，保证正文与附图分界不会产生歧义。
    std::string prefix = "mmm.chat.v1|";
    prefix.append(room);
    // 使用发件端的序号。房主和访客的本地历史长度不同，接收编号不一致。
    prefix += "|" + chat.participantId + "|" + chat.senderSession + "|" +
              std::to_string(chat.senderSequence) + "|" +
              std::to_string(chat.text.size()) + "|" + chat.text;
    // 附件直接作为后缀交给摘要实现，不在前缀字符串里再复制一次。
    return Network::Collaboration::collaborationDigest(prefix, chat.image);
}

/// @brief 从可能为空的公开投影读取有类型的字段。
/// @param object 账号端点对单条消息的答复，也可能是未登记的 null。
/// @param key 公开资料的字段名，缺失与类型错误都按空字段处理。
/// @return 独立的字符串副本，后台应答释放后仍可交给绘制线程。
std::string field(const Json& object, const char* key)
{
    const auto value = object.find(key);
    return value != object.end() && value->is_string()
               ? value->get<std::string>()
               : std::string{};
}
}  // namespace

/// @brief 复用头像查询的身份边界，不依赖异步资料何时返回。
/// @warning 可见列表逐条调用，只借用相邻记录，不构造持久分组。
bool CollaborationChatAuthors::continuesGroup(const Message* previous,
                                              const Message& current)
{
    // 历史达到条数或图片预算后可能从中间截断一组。
    // 新首条必须重新带上署名；缺失身份的旧协议消息也不能借用相邻账号。
    if ( !previous || !current.peerId || current.participantId.empty() ||
         current.senderSession.empty() || !previous->senderSequence ||
         !current.senderSequence )
        return false;
    // 同名成员、断线重连和槽位复用都要重新显示头像。
    // 消息序号只刻画单次发送，不属于发送者身份。
    return senderKey(*previous) == senderKey(current);
}

/// @brief 已确认的发送者可立即显示头像与资料链接。
/// @warning 每条消息绘制时仅借用现有字段，不等待批次调度。
const CollaborationChatAuthors::Author* CollaborationChatAuthors::find(
    const Message& message, std::uint64_t generation) const
{
    // 侧栏可能在 update 重置代次之前先画出新房间的第一帧。
    // 旧协议没有可核验的发送序号，不能因同名就显示账号。
    if ( generation != m_generation || message.senderSequence == 0 )
        return nullptr;
    // 只返回已经成功登记的记录，待查表即使存在同一条消息也不能提供链接。
    const auto it = m_confirmed.find(senderKey(message));
    return it == m_confirmed.end() ? nullptr : &it->second;
}

/// @brief 房间重建后可能复用本地消息编号，旧任务不能交付给新房间。
/// @warning 每帧比较代次。线程池任务仅持有值副本，丢弃旧句柄不等待网络。
void CollaborationChatAuthors::syncGeneration(std::uint64_t generation)
{
    if ( m_generation == generation ) return;
    // 一并复位扫描时钟，新房间的首次查询不应继承旧房间的限频。
    // 旧作业没有捕获 this，不能通过异步回调重新写入已清空的表。
    *this        = CollaborationChatAuthors{};
    m_generation = generation;
}

/// @brief 仅将账号服务确认的身份提升为共享资料。
/// @details 未登记消息的空结果不代表整个连接都未登录。
void CollaborationChatAuthors::acceptResult(Result result, double now)
{
    // 只有被选入请求的序号才有可信的本地身份快照。
    // 丢弃无对应请求的结果，避免默认构造的空键使不同消息共享资料。
    const auto it = m_entries.find(result.m_sequence);
    if ( it == m_entries.end() ) return;
    auto& entry = it->second;
    if ( !result.m_author.m_id.empty() ) {
        // 历史和新消息都会直接按身份命中，不必逐条改写聊天记录。
        // 服务端可能已经改名。以发送时的原始身份查找，以回执中的规范名称显示。
        // 无头像的已确认账号同样命中，空图像不能导致每条消息反复验证。
        m_confirmed.emplace(std::move(entry.m_sender),
                            std::move(result.m_author));
        m_entries.erase(it);
        return;
    }
    // 登记与接收并行，首轮失败后沿用原指纹，最多再补查两次。
    // 退避从收到应答开始，而不是请求发出时，避免慢连接使重试立即到期。
    // 重试窗口只约束此指纹，不阻塞同一发送者更早的已登记消息。
    entry.m_fingerprint = std::move(result.m_fingerprint);
    entry.m_retryAt     = now + (entry.m_attempt == 0 ? 2.0 : 6.0);
    ++entry.m_attempt;
}

/// @brief 优先查询最近发言的不同参与者。
/// @details 同一人连发图片时，只复制一条待确认消息到后台。
/// @warning 限频调用，遍历范围受房间历史上限约束，不读取附件内容。
/// @pre 上一批已经消费完毕，不存在并发修改的待查条目。
/// @return 指针指向本轮房间历史；提交线程池之前必须转换成独立数据。
std::vector<const CollaborationChatAuthors::Message*>
CollaborationChatAuthors::selectQueries(const std::vector<Message>& messages,
                                        double                      now)
{
    std::vector<const Message*> selected;
    if ( messages.empty() ) return selected;
    // 历史按接收顺序淘汰。只移除过期重试，在线成员的身份继续保留。
    m_entries.erase(m_entries.begin(),
                    m_entries.lower_bound(messages.front().sequence));
    // 倒序能在最新一屏优先展示。批量上限同时约束首次查询的图片拷贝量。
    // 一旦确认，不论消息是否属于发起验证的那一批，都从候选中排除。
    for ( auto it = messages.rbegin();
          it != messages.rend() && selected.size() < 4;
          ++it ) {
        const auto& message = *it;
        // 缺少连接身份时无法建立可靠的跨消息关联。
        if ( message.senderSession.empty() || message.participantId.empty() ||
             message.senderSequence == 0 || find(message, m_generation) )
            continue;
        // 先去重，再登记重试状态。一批最多四人，不必额外分配查找表。
        if ( std::ranges::any_of(selected, [&](const Message* other) {
                 return senderKey(*other) == senderKey(message);
             }) )
            continue;
        // 尚未轮到查询的同一作者消息不消耗次数。若首选消息始终无法确认，
        // 较早的消息在下一轮仍有机会为整条连接提供有效资料。
        auto& entry = m_entries[message.sequence];
        if ( entry.m_attempt >= 3 || now < entry.m_retryAt ) continue;
        // 冻结接收序号与身份的关联。应答到达时消息可能已被房间裁剪。
        if ( entry.m_attempt == 0 ) entry.m_sender = senderKey(message);
        selected.push_back(&message);
    }
    return selected;
}

/// @brief 隔离不同房间的作者资料，按小批次查询首次发言的成员。
/// @warning 每帧只探测就绪状态。摘要与 TLS 交换由后台完成。
void CollaborationChatAuthors::update(
    UIManager& manager, const Network::Collaboration::CollaborationRoom& room)
{
    // 先隔离房间，再检查任务，避免消费前一房间恰好完成的应答。
    syncGeneration(room.chatGeneration());
    const auto now = ImGui::GetTime();
    // 同一时刻只有一批在途，每个结果只会更新一次对应的退避计数。
    // 未完成时继续绘制缓存命中的消息，不能在这里等待线程完成。
    if ( m_job.valid() ) {
        if ( m_job.wait_for(std::chrono::seconds(0)) !=
             std::future_status::ready )
            return;
        // 立即发布完成结果，不依赖下一轮限频扫描。
        for ( auto& result : m_job.get() ) acceptResult(std::move(result), now);
    }
    const auto& messages = room.chatMessages();
    if ( messages.empty() || room.roomId().empty() || now < m_scanAt ) return;
    // 空闲帧也会进入此函数。只限制网络候选的扫描，不限制 find 的即时命中。
    m_scanAt = now + 1.0;
    // 长房间可能经历多次重连。超过历史与在线人数之和时才做回收，
    // 保留仍在房间的参与者及仍能滚动查看的历史署名。
    const auto& participants = room.participants();
    if ( m_confirmed.size() > participants.size() + messages.size() ) {
        // 一个在线成员和一条历史各自最多保留一个键，超界说明必有可回收项。
        // 平时不为每条消息维护引用计数，也不需要在断开时逐条通知视图。
        std::erase_if(m_confirmed, [&](const auto& item) {
            const auto& [peer, participant, sessionId, name] = item.first;
            const auto active = participants.find(peer);
            if ( active != participants.end() &&
                 active->second.participantId == participant &&
                 active->second.sessionId == sessionId &&
                 active->second.creator == name )
                return false;
            // 离线后显示旧消息仍需原来的头像，不能只按路由槽位判断。
            return std::ranges::none_of(messages, [&](const auto& chat) {
                return senderKey(chat) == item.first;
            });
        });
    }
    // 已确认的成员不再需要获取账号会话或触发网络请求。
    const auto selected = selectQueries(messages, now);
    if ( selected.empty() ) return;
    // 选取候选尚未计为一次尝试。账号或线程池未就绪时可以在下轮重新派发。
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
    // 候选指针不能保存在任务里。就算正文为空，附件也属于指纹的一部分。
    std::vector<Job> pending;
    // 进入线程池前复制消息，工作线程不能借用会被房间裁剪的记录。
    for ( const auto* candidate : selected ) {
        const auto& message = *candidate;
        const auto& entry   = m_entries.find(message.sequence)->second;
        // 重试只用已缓存的摘要和最初的署名，无需再读取图像数据。
        if ( entry.m_fingerprint.empty() ) {
            pending.push_back({ message, {} });
        } else {
            // 此处省略发送会话是安全的：摘要非空时工作线程不会重新计算它。
            // 接收序号只在本地交付结果，名称才会随摘要发给服务器。
            CollaborationChatEntry light;
            light.sequence = message.sequence;
            light.creator  = message.creator;
            pending.push_back({ std::move(light), entry.m_fingerprint });
        }
    }
    // 独立保存端点和房间编号。协作连接可能在任务开始执行前已经断开。
    // 查询只返回公开资料，不需要在查询作业里保留发送方的登录令牌。
    m_job = pool->enqueue([pending = std::move(pending),
                           endpoint,
                           roomId = room.roomId()]() mutable {
        // 服务按数组下标返回作者，结果与请求必须使用同一顺序。
        auto                query = Json::array();
        std::vector<Result> result;
        result.reserve(pending.size());
        for ( auto& item : pending ) {
            if ( item.m_digest.empty() )
                item.m_digest = fingerprint(roomId, item.m_message);
            query.push_back({ { "fingerprint", item.m_digest },
                              { "username", item.m_message.creator } });
            // 先为每项建立失败结果，网络失败时仍能按原序号复用已算出的摘要。
            result.push_back(
                { item.m_message.sequence, std::move(item.m_digest), {} });
        }
        // 服务仅收到摘要和署名，原始正文和附件仍只经过房间通道。
        const auto reply = Network::requestEditorActivity(
            endpoint.address,
            endpoint.signalingPort,
            endpoint.useTls,
            { { "type", "creator_chat_authors" },
              { "messages", std::move(query) } });
        // 拒绝长度不一致的部分应答，防止身份与消息错位。
        const auto authors = reply.find("authors");
        if ( authors == reply.end() || !authors->is_array() ||
             authors->size() != result.size() )
            return result;
        for ( std::size_t i = 0; i < result.size(); ++i ) {
            // 尚未签发的项为 null，保留空标识以便有限重试。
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
/// @param manager 用于读取当前账号端点与会话令牌。
/// @param room 发送时所在的房间，包含本机成员标识。
/// @param sequence 可靠通道接受该消息时分配的发送编号。
/// @param text 编辑框中实际发出的文本，在本函数返回后可能立即被清空。
/// @param image 本地发送的原图，缩略图不能替代原始数据参与验证。
void CollaborationChatAuthors::attestSentMessage(
    UIManager& manager, const Network::Collaboration::CollaborationRoom& room,
    std::uint64_t sequence, std::string_view text,
    const std::vector<std::uint8_t>& image)
{
    const auto  session = manager.creatorGallerySession();
    auto*       pool = Runtime::AppThreadPool::instance().getFileThreadPool();
    const auto& endpoint = room.serverEndpoint();
    // 访客发送后会收到房主广播。不能等广播到达再反推本机原始输入。
    const auto local = room.participants().find(room.localPeerId());
    // 本机只为账号端点一致、本人明确提交的消息登记摘要。
    // 房主收到访客消息后转发，不代表其可以替访客登记身份。
    if ( !pool || !session || session->m_token.empty() ||
         room.roomId().empty() || endpoint.address != session->m_host ||
         endpoint.signalingPort != session->m_port ||
         endpoint.useTls != session->m_tls ||
         local == room.participants().end() ||
         local->second.creator !=
             Config::AppConfig::instance().getAccountCreatorForUi() )
        return;
    // 后加入的访客看不到早先消息，仍需用自己收到的第一条确认作者。
    // 因而发送方不能依据本机缓存决定是否跳过登记。
    CollaborationChatEntry sent;
    sent.participantId  = local->second.participantId;
    sent.senderSession  = local->second.sessionId;
    sent.senderSequence = sequence;
    // 草稿生命周期只持续到提交结束，后台线程必须拥有正文和图片副本。
    sent.text  = text;
    sent.image = image;
    // 捕获发送时的房间和身份，避免切换房间后读到另一次连接的数据。
    (void)pool->enqueue([sent = std::move(sent),
                         endpoint,
                         token  = session->m_token,
                         roomId = room.roomId()] {
        // 登记只证明令牌所属账号发过此内容。显示路径仍通过公开查询取得资料。
        // 发送成功不依赖登记结果，短时服务故障不会把已发消息再次塞回输入框。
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
