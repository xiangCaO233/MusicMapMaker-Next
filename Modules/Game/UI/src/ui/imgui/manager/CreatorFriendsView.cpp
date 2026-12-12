#include "ui/imgui/manager/CreatorFriendsView.h"

#include "config/AppConfig.h"
#include "config/skin/translation/Translation.h"
#include "graphic/imguivk/VKContext.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectController.h"
#include "mmm/project/Project.h"
#include "network/EditorActivityClient.h"
#include "network/GalleryClient.h"
#include "network/collaboration/CollaborationBuildFingerprint.h"
#include "network/collaboration/CollaborationRoom.h"
#include "runtime/AppThreadPool.h"
#include "ui/Icons.h"
#include "ui/UIManager.h"
#include "ui/imgui/DockNodeIds.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <future>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace MMM::UI
{
namespace
{
/// @brief 好友和搜索使用相同的账号路由及字段。
using Json = nlohmann::json;

/// @brief 界面只借助公开身份显示他人信息。
struct Contact {
    std::string m_id;              ///< @brief 不随改名变化的公开标识。
    std::string m_name;            ///< @brief 当前规范用户名。
    std::string m_state;           ///< @brief 以当前账户视角解释的关系。
    bool        m_online = false;  ///< @brief 已确认好友才显示在线状态。
};

/// @brief 拒绝非字符串字段，将正常字符串存入本机快照。
std::string contactText(const Json& row, const char* field)
{
    const auto value = row.find(field);
    return value != row.end() && value->is_string() ? value->get<std::string>()
                                                    : std::string{};
}

/// @brief 将服务器记录按稳定键转换成可渲染的好友条目。
Contact readContact(const Json& row)
{
    const auto online = row.find("online");
    return { contactText(row, "creatorId"),
             contactText(row, "username"),
             contactText(row, "state"),
             online != row.end() && *online == true };
}

/// @brief 在应用的网络工作池提交带当前设备凭据的请求。
/// @warning 轮询到期或用户发起动作时调用。线程池任务不捕获 UI 对象。
std::future<Json> request(UIManager& manager, Json input)
{
    const auto session = manager.creatorGallerySession();
    auto*      pool    = Runtime::AppThreadPool::instance().getFileThreadPool();
    if ( !pool || !session || session->m_token.empty() ) return {};
    input["token"] = session->m_token;
    return pool->enqueue([host  = session->m_host,
                          port  = session->m_port,
                          tls   = session->m_tls,
                          input = std::move(input)]() mutable {
        return Network::requestEditorActivity(
            host, port, tls, std::move(input));
    });
}

/// @brief 从线程池读取已完成回执；未来值未就绪时界面正常推进。
/// @warning 每帧调用，等待窗口恒为零。
bool ready(const std::future<Json>& job)
{
    return job.valid() &&
           job.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}
/// @brief 只允许使用真正的本机项目发出协作邀请。
/// @warning 只从 UI 工作区快照读取，只读谱包和联机访客不会成为房主。
const Project* inviteProject(UIManager& manager)
{
    const auto* room    = manager.getCollaborationRoom();
    const auto* project = Logic::ProjectController::instance().currentProject();
    return room && !room->isActive() && project &&
                   !project->m_isTemporaryProject
               ? project
               : nullptr;
}

/// @brief 当前账号的邀请交接。账号退出后任务和会话路径全部清除。
class RoomInvitations
{
public:
    /// @brief 定时读取邀请并推进本机已经确认的开房或入房。
    /// @warning 每帧只检查已完成的任务，等待期间不阻塞渲染或项目操作。
    void poll(UIManager& manager)
    {
        if ( ready(m_list) ) {
            const auto answer = m_list.get();
            const auto rows   = answer.find("invitations");
            if ( rows != answer.end() && rows->is_array() ) receive(*rows);
        }
        if ( ready(m_action) ) finish();
        const auto now = ImGui::GetTime();
        if ( !m_list.valid() && now >= m_refreshAt ) {
            m_refreshAt = now + 4.0;
            m_list = request(manager, { { "type", "creator_room_invites" } });
        }
        if ( now >= m_inviteUntil ) {
            // 离线或项目切换造成的旧邀请不可无限拦住下一次用户请求。
            m_hostId.clear();
            m_guestId.clear();
            m_opening = false;
        }
        if ( !m_action.valid() && (!m_hostId.empty() || !m_guestId.empty()) )
            advance(manager);
    }

    /// @brief 发件时冻结当前项目根和供对方展示的标题，不发送本机路径。
    void send(UIManager& manager, const Contact& contact)
    {
        const auto* project = inviteProject(manager);
        if ( !project || m_action.valid() || !m_hostId.empty() ) return;
        if ( !Logic::EditorEngine::instance().getActiveNonLogoSession() ) {
            m_status = "ui.friends.invite.no_chart";
            return;
        }
        m_project  = project->m_projectRoot;
        auto title = project->m_metadata.m_title;
        if ( title.size() > 120 ) {
            // 确保截断后的 UTF-8 仍能用于 JSON 与协作房间名称。
            auto end = std::size_t{ 120 };
            while ( end > 0 &&
                    (static_cast<unsigned char>(title[end]) & 0xc0) == 0x80 )
                --end;
            title.resize(end);
        }
        for ( auto& c : title ) {
            if ( static_cast<unsigned char>(c) < 0x20 || c == 0x7f ) c = ' ';
        }
        if ( title.empty() )
            title = TR_CACHE("ui.friends.invite.project").toString();
        m_operation = Operation::Send;
        m_status    = nullptr;
        m_action    = request(manager,
                              { { "type", "creator_invite_room" },
                                { "creatorId", contact.m_id },
                                { "projectName", std::move(title) } });
    }

    /// @brief 绘制邀请处理项。只有本机明确接受的邀请才会自动加入。
    /// @warning 可见帧只绘制经过认证的邀请快照。
    void draw(UIManager& manager)
    {
        if ( m_status ) ImGui::TextWrapped("%s", TR(m_status).data());
        for ( const auto& invite : m_rows ) {
            if ( invite.m_outgoing || invite.m_state == 2 ) continue;
            ImGui::PushID(invite.m_id.c_str());
            ImGui::TextWrapped(
                "%s · %s", invite.m_sender.c_str(), invite.m_title.c_str());
            if ( invite.m_state == 0 ) {
                const auto* room = manager.getCollaborationRoom();
                ImGui::BeginDisabled(!room || room->isActive() ||
                                     m_action.valid() || !m_guestId.empty());
                if ( FeedbackButton(
                         TR_CACHE("ui.friends.invite.accept").data()) )
                    respond(manager, invite.m_id, true);
                ImGui::EndDisabled();
                ImGui::SameLine();
                if ( FeedbackButton(
                         TR_CACHE("ui.friends.invite.decline").data()) )
                    respond(manager, invite.m_id, false);
            } else {
                ImGui::TextDisabled(
                    "%s", TR_CACHE("ui.friends.invite.preparing").data());
            }
            ImGui::PopID();
        }
    }

private:
    /// @brief 信令房号与一次性加入凭据只在对应阶段收到。
    struct Invite {
        std::string m_id;        ///< @brief 用于匹配正在交接的邀请编号。
        std::string m_sender;    ///< @brief 对方当前的创作者名称。
        std::string m_title;     ///< @brief 发件时的本机项目标题。
        std::string m_room;      ///< @brief 房主实际建立的私有房间。
        std::string m_key;       ///< @brief 只用于这次信令交接的凭据。
        bool        m_outgoing;  ///< @brief 当前账号是发件方。
        int         m_state;  ///< @brief 依次为待处理、已接受、房间就绪、拒绝。
    };
    /// @brief 邀请操作按明确类型分流回执，禁止并行覆盖正在确认的动作。
    enum class Operation { Send, Respond, Publish };

    /// @brief 消费已认证邀请列表，并给新到达的项目邀请发送应用内提示。
    void receive(const Json& rows)
    {
        m_rows.clear();
        std::set<std::string> seen;
        for ( const auto& row : rows ) {
            auto       id    = contactText(row, "inviteId");
            const auto state = row.find("state");
            if ( id.empty() || state == row.end() ||
                 !state->is_number_integer() )
                continue;
            const bool outgoing =
                row.contains("outgoing") && row["outgoing"] == true;
            const int status = state->get<int>();
            if ( !outgoing && status == 0 ) {
                seen.insert(id);
                if ( !m_seen.contains(id) ) {
                    if ( auto graphic = Graphic::VKContext::get() )
                        graphic->get().showCenterNotification(
                            TR_CACHE("ui.friends.invite.received").toString());
                }
            }
            m_rows.push_back({ std::move(id),
                               contactText(row, "username"),
                               contactText(row, "projectName"),
                               contactText(row, "roomId"),
                               contactText(row, "inviteKey"),
                               outgoing,
                               status });
        }
        m_seen = std::move(seen);
    }

    /// @brief 记录本机接受动作，账号其他设备不能被这份回执自动切换到房间。
    void respond(UIManager& manager, const std::string& id, bool accept)
    {
        if ( m_action.valid() ) return;
        if ( accept ) {
            m_guestId     = id;
            m_inviteUntil = ImGui::GetTime() + 180.0;
        }
        m_operation = Operation::Respond;
        m_status    = nullptr;
        m_action    = request(manager,
                              { { "type", "creator_respond_room_invite" },
                                { "inviteId", id },
                                { "accept", accept } });
    }

    /// @brief 交接写入后立即刷新，不等待下一次轮询周期。
    void finish()
    {
        const auto answer = m_action.get();
        m_refreshAt       = 0.0;
        if ( m_operation == Operation::Send ) {
            m_hostId      = contactText(answer, "inviteId");
            m_inviteUntil = ImGui::GetTime() + 180.0;
            m_status      = m_hostId.empty() ? "ui.friends.invite.failed"
                                             : "ui.friends.invite.sent";
        } else if ( m_operation == Operation::Publish ) {
            m_status  = answer.contains("updated") ? nullptr
                                                   : "ui.friends.invite.failed";
            m_opening = false;
            m_hostId.clear();
        } else if ( !answer.contains("updated") ) {
            m_guestId.clear();
            m_status = "ui.friends.invite.failed";
        }
    }

    /// @brief 房号到达后进入既有访客准备；受邀房主身份确认后才能开始开房。
    /// @warning 只在本机持有明确邀请时遍历有界快照。
    void advance(UIManager& manager)
    {
        if ( !m_hostId.empty() ) {
            const auto invite =
                std::ranges::find(m_rows, m_hostId, &Invite::m_id);
            if ( invite != m_rows.end() ) {
                if ( invite->m_state == 1 )
                    host(manager, *invite);
                else if ( invite->m_state == 3 ) {
                    m_hostId.clear();
                    m_status = "ui.friends.invite.declined";
                }
            }
        }
        if ( m_guestId.empty() ) return;
        const auto invite = std::ranges::find(m_rows, m_guestId, &Invite::m_id);
        if ( invite == m_rows.end() || invite->m_state != 2 ||
             invite->m_key.empty() || invite->m_room.empty() )
            return;
        const bool joining = manager.joinCreatorInvite(
            invite->m_room, invite->m_title, invite->m_key);
        // 加入阶段与关闭确认都已有协作侧栏状态；这里仅保留入口异常反馈。
        m_status = joining ? nullptr : "ui.friends.invite.failed";
        m_guestId.clear();
    }

    /// @brief 好友接受后创建双人私有房间，原始工程已切换时拒绝开房。
    /// @warning 开房只在构建指纹准备好后派发，期间不读取磁盘。
    void host(UIManager& manager, const Invite& invite)
    {
        auto* room = manager.getCollaborationRoom();
        if ( !room ) return;
        if ( m_opening ) {
            if ( room->isHost() && !room->roomId().empty() ) {
                m_operation = Operation::Publish;
                m_action = request(manager,
                                   { { "type", "creator_publish_invite_room" },
                                     { "inviteId", invite.m_id },
                                     { "roomId", room->roomId() } });
            } else if ( !room->isActive() ) {
                m_hostId.clear();
                m_opening = false;
                m_status  = "ui.friends.invite.failed";
            }
            return;
        }
        const auto* project = inviteProject(manager);
        if ( !project || project->m_projectRoot != m_project ) {
            m_hostId.clear();
            m_status = "ui.friends.invite.project_changed";
            return;
        }
        auto fingerprint =
            Network::Collaboration::collaborationBuildFingerprint();
        if ( fingerprint.empty() ) return;
        const auto session = manager.creatorGallerySession();
        if ( !session || session->m_token.empty() || invite.m_key.empty() ||
             !Logic::EditorEngine::instance().getActiveNonLogoSession() ) {
            m_hostId.clear();
            m_status = "ui.friends.invite.failed";
            return;
        }
        Network::Collaboration::CollaborationHostRoomConfig config;
        config.creator = Config::AppConfig::instance().getAccountCreatorForUi();
        config.participantId =
            Config::AppConfig::instance().getCollaborationParticipantId();
        config.roomName  = invite.m_title;
        config.endpoint  = { session->m_host, session->m_port, session->m_tls };
        config.inviteKey = invite.m_key;
        config.buildFingerprint = std::move(fingerprint);
        // 账号邀请仍经过协作协议版本校验，但允许不同平台的兼容构建加入。
        config.requireMatchingBuildFingerprint = false;
        m_opening = room->startHost(std::move(config));
        if ( !m_opening ) m_hostId.clear();
        m_status = m_opening ? "ui.friends.invite.preparing"
                             : "ui.friends.invite.failed";
    }

    std::vector<Invite>   m_rows;     ///< @brief 当前账号的有界邀请快照。
    std::set<std::string> m_seen;     ///< @brief 当前已提示过的待处理邀请。
    std::filesystem::path m_project;  ///< @brief 原始项目根，只用于本机比较。
    std::string           m_hostId;   ///< @brief 当前设备发出的邀请。
    std::string           m_guestId;  ///< @brief 当前设备接受的邀约。
    std::future<Json>     m_list;     ///< @brief 后台轮询槽。
    std::future<Json>     m_action;   ///< @brief 邀请写入槽。
    Operation m_operation   = Operation::Send;  ///< @brief 写入请求的业务类型。
    double    m_refreshAt   = 0.0;  ///< @brief 下次允许读取邀请的时间。
    double    m_inviteUntil = 0.0;  ///< @brief 最长保留本机交接状态的时间。
    bool      m_opening = false;  ///< @brief 已发起私有房间连接但尚未发布房号。
    const char* m_status = nullptr;  ///< @brief 当前邀请操作的反馈翻译键。
};
}  // namespace

/// @brief 保存单个登录账号的好友快照、筛选和操作回执。
class CreatorFriendsView::Impl
{
public:
    /// @brief 定时公布在线状态并替换上一份完整快照。
    /// @warning 每帧检查本地时钟与 future。排序仅发生在网络回执就绪时。
    void poll(UIManager& manager)
    {
        m_invitations.poll(manager);
        if ( ready(m_listJob) ) {
            auto       reply = m_listJob.get();
            const auto rows  = reply.find("contacts");
            if ( rows != reply.end() && rows->is_array() ) {
                // 新申请和好友由同一张关系表导出，一次替换避免两部分互相矛盾。
                m_contacts.clear();
                for ( const auto& row : *rows ) {
                    auto contact = readContact(row);
                    if ( !contact.m_id.empty() )
                        m_contacts.push_back(std::move(contact));
                }
                std::ranges::sort(m_contacts, {}, &Contact::m_name);
                m_listFailed = false;
            } else {
                m_listFailed = true;
            }
        }
        if ( ready(m_lookupJob) ) {
            m_target   = readContact(m_lookupJob.get());
            m_notFound = m_target.m_id.empty();
        }
        if ( ready(m_updateJob) ) {
            const auto reply   = m_updateJob.get();
            const auto updated = reply.contains("updated");
            m_updateFailed     = !updated;
            if ( updated && !m_sentTo.empty() && m_target.m_id == m_sentTo )
                m_target.m_state = "outgoing";
            m_sentTo.clear();
            // 即使过期申请被服务拒绝，也重新读取列表以撤下已经失效的控件。
            m_refreshAt = 0.0;
        }
        const double now = ImGui::GetTime();
        if ( !m_listJob.valid() && now >= m_refreshAt ) {
            m_refreshAt = now + 8.0;
            m_listJob   = request(manager, { { "type", "creator_contacts" } });
        }
    }

    /// @brief 按输入的完整名称查询一位未必在联系人列表中的用户。
    void lookup(UIManager& manager)
    {
        if ( m_lookupJob.valid() || m_filter.front() == '\0' ) return;
        m_target   = {};
        m_notFound = m_updateFailed = false;
        m_lookupJob                 = request(
            manager,
            { { "type", "creator_find" }, { "username", m_filter.data() } });
    }

    /// @brief 冻结联系人身份，等待服务对指定关系变更做认证和并发校验。
    void updateFriend(UIManager& manager, const std::string& creatorId,
                      bool response, bool accept = false)
    {
        if ( m_updateJob.valid() ) return;
        auto input = Json{ { "type",
                             response ? "creator_respond_friend"
                                      : "creator_request_friend" },
                           { "creatorId", creatorId } };
        if ( response ) input["accept"] = accept;
        m_sentTo       = response ? std::string{} : creatorId;
        m_updateFailed = false;
        m_updateJob    = request(manager, std::move(input));
    }

    /// @brief 绘制好友搜索、新朋友申请及好友列表，按窗口宽度自然伸缩。
    /// @warning 可见帧使用已读快照。列表走现有头像缓存，网络修改只响应点击。
    void draw(UIManager& manager)
    {
        const auto& style = ImGui::GetStyle();
        // 预留按当前字体测量的实际按钮宽度，主题加大水平内边距时也不会裁掉加号。
        const float addWidth =
            ImGui::CalcTextSize("+").x + style.FramePadding.x * 2.0F;
        ImGui::SetNextItemWidth(-addWidth - style.ItemSpacing.x);
        if ( ImGui::InputTextWithHint("##FriendsSearch",
                                      TR_CACHE("ui.friends.search").data(),
                                      m_filter.data(),
                                      m_filter.size(),
                                      ImGuiInputTextFlags_EnterReturnsTrue) ) {
            m_showAdd = true;
            lookup(manager);
        }
        ImGui::SameLine();
        if ( FeedbackButton("+##AddFriend") ) m_showAdd = !m_showAdd;
        if ( ImGui::IsItemHovered() )
            ImGui::SetTooltip("%s", TR_CACHE("ui.friends.add").data());

        // 加号展开网络查找；日常查找已知好友时输入框只过滤本地列表。
        if ( m_showAdd ) {
            if ( FeedbackButton(TR_CACHE("ui.friends.lookup").data()) )
                lookup(manager);
            if ( m_lookupJob.valid() )
                ImGui::TextDisabled("%s",
                                    TR_CACHE("ui.friends.searching").data());
            if ( m_notFound )
                ImGui::TextDisabled("%s",
                                    TR_CACHE("ui.friends.not_found").data());
        }
        if ( !m_target.m_id.empty() ) drawTarget(manager);
        if ( m_updateFailed )
            ImGui::TextDisabled("%s",
                                TR_CACHE("ui.friends.update_failed").data());
        if ( m_listFailed )
            ImGui::TextDisabled("%s",
                                TR_CACHE("ui.friends.list_failed").data());
        m_invitations.draw(manager);
        ImGui::Separator();
        if ( FeedbackSelectableButton(TR_CACHE("ui.friends.requests").data(),
                                      m_showRequests) )
            m_showRequests = !m_showRequests;
        if ( m_showRequests ) drawContacts(manager, "incoming");
        ImGui::SeparatorText(TR_CACHE("ui.friends.title").data());
        drawContacts(manager, "accepted");
    }

    /// @brief 展示查找结果或从创作者资料选中的目标，重复申请由服务端去重。
    /// @warning 每帧只从已缓存的关系推导按钮，不重复查询。
    void drawTarget(UIManager& manager)
    {
        const auto known =
            std::ranges::find(m_contacts, m_target.m_id, &Contact::m_id);
        const auto& item = known == m_contacts.end() ? m_target : *known;
        ImGui::PushID("FriendLookup");
        manager.drawPublicCreatorIdentity(
            item.m_id, {}, item.m_name.c_str(), ImGui::GetFrameHeight());
        ImGui::SameLine();
        if ( item.m_state == "accepted" ) {
            ImGui::TextDisabled("%s",
                                TR_CACHE("ui.friends.already_added").data());
        } else if ( item.m_state == "outgoing" ) {
            ImGui::TextDisabled("%s", TR_CACHE("ui.friends.requested").data());
        } else if ( item.m_state == "incoming" ) {
            ImGui::TextDisabled("%s", TR_CACHE("ui.friends.requests").data());
        } else if ( FeedbackButton(TR_CACHE("ui.friends.request").data()) ) {
            updateFriend(manager, item.m_id, false);
        }
        ImGui::PopID();
    }

    /// @brief 按角色绘制申请或好友。申请操作使用同一行稳定公开标识。
    /// @warning 每帧只扫描好友快照，不对用户或项目实体进行查询或排序。
    void drawContacts(UIManager& manager, std::string_view state)
    {
        bool any = false;
        for ( const auto& item : m_contacts ) {
            if ( item.m_state != state ) continue;
            // 筛选只用于已确认好友，避免遗漏新到达的申请。
            if ( state == "accepted" &&
                 item.m_name.find(m_filter.data()) == std::string::npos )
                continue;
            any = true;
            ImGui::PushID(item.m_id.c_str());
            manager.drawPublicCreatorIdentity(
                item.m_id, {}, item.m_name.c_str(), ImGui::GetFrameHeight());
            ImGui::SameLine();
            if ( state == "incoming" ) {
                if ( FeedbackButton(ICON_MMM_CHECK) )
                    updateFriend(manager, item.m_id, true, true);
                if ( ImGui::IsItemHovered() )
                    ImGui::SetTooltip("%s",
                                      TR_CACHE("ui.friends.accept").data());
                ImGui::SameLine();
                if ( FeedbackButton(ICON_MMM_CLOSE) )
                    updateFriend(manager, item.m_id, true);
                if ( ImGui::IsItemHovered() )
                    ImGui::SetTooltip("%s",
                                      TR_CACHE("ui.friends.decline").data());
            } else {
                ImGui::TextDisabled(
                    "%s",
                    item.m_online ? TR_CACHE("ui.friends.online").data()
                                  : TR_CACHE("ui.friends.offline").data());
                if ( item.m_online && inviteProject(manager) ) {
                    ImGui::SameLine();
                    if ( FeedbackButton(
                             TR_CACHE("ui.friends.invite.button").data()) )
                        m_invitations.send(manager, item);
                }
            }
            ImGui::PopID();
        }
        if ( !any )
            ImGui::TextDisabled("%s",
                                state == "incoming"
                                    ? TR_CACHE("ui.friends.no_requests").data()
                                    : TR_CACHE("ui.friends.empty").data());
    }

    bool m_connected    = false;  ///< @brief 会话关闭后销毁上一账号的快照。
    bool m_focus        = false;  ///< @brief 中心停靠设置尚未生效。
    bool m_showAdd      = false;  ///< @brief 展开远端用户名查找入口。
    bool m_showRequests = false;  ///< @brief 是否展开新朋友列表。
    bool m_listFailed = false;  ///< @brief 保留上一列表时提示最近一次刷新失败。
    bool m_notFound   = false;  ///< @brief 最近一次用户名查找没有可用目标。
    bool m_updateFailed = false;  ///< @brief 最近一次关系更新未获确认。
    double m_refreshAt  = 0.0;    ///< @brief 下次允许派发列表请求的应用时间。
    std::array<char, 129> m_filter{};  ///< @brief 完整用户名的 UTF-8 输入上限。
    std::vector<Contact>  m_contacts;  ///< @brief 当前账号最近确认的关系列表。
    Contact               m_target;    ///< @brief 查找或从资料选中的目标。
    std::string
        m_sentTo;  ///< @brief 正在提交的发件目标，旧回执不能修改新搜索结果。
    std::future<Json> m_listJob;    ///< @brief 同步好友列表及在线心跳。
    std::future<Json> m_lookupJob;  ///< @brief 活动的精确用户名查询。
    std::future<Json>
        m_updateJob;  ///< @brief 串行提交单个关系变更，防止重复点击。
    RoomInvitations m_invitations;  ///< @brief 独立管理项目邀请与房间交接。
};

/// @brief 隐藏窗口注册为持久视图，登录后才开始网络同步。
CreatorFriendsView::CreatorFriendsView()
    : IUIView(VIEW_NAME), m_impl(std::make_unique<Impl>())
{
    m_isOpen = false;
}

/// @brief 已派发任务只持有独立请求，可自然结束。
CreatorFriendsView::~CreatorFriendsView() = default;

/// @brief 从工作区入口聚焦好友页，来自资料的目标直接在该页确认。
void CreatorFriendsView::open(std::string_view creatorId,
                              std::string_view username)
{
    m_isOpen = m_impl->m_focus = true;
    m_impl->m_refreshAt        = 0.0;
    if ( !creatorId.empty() ) {
        m_impl->m_target = {
            std::string(creatorId), std::string(username), "none", false
        };
        // 旧查找涉及另一创作者，后到回执不可覆盖资料传入的新目标。
        m_impl->m_lookupJob = {};
    }
}

/// @brief 与消息和设置相同的中心停靠标签，退出时清除当前账号数据。
/// @warning 每帧推进。只有已打开的标签绘制，绘制阶段不等待服务端。
void CreatorFriendsView::update(UIManager* manager)
{
    if ( !manager->isCreatorSignedIn() ) {
        if ( m_impl->m_connected ) *m_impl = Impl{};
        m_isOpen = false;
        return;
    }
    m_impl->m_connected = true;
    m_impl->poll(*manager);
    if ( !m_isOpen ) return;

    // 主 DockSpace 提交后再解析中心节点，避免先打开好友时形成独立浮窗。
    if ( m_impl->m_focus ) {
        if ( const auto dock = DockNodeIds::getCenterDockId(); dock != 0 ) {
            ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
            m_impl->m_focus = false;
        }
        ImGui::SetNextWindowFocus();
    }
    const bool wasOpen = m_isOpen;
    const bool visible =
        ImGui::Begin(TR_CACHE("ui.friends.window").data(), &m_isOpen);
    FeedbackCurrentWindowCloseButton(wasOpen, &m_isOpen);
    if ( visible && m_isOpen ) m_impl->draw(*manager);
    ImGui::End();
}
}  // namespace MMM::UI
