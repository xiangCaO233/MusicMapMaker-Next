/// @file CreatorFriendsView.cpp
/// @brief 创作者关注和协作邀请共用的工作区页面。
#include "ui/imgui/manager/CreatorFriendsView.h"

#include "EditorAccountForm.h"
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
#include "ui/imgui/manager/GalleryInboxView.h"
#include "ui/utils/UIThemeUtils.h"
#include "ui/utils/UIWidgetUtils.h"
#ifdef MMM_MOBILE
#    include "ui/workspace/MobileDockLayout.h"
#endif

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MMM::UI
{
namespace
{
/// @brief 关注列表和搜索使用相同的账号路由及字段。
using Json = nlohmann::json;

/// @brief 触屏抬手留下的坐标不能用来推断用户还在查看哪条记录。
/// @return 当前输入设备能够在没有按下动作的情况下提供悬停位置。
/// @details 不能仅凭是否按下按键判定，因为回执可能在触摸结束后才到达。
/// 移动端可切换到外接鼠标，不能直接按编译平台屏蔽全部提示。
/// @warning 每帧只读当前指针来源，外接鼠标移动后仍能查看完整提示。
bool supportsHover()
{
    return ImGui::GetIO().MouseSource != ImGuiMouseSource_TouchScreen;
}

/// @brief 界面只借助公开身份显示他人信息。
/// @details 同一结构既可表示列表条目，也可表示精确查询返回的陌生人。
/// 展示名可以重复参与搜索，只有公开标识可以作为操作目标。
struct Contact {
    /// @brief 不随改名变化的公开标识。
    std::string m_id;
    /// @brief 当前规范用户名。
    std::string m_name;
    /// @brief 以当前账户视角解释的关系。
    std::string m_state;
    /// @brief 已主动关注才显示在线状态。
    bool m_online = false;
};

/// @brief 拒绝非字符串字段，将正常字符串存入本机快照。
/// @param row 单个账号或邀请的服务回执。
/// @param field 不带路径的字段名。
/// @return 缺失、类型不符和空值统一返回空串，由调用者决定该字段是否必需。
std::string contactText(const Json& row, const char* field)
{
    // 字段可能来自不同版本的服务。先检查类型再取值，避免隐式转换数字标识。
    const auto value = row.find(field);
    return value != row.end() && value->is_string() ? value->get<std::string>()
                                                    : std::string{};
}

/// @brief 将服务器记录按稳定键转换成可渲染的关注条目。
/// @param row 来自联系人数组的元素或单个查找结果。
/// @return 不携带对原始 JSON 的引用，回执销毁后可以继续绘制。
Contact readContact(const Json& row)
{
    // 只有明确的布尔值才表示在线。缺少该字段的查找结果不能提供邀请入口。
    const auto online = row.find("online");
    return { contactText(row, "creatorId"),
             contactText(row, "username"),
             contactText(row, "state"),
             online != row.end() && *online == true };
}

/// @brief 在应用的网络工作池提交带当前设备凭据的请求。
/// @warning 轮询到期或用户发起动作时调用。线程池任务不捕获 UI 对象。
/// @param manager 仅用于在提交线程读取当前账号和通信端点。
/// @param input 调用方构造的业务载荷，移交后由工作任务独占。
/// @return 无可用会话或线程池时返回空槽，允许后续刷新重新尝试。
std::future<Json> request(UIManager& manager, Json input)
{
    const auto session = manager.creatorGallerySession();
    auto*      pool    = Runtime::AppThreadPool::instance().getFileThreadPool();
    // 轮询与退出登录可以相邻发生，不允许缺少凭据的操作进入工作队列。
    if ( !pool || !session || session->m_token.empty() ) return {};
    input["token"] = session->m_token;
    // 将端点和载荷一起冻结，避免异步执行时跨账号取到不同的服务地址。
    // 任务只向关联的 future 交付结果，页面关闭不要求工作线程访问窗口。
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
/// @param job 默认构造、已消费以及已放弃的请求均可传入。
/// @return 仅在能立即消费回执时为真，不代表业务操作成功。
bool ready(const std::future<Json>& job)
{
    // 空槽没有共享状态，必须先检查有效性才能查询完成状态。
    return job.valid() &&
           job.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}
/// @brief 只允许使用真正的本机项目发出协作邀请。
/// @warning 只从 UI 工作区快照读取，只读谱包和联机访客不会成为房主。
/// @param manager 当前编辑工作区，提供协作会话。
/// @return 当前操作可借用的工程指针，调用方不得跨帧保存。
const Project* inviteProject(UIManager& manager)
{
    const auto* room    = manager.getCollaborationRoom();
    const auto* project = Logic::ProjectController::instance().currentProject();
    // 在渲染入口和实际点击时都检查，避免跨过工程关闭或入房的边界。
    return room && !room->isActive() && project &&
                   !project->m_isTemporaryProject
               ? project
               : nullptr;
}

/// @brief 当前账号的邀请交接。账号退出后任务和会话路径全部清除。
/// @details 发件方等待对方接受后才占用本机协作房间。
/// 收件方需要本机明确接受并等到房号和凭据才进入协作流程。
/// 两条路径共用写入槽，列表刷新则可以独立完成。
class RoomInvitations
{
public:
    /// @brief 定时读取邀请并推进本机已经确认的开房或入房。
    /// @warning 每帧只检查已完成的任务，等待期间不阻塞渲染或项目操作。
    /// @param manager 本机当前登录会话及其协作入口。
    void poll(UIManager& manager)
    {
        // 保留上一份可用列表，只有结构完整的数组才能撤下已显示的邀请。
        if ( ready(m_list) ) {
            const auto answer = m_list.get();
            const auto rows   = answer.find("invitations");
            if ( rows != answer.end() && rows->is_array() ) receive(*rows);
        }
        // 写入确认可能要求立即重读列表，先处理它再判断下一次轮询时间。
        if ( ready(m_action) ) finish();
        const auto now = ImGui::GetTime();
        // 按派发时刻设置下次期限。网络较慢时已有任务占用槽位，不累积请求。
        if ( !m_list.valid() && now >= m_refreshAt ) {
            m_refreshAt = now + 4.0;
            m_list = request(manager, { { "type", "creator_room_invites" } });
        }
        if ( now >= m_inviteUntil &&
             (!m_hostId.empty() || !m_guestId.empty()) ) {
            // 本机接受后只有取得房号才转交协作窗口，等待超时也需要原地反馈。
            if ( !m_guestId.empty() ) notifyGuest("ui.friends.invite.failed");
            // 离线或项目切换造成的旧邀请不可无限拦住下一次用户请求。
            m_hostId.clear();
            m_guestId.clear();
            m_opening = false;
        }
        // 交接需要发送房号时也会使用写入槽，不能覆盖尚未消费的接受回执。
        if ( !m_action.valid() && (!m_hostId.empty() || !m_guestId.empty()) )
            advance(manager);
    }

    /// @brief 发件时冻结当前项目根和供对方展示的标题，不发送本机路径。
    /// @param manager 读取当前工程和账号，不将工程指针传到后台。
    /// @param contact 关注列表中被点击的在线联系人。
    /// @pre 仅由邀请按钮触发，发送成功仍需对方确认。
    void send(UIManager& manager, const Contact& contact)
    {
        const auto* project = inviteProject(manager);
        // 已在等待对方的邀请必须继续关联原工程，禁止用二次点击替换它。
        // 不能仅凭在线状态发起邀请。服务端在写入时还要重新检查双方的关注。
        if ( !contact.m_online || contact.m_state != "mutual" || !project ||
             m_action.valid() || !m_hostId.empty() || !m_guestId.empty() )
            return;
        // 主窗口可能只剩启动标签，此时没有可交给协作房间的活动谱面。
        if ( !Logic::EditorEngine::instance().getActiveNonLogoSession() ) {
            m_status = "ui.friends.invite.no_chart";
            return;
        }
        // 项目与协作控制器可能比服务应答更早被关闭，等待期间不可保留工程借用。
        // 项目路径只作后续一致性比较。接收方只能看到下方整理过的显示名。
        m_project  = project->m_projectRoot;
        auto title = project->m_metadata.m_title;
        if ( title.size() > 120 ) {
            // 确保截断后的 UTF-8 仍能用于 JSON 与协作房间名称。
            // 限制按字节计算，end 指向第一个不保留的字节。
            // 若停在续字节上，回退到该码点的起始字节并丢弃整个码点。
            auto end = std::size_t{ 120 };
            while ( end > 0 &&
                    (static_cast<unsigned char>(title[end]) & 0xc0) == 0x80 )
                --end;
            title.resize(end);
        }
        // 标题会与发件人同行显示，换行和制表符需要归一为普通空格。
        for ( auto& c : title ) {
            if ( static_cast<unsigned char>(c) < 0x20 || c == 0x7f ) c = ' ';
        }
        // 元数据尚未填写的本地项目也要提供可读标题，不回退到本机目录名。
        if ( title.empty() )
            title = TR_CACHE("ui.friends.invite.project").toString();
        // 写入任务的类型决定如何解析回执，必须在提交前固定。
        m_operation = Operation::Send;
        m_status    = nullptr;
        m_action    = request(manager,
                              { { "type", "creator_invite_room" },
                                { "creatorId", contact.m_id },
                                { "projectName", std::move(title) } });
    }

    /// @brief 关注页仅反馈本机主动发出的邀请，不在联系人表格中插入收件操作。
    /// @warning 每帧只翻译当前状态，不读取网络。
    void drawSenderStatus() const
    {
        if ( m_status ) ImGui::TextWrapped("%s", TR(m_status).data());
    }

    /// @brief 将当前待处理邀请锚定在主工作区右下角，不依赖关注页可见性。
    /// @param manager 提供本机当前房间和应答通道。
    /// @warning 每帧仅读取当前索引，不复制列表或访问网络。
    /// @details
    /// 快照或操作结果决定展示对象，关闭关注页不会丢失用户尚未处理的请求。
    /// 弹窗不记录停靠布局，也不创建系统级通知，因此不会脱离当前账号工作区。
    void drawPopup(UIManager& manager)
    {
        if ( m_popup >= m_rows.size() ) return;
        const auto& invite   = m_rows[m_popup];
        const auto* viewport = ImGui::GetMainViewport();
        const auto  work     = viewport->WorkSize;
        if ( work.x <= 0 || work.y <= 0 ) return;

        // 使用绝对时间插值，高刷与低刷的入场时长一致。主窗口缩放时重算终点，
        // 而非累计像素步长，以免窗口移到不同缩放比例的显示器后跳动。
        const float em = ImGui::GetFontSize();
        const float t  = std::clamp(
            static_cast<float>((ImGui::GetTime() - m_appearAt) / 0.24),
            0.0F,
            1.0F);
        const float remain = (1 - t) * (1 - t) * (1 - t);
        const float pad    = std::min(em, work.x * 0.04F);
        const float width  = std::min(23.0F * em, work.x - 2 * pad);
        // 从右向左滑入并渐显。强制归属主视口，避免入场时在屏幕边缘生成新平台窗口。
        // 右下锚点同时固定纵向位置，项目名换行时向上扩展。
        ImGui::SetNextWindowViewport(viewport->ID);
        ImGui::SetNextWindowPos(
            { viewport->WorkPos.x + work.x - pad + remain * width * 0.35F,
              viewport->WorkPos.y + work.y - 2.6F * em },
            ImGuiCond_Always,
            { 1, 1 });
        // 宽度由主工作区限定，高度随换行结果测量。保留下方状态栏的操作空间。
        ImGui::SetNextWindowSize({ width, 0 }, ImGuiCond_Always);
        // 读取皮肤的弹窗底色和圆角，入场透明度与用户设置相乘。
        // 弹窗本身不进入模态栈，不能借用系统菜单的自动关闭机制。
        const auto& style = ImGui::GetStyle();
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, style.Alpha * (1 - remain));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { pad, pad });
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, style.PopupRounding);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize,
                            std::max(1.0F, style.PopupBorderSize));
        ImGui::PushStyleColor(ImGuiCol_WindowBg,
                              ImGui::GetStyleColorVec4(ImGuiCol_PopupBg));
        // 使用普通非模态窗口。出现时不抢占编辑器焦点，移动途中也不能截获原来的操作。
        ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNavFocus | ImGuiWindowFlags_AlwaysAutoResize;
        if ( t < 1.0F ) flags |= ImGuiWindowFlags_NoInputs;
        if ( ImGui::Begin("###CreatorRoomInvitation", nullptr, flags) ) {
            // 同名工程可能由不同用户邀请，按邀请标识隔离按下和释放两帧的按钮状态。
            ImGui::PushID(invite.m_id.c_str());
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_TextLink),
                               "%s  %s",
                               ICON_MMM_MUSIC,
                               TR_CACHE("ui.friends.invite.received").data());
            ImGui::Spacing();
            // 远端文案以纯文本显示，工程名中的百分号不能作为格式串解释。
            ImGui::TextWrapped("%s", invite.m_sender.c_str());
            ImGui::TextWrapped("%s", invite.m_title.c_str());
            ImGui::Spacing();
            const auto* accept  = TR_CACHE("ui.friends.invite.accept").data();
            const auto* decline = TR_CACHE("ui.friends.invite.decline").data();
            const float available = ImGui::GetContentRegionAvail().x;
            const float half =
                std::floor((available - style.ItemSpacing.x) * 0.5F);
            // 小屏和较长译文优先保证文字完整，必要时两行排列。
            const bool stack = half < std::max(ImGui::CalcTextSize(accept).x,
                                               ImGui::CalcTextSize(decline).x) +
                                          2 * style.FramePadding.x;
            const ImVec2 size{ stack ? available : half,
                               std::max(2.2F * em, ImGui::GetFrameHeight()) };
            const auto*  room = manager.getCollaborationRoom();
            // 同一写入请求在途时两个按钮都禁用。已有房间只限制接受，仍可以拒绝。
            ImGui::BeginDisabled(m_action.valid());
            const bool reject = FeedbackButton(decline, size);
            if ( !stack ) ImGui::SameLine();
            // 房主和来宾共用本机的协作会话，正在等对方回应时不能并发建立第二个房间。
            // 拒绝仅变更对应的服务端邀请，不会撤销其它已在进行的交接。
            ImGui::BeginDisabled(!room || room->isActive() ||
                                 !m_guestId.empty() || !m_hostId.empty());
            ImGui::PushStyleColor(ImGuiCol_Button,
                                  ImGui::GetColorU32(ImGuiCol_TextLink, 0.28F));
            const bool join = FeedbackButton(accept, size);
            ImGui::PopStyleColor();
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::PopID();
            // 两个控件都提交后才改变写入状态，避免一个点击被当成两次选择。
            if ( join || reject ) respond(manager, invite.m_id, join);
        }
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(4);
    }

private:
    /// @brief 信令房号与一次性加入凭据只在对应阶段收到。
    /// @details 与联系人快照分开持有，联系人排序和筛选不改变交接目标。
    struct Invite {
        /// @brief 用于匹配正在交接的邀请编号。
        std::string m_id;
        /// @brief 对方当前的创作者名称。
        std::string m_sender;
        /// @brief 发件时的本机项目标题。
        std::string m_title;
        /// @brief 房主实际建立的私有房间。
        std::string m_room;
        /// @brief 只用于这次信令交接的凭据。
        std::string m_key;
        /// @brief 当前账号是发件方。
        bool m_outgoing;
        /// @brief 依次为待处理、已接受、房间就绪、拒绝。
        int m_state;
    };
    /// @brief 邀请操作按明确类型分流回执，禁止并行覆盖正在确认的动作。
    enum class Operation { Send, Respond, Publish };

    /// @brief 只在邀请快照或应答状态变化时选择下一条收件。
    /// @details 保留正在操作的邀请，新到的记录不会替换鼠标下的按钮。
    /// 服务按过期时间降序返回，原邀请消失后优先呈现最早到期的待办。
    void selectPopup()
    {
        // 这里重建的是当次列表内的索引，不能保留上一轮 vector 元素的地址。
        // 用尾后位置表示无可操作记录，空列表也满足相同的绘制前置检查。
        m_popup = m_rows.size();
        for ( std::size_t i = 0; i < m_rows.size(); ++i ) {
            const auto& row = m_rows[i];
            // 发件、其他设备已应答及已经进入房间交接的邀请均不要求再次确认。
            if ( row.m_outgoing || row.m_state != 0 ) continue;
            // 后遇到的候选过期更早；若遇到正在显示的编号，则以交互稳定性为先。
            m_popup = i;
            if ( row.m_id == m_popupId ) return;
        }
        // 重复快照沿用原动画时钟。只有实际切换到下一项才重新入场。
        if ( m_popup == m_rows.size() )
            m_popupId.clear();
        else {
            // 仅切换目标时保留一份独立编号，后续刷新可先释放上一份快照。
            m_popupId  = m_rows[m_popup].m_id;
            m_appearAt = ImGui::GetTime();
        }
    }

    /// @brief 消费已认证邀请列表，刷新展示索引和原有房间交接数据。
    /// @param rows 服务确认的有界快照，通信失败时不调用。
    void receive(const Json& rows)
    {
        // 已完成或撤回的邀请可能直接从服务端消失，因此以整份快照为准。
        m_rows.clear();
        for ( const auto& row : rows ) {
            auto       id    = contactText(row, "inviteId");
            const auto state = row.find("state");
            // 缺少编号将无法安全应答，状态类型异常也不能按默认的待处理状态展示。
            if ( id.empty() || state == row.end() ||
                 !state->is_number_integer() )
                continue;
            // 只有明确属于本账号的收件才可以弹窗。方向缺失时不能把发件当作邀请。
            const auto direction = row.find("outgoing");
            if ( direction == row.end() || !direction->is_boolean() ||
                 *state < 0 || *state > 3 )
                continue;
            const bool outgoing = direction->get<bool>();
            const int  status   = state->get<int>();
            // 快照跨越多帧使用，所有展示文本都需要独立于原回执存活。
            // 已处理的条目仍可能携带发布房号所需的信息，不在绘制过滤前删除。
            m_rows.push_back({ std::move(id),
                               contactText(row, "username"),
                               contactText(row, "projectName"),
                               contactText(row, "roomId"),
                               contactText(row, "inviteKey"),
                               outgoing,
                               status });
        }
        // 只有成功读取的邀请快照才会进入此处。网络错误保留交接意图，
        // 以免一次断网就把真实存在的邀请误报成已撤销。
        // 服务端优先返回全部待交接邀请。解除互关时记录会直接消失，
        // 无须等到本地兜底期限，便可释放下一次邀请所需的操作槽。
        if ( !m_hostId.empty() &&
             std::ranges::find(m_rows, m_hostId, &Invite::m_id) ==
                 m_rows.end() ) {
            // 只终止本次邀请的房号交接，不主动断开用户已建立的协作。
            m_hostId.clear();
            m_opening = false;
            m_status  = "ui.friends.invite.failed";
        }
        if ( !m_guestId.empty() &&
             std::ranges::find(m_rows, m_guestId, &Invite::m_id) ==
                 m_rows.end() ) {
            // 受邀方可能在其它页面等待房号，需要使用全局提醒。
            m_guestId.clear();
            notifyGuest("ui.friends.invite.failed");
        }
        selectPopup();
    }

    /// @brief 记录本机接受动作，账号其他设备不能被这份回执自动切换到房间。
    /// @param manager 发出认证应答的当前会话。
    /// @param id 本行对应的邀请编号，不用联系人编号替代。
    /// @param accept 拒绝仅回写关系，接受还要在本机等待房号。
    void respond(UIManager& manager, const std::string& id, bool accept)
    {
        if ( m_action.valid() ) return;
        // 只记录本机选择，服务端确认后才允许访客准备逻辑使用该编号。
        m_operation = Operation::Respond;
        m_action    = request(manager,
                              { { "type", "creator_respond_room_invite" },
                                { "inviteId", id },
                                { "accept", accept } });
        // 派发失败时没有可消费的回执，不能据此移除邀请或占用来宾槽位。
        if ( !m_action.valid() ) {
            notifyGuest("ui.friends.invite.failed");
            return;
        }
        // 列表请求可能早于写入返回，不能让应答依赖当前展示索引。
        m_responseId = id;
        m_accept     = accept;
    }

    /// @brief 访客的应答结果在当前工作区提示，不能要求打开关注页查看。
    /// @param key 仅使用本地翻译键，不展示服务的原始错误。
    void notifyGuest(const char* key) const
    {
        if ( auto graphic = Graphic::VKContext::get() )
            graphic->get().showCenterNotification(TR(key).toString());
    }

    /// @brief 交接写入后立即刷新，不等待下一次轮询周期。
    /// @pre 写入槽已完成，必须在开始下一次操作之前消费。
    /// @post 释放写入槽，请求刷新列表以确认服务端最终状态。
    void finish()
    {
        // 同步读取只针对已就绪的写入句柄，列表句柄由轮询入口另行消费。
        const auto answer = m_action.get();
        m_refreshAt       = 0.0;
        // 发送成功只拿到邀请编号，后续是否开房取决于同一编号的接受状态。
        if ( m_operation == Operation::Send ) {
            // 发件前派发的读取不可能可靠反映此次交接。放弃在途回执，
            // 确保缺少编号的快照确实来自发件之后，避免误判为取消关注。
            m_list        = {};
            m_hostId      = contactText(answer, "inviteId");
            m_inviteUntil = ImGui::GetTime() + 180.0;
            m_status      = m_hostId.empty() ? "ui.friends.invite.failed"
                                             : "ui.friends.invite.sent";
        } else if ( m_operation == Operation::Publish ) {
            // 发布请求已经完成。无论回执是否成功，都不能在下一帧重复开房。
            m_status  = answer.contains("updated") ? nullptr
                                                   : "ui.friends.invite.failed";
            m_opening = false;
            m_hostId.clear();
        } else {
            // 舍弃应答前发出的读取句柄。线程池任务不借用视图，
            // 返回的旧快照也就不能让已应答的邀请再次弹出。
            m_list = {};
            if ( !answer.contains("updated") || answer["updated"] != true ) {
                // 网络失败保留原按钮供重试。过期或其它设备已响应时由新快照撤下。
                notifyGuest("ui.friends.invite.failed");
            } else {
                // 读写可能交错，按应答编号定位，不能移除刚切换显示的另一条邀请。
                auto row =
                    std::ranges::find(m_rows, m_responseId, &Invite::m_id);
                // 如果房主已发布房号，保留新快照中的凭据，不把就绪状态退回已接受。
                if ( row != m_rows.end() && row->m_state == 0 )
                    row->m_state = m_accept ? 1 : 3;
                if ( m_accept ) {
                    // 只有明确接受的设备等待房主准备。拒绝不会授权后续任何入房。
                    m_guestId     = m_responseId;
                    m_inviteUntil = ImGui::GetTime() + 180.0;
                    notifyGuest("ui.friends.invite.preparing");
                }
                selectPopup();
            }
            // 本次写入对应的编号只使用一次。后续轮询即使仍有同名工程，
            // 也只能通过新的点击建立新的授权，不能从名称恢复已消费的应答。
            m_responseId.clear();
        }
    }

    /// @brief 房号到达后进入既有访客准备；受邀房主身份确认后才能开始开房。
    /// @warning 只在本机持有明确邀请时遍历有界快照。
    /// @param manager 持有实际房间和访客准备流程的工作区。
    /// @pre 没有尚待处理的邀请写入，且本机交接期限尚未结束。
    void advance(UIManager& manager)
    {
        if ( !m_hostId.empty() ) {
            // 发送回执可能比下一份列表更早到达，暂时查不到编号时继续等待。
            const auto invite =
                std::ranges::find(m_rows, m_hostId, &Invite::m_id);
            if ( invite != m_rows.end() ) {
                if ( invite->m_state == 1 )
                    host(manager, *invite);
                else if ( invite->m_state == 3 ) {
                    // 明确拒绝即可释放发件槽，无需等待本地超时。
                    m_hostId.clear();
                    m_status = "ui.friends.invite.declined";
                }
            }
        }
        if ( m_guestId.empty() ) return;
        const auto invite = std::ranges::find(m_rows, m_guestId, &Invite::m_id);
        // 访客只能使用同一条就绪记录中的房号和凭据，分批到达时等待下次刷新。
        if ( invite == m_rows.end() || invite->m_outgoing ||
             invite->m_state != 2 || invite->m_key.empty() ||
             invite->m_room.empty() )
            return;
        // 将后续工程切换交给已有的协作入口，当前视图不直接操作编辑会话。
        const bool joining = manager.joinCreatorInvite(
            invite->m_room, invite->m_title, invite->m_key);
        // 加入阶段与关闭确认都已有协作侧栏状态；这里仅保留入口异常反馈。
        if ( !joining ) notifyGuest("ui.friends.invite.failed");
        // 无论入口是否成功，同一轮询结果都不能重复拉起加入确认。
        m_guestId.clear();
    }

    /// @brief 对方接受后创建双人私有房间，原始工程已切换时拒绝开房。
    /// @warning 开房只在构建指纹准备好后派发，期间不读取磁盘。
    /// @param manager 当前工作区，用于校验工程、账号和活动谱面。
    /// @param invite 本机发出且已经得到接受确认的邀请。
    /// @details 首次调用启动异步开房，后续调用只检查启动进度并发布房号。
    void host(UIManager& manager, const Invite& invite)
    {
        auto* room = manager.getCollaborationRoom();
        if ( !room ) return;
        // 必须先处理本机已经发起的连接。此时房间可能处于活动状态，
        // 不能再次套用仅供首次发送时使用的空闲检查。
        if ( m_opening ) {
            if ( room->isHost() && !room->roomId().empty() ) {
                // 房间号由协作服务分配，不能直接用邀请编号充当信令地址。
                m_operation = Operation::Publish;
                m_action = request(manager,
                                   { { "type", "creator_publish_invite_room" },
                                     { "inviteId", invite.m_id },
                                     { "roomId", room->roomId() } });
            } else if ( !room->isActive() ) {
                // 连接已结束且未获得可发布的房号，本次交接无法继续。
                m_hostId.clear();
                m_opening = false;
                m_status  = "ui.friends.invite.failed";
            }
            return;
        }
        // 接受可能发生在用户切换工程后。仅比较标题会误把同名项目共享出去。
        const auto* project = inviteProject(manager);
        if ( !project || project->m_projectRoot != m_project ) {
            m_hostId.clear();
            m_status = "ui.friends.invite.project_changed";
            return;
        }
        // 指纹由协作模块准备。还未生成时保留交接意图，下一帧再检查。
        auto fingerprint =
            Network::Collaboration::collaborationBuildFingerprint();
        // 空指纹表示准备工作尚未结束，不把它作为一次房间连接失败来提示。
        if ( fingerprint.empty() ) return;
        const auto session = manager.creatorGallerySession();
        // 发送后的等待期间账号和谱面都可能变化，启动房间前再次核对。
        if ( !session || session->m_token.empty() || invite.m_key.empty() ||
             !Logic::EditorEngine::instance().getActiveNonLogoSession() ) {
            m_hostId.clear();
            m_status = "ui.friends.invite.failed";
            return;
        }
        // 协作参与者与账号公开标识各自有自己的命名空间，使用配置中的协作身份。
        Network::Collaboration::CollaborationHostRoomConfig config;
        config.creator = Config::AppConfig::instance().getAccountCreatorForUi();
        config.participantId =
            Config::AppConfig::instance().getCollaborationParticipantId();
        config.roomName = invite.m_title;
        // 与收到邀请的账号共用服务端点，单次凭据仅交给私有房间。
        config.endpoint  = { session->m_host, session->m_port, session->m_tls };
        config.inviteKey = invite.m_key;
        config.buildFingerprint = std::move(fingerprint);
        // 账号邀请仍经过协作协议版本校验，但允许不同平台的兼容构建加入。
        config.requireMatchingBuildFingerprint = false;
        // 只有成功受理开房的协作模块才会在后续更新中产生可发布的房号。
        m_opening = room->startHost(std::move(config));
        if ( !m_opening ) m_hostId.clear();
        m_status = m_opening ? "ui.friends.invite.preparing"
                             : "ui.friends.invite.failed";
    }

    /// @brief 当前账号的有界邀请快照。
    std::vector<Invite> m_rows;
    /// @brief 仅在本次列表有效的索引，等于列表长度时不绘制。
    std::size_t m_popup = 0;
    /// @brief 用稳定编号在列表刷新后重新定位同一条提醒。
    std::string m_popupId;
    /// @brief 本条提醒首次展示时的界面时间。
    double m_appearAt = 0;
    /// @brief 应答时冻结的邀请标识，不跟随下一次列表排序。
    std::string m_responseId;
    /// @brief 与应答编号一起冻结，写入确认后区分接受和拒绝。
    bool m_accept = false;
    /// @brief 原始项目根，只用于本机比较。
    std::filesystem::path m_project;
    /// @brief 当前设备发出的邀请。
    std::string m_hostId;
    /// @brief 当前设备接受的邀约。
    std::string m_guestId;
    /// @brief 后台轮询槽。
    std::future<Json> m_list;
    /// @brief 邀请写入槽。
    std::future<Json> m_action;
    /// @brief 写入请求的业务类型。
    Operation m_operation = Operation::Send;
    /// @brief 下次允许读取邀请的时间。
    double m_refreshAt = 0.0;
    /// @brief 最长保留本机交接状态的时间。
    double m_inviteUntil = 0.0;
    /// @brief 已发起私有房间连接但尚未发布房号。
    bool m_opening = false;
    /// @brief 当前邀请操作的反馈翻译键。
    const char* m_status = nullptr;
};
}  // namespace

/// @brief 保存单个登录账号的关注快照、筛选和操作回执。
/// @details 关系快照只在界面线程替换。搜索、输入和滚动均为当前视图状态，
/// 调整停靠区尺寸时不得重置这些状态或触发额外的联系人请求。
class CreatorFriendsView::Impl
{
public:
    /// @brief 用公开编号合并单人结果，删除操作只移除对应的目标。
    /// @param item 服务端查询或写入成功后返回的完整联系人。
    /// @note 只在收到网络回执时执行。重排放在同一轮回执全部处理之后。
    void replaceContact(Contact item)
    {
        const auto it =
            std::ranges::find(m_contacts, item.m_id, &Contact::m_id);
        // 公开编号贯穿改名与不同设备上的操作。名称只能用于展示和检索，
        // 不能当作覆盖行的依据，否则旧用户名被复用时可能改动另一个账号。
        if ( item.m_state == "none" ) {
            // 另一个设备可能已经取消了关注，列表缺少目标时同样算成功。
            if ( it != m_contacts.end() ) m_contacts.erase(it);
        } else if ( it == m_contacts.end() ) {
            m_contacts.push_back(std::move(item));
        } else {
            // 状态和心跳取自同一份结果，不能只换标记而保留旧在线状态。
            *it = std::move(item);
        }
    }

    /// @brief 只在列表变更时刷新在线人数与查找顺序。
    /// @details 搜索结果命中已关注账号时保留普通列表行，避免重复显示关注按钮。
    void refreshContacts()
    {
        // 用户从搜索结果进入主页后也能关注。只按公开编号消除临时结果，
        // 不清空搜索词，让用户回到列表后仍能看到刚刚操作的那一行。
        if ( !m_target.m_id.empty() &&
             std::ranges::find(m_contacts, m_target.m_id, &Contact::m_id) !=
                 m_contacts.end() )
            m_target = {};
        // 先完成合并再排序，输入框按区分大小写的精确用户名做二分查找。
        std::ranges::sort(m_contacts, {}, &Contact::m_name);
        // 分母是账号的完整关注数，筛选文字只改变可见行，不改变这个计数。
        const auto online =
            std::ranges::count(m_contacts, true, &Contact::m_online);
        m_presence =
            std::to_string(online) + "/" + std::to_string(m_contacts.size());
    }

    /// @brief 消费关注快照和用户主动触发的操作，回执优先于同帧旧列表。
    /// @warning 每帧非阻塞推进，排序和合并仅在新回执到达时执行。
    /// @param manager 当前账号的工作区，关闭标签时仍保持在线心跳与邀请可用。
    void poll(UIManager& manager)
    {
        // 邀请更新与关系快照各有自己的周期，不能等用户打开关注列表才处理。
        m_invitations.poll(manager);
        // 同帧可能同时完成整表、搜索及写入，统一在最后更新排序索引和计数。
        bool  changed = false;
        auto* inbox =
            manager.getView<GalleryInboxView>(GalleryInboxView::VIEW_NAME);
        Json reply;
        if ( inbox && inbox->takeContacts(m_refreshContacts, reply) ) {
            const auto rows = reply.find("contacts");
            // 底层合并完所有分页后才交付。失败不能清除上次快照，
            // 否则公开资料会把掉线误显示为可以重新关注。
            m_listFailed = rows == reply.end() || !rows->is_array();
            if ( !m_listFailed ) {
                // 快照包含其它设备发起的取消关注，因此不能只追加本机未见的行。
                // 暂存整页结果，不能让错误的单行把一个真实关注变成“未关注”。
                // 如果服务仍返回旧的好友申请枚举，提示刷新失败并保留上次确认的快照。
                std::vector<Contact> next;
                next.reserve(rows->size());
                for ( const auto& row : *rows ) {
                    auto contact = readContact(row);
                    // 服务只返回本人的主动关注，收到其它枚举不能推断邀请资格。
                    if ( contact.m_id.empty() || contact.m_name.empty() ||
                         (contact.m_state != "following" &&
                          contact.m_state != "mutual") ) {
                        m_listFailed = true;
                        break;
                    }
                    next.push_back(std::move(contact));
                }
                // 空数组也是成功的首次同步，此时新用户可以从主页发起首次关注。
                // 失败时保留加载标记的旧值，首次加载和后续刷新使用不同提示。
                if ( !m_listFailed ) {
                    m_contacts = std::move(next);
                    m_loaded   = true;
                    changed    = true;
                }
            }
        }
        if ( ready(m_lookupJob) ) {
            auto result = readContact(m_lookupJob.get());
            // 搜索返回的是单个用户，不把它当作完整列表的就绪信号。
            // 对列表中已经存在的人优先使用已同步的资料和在线状态。
            if ( result.m_id.empty() || result.m_name.empty() ) {
                m_notFound = true;
            } else if ( result.m_state == "none" ) {
                // 未关注者不参与总人数统计，也不暴露其可能的反向关注。
                m_target = std::move(result);
                changed  = true;
            } else if ( result.m_state == "following" ||
                        result.m_state == "mutual" ) {
                // 其它设备可能刚刚关注此人，提前纳入本地行，不再给出重复入口。
                replaceContact(std::move(result));
                changed = true;
            } else {
                // 无法识别的关系枚举可能来自不同版本的服务，不能推测为互关。
                m_listFailed = true;
            }
        }
        if ( ready(m_updateJob) ) {
            auto result = readContact(m_updateJob.get());
            // 用户可能已经切换到另一份资料。按操作时冻结的编号核验并更新，
            // 不把前一个人的回执应用到现在查看的创作者上。
            // 回关可能发生在点击和提交之间，单向和互关都实现了关注意图。
            // 取消的合法结果只有 none，不能用空回执代替成功。
            const bool followed =
                result.m_state == "following" || result.m_state == "mutual";
            if ( result.m_id == m_sentTo && !result.m_name.empty() &&
                 (m_desired ? followed : result.m_state == "none") ) {
                replaceContact(std::move(result));
                changed = true;
            } else {
                // 保留最近一次确认的关系，以便重试时仍发送原来要求的方向。
                followFailed();
            }
            m_sentTo.clear();
            // 提前轮询会丢弃尚未返回的旧快照，也能校准服务已写入但回执丢失的情况。
            m_refreshContacts = true;
        }
        if ( changed ) refreshContacts();
    }

    /// @brief 按输入的完整名称查询一位未必在联系人列表中的用户。
    /// @param manager 取自当前输入框所在的工作区。
    /// @note 搜索不改变输入的大小写，服务端按完整用户名匹配。
    void lookup(UIManager& manager)
    {
        // 连续回车不会重复提交，空词只用于恢复本地完整列表。
        if ( m_updateJob.valid() || m_lookupJob.valid() ||
             m_filter.front() == '\0' )
            return;
        // 旧结果及失败提示只能和当时的查询词配对，不能保留到新任务完成。
        m_target    = {};
        m_notFound  = false;
        m_lookupJob = request(
            manager,
            { { "type", "creator_find" }, { "username", m_filter.data() } });
    }

    /// @brief 将写入派发失败和服务端拒绝统一交给同一处反馈。
    /// @pre 目标编号与意图仍保留在本次写入槽中。
    /// @warning 只在写入失败时触发一次，绘制列表时不能逐行重复提示。
    void followFailed()
    {
        // 主页和搜索结果按公开编号匹配错误，以免另一位创作者看到旧提示。
        m_failedId = m_sentTo;
        // 发起关注时已有原位反馈。列表取关的目标可能已滚出可视区，
        // 通过工作区提示本次失败，仍保留原行供重试。
        if ( m_desired ) return;
        if ( auto graphic = Graphic::VKContext::get() )
            graphic->get().showCenterNotification(
                TR("ui.friends.update_failed").toString());
    }

    /// @brief 列表、搜索和详情共用一个写入槽。发送绝对目标，重试不会反转状态。
    /// @warning 只由点击触发，任务只持有请求副本，不持有视图或列表行。
    /// @param manager 提交时读取登录凭据，后续页面切换不改变该请求的主体。
    /// @param creatorId 仅在当前调用中借用。资料页退出后其字符串可能已释放。
    /// @param desired 只声明本人对该创作者的意愿；对方是否回关由服务端合并。
    void setFollowing(UIManager& manager, std::string_view creatorId,
                      bool desired)
    {
        if ( m_updateJob.valid() || creatorId.empty() ) return;
        // 先前的精确查找可能还在途中，不让旧结果把刚取消的人插回列表。
        m_lookupJob = {};
        m_failedId.clear();
        // 按钮在收到确认后才改变方向。网络写入失败时无需回滚列表或在线人数。
        m_desired   = desired;
        m_sentTo    = creatorId;
        m_updateJob = request(manager,
                              { { "type", "creator_set_follow" },
                                { "creatorId", m_sentTo },
                                { "following", desired } });
        // 工作池关闭时没有后续回执，直接恢复可点击状态并给出本次错误。
        if ( !m_updateJob.valid() ) {
            followFailed();
            m_sentTo.clear();
        }
    }

    /// @brief 合并本地筛选与显式的完整用户名查找。
    /// @param manager 提供查找时所需的设备会话。
    /// @param width 搜索框与末尾操作所占的总宽度。
    /// @warning 输入过程只修改本地过滤条件，回车或点击才允许网络查找。
    /// @details 输入框在两种布局下共用控件身份，换行时保留键盘焦点。
    /// 输入按本地子串筛选，精确查找使用同一份未改写的文本。
    void drawSearch(UIManager& manager, float width)
    {
        const float side = ImGui::GetFrameHeight();
        // 按钮宽度取当前主题下的控件高度，输入框吸收所有剩余空间。
        // 避免向宽度接口传入负数，负数会按相对右边界的语义重新解释。
        const float input =
            std::max(1.0F, width - side - ImGui::GetStyle().ItemInnerSpacing.x);
        const auto* hint = TR_CACHE("ui.friends.search").data();
        // 搜索框在窄栏优先保留输入空间，完整用法仍可悬浮查看。
        const bool shortHint =
            ImGui::CalcTextSize(hint).x + 2 * ImGui::GetStyle().FramePadding.x >
            input;
        // 加号位于输入框之后，必须在下一帧提交输入项之前交还焦点。
        if ( std::exchange(m_focusSearch, false) )
            ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(input);
        // 回车用于主动提交。普通编辑事件单独由下方的编辑标志处理。
        const bool enter = ImGui::InputTextWithHint(
            "##FriendsSearch",
            shortHint ? TR_CACHE("ui.sidebar.search").data() : hint,
            m_filter.data(),
            m_filter.size(),
            ImGuiInputTextFlags_EnterReturnsTrue);
        if ( shortHint && supportsHover() && ImGui::IsItemHovered() )
            ImGui::SetTooltip("%s", hint);
        // 切换资料页保留筛选条件，实际改字才作废上一次精确查找。
        if ( ImGui::IsItemEdited() ) {
            // 查找结果只属于提交时的用户名，改字后不再展示或接收旧结果。
            m_target = {};
            // 放弃的只是工作池回执，后台任务不持有当前视图的引用。
            m_lookupJob = {};
            m_notFound  = false;
        }
        // 布局与预算使用同一个内部间距，避免宽边距主题把按钮推到下一行。
        ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
        // 列表在接收回执时已按规范用户名排序。沿用服务端的大小写语义，
        // 只在完整命中时把加号替换为清空，部分匹配依然允许查找其他账号。
        const std::string_view query(m_filter.data());
        const auto match = query.empty()
                               ? m_contacts.end()
                               : std::ranges::lower_bound(
                                     m_contacts, query, {}, &Contact::m_name);
        const bool following =
            match != m_contacts.end() && match->m_name == query;
        const bool showing = following || !m_target.m_id.empty() ||
                             m_notFound || m_lookupJob.valid();
        const bool pressed = FeedbackButton(
            showing ? ICON_MMM_CLOSE : ICON_MMM_PLUS, { side, side });
        if ( supportsHover() && ImGui::IsItemHovered() )
            ImGui::SetTooltip("%s",
                              showing
                                  ? TR_CACHE("ui.settings.search.clear").data()
                                  : TR_CACHE("ui.friends.lookup").data());
        // 取消查询只撤下本地结果，不影响已经提交的关注操作。
        if ( pressed && showing ) {
            m_filter.front() = '\0';
            m_target         = {};
            m_lookupJob      = {};
            m_notFound       = false;
        } else if ( !following && (enter || pressed) ) {
            // 空输入保留为本地筛选的初始状态，避免无意义的账号请求。
            if ( m_filter.front() )
                lookup(manager);
            else
                m_focusSearch = true;
        }
    }

    /// @brief 按可用宽度组合搜索、导航和独立滚动的关注列表。
    /// @param manager 提供公开资料入口与账号操作。
    /// @warning 可见帧只测量固定数量的控件。布局变化不得引发网络读取。
    /// @details 停靠窗口统一绘制主题背景，内容区随面板宽度伸缩。
    /// 搜索与人数固定在顶部，列表滚动条只占用下方内容区。
    void draw(UIManager& manager)
    {
        const auto& style = ImGui::GetStyle();
        const float em    = ImGui::GetFontSize();
        // 外层和滚动区都沿用父窗口底色，避免主题的子窗口底色在边缘形成色带。
        // 零尺寸占满剩余区域，保留皮肤内边距以隔开停靠标签和工具行。
        if ( ImGui::BeginChild("FriendsPane",
                               {},
                               ImGuiChildFlags_AlwaysUseWindowPadding,
                               ImGuiWindowFlags_NoBackground) ) {
            // 外层给出的宽度包含窗口边距，布局断点和输入宽度均以子窗口内测量为准。
            const float inner =
                std::max(1.0F, ImGui::GetContentRegionAvail().x);
            const float gap = style.ItemSpacing.x;
            // 标题按搜索框的内边距对齐，换行时仍保持一致的基线。
            // 仅调整工具行高度，列表内资料和操作需要各自独立的垂直间距。
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                ImVec2{ em * 0.65F, em * 0.52F });
            // 标题和在线计数不使用固定宽度，以便容纳不同语言与多位数字。
            // 搜索框含有额外的查找按钮，必须保证换行前仍有可编辑空间。
            // 宽栏把在线人数和搜索放在同一行，窄栏让搜索框独占下一行。
            // 首次查询没有人数，测量终点取标题末尾，完成后自动改为计数末尾。
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(ICON_MMM_USERS);
            // 极窄分栏优先保留图标和完整人数，避免计数只显示到斜杠。
            // 宽度从图标右缘开始计算，标题和人数之间另外留一次间距。
            const auto* title = TR_CACHE("ui.friends.title").data();
            const float room  = inner - (ImGui::GetItemRectMax().x -
                                         ImGui::GetCursorScreenPos().x);
            // 未收到第一轮关注快照时没有人数，也不应提前消耗两项之间的空隙。
            const float countWidth =
                m_presence.empty()
                    ? 0.0F
                    : gap + ImGui::CalcTextSize(m_presence.c_str()).x;
            if ( gap + ImGui::CalcTextSize(title).x + countWidth <= room ) {
                ImGui::SameLine();
                ImGui::TextUnformatted(title);
            }
            if ( !m_presence.empty() ) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", m_presence.c_str());
            }
            const float used =
                ImGui::GetItemRectMax().x - ImGui::GetCursorScreenPos().x + gap;
            if ( inner - used >= em * 15.0F ) {
                ImGui::SameLine();
                drawSearch(manager, inner - used);
            } else {
                drawSearch(manager, inner);
            }
            ImGui::PopStyleVar();

            // 只滚动联系人，输入框保持可访问。邀请应答独立于这个子窗口。
            if ( ImGui::BeginChild("FriendsList",
                                   {},
                                   ImGuiChildFlags_None,
                                   ImGuiWindowFlags_NoBackground) ) {
                if ( m_lookupJob.valid() )
                    ImGui::TextDisabled(
                        "%s", TR_CACHE("ui.friends.searching").data());
                if ( m_notFound )
                    ImGui::TextWrapped("%s",
                                       TR_CACHE("ui.friends.not_found").data());
                if ( !m_target.m_id.empty() ) drawTarget(manager);
                // 写入和刷新可能独立失败。提示根据当前宽度换行，旧列表仍然可用。
                if ( !m_failedId.empty() && m_failedId == m_target.m_id )
                    ImGui::TextWrapped(
                        "%s", TR_CACHE("ui.friends.update_failed").data());
                if ( m_listFailed )
                    ImGui::TextWrapped(
                        "%s", TR_CACHE("ui.friends.list_failed").data());
                // 发送结果仍靠近主动操作的位置，受邀者的确认入口由工作区统一绘制。
                m_invitations.drawSenderStatus();
                drawContacts(manager);
            }
            // 即使停靠面板被裁剪，子窗口的结束操作也要与开始操作配对。
            ImGui::EndChild();
        }
        ImGui::EndChild();
    }

    /// @brief 精确搜索的未关注结果可直接关注，点击头像仍进入资料页。
    /// @warning 仅读取本地结果，点击时才冻结公开编号。
    void drawTarget(UIManager& manager)
    {
        // 临时结果和下面的部分匹配项可同时可见，分别隔离头像与操作的 ID。
        // 头像与姓名复用资料入口，关注按钮本身不承担导航。
        ImGui::PushID("FollowLookup");
        const float width = ImGui::GetContentRegionAvail().x;
        manager.drawPublicCreatorIdentity(m_target.m_id,
                                          {},
                                          m_target.m_name.c_str(),
                                          ImGui::GetFrameHeight());
        // 姓名很长时将按钮换到下一行，保留完整的资料点击范围。
        const auto* label = TR_CACHE("ui.friends.follow").data();
        const auto& style = ImGui::GetStyle();
        const float action =
            ImGui::CalcTextSize(label).x + 2 * style.FramePadding.x;
        if ( ImGui::GetItemRectSize().x + style.ItemSpacing.x + action <=
             width )
            ImGui::SameLine();
        // 资料页可能正在提交另一个目标，两个入口共用一个串行写入槽。
        ImGui::BeginDisabled(m_updateJob.valid());
        if ( FeedbackButton(label) ) setFollowing(manager, m_target.m_id, true);
        ImGui::EndDisabled();
        ImGui::PopID();
    }

    /// @brief 每行左侧显示可点击的创作者，右侧并排显示在线状态、互关和操作。
    /// @param manager 提供公开资料和工程邀请入口。
    /// @warning 可见帧只扫描一次当前快照，译文宽度按本帧字体统一测量。
    /// @details
    /// 资料列伸缩，先为右边的状态预留空间，长姓名由原资料控件按平台排版。
    /// 不创建额外的点击层，以免覆盖头像、完整姓名提示或邀请按钮。
    void drawContacts(UIManager& manager)
    {
        const float em    = ImGui::GetFontSize();
        const float width = ImGui::GetContentRegionAvail().x;
        // 头像和邀请按钮共用行高。垂直内边距也用于状态文字的基线对齐。
        const float side    = std::floor(em * 1.9F);
        const float padding = std::min(em * 0.6F, width * 0.025F);
        const float gap = std::min(ImGui::GetStyle().ItemSpacing.x, padding);

        // 取两种在线状态的较大宽度，心跳更新不会挤动左侧姓名的裁剪边界。
        const auto* online   = TR_CACHE("ui.friends.online").data();
        const auto* offline  = TR_CACHE("ui.friends.offline").data();
        const auto* mutual   = TR_CACHE("ui.friends.mutual").data();
        const auto* caption  = TR_CACHE("ui.friends.invite.button").data();
        const auto* unfollow = TR_CACHE("ui.friends.unfollow_short").data();
        const float presenceWidth = std::max(ImGui::CalcTextSize(online).x,
                                             ImGui::CalcTextSize(offline).x);
        const float mutualWidth   = ImGui::CalcTextSize(mutual).x;
        const float inviteWidth   = ImGui::CalcTextSize(caption).x + em;
        const float unfollowText  = ImGui::CalcTextSize(unfollow).x;
        const float unfollowWidth = unfollowText + em;
        const bool  project       = inviteProject(manager) != nullptr;
        // 为头像、姓名和两列间距留出空间，余下部分按译文实际宽度分配。
        // 使用互关且在线这一最长情况，避免列表滚动和在线人数变化时列宽跳动。
        // 没有打开可邀请的工程时完全收回邀请列预算，留给姓名和状态。
        // 移动端没有悬停补读，优先给常用短名称留出四个全角字的位置。
        // 头像与姓名之间也有间距，计算可分配宽度时不能把这部分算进文字。
        // 这是切换短标签的阈值，不能设为硬性最小列宽，否则会将取关推出屏幕。
        // 达到最紧凑布局后由身份控件根据实际列宽换行，不按用户名字节数截断。
#ifdef MMM_MOBILE
        const float nameSpace =
            em * 4.0F + ImGui::GetStyle().ItemInnerSpacing.x;
#else
        const float nameSpace = em * 2.5F;
#endif
        const float budget = width - 2 * padding - side - nameSpace;
        // 状态之间只需要一个间距，最后一项和按钮间的间距计入按钮自身。
        // 从最宽的邀请操作开始收缩，优先保留两个状态的可读文字。
        const float badges = presenceWidth + gap + mutualWidth;
        const bool  compact =
            project &&
            badges + gap + inviteWidth + gap + unfollowWidth > budget;
        const float action =
            project ? (compact ? side : inviteWidth) + gap : 0.0F;
        // 按钮收成图标后仍有独立的方形点击范围，不能靠缩小热区来换取空间。
        // 只有在短标签也无法放下时才隐藏取关文字，并保留完整的悬停说明。
        // 先移除额外留白。两字短标签通常仍能完整显示在方形按钮中。
        // 长译文再切换为图标，避免把半个单词当作完整的操作提示。
        const bool  tight = badges + action + gap + unfollowWidth > budget;
        const bool  shortUnfollow = tight && unfollowText > side - 2.0F;
        const float removeSlot    = gap + (tight ? side : unfollowWidth);
        // 每一步都使用上一步缩减后的实际宽度，优先保留明确的在线与离线文字。
        // 极窄时双向箭头仅代表互关，离线用户仍然可以同时拥有两种标记。
        const bool  shortMutual = badges + action + removeSlot > budget;
        const auto* mutualLabel = shortMutual ? ICON_MMM_EXCHANGE : mutual;
        const float mutualSlot  = gap + ImGui::CalcTextSize(mutualLabel).x;
        const bool  shortPresence =
            presenceWidth + mutualSlot + action + removeSlot > budget;
        const float statusWidth =
            shortPresence ? std::max(ImGui::CalcTextSize(ICON_MMM_CHECK).x,
                                     ImGui::CalcTextSize(ICON_MMM_CLOCK).x)
                          : presenceWidth;
        // 同一列表使用相同的列边界，各行只在右侧列内按实际内容靠右。
        // 未互关或离线时不绘制空邀请按钮，状态紧靠最右边的取关操作。
        // 所有宽度都包含对应控件前的间距，状态前没有额外的隐式间隔。
        const float right = statusWidth + mutualSlot + action + removeSlot;
        bool        any   = false;
        for ( const auto& item : m_contacts ) {
            // 本地筛选不改动完整的关注快照，清空搜索后可以直接恢复原列表。
            // 过滤在分配行号前完成，避免未命中的记录留下空行或分隔线。
            if ( item.m_name.find(m_filter.data()) == std::string::npos )
                continue;
            if ( !any ) {
                // 有命中记录才创建表格，空态保留完整的居中区域。
                ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,
                                    ImVec2{ padding, em * 0.5F });
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                    ImVec2{ em * 0.25F, (side - em) * 0.5F });
                // 列宽随停靠和字体变化重新计算，不恢复历史手动列宽。
                any = ImGui::BeginTable("##FollowingRows",
                                        2,
                                        ImGuiTableFlags_BordersInnerH |
                                            ImGuiTableFlags_NoSavedSettings);
                if ( !any ) {
                    // 表格被裁剪时没有结束调用，局部样式仍需配对恢复。
                    ImGui::PopStyleVar(2);
                    return;
                }
                // 姓名热区服从可伸缩列的裁剪边界，触屏换行后表格跟随实际高度。
                // 不能给所有行设置同一个固定高度，否则长名称会覆盖后面的用户。
                // 操作列始终保留，点击取关不应因姓名长度变化而误开主页。
                ImGui::TableSetupColumn("##Identity",
                                        ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn(
                    "##Status", ImGuiTableColumnFlags_WidthFixed, right);
            }
            // 按公开编号隔离同名控件。跳过被裁剪的资料列仍要推进状态列。
            ImGui::PushID(item.m_id.c_str());
            if ( ImGui::TableNextColumn() )
                manager.drawPublicCreatorIdentity(
                    item.m_id, {}, item.m_name.c_str(), side);
            if ( ImGui::TableNextColumn() ) {
                const bool paired = item.m_state == "mutual";
                // 离线只撤下邀请，仍然展示双方已互关。写入时服务端再次验证权限。
                const bool  invite   = paired && item.m_online && project;
                const auto* presence = item.m_online ? online : offline;
                const auto* label =
                    shortPresence
                        ? (item.m_online ? ICON_MMM_CHECK : ICON_MMM_CLOCK)
                        : presence;
                const float used = ImGui::CalcTextSize(label).x +
                                   (paired ? mutualSlot : 0.0F) +
                                   (invite ? action : 0.0F) + removeSlot;
                // 以单元格右边缘为锚点，防止从姓名控件的末尾起算造成错位。
                ImGui::SetCursorPosX(
                    ImGui::GetCursorPosX() +
                    std::max(0.0F, ImGui::GetContentRegionAvail().x - used));
                // 文字与反馈按钮共享基线，不用手动改写纵向游标。
                // 即使当前行只有一个状态，也以头像的中心作为垂直对齐点。
                ImGui::AlignTextToFramePadding();
                // 在线与离线同时区分文字和颜色，降低离线透明度时不改动全局主题。
                auto color = ImGui::GetStyleColorVec4(
                    item.m_online ? ImGuiCol_TextLink : ImGuiCol_Text);
                if ( !item.m_online ) color.w *= 0.65F;
                ImGui::TextColored(color, "%s", label);
                // 图标提示必须紧跟各自的文字项，不能在提交按钮后再绑定。
                // 否则在窄栏里悬停操作区会误报前一个状态。
                if ( shortPresence && supportsHover() )
                    ImGui::SetItemTooltip("%s", presence);
                if ( paired ) {
                    ImGui::SameLine(0.0F, gap);
                    ImGui::TextUnformatted(mutualLabel);
                    if ( shortMutual && supportsHover() )
                        ImGui::SetItemTooltip("%s", mutual);
                }
                // 取关已经在途时不再为同一人开启邀请，其他行的邀请不受影响。
                // 当前行即使等待回执也要保持尺寸，不能让相邻操作移动到指针下。
                if ( invite ) {
                    ImGui::BeginDisabled(m_updateJob.valid() &&
                                         m_sentTo == item.m_id);
                    // 和预算使用同一份间距，纸飞机保留方形点击范围与完整提示。
                    ImGui::SameLine(0.0F, gap);
                    if ( FeedbackButton(
                             compact ? ICON_MMM_PAPER_PLANE : caption,
                             { action - gap, side }) )
                        m_invitations.send(manager, item);
                    if ( compact && supportsHover() )
                        ImGui::SetItemTooltip("%s", caption);
                    ImGui::EndDisabled();
                }
                // 取关和资料页复用同一个写入槽，只禁止重复写入。
                // 行本身和滚动仍然可用。这里只冻结目标编号，不能在遍历时删除元素。
                // 确认后统一更新行、在线人数和已打开的资料页按钮。
                // 始终按公开编号派发，筛选和排序只改变显示位置，不能改变操作对象。
                ImGui::SameLine(0.0F, gap);
                ImGui::BeginDisabled(m_updateJob.valid());
                if ( FeedbackButton(shortUnfollow ? ICON_MMM_CLOSE : unfollow,
                                    { removeSlot - gap, side }) )
                    setFollowing(manager, item.m_id, false);
                // 悬停时显示目标全名，长署名被裁剪时也能在点击前核对身份。
                // 用户名作为普通文本参数，避免名称中的百分号被解析为格式符。
                // 回执移除这一行后，下一位用户可能刚好补到同一个触点下。
                // 仅过滤悬停提示，触摸命中和按公开编号发送请求的逻辑保持独立。
                if ( supportsHover() )
                    ImGui::SetItemTooltip(
                        "%s · %s",
                        TR_CACHE("ui.friends.unfollow").data(),
                        item.m_name.c_str());
                ImGui::EndDisabled();
            }
            ImGui::PopID();
        }
        if ( any ) {
            // 有表格就代表至少有一条筛选命中，不再绘制空态占位。
            ImGui::EndTable();
            ImGui::PopStyleVar(2);
            return;
        }
        // 查询未完成、服务错误和真正空列表互斥，避免展示相互矛盾的提示。
        if ( m_listFailed || m_presence.empty() || m_lookupJob.valid() ||
             m_notFound || !m_target.m_id.empty() )
            return;
        const auto* message = TR_CACHE("ui.friends.empty").data();
        const auto* icon    = ICON_MMM_USERS;
        // 图标借用当前文字颜色，透明度降低后给下方说明保留主要视觉权重。
        const auto color  = ImGui::GetColorU32(ImGuiCol_Text, 0.48F);
        const auto origin = ImGui::GetCursorScreenPos();
        // 相对剩余区域略偏上摆放。若顶部已有邀请或提示，
        // 余量不足时从它们之后开始，不能回退光标覆盖已有控件。
        const float y =
            std::max(0.0F, (ImGui::GetContentRegionAvail().y - 4 * em) * 0.4F);
        const float iconWidth = ImGui::CalcTextSize(icon).x * 2;
        // 使用当前字体图集中的较大字形，不为两个空态维护额外的图像资源。
        ImGui::GetWindowDrawList()->AddText(
            ImGui::GetFont(),
            em * 2,
            { origin.x + (width - iconWidth) * 0.5F, origin.y + y },
            color,
            icon);
        // 绘制列表中的装饰不占布局空间，用占位项让正文与滚动范围包含图标。
        ImGui::Dummy({ 1, y + em * 2.35F });
        // 超长翻译交给 ImGui 换行，避免按字节裁掉多字节字符。
        const float offset =
            std::max(0.0F, (width - ImGui::CalcTextSize(message).x) * 0.5F);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
        ImGui::TextWrapped("%s", message);
    }

    /// @brief 会话关闭后销毁上一账号的快照。
    bool m_connected = false;
    /// @brief 中心停靠设置尚未生效。
    bool m_focus = false;
    /// @brief 空搜索词点击加号时，下一帧将焦点交给输入框。
    bool m_focusSearch = false;
    /// @brief 最近一次成功快照中的在线与关注总数，首个回执前为空。
    std::string m_presence;
    /// @brief 只有完整列表回执才能证明未命中的人尚未关注。
    /// @details 该标志属于已登录会话，与关注标签是否可见无关。
    /// 个人主页先于列表打开时，也必须等到首次轮询返回才能提供操作。
    bool m_loaded = false;
    /// @brief 暂时读取失败时保留已展示的联系人。
    bool m_listFailed = false;
    /// @brief 最近一次用户名查找没有可用目标。
    bool m_notFound = false;
    /// @brief 失败提示只属于被操作的创作者，不跟随标签切换。
    std::string m_failedId;
    /// @brief 当前请求的绝对目标，用于验证响应。
    bool m_desired = false;
    /// @brief 主动打开或应答后置位，由后台计时器确认接收后复位。
    bool m_refreshContacts = false;
    /// @brief 完整用户名的 UTF-8 输入上限。
    std::array<char, 129> m_filter{};
    /// @brief 当前账号最近确认的关系列表。
    std::vector<Contact> m_contacts;
    /// @brief 查找或从资料选中的目标。
    Contact m_target;
    /// @brief 正在修改关注关系的目标，与写谱邀请的收发编号独立。
    /// @details 只在写入槽占用期间参与校验，页面切换不重定向该编号。
    std::string m_sentTo;
    /// @brief 活动的精确用户名查询。
    std::future<Json> m_lookupJob;
    /// @brief 串行提交单个关系变更，防止重复点击。
    std::future<Json> m_updateJob;
    /// @brief 独立管理项目邀请与房间交接。
    RoomInvitations m_invitations;
};

/// @brief 隐藏窗口注册为持久视图，登录后才开始网络同步。
/// @details 默认不占用停靠区，侧栏或资料入口主动打开后才创建可见窗口。
CreatorFriendsView::CreatorFriendsView()
    : IUIView(VIEW_NAME), m_impl(std::make_unique<Impl>())
{
    m_isOpen = false;
}

/// @brief 已派发任务只持有独立请求，可自然结束。
CreatorFriendsView::~CreatorFriendsView() = default;

/// @brief 在资料页根据当前登录者的完整快照提供关注或取消关注操作。
/// @param manager 与后台轮询共享同一设备会话。
/// @param creatorId 主页对应的公开编号，不能使用可能已发生变更的历史署名。
/// @pre 调用方已经确认公开资料加载成功，且当前查看的不是本人。
/// @warning 每帧仅借用当前快照，设备切换时由 update 清空旧状态。
void CreatorFriendsView::drawFollowAction(UIManager&       manager,
                                          std::string_view creatorId)
{
    // 初次登录的完整快照到达前，不把未加载误判为未关注。
    if ( !m_impl->m_loaded ) {
        // 重试只要求重新获取关系，不重复请求头像和年度活动日历。
        if ( m_impl->m_listFailed ) {
            if ( CreatorSettingsCard::centeredButton(
                     TR_CACHE("ui.creator.public_retry").data()) )
                m_impl->m_refreshContacts = true;
        } else {
            // 联系人快照可能比公开资料稍晚到达，等待提示也沿用资料卡中线。
            ImGui::BeginDisabled();
            CreatorSettingsCard::drawCenteredText(
                TR_CACHE("ui.creator.public_loading").data());
            ImGui::EndDisabled();
        }
        return;
    }
    // 查找范围不受关注页的筛选词影响，直接从展览或消息进入时结果也一致。
    // 不缓存行指针，周期同步和其它设备的关注操作都可能重建容器。
    const auto& contacts = m_impl->m_contacts;
    const bool  following =
        std::ranges::find(contacts, creatorId, &Contact::m_id) !=
        contacts.end();
    // 资料页和搜索结果共用操作槽，不会因重复点击并发翻转目标状态。
    ImGui::BeginDisabled(m_impl->m_updateJob.valid());
    if ( CreatorSettingsCard::centeredButton(
             following ? TR_CACHE("ui.friends.unfollow").data()
                       : TR_CACHE("ui.friends.follow").data()) )
        m_impl->setFollowing(manager, creatorId, !following);
    ImGui::EndDisabled();
    // 报错只在对应主页显示，换看下一位创作者时不能沿用上一笔操作的提示。
    if ( m_impl->m_failedId == creatorId )
        CreatorSettingsCard::drawCenteredText(
            TR_CACHE("ui.friends.update_failed").data());
}

/// @brief 仅导航到关注列表，切换标签不会更改任何关系。
void CreatorFriendsView::open()
{
    m_isOpen = m_impl->m_focus = true;
    m_impl->m_refreshContacts  = true;
}

/// @brief 与消息和设置相同的中心停靠标签，退出时清除当前账号数据。
/// @warning 每帧推进。只有已打开的标签绘制，绘制阶段不等待服务端。
/// @param manager 工作区拥有的界面管理器，本次更新期间始终有效。
void CreatorFriendsView::update(UIManager* manager)
{
    if ( !manager->isCreatorSignedIn() ) {
        // 仅在已登录到未登录的转换时清空数据，避免每帧重复重置空容器。
        // 旧账号的工作任务即使稍后结束也不能再把结果写入当前视图。
        if ( m_impl->m_connected ) *m_impl = Impl{};
        m_isOpen = false;
        return;
    }
    m_impl->m_connected = true;
    // 隐藏标签仍维持登录心跳，并允许用户先前接受的协作邀请继续推进。
    m_impl->poll(*manager);
    // 提醒是账号级窗口，关注页从未打开、后台停靠或已经关闭都不影响应答。
    m_impl->m_invitations.drawPopup(*manager);
    if ( !m_isOpen ) return;

    // 主 DockSpace 提交后再解析中心节点，避免先打开关注列表时形成独立浮窗。
    if ( m_impl->m_focus ) {
        // 停靠树尚未完成初始化时保留焦点意图，下帧重新获取中心节点。
        if ( const auto dock = DockNodeIds::getCenterDockId(); dock != 0 ) {
            ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
            m_impl->m_focus = false;
        }
        ImGui::SetNextWindowFocus();
    }
    // 记录关闭前的状态，只有从打开到关闭的转换才产生窗口反馈。
    const bool wasOpen = m_isOpen;
#ifdef MMM_MOBILE
    // 直接创建的停靠窗口也要使用宿主的触摸标签高度，否则首行会覆盖标签。
    // 只在 Begin 期间改变内边距，不能把标签的最小高度传给列表控件。
    ImGui::PushStyleVar(
        ImGuiStyleVar_FramePadding,
        MobileDockLayout::tabPadding(
            Config::AppConfig::instance().getWindowContentScale()));
#endif
    const bool visible =
        ImGui::Begin(TR_CACHE("ui.friends.window").data(), &m_isOpen);
#ifdef MMM_MOBILE
    ImGui::PopStyleVar();
#endif
    FeedbackCurrentWindowCloseButton(wasOpen, &m_isOpen);
    // 隐藏的标签仍要完成窗口配对，避免影响后续停靠窗口的绘制。
    if ( visible && m_isOpen ) m_impl->draw(*manager);
    ImGui::End();
}
}  // namespace MMM::UI
