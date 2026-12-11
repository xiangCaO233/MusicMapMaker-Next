#include "ui/imgui/manager/GalleryInboxView.h"

#include "config/skin/translation/Translation.h"
#include "graphic/imguivk/VKContext.h"
#include "network/GalleryClient.h"
#include "runtime/AppThreadPool.h"
#include "ui/UIManager.h"
#include "ui/imgui/DockNodeIds.h"
#include "ui/utils/UIWidgetUtils.h"

#include <fmt/format.h>
#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <future>
#include <string>
#include <utility>
#include <vector>

namespace MMM::UI
{
namespace
{
/// @brief 列表、未读计数和已读确认都使用同一个有类型的协议载体。
using Json = nlohmann::json;

/// @brief 消费单个已完成的整数结果。坏响应不产生可点击目标。
std::int64_t number(const Json& value, const char* key)
{
    const auto found = value.find(key);
    if ( found == value.end() || !found->is_number_integer() ) return 0;
    const auto id = found->get<std::int64_t>();
    return std::max<std::int64_t>(0, id);
}

/// @brief 跨帧展示的文本不能继续借用响应对象的缓冲。
std::string text(const Json& value, const char* key)
{
    const auto found = value.find(key);
    if ( found == value.end() || !found->is_string() ) return {};
    return found->get<std::string>();
}

/// @brief 将服务时间一次性转换为本机显示时区。
std::string date(std::int64_t timestamp)
{
    if ( timestamp <= 0 || !std::in_range<std::time_t>(timestamp) ) return {};
    const auto seconds = static_cast<std::time_t>(timestamp);
    std::tm    local{};
#ifdef _WIN32
    if ( localtime_s(&local, &seconds) != 0 ) return {};
#else
    if ( !localtime_r(&seconds, &local) ) return {};
#endif
    char buffer[24]{};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local);
    return buffer;
}

/// @brief 一页消息在 UI 内使用的确认快照，点击目标包含同一个讨论串的 ID。
struct Message {
    std::string  m_key;           ///< @brief 该消息对应的稳定 ImGui 身份。
    std::int64_t m_id;            ///< @brief 向本账号消息列表确认已读的标识。
    std::int64_t m_post;          ///< @brief 展览帖子。
    std::int64_t m_root;          ///< @brief 展览回复串主楼。
    std::int64_t m_entry;         ///< @brief 实际滚动到的评论。
    bool         m_seen;          ///< @brief 是否在任意设备查看过。
    std::string  m_author;        ///< @brief 当前公开身份，匿名时为空。
    std::string  m_creatorId;     ///< @brief 匿名消息不会包含创作者链接。
    std::string  m_avatarDigest;  ///< @brief 公开头像的版本。
    std::string  m_title;         ///< @brief 消息所属展览的谱面标题。
    std::string  m_body;          ///< @brief 回复或收到赞的原评论摘要。
    std::string  m_target;        ///< @brief 回复引用的原评论摘要。
    std::string  m_date;          ///< @brief 按本地时区格式化的交互时间。
};

/// @brief 将消息列表转成界面快照，并跳过缺少导航身份的畸形行。
/// @warning 只在后台回执完成时解析，从不在绘制过程中创建整页字符串。
std::vector<Message> readMessages(const Json& response)
{
    std::vector<Message> result;
    const auto           rows = response.find("notifications");
    if ( rows == response.end() || !rows->is_array() ) return result;
    result.reserve(rows->size());
    for ( const auto& row : *rows ) {
        const auto id    = number(row, "id");
        const auto post  = number(row, "postId");
        const auto root  = number(row, "threadRootId");
        const auto entry = number(row, "entryId");
        if ( !id || !post || !root || !entry ) continue;
        const auto seen = row.find("seen");
        result.push_back({ std::to_string(id),
                           id,
                           post,
                           root,
                           entry,
                           seen != row.end() && *seen == true,
                           text(row, "author"),
                           text(row, "creatorId"),
                           text(row, "avatarDigest"),
                           text(row, "title"),
                           text(row, "body"),
                           text(row, "targetBody"),
                           date(number(row, "createdAt")) });
    }
    return result;
}
}  // namespace

/// @brief 消息页有独立轮询，与展览上传、回复和编辑任务互不等待。
class GalleryInboxView::Impl
{
public:
    /// @brief 一次刷新可以同时确认提醒数量并取得页面。
    struct Refresh {
        Json         m_badge;    ///< @brief 已送达及未读计数。
        Json         m_page;     ///< @brief 只有窗口打开时才请求列表。
        bool         m_replies;  ///< @brief 响应对应的分类。
        std::int64_t m_cursor;   ///< @brief 响应对应的游标，过期时只消费角标。
    };

    /// @brief 冻结筛选和账号，派发有界的服务器查询。
    /// @warning 窗口隐藏时只同步角标与提醒，每个周期至多发起一个后台任务。
    void refresh(UIManager& manager, bool page)
    {
        const auto session = manager.creatorGallerySession();
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool || !session || session->m_token.empty() ) return;
        m_request = pool->enqueue(
            [session = *session, page, reply = m_replies, cursor = m_cursor] {
                Refresh result{ {}, {}, reply, cursor };
                result.m_badge = Network::requestGallery(
                    session, { { "type", "gallery_claim_notifications" } });
                if ( page ) {
                    auto request = Json{ { "type", "gallery_notifications" },
                                         { "kind", reply ? "reply" : "like" } };
                    if ( cursor ) request["cursor"] = cursor;
                    result.m_page =
                        Network::requestGallery(session, std::move(request));
                }
                return result;
            });
    }

    /// @brief 只在收到成功回执时更新角标。提示交付由服务端持久去重。
    /// @warning 每帧零等待检查。即使窗口关闭也会处理已经确认的提醒数。
    void poll()
    {
        if ( m_request.valid() && m_request.wait_for(std::chrono::seconds(0)) ==
                                      std::future_status::ready ) {
            auto result = m_request.get();
            if ( result.m_badge.contains("unread") )
                m_unread = number(result.m_badge, "unread");
            if ( number(result.m_badge, "delivered") > 0 ) {
                if ( auto graphic = Graphic::VKContext::get() )
                    graphic->get().showCenterNotification(
                        TR_CACHE("ui.inbox.new_message").toString());
            }
            const bool samePage =
                result.m_replies == m_replies && result.m_cursor == m_cursor;
            if ( samePage && result.m_page.contains("notifications") ) {
                m_items = readMessages(result.m_page);
                m_next  = number(result.m_page, "nextCursor");
                m_error = false;
            } else if ( samePage && result.m_page.contains("error") ) {
                m_error = true;
            }
        }
        if ( m_read.valid() && m_read.wait_for(std::chrono::seconds(0)) ==
                                   std::future_status::ready ) {
            (void)m_read.get();
            m_refreshAt = 0.0;
        }
    }

    /// @brief 将消息确认和导航分开，由收到的楼层编号打开实际展览。
    /// @warning 由明确的用户点击触发。已读确认或加载失败不会锁住当前工作区。
    void follow(UIManager& manager, const Message& message)
    {
        if ( !message.m_seen ) {
            const auto session = manager.creatorGallerySession();
            auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
            if ( pool && session && !session->m_token.empty() ) {
                m_read = pool->enqueue([session = *session, id = message.m_id] {
                    return Network::requestGallery(
                        session,
                        { { "type", "gallery_read_notification" },
                          { "notificationId", id } });
                });
            }
        }
        manager.openGalleryComment(
            message.m_post, message.m_root, message.m_entry);
    }

    /// @brief 账号切换后丢弃旧权限下的结果、提醒状态与列表。
    void clear()
    {
        m_ticket  = false;
        m_request = {};
        m_read    = {};
        m_unread = m_cursor = m_next = 0;
        m_items.clear();
        m_refreshAt = 0.0;
        m_error     = false;
    }

    /// @brief 下一次提交的最早应用时间，后台页面与前台使用相同有界频率。
    double m_refreshAt = 0.0;
    /// @brief 当前有效的会话边沿。
    bool m_ticket = false;
    /// @brief true 表示回复我的，false 表示收到的赞。
    bool m_replies = true;
    /// @brief 翻页冻结的起始消息 ID，零从最新记录开始。
    std::int64_t m_cursor = 0;
    /// @brief 响应附带了更旧页面时才有值。
    std::int64_t m_next = 0;
    /// @brief 经服务器确认的全分类未读总数。
    std::int64_t m_unread = 0;
    /// @brief 标签打开后尚待设置的停靠与焦点。
    bool m_focus = false;
    /// @brief 分类或游标切换后清空正文，但仍接收已认领的提醒回执。
    bool m_freshPage = false;
    /// @brief 读取失败后仍保留上一份已确认的消息列表。
    bool m_error = false;
    /// @brief 当前分类仅保留一页，外加一个继续向旧消息浏览的游标。
    std::vector<Message> m_items;
    /// @brief 批量读取不占用发帖传输队列。
    std::future<Refresh> m_request;
    /// @brief 当前一次显式阅读确认，网络结果只触发下一次刷新。
    std::future<Json> m_read;
};

/// @brief 标签初始隐藏，后台轮询要等用户登录才开始。
GalleryInboxView::GalleryInboxView()
    : IUIView(VIEW_NAME), m_impl(std::make_unique<Impl>())
{
    m_isOpen = false;
}

/// @brief 普通线程池任务并不以窗口对象为所有者。
GalleryInboxView::~GalleryInboxView() = default;

/// @brief 请求将消息标签定位到与设置相同的中心停靠区域。
void GalleryInboxView::open()
{
    m_isOpen = m_impl->m_focus = true;
    m_impl->m_refreshAt        = 0.0;
}

/// @brief 侧栏只取最后一次成功请求的轻量计数。
std::int64_t GalleryInboxView::unread() const
{
    return m_impl->m_unread;
}

/// @brief 独立标签使用左侧分类、右侧消息列表，窄窗口切为两项顶部导航。
/// @warning 热路径不等待网络。分类和已读均从用户的实际动作启动。
void GalleryInboxView::update(UIManager* manager)
{
    const bool signedIn = manager->isCreatorSignedIn();
    if ( !signedIn ) {
        if ( m_impl->m_ticket ) m_impl->clear();
        m_isOpen = false;
        return;
    }
    m_impl->m_ticket = true;
    m_impl->poll();
    const auto now = ImGui::GetTime();
    if ( !m_impl->m_request.valid() && now >= m_impl->m_refreshAt ) {
        // 提醒即使在列表关闭时也可到达。不在暂时失去焦点的帧消费线上提醒。
        if ( !ImGui::GetIO().AppFocusLost ) {
            m_impl->m_refreshAt = now + 8.0;
            m_impl->refresh(*manager, m_isOpen);
        }
    }
    if ( !m_isOpen ) return;
    if ( m_impl->m_focus ) {
        const auto dock = DockNodeIds::getCenterDockId();
        if ( dock ) {
            ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
            m_impl->m_focus = false;
        }
        ImGui::SetNextWindowFocus();
    }
    const bool wasOpen = m_isOpen;
    const bool visible =
        ImGui::Begin(TR_CACHE("ui.inbox.window").data(), &m_isOpen);
    FeedbackCurrentWindowCloseButton(wasOpen, &m_isOpen);
    if ( visible && m_isOpen ) {
        const auto category = [&](const char* caption, bool reply) {
            if ( !FeedbackSelectableButton(caption,
                                           m_impl->m_replies == reply) ||
                 m_impl->m_replies == reply )
                return;
            // 旧分类的列表响应会按游标忽略，已认领的提醒回执仍要消费。
            m_impl->m_replies = reply;
            m_impl->m_cursor = m_impl->m_next = 0;
            m_impl->m_freshPage               = true;
        };
        const float navWidth = ImGui::GetFontSize() * 9.0F;
        const bool  wide = ImGui::GetContentRegionAvail().x > navWidth * 2.8F;
        if ( wide ) ImGui::BeginChild("MessageCategories", { navWidth, 0 });
        category(TR_CACHE("ui.inbox.replies").data(), true);
        if ( !wide ) ImGui::SameLine();
        category(TR_CACHE("ui.inbox.likes").data(), false);
        if ( wide ) {
            ImGui::EndChild();
            ImGui::SameLine();
        }
        if ( ImGui::BeginChild(
                 "MessageList", { 0, 0 }, ImGuiChildFlags_Borders) ) {
            for ( const auto& item : m_impl->m_items ) {
                ImGui::PushID(item.m_key.c_str());
                manager->drawPublicCreatorIdentity(
                    item.m_creatorId,
                    item.m_avatarDigest,
                    item.m_author.empty()
                        ? TR_CACHE("ui.annotation.table.anonymous").data()
                        : item.m_author.c_str(),
                    ImGui::GetFrameHeight() * 1.25F);
                ImGui::SameLine();
                ImGui::TextDisabled("%s",
                                    m_impl->m_replies
                                        ? TR_CACHE("ui.inbox.replied").data()
                                        : TR_CACHE("ui.inbox.liked").data());
                ImGui::TextWrapped("%s", item.m_body.c_str());
                if ( m_impl->m_replies && !item.m_target.empty() )
                    ImGui::TextDisabled("%s", item.m_target.c_str());
                ImGui::TextDisabled("%s", item.m_date.c_str());
                if ( FeedbackButton(
                         item.m_seen
                             ? TR_CACHE("ui.inbox.open").data()
                             : TR_CACHE("ui.inbox.open_unread").data()) )
                    m_impl->follow(*manager, item);
                ImGui::SameLine();
                ImGui::TextWrapped("%s", item.m_title.c_str());
                ImGui::Separator();
                ImGui::PopID();
            }
            if ( m_impl->m_error )
                ImGui::TextDisabled("%s", TR_CACHE("ui.inbox.error").data());
            else if ( m_impl->m_items.empty() && !m_impl->m_request.valid() )
                ImGui::TextDisabled("%s", TR_CACHE("ui.inbox.empty").data());
            if ( m_impl->m_cursor &&
                 FeedbackButton(TR_CACHE("ui.inbox.latest").data()) ) {
                m_impl->m_cursor    = 0;
                m_impl->m_freshPage = true;
            }
            if ( m_impl->m_next &&
                 FeedbackButton(TR_CACHE("ui.inbox.older").data()) ) {
                m_impl->m_cursor    = m_impl->m_next;
                m_impl->m_freshPage = true;
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();
    if ( std::exchange(m_impl->m_freshPage, false) ) {
        // 允许已经派发的请求交付提醒；处理完之后按新分类派发。
        m_impl->m_items.clear();
        m_impl->m_refreshAt = 0.0;
    }
}
}  // namespace MMM::UI
