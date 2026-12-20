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

/// @brief 两种场景独立初始化，避免缓存污染掩盖首次查询。
int main()
{
    // 由测试框架收集日志，失败以非零退出码传给 CTest。
    using MMM::UI::CollaborationChatAuthorsTestAccess;
    if ( !CollaborationChatAuthorsTestAccess::reuse() ||
         !CollaborationChatAuthorsTestAccess::isolation() ) {
        XERROR("协作聊天头像复用或身份隔离失败");
        return 1;
    }
    return 0;
}
