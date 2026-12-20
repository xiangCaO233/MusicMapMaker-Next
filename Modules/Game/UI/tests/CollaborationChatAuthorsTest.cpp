#include "../src/ui/imgui/manager/CollaborationChatAuthors.h"

#include "log/colorful-log.h"
#include "network/collaboration/CollaborationRoom.h"

#include <vector>

/// @file CollaborationChatAuthorsTest.cpp
/// @brief 模拟先收到聊天、后收到账号服务应答的交错顺序。
/// @details
/// 不使用睡眠或真实时间推进。通过查询列表是否为空来判定有没有多发请求，
/// 仅检查头像能显示不足以发现仍在后台逐条查作者的问题。
namespace MMM::UI
{
/// @brief 用确定的应答验证查询调度和绘制路径，不依赖公网房间或帧率。
/// @details 消息和公开身份取不同编号，确保测试能发现混用两者的情况。
struct CollaborationChatAuthorsTestAccess {
    /// @brief 构造带有原始会话和本地接收编号的消息。
    /// @return 与首次确认的公开名不同，覆盖查询期间用户已经改名的情况。
    static CollaborationChatAuthors::Message message()
    {
        CollaborationChatAuthors::Message chat;
        // 接收编号从一开始，发送编号模拟中途加入的访客看不到早期历史。
        // 两个编号不相等时，错误使用发送编号投递应答会直接导致验证失败。
        chat.sequence       = 1;
        chat.senderSequence = 42;
        // 每种身份字段都取独立值，下方可以单独模拟路由复用或同名用户。
        chat.peerId        = 2;
        chat.creator       = "Ada";
        chat.participantId = "member";
        chat.senderSession = "first";
        return chat;
    }

    /// @brief 验证分组只看相邻发言，身份缺失或重连时不能沿用头像。
    /// @return 纯图、图文交替及历史截断均保留正确的组首。
    static bool grouping()
    {
        using Authors = CollaborationChatAuthors;
        // 文字和附件必须来自两份独立的历史记录，防止地址相等掩盖错误。
        // 分组不解码图片，任意非空字节即可覆盖纯附件分支。
        auto first  = message();
        first.text  = "A";
        auto image  = message();
        image.image = { 1, 2, 3 };
        // 同一人连发时本地接收序号和远端发送序号都会前进。
        // 它们不能作为组键，也不要求数值相同。
        ++image.sequence;
        ++image.senderSequence;
        // 首条无论是文字还是被历史预算截断后留下的图片，都需要显示作者。
        // 同一发送者的后续图片无需等待账户回执，内容差异不影响分组。
        if ( Authors::continuesGroup(nullptr, first) ||
             Authors::continuesGroup(nullptr, image) ||
             !Authors::continuesGroup(&first, image) )
            return false;
        // 验证文字、纯图、再发文字时只有第一条显示作者。
        // 图片即使仍在后台解码也算独立消息，不能用正文为空判断是否分组。
        auto after = first;
        after.sequence += 2;
        after.senderSequence += 2;
        if ( !Authors::continuesGroup(&image, after) ) return false;
        auto reply = image;
        // 同名不同人发言，前后两组必须各自展示身份。
        // 两条边界分别检查，避免返回原作者后误用上一组的头像。
        reply.participantId = "another";
        if ( Authors::continuesGroup(&first, reply) ||
             Authors::continuesGroup(&reply, image) )
            return false;
        // 单独改变连接代次、路由、原始署名，防止只按姓名或者临时槽位合并。
        reply               = image;
        reply.senderSession = "second";
        if ( Authors::continuesGroup(&first, reply) ) return false;
        // 只换路由，模拟成员连接映射重建。其余字段从原始样本恢复，
        // 保证前一个测试中的会话变化不能替代这次比较。
        reply = image;
        ++reply.peerId;
        if ( Authors::continuesGroup(&first, reply) ) return false;
        // 原始署名区分大小写。账号资料回传的展示名称不参与此比较。
        reply         = image;
        reply.creator = "ada";
        if ( Authors::continuesGroup(&first, reply) ) return false;
        // 旧协议即使带有同名署名，也不能与已经核验的相邻消息共用资料。
        // 两种顺序都验证，不能只校验新到达的消息而忽略前一条。
        // 缺失连接代次时两份空值相等也不能当作同一个会话。
        first.senderSession.clear();
        after.senderSession.clear();
        if ( Authors::continuesGroup(&first, after) ) return false;
        first.senderSession  = image.senderSession;
        image.senderSequence = 0;
        return !Authors::continuesGroup(&first, image) &&
               !Authors::continuesGroup(&image, first);
    }

    /// @brief 验证首次查询成功后，同一连接上的图片和文字立即共用资料。
    /// @return 历史回填、立即展示和网络去重必须同时成立。
    static bool reuse()
    {
        CollaborationChatAuthors cache;
        cache.syncGeneration(7);
        auto        chat = message();
        std::vector history{ chat };
        // 两条相邻消息到达同一批，不能让一个发送者占用两次查询。
        ++chat.sequence;
        ++chat.senderSequence;
        history.push_back(chat);
        // 后到的消息优先。若选择首条，下面模拟的第二条回执不会找到待查项。
        const auto selected = cache.selectQueries(history, 0);
        if ( selected.size() != 1 || selected.front() != &history.back() )
            return false;
        // 仅第二条得到确认，第一条历史也应能使用相同的公开头像。
        cache.acceptResult({ 2, "hash", { "public-id", "NewName", "picture" } },
                           0.1);
        // 账号服务返回了新名字，但房间仍保留旧署名。
        // 新名字用于展示，后续消息依然需要按照连接建立时的名字命中。
        const auto* first = cache.find(history.front(), 7);
        if ( !first || first->m_avatarDigest != "picture" ||
             first->m_name != "NewName" )
            return false;
        // 模拟历史滚动，确认用的记录已经不存在，新增图片还没走过扫描。
        chat.sequence       = 201;
        chat.senderSequence = 300;
        // 这里只验证调度，不进行图片解码。模拟非空附件以覆盖纯图片消息。
        chat.image = { 1, 2, 3 };
        history    = { chat };
        // 先调用绘制用的 find，再模拟下一次扫描。交换顺序会掩盖一帧占位。
        // 复用相同对象同时证明没有按每条消息重复构造公开资料。
        if ( cache.find(chat, 7) != first ||
             !cache.selectQueries(history, 1).empty() )
            return false;
        // 重连之前的历史仍有署名；新连接必须单独验证。
        // 保持槽位、参与者和显示名不变，仅会话与消息编号更新。
        ++chat.sequence;
        chat.senderSession = "second";
        if ( cache.find(chat, 7) ) return false;
        history.push_back(chat);
        // 历史中同时包含两个连接，但只有第二个需要发起查询。
        return cache.selectQueries(history, 2).size() == 1 &&
               cache.find(history.front(), 7) == first;
    }

    /// @brief 验证迟到的签发、同名参与者和跨房间隔离。
    /// @return 无效应答不能发布，且任何不匹配的连接都拿不到之前的身份。
    static bool isolation()
    {
        CollaborationChatAuthors cache;
        cache.syncGeneration(3);
        const auto        chat = message();
        const std::vector history{ chat };
        if ( cache.selectQueries(history, 0).size() != 1 ) return false;
        // 先查询后登记时收到空资料，不能命中缓存或连续发送请求。
        cache.acceptResult({ 1, "digest", {} }, 0);
        // 第一秒依旧退避，第二秒到期。只有后续成功应答才能解除占位。
        if ( cache.find(chat, 3) || !cache.selectQueries(history, 1).empty() ||
             cache.selectQueries(history, 2).size() != 1 )
            return false;
        // 允许失败后的同一指纹完成确认，避免永久记住第一次查询的空值。
        cache.acceptResult({ 1, "digest", { "id", "Ada", "image" } }, 2);
        if ( !cache.find(chat, 3) ) return false;

        // 分别改变同一键中的一个字段，避免测试因为其它字段也不同而误通过。
        auto other          = chat;
        other.participantId = "another";
        if ( cache.find(other, 3) ) return false;
        other = chat;
        // 名字本身区分大小写，不能通过折叠大小写扩大缓存命中范围。
        other.creator = "ada";
        if ( cache.find(other, 3) ) return false;
        other = chat;
        // 成员的临时路由发生变化时，不跨槽位沿用此前的展示关联。
        ++other.peerId;
        if ( cache.find(other, 3) ) return false;
        // 旧协议记录缺少发送序号，不能凭已经见过同名成员就补上头像。
        other                = chat;
        other.senderSequence = 0;
        if ( cache.find(other, 3) ) return false;

        // 新房间第一次绘制可早于轮询。切换前后都不能暴露上一间的身份。
        if ( cache.find(chat, 4) ) return false;
        // 模拟重新进入同一房号，服务端返回的所有标识都和上一间相同。
        // 房间代次才是此场景中可靠的隔离边界。
        cache.syncGeneration(4);
        return !cache.find(chat, 4) &&
               cache.selectQueries(history, 3).size() == 1;
    }
};
}  // namespace MMM::UI

/// @brief 分组与缓存场景独立初始化，避免先前结果掩盖首次查询。
int main()
{
    // 由测试框架收集日志，失败以非零退出码传给 CTest。
    using MMM::UI::CollaborationChatAuthorsTestAccess;
    if ( !CollaborationChatAuthorsTestAccess::grouping() ||
         !CollaborationChatAuthorsTestAccess::reuse() ||
         !CollaborationChatAuthorsTestAccess::isolation() ) {
        XERROR("协作聊天分组、头像复用或身份隔离失败");
        return 1;
    }
    return 0;
}
