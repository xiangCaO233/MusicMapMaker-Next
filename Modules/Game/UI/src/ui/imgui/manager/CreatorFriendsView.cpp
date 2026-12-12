/// @file CreatorFriendsView.cpp
/// @brief 创作者关系、好友申请和协作邀请共用的工作区页面。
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
#include "ui/imgui/manager/GalleryInboxView.h"
#include "ui/utils/UIThemeUtils.h"
#include "ui/utils/UIWidgetUtils.h"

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
/// @brief 好友和搜索使用相同的账号路由及字段。
using Json = nlohmann::json;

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
    /// @brief 已确认好友才显示在线状态。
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

/// @brief 将服务器记录按稳定键转换成可渲染的好友条目。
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
    /// @param contact 好友列表中被点击的在线联系人。
    /// @pre 仅由邀请按钮触发，发送成功仍需对方确认。
    void send(UIManager& manager, const Contact& contact)
    {
        const auto* project = inviteProject(manager);
        // 已在等待对方的邀请必须继续关联原工程，禁止用二次点击替换它。
        if ( !project || m_action.valid() || !m_hostId.empty() ||
             !m_guestId.empty() )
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

    /// @brief 好友页仅反馈本机主动发出的邀请，不在联系人表格中插入收件操作。
    /// @warning 每帧只翻译当前状态，不读取网络。
    void drawSenderStatus() const
    {
        if ( m_status ) ImGui::TextWrapped("%s", TR(m_status).data());
    }

    /// @brief 将当前待处理邀请锚定在主工作区右下角，不依赖好友页可见性。
    /// @param manager 提供本机当前房间和应答通道。
    /// @warning 每帧仅读取当前索引，不复制列表或访问网络。
    /// @details
    /// 快照或操作结果决定展示对象，关闭好友页不会丢失用户尚未处理的请求。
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
            // 房主和来宾共用本机的协作会话，正在等好友回应时不能并发建立第二个房间。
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
    /// @details 与联系人快照分开持有，联系人排序和切换分类不改变交接目标。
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

    /// @brief 访客的应答结果在当前工作区提示，不能要求打开好友页查看。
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

    /// @brief 好友接受后创建双人私有房间，原始工程已切换时拒绝开房。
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
                // 房间号由协作服务分配，不能直接用好友邀请编号充当信令地址。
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

/// @brief 保存单个登录账号的好友快照、筛选和操作回执。
/// @details 关系快照只在界面线程替换。分类、输入和滚动均为当前视图状态，
/// 调整停靠区尺寸时不得重置这些状态或触发额外的联系人请求。
class CreatorFriendsView::Impl
{
public:
    /// @brief 在收到关系数据时合并同一账号，生成好友和申请共用的列表。
    /// @warning 只在列表或单人查询回执到达时调用，缩放和重绘不触发重排。
    /// @details 公开资料和好友搜索都可能先于列表确认某人已是好友。
    /// 已确认的身份必须进入普通联系人表格，不能占用申请操作行。
    void refreshContacts()
    {
        if ( !m_target.m_id.empty() ) {
            // 用不可变的公开标识处理改名、分页与两个请求的回执乱序。
            const auto it =
                std::ranges::find(m_contacts, m_target.m_id, &Contact::m_id);
            if ( it != m_contacts.end() && it->m_state == "accepted" ) {
                // 列表已经接管在线状态，之后的刷新无需继续补入查询结果。
                m_target = {};
            } else if ( m_target.m_state == "accepted" ) {
                // 查询先确认时补入缺失行或覆盖旧申请，同一人只计数一次。
                if ( it == m_contacts.end() )
                    m_contacts.push_back(m_target);
                else
                    *it = m_target;
            }
        }
        // 在线率只针对已确认关系。主动发出的申请仍可用于核对资料页，
        // 但不进入收件人的待办计数。
        int friends = 0, online = 0, pending = 0;
        for ( const auto& contact : m_contacts ) {
            if ( contact.m_state == "accepted" ) {
                ++friends;
                if ( contact.m_online ) ++online;
            } else if ( contact.m_state == "incoming" )
                ++pending;
        }
        // 合并后统一排序，输入框的完整姓名匹配也依赖此顺序。
        std::ranges::sort(m_contacts, {}, &Contact::m_name);
        m_presence = std::to_string(online) + "/" + std::to_string(friends);
        // 消息入口使用整数，页内导航用预排好的字符串，两者同帧生效。
        m_pendingCount = pending;
        m_pending      = pending ? std::to_string(pending) : std::string{};
    }

    /// @brief 从账号轮询器取走联系人回执，替换上一份完整快照。
    /// @warning 每帧检查本地时钟与 future。排序仅发生在网络回执就绪时。
    /// @param manager 当前登录账户所在的工作区。
    /// @note 即使窗口关闭也要推进心跳和已确认的协作交接。
    void poll(UIManager& manager)
    {
        // 房间邀请与好友申请使用不同的轮询节奏，不能被当前的分段选择阻断。
        m_invitations.poll(manager);
        bool changed = false;
        // 消息页即使从未显示也持有当前登录的计时器。这里不再维护第二套心跳。
        auto* inbox =
            manager.getView<GalleryInboxView>(GalleryInboxView::VIEW_NAME);
        Json reply;
        if ( inbox && inbox->takeContacts(m_refreshContacts, reply) ) {
            const auto rows = reply.find("contacts");
            // 失败时沿用已有关系和人数，避免临时断网让已确认的好友消失。
            if ( rows != reply.end() && rows->is_array() ) {
                // 新申请和好友由同一张关系表导出，一次替换避免两部分互相矛盾。
                changed = true;
                m_contacts.clear();
                for ( const auto& row : *rows ) {
                    auto contact = readContact(row);
                    // 关系列表只包含好友与申请。陌生人的 none
                    // 只能由单人查询返回。
                    // 丢弃缺失标识或状态异常的行，不能用它覆盖精确查询结果。
                    if ( contact.m_id.empty() ||
                         (contact.m_state != "accepted" &&
                          contact.m_state != "incoming" &&
                          contact.m_state != "outgoing") )
                        continue;
                    m_contacts.push_back(std::move(contact));
                }
                // 首页缺少某个账号不能说明没有关系，资料入口需区分是否还有续页。
                m_hasMore    = reply.contains("next");
                m_listFailed = false;
            } else {
                m_listFailed = true;
            }
        }
        // 公开资料只提供身份。首次进入时单独核对关系，避免把未知当成陌生人。
        // 即使列表还在加载，精确查询也可以独立给出已确认的关系。
        if ( !m_profileId.empty() && !m_lookupJob.valid() ) {
            m_lookupJob = request(
                manager,
                { { "type", "creator_find" }, { "username", m_profileName } });
            // 无法派发时结束本次意图，不在后续每帧重试。
            if ( !m_lookupJob.valid() ) {
                m_profileId.clear();
                m_notFound = true;
            }
        }
        if ( ready(m_lookupJob) ) {
            m_target = readContact(m_lookupJob.get());
            // 原用户名可能已被别人注册，不能把原资料页的操作转给另一个账号。
            if ( !m_profileId.empty() && m_profileId != m_target.m_id )
                m_target = {};
            // 本次标识约束只针对从资料页发起的查找，不能带入手动搜索。
            m_profileId.clear();
            // 缺失或无法识别的关系不能回退成可发送状态。
            const auto& state = m_target.m_state;
            if ( state != "none" && state != "accepted" &&
                 state != "outgoing" && state != "incoming" )
                m_target = {};
            m_notFound = m_target.m_id.empty();
            changed    = changed || state == "accepted";
        }
        // 两个回执同时到达时只发布一次，避免中间状态进入导航计数。
        if ( changed ) refreshContacts();
        if ( ready(m_updateJob) ) {
            const auto reply   = m_updateJob.get();
            const auto updated = reply.contains("updated");
            m_updateFailed     = !updated;
            // 等待期间用户可能已换了搜索目标。只更新原申请对应的展示状态，
            // 其余关系由下一次联系人刷新统一确认。
            if ( updated && !m_sentTo.empty() && m_target.m_id == m_sentTo &&
                 m_target.m_state == "none" )
                m_target.m_state = "outgoing";
            m_sentTo.clear();
            // 即使过期申请被服务拒绝，也重新读取列表以撤下已经失效的控件。
            m_refreshContacts = true;
        }
    }

    /// @brief 按输入的完整名称查询一位未必在联系人列表中的用户。
    /// @param manager 取自当前输入框所在的工作区。
    /// @note 搜索不改变输入的大小写，服务端按完整用户名匹配。
    void lookup(UIManager& manager)
    {
        // 连续回车不会重复提交，空词只用于恢复本地完整列表。
        if ( m_lookupJob.valid() || m_filter.front() == '\0' ) return;
        m_showRequests = false;
        m_target       = {};
        m_notFound = m_updateFailed = false;
        m_lookupJob                 = request(
            manager,
            { { "type", "creator_find" }, { "username", m_filter.data() } });
    }

    /// @brief 冻结联系人身份，等待服务对指定关系变更做认证和并发校验。
    /// @param manager 提供当前登录设备的请求凭据。
    /// @param creatorId 本次操作的稳定目标，不能使用过滤后的行号。
    /// @param response 是否处理收到的申请，为假时主动申请成为好友。
    /// @param accept 仅处理收到的申请时读取，默认拒绝。
    void updateFriend(UIManager& manager, const std::string& creatorId,
                      bool response, bool accept = false)
    {
        // 资料入口与列表共用一个写入槽。即便切换分类也不得覆盖前一个操作。
        if ( m_updateJob.valid() ) return;
        auto input = Json{ { "type",
                             response ? "creator_respond_friend"
                                      : "creator_request_friend" },
                           { "creatorId", creatorId } };
        // 只有应答协议读取接受标志，主动申请不得夹带默认的拒绝值。
        if ( response ) input["accept"] = accept;
        // 主动申请需在查找结果上就地显示反馈，应答则由联系人列表直接反映。
        m_sentTo       = response ? std::string{} : creatorId;
        m_updateFailed = false;
        m_updateJob    = request(manager, std::move(input));
    }

    /// @brief 将好友与待处理申请放在同一条分段导航内。
    /// @param width 整条导航可用宽度，包含两个等宽点击区。
    /// @warning 每个可见帧绘制一次。数字来自同一份列表回执，不在此扫描联系人。
    /// @details 分段区域共享外框。每个半区都包含完整的点击范围，
    /// 即使只显示图标也能用原来的整段宽度操作。
    void drawTabs(float width)
    {
        const float em     = ImGui::GetFontSize();
        const float height = ImGui::GetFrameHeight();
        // 分界点取整，余下不足一个像素的偏差全部交给右段。
        const float half   = std::max(1.0F, std::floor(width * 0.5F));
        const auto  origin = ImGui::GetCursorScreenPos();
        const auto  radius = ImGui::GetStyle().FrameRounding;
        auto*       draw   = ImGui::GetWindowDrawList();
        // 共用一块底色；每个选项只有命中区域，选中块与底色间保留一圈内边距。
        draw->AddRectFilled(origin,
                            { origin.x + width, origin.y + height },
                            ImGui::GetColorU32(ImGuiCol_FrameBg),
                            radius);

        // 从当前翻译表取显示文本。控件身份在下方独立指定，不随本地化改变。
        const auto* friends  = TR_CACHE("ui.friends.title").data();
        const auto* requests = TR_CACHE("ui.friends.requests").data();
        // 两侧一起压缩。先隐藏计数，再用语义图标替代文字。
        // 翻译和菜单字体都可能在窗口打开时改变，不缓存测量结果。
        const float friendsWidth  = ImGui::CalcTextSize(friends).x +
                                    ImGui::CalcTextSize(ICON_MMM_USERS).x;
        const float requestsWidth = ImGui::CalcTextSize(requests).x +
                                    ImGui::CalcTextSize(ICON_MMM_INBOX).x;
        const bool  iconsOnly =
            half < std::max(friendsWidth, requestsWidth) + em * 1.4F;
        // 用户数通常比申请数长，不能将两侧最宽的标签和数字错误地累加。
        const bool counts =
            half >=
            std::max(friendsWidth + ImGui::CalcTextSize(m_presence.c_str()).x,
                     requestsWidth + ImGui::CalcTextSize(m_pending.c_str()).x) +
                em * 1.9F;

        // 图标、文字和数字共用同一个控件。只使用稳定 ID，更新人数不打断按压。
        // 透明样式仅覆盖按钮自己的底色，图标与文字最后绘制在反馈之上。
        Utils::UIThemeUtils::pushTransparentButtonStyles();
        /// @brief 在单个反馈按钮的命中区内叠绘图标、分类名与可选计数。
        /// @param incoming 区分申请与好友，既决定几何位置也决定选中语义。
        /// @param icon 当前图标字体支持的分类字形。
        /// @param label 未拼接计数的本地化标题。
        /// @param count 已预先格式化的快照计数，空串不占版面。
        /// @return 本帧是否激活这一段。
        /// @warning 每个分类每帧调用一次，不在这里构造带动态计数的按钮标题。
        const auto tab = [&](bool               incoming,
                             const char*        icon,
                             const char*        label,
                             const std::string& count) {
            const float w = incoming ? std::max(1.0F, width - half) : half;
            const bool  clicked = FeedbackButton(
                incoming ? "##Incoming" : "##Accepted", { w, height });
            // 从实际命中矩形定位，高缩放下避免手算坐标与按钮像素边界错位。
            const auto pos      = ImGui::GetItemRectMin();
            const bool selected = incoming == m_showRequests;
            const auto tint     = selected ? ImGuiCol_TextLink : ImGuiCol_Text;
            // 使用当前主题的链接色做轻量底纹，保留统一按钮自带的悬浮过渡。
            if ( selected ) {
                // 内缩量跟随字高，外框为直角的皮肤不能得到负圆角半径。
                const float inset = em * 0.15F;
                draw->AddRectFilled(
                    { pos.x + inset, pos.y + inset },
                    { pos.x + w - inset, pos.y + height - inset },
                    ImGui::GetColorU32(tint, 0.16F),
                    std::max(0.0F, radius - inset));
            }
            // 计入图标字体自身的字宽。不同图形不能假定各占一个汉字宽。
            const float iconWidth = ImGui::CalcTextSize(icon).x;
            const float labelWidth =
                iconsOnly ? 0 : ImGui::CalcTextSize(label).x + em * 0.4F;
            // 计数为空时一并撤掉前导间距，避免无待办时标题偏向左侧。
            const float badge =
                counts && !count.empty()
                    ? ImGui::CalcTextSize(count.c_str()).x + em * 0.5F
                    : 0;
            const float x = pos.x + (w - iconWidth - labelWidth - badge) * 0.5F;
            const float y = pos.y + (height - em) * 0.5F;
            // 仅对非活动项减弱前景，透明度交由当前窗口样式统一合成。
            const auto color = ImGui::GetColorU32(tint, selected ? 1.0F : 0.8F);
            // 文字和数字共享纵向基线，改变计数位数只影响整体水平起点。
            draw->AddText({ x, y }, color, icon);
            if ( !iconsOnly )
                draw->AddText({ x + iconWidth + em * 0.4F, y }, color, label);
            if ( counts && !count.empty() )
                draw->AddText({ x + iconWidth + labelWidth + em * 0.5F, y },
                              ImGui::GetColorU32(tint, 0.8F),
                              count.c_str());
            // 数字放不下时保留待办圆点，悬停仍可读出完整数量。
            if ( incoming && !counts && !count.empty() )
                draw->AddCircleFilled(
                    { pos.x + w - em * 0.5F, pos.y + em * 0.5F },
                    em * 0.16F,
                    ImGui::GetColorU32(ImGuiCol_TextLink));
            if ( !counts && ImGui::IsItemHovered() )
                ImGui::SetTooltip("%s  %s", label, count.c_str());
            return clicked;
        };
        const bool friendsClicked =
            tab(false, ICON_MMM_USERS, friends, m_presence);
        // 两个半区须完全相接，普通的项目间隙会侵占右侧命中区。
        ImGui::SameLine(0, 0);
        const bool requestsClicked =
            tab(true, ICON_MMM_INBOX, requests, m_pending);
        // 绘制完导航即恢复按钮样式，旁边的搜索操作应有普通按钮的背景。
        Utils::UIThemeUtils::popTransparentButtonStyles();
        // 点击时只换本地筛选。新朋友与好友共享同一快照，不需要重新请求。
        // 先收齐左右段的点击结果再切换，避免本帧出现两段同时高亮。
        if ( friendsClicked || requestsClicked )
            m_showRequests = requestsClicked;
    }

    /// @brief 判断精确查找结果是否还需要独立的申请行。
    /// @return 只有未加入好友列表的目标需要申请操作或待处理提示。
    /// @warning 搜索栏、操作区与空态每帧共享此判断，不能再次扫描列表。
    bool hasApplicationTarget() const
    {
        // 查询先返回时仍需暂存已确认好友，供下一次分页列表按标识去重。
        // 这份暂存数据不应占用搜索框的关闭按钮或挡住新朋友空态。
        return !m_target.m_id.empty() && m_target.m_state != "accepted";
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
        if ( shortHint && ImGui::IsItemHovered() )
            ImGui::SetTooltip("%s", hint);
        // 分类切换不清空输入，只有实际改字才回到可筛选的好友列表。
        if ( ImGui::IsItemEdited() ) {
            // 查找结果只属于提交时的用户名，改字后不再展示或接收旧结果。
            m_target = {};
            // 放弃的只是工作池回执，后台任务不持有当前视图的引用。
            m_lookupJob = {};
            m_profileId.clear();
            m_notFound     = false;
            m_showRequests = false;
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
        const bool isFriend = match != m_contacts.end() &&
                              match->m_name == query &&
                              match->m_state == "accepted";
        const bool showing = isFriend || hasApplicationTarget() || m_notFound ||
                             m_lookupJob.valid();
        const bool pressed = FeedbackButton(
            showing ? ICON_MMM_CLOSE : ICON_MMM_PLUS, { side, side });
        if ( ImGui::IsItemHovered() )
            ImGui::SetTooltip("%s",
                              showing
                                  ? TR_CACHE("ui.settings.search.clear").data()
                                  : TR_CACHE("ui.friends.lookup").data());
        // 取消查询只撤下本地结果，不影响已经提交的好友申请。
        if ( pressed && showing ) {
            m_filter.front() = '\0';
            m_target         = {};
            m_lookupJob      = {};
            m_profileId.clear();
            m_notFound = false;
        } else if ( enter && isFriend ) {
            // 已加好友直接展示筛选结果，不再重复一次远端查询和一行申请操作。
            m_showRequests = false;
        } else if ( enter || pressed ) {
            // 空输入保留为本地筛选的初始状态，避免无意义的账号请求。
            if ( m_filter.front() )
                lookup(manager);
            else
                m_focusSearch = true;
        }
    }

    /// @brief 按可用宽度组合搜索、导航和独立滚动的好友列表。
    /// @param manager 提供公开资料入口与账号操作。
    /// @warning 可见帧只测量固定数量的控件。布局变化不得引发网络读取。
    /// @details 停靠窗口统一绘制主题背景，内容区随面板宽度伸缩。
    /// 搜索与分类固定在顶部，列表滚动条只占用下方内容区。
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
            // 搜索与分段导航使用相同高度。文字放不下时把搜索移到上方独占一行。
            // 仅调整工具行高度，列表内资料和操作需要各自独立的垂直间距。
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                ImVec2{ em * 0.65F, em * 0.52F });
            // 先给分类分配接近一半的宽度，再限制上下界。
            // 搜索框含有额外的添加按钮，必须保证换行前仍有可编辑空间。
            const float tabs =
                std::clamp(inner * 0.48F, 18.0F * em, 25.0F * em);
            if ( inner >= tabs + gap + 16.0F * em ) {
                // 同行时先导航再搜索，使左侧列表起点与分类对齐。
                drawTabs(tabs);
                ImGui::SameLine();
                drawSearch(manager, inner - tabs - gap);
            } else {
                // 换行时把分类紧贴联系人，避免输入框把分类与它控制的列表分开。
                drawSearch(manager, inner);
                drawTabs(inner);
            }
            // 搜索按钮与分段使用的边距不能继承到资料页发来的申请操作。
            ImGui::PopStyleVar();

            // 申请处理、搜索结果与邀请都留在滚动区内，避免挤走固定搜索入口。
            // 两个分类各自保留滚动位置，切换到短申请列表不会沿用长好友列表的偏移。
            if ( ImGui::BeginChild(
                     m_showRequests ? "RequestsList" : "FriendsList",
                     {},
                     ImGuiChildFlags_None,
                     ImGuiWindowFlags_NoBackground) ) {
                if ( m_lookupJob.valid() )
                    ImGui::TextDisabled(
                        "%s", TR_CACHE("ui.friends.searching").data());
                if ( m_notFound )
                    ImGui::TextWrapped("%s",
                                       TR_CACHE("ui.friends.not_found").data());
                if ( hasApplicationTarget() ) drawTarget(manager);
                // 写入和刷新可能独立失败。提示根据当前宽度换行，旧列表仍然可用。
                if ( m_updateFailed )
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

    /// @brief 展示查找结果或从创作者资料选中的目标，重复申请由服务端去重。
    /// @warning 每帧只从已缓存的关系推导按钮，不重复查询。
    /// @param manager 用于显示可点击的公开身份并提交关系变更。
    void drawTarget(UIManager& manager)
    {
        // 搜索后可能已在别处处理申请，优先显示列表中同一公开标识的关系。
        const auto known =
            std::ranges::find(m_contacts, m_target.m_id, &Contact::m_id);
        // 已确认好友只通过普通列表绘制，申请区不重复显示身份或关系说明。
        const auto& item = known == m_contacts.end() ? m_target : *known;
        if ( item.m_state == "accepted" ) return;
        ImGui::PushID("FriendLookup");
        manager.drawPublicCreatorIdentity(
            item.m_id, {}, item.m_name.c_str(), ImGui::GetFrameHeight());
        // 状态与提交按钮都要给长用户名留出换行余地。
        const auto* caption    = item.m_state == "outgoing"
                                     ? TR_CACHE("ui.friends.requested").data()
                                 : item.m_state == "incoming"
                                     ? TR_CACHE("ui.friends.requests").data()
                                     : TR_CACHE("ui.friends.request").data();
        const auto& style      = ImGui::GetStyle();
        const bool  knownState = item.m_state != "none";
        const float width      = ImGui::CalcTextSize(caption).x +
                                 (knownState ? 0 : style.FramePadding.x * 2);
        const float available  = ImGui::GetContentRegionAvail().x;
        const float remaining  = ImGui::GetCursorScreenPos().x + available -
                                 ImGui::GetItemRectMax().x;
        // 资料入口有自己的点击范围，只有余量足够才把操作右对齐到同一行。
        const bool inlineAction = remaining >= width + style.ItemSpacing.x;
        if ( inlineAction ) ImGui::SameLine(0, remaining - width);
        if ( knownState ) {
            if ( inlineAction ) ImGui::AlignTextToFramePadding();
            ImGui::TextWrapped("%s", caption);
        } else {
            // 很窄的侧栏可能连整行都放不下英文按钮，仍需保留发送入口。
            const bool compact = width > available;
            ImGui::BeginDisabled(m_updateJob.valid());
            if ( FeedbackButton(compact ? ICON_MMM_PAPER_PLANE : caption,
                                { inlineAction ? width : available, 0 }) )
                updateFriend(manager, item.m_id, false);
            if ( compact && ImGui::IsItemHovered() )
                ImGui::SetTooltip("%s", caption);
            ImGui::EndDisabled();
        }
        ImGui::PopID();
    }

    /// @brief 在独立的操作列中绘制申请按钮或在线状态。
    /// @param manager 提供当前协作房间与账号绑定。
    /// @param item 与左侧公开身份同一条联系人记录。
    /// @param side 以当前正文行高确定的正方形操作尺寸。
    /// @warning 每帧只对可见单元格调用。只有用户操作才会发送网络请求。
    void drawActions(UIManager& manager, const Contact& item, float side)
    {
        // 收到的申请才允许同意与拒绝，两项动作必须绑定同一账号。
        if ( m_showRequests ) {
            // 图标按钮的宽度由行高给定，宽边距皮肤不能把字形推到裁剪区外。
            // 一次只允许一项关系写入，正在等待确认时也保留原有按钮尺寸。
            ImGui::BeginDisabled(m_updateJob.valid());
            // 应答请求只读取当前行标识，提交后在下一次列表回执中确认分组变化。
            if ( FeedbackButton(ICON_MMM_CHECK, { side, side }) )
                updateFriend(manager, item.m_id, true, true);
            if ( ImGui::IsItemHovered() )
                ImGui::SetTooltip("%s", TR_CACHE("ui.friends.accept").data());
            // 横向间距与表格计算操作列宽度使用同一个样式字段。
            ImGui::SameLine();
            if ( FeedbackButton(ICON_MMM_CLOSE, { side, side }) )
                updateFriend(manager, item.m_id, true);
            if ( ImGui::IsItemHovered() )
                ImGui::SetTooltip("%s", TR_CACHE("ui.friends.decline").data());
            ImGui::EndDisabled();
            return;
        }
        // 邀请本身表明好友在线。使用同一操作列，离线项不会出现占位按钮。
        if ( item.m_online && inviteProject(manager) ) {
            // 按译文实际字宽选择显示形式，无法完整容纳时以图标和悬浮提示替代。
            const auto* caption   = TR_CACHE("ui.friends.invite.button").data();
            const float available = ImGui::GetContentRegionAvail().x;
            const bool  iconOnly =
                available < ImGui::CalcTextSize(caption).x +
                                2 * ImGui::GetStyle().FramePadding.x;
            if ( FeedbackButton(iconOnly ? ICON_MMM_PAPER_PLANE : caption,
                                { available, side }) )
                m_invitations.send(manager, item);
            if ( iconOnly && ImGui::IsItemHovered() )
                ImGui::SetTooltip("%s", caption);
            return;
        }
        // 非协作状态只展示在线信息。列宽按两种状态的最大值确定，
        // 好友上下线时不应使姓名区域来回伸缩。
        const auto* presence = item.m_online
                                   ? TR_CACHE("ui.friends.online").data()
                                   : TR_CACHE("ui.friends.offline").data();
        // 文字基线与同一行的头像按钮对齐，无需手动移动整个表格行。
        ImGui::AlignTextToFramePadding();
        const auto tint = item.m_online ? ImGuiCol_TextLink : ImGuiCol_Text;
        // 使用主题原有的前景透明度作为上限，离线项降低强调但仍能阅读。
        auto color = ImGui::GetStyleColorVec4(tint);
        if ( !item.m_online ) color.w *= 0.55F;
        ImGui::TextColored(color, "%s", presence);
    }

    /// @brief 将每个联系人拆为可伸缩的资料列和固定的操作列。
    /// @param manager 提供公开资料和好友操作入口。
    /// @warning 可见帧只扫描一次已有快照，排序和计数都留给列表回执。
    /// @details 不同宽度只改变每行容纳的联系人数量，记录始终按行依次排列。
    /// 表格由相邻两列表示一名联系人，资料列负责消化剩余宽度，
    /// 操作列不参与姓名长度分配，避免重复刷新时按钮位置跳动。
    void drawContacts(UIManager& manager)
    {
        const float em    = ImGui::GetFontSize();
        const float width = ImGui::GetContentRegionAvail().x;
        // 表格行高与头像共用一套像素尺寸。取整避免相邻行边缘出现半像素偏差。
        const float side  = std::floor(em * 1.9F);
        const auto& style = ImGui::GetStyle();
        // 本地化可能使离线文本更宽，不能只按最常出现的状态估算列宽。
        const float status = std::max(
            ImGui::CalcTextSize(TR_CACHE("ui.friends.online").data()).x,
            ImGui::CalcTextSize(TR_CACHE("ui.friends.offline").data()).x);
        // 用两枚按钮的实际占位计算申请操作列。在线状态按较长的本地化文本预留。
        float actions =
            m_showRequests ? side * 2 + style.ItemSpacing.x : status;
        // 有本地项目时预留邀请位置，窄栏至少保留一枚图标的点击宽度。
        if ( !m_showRequests && inviteProject(manager) )
            actions = std::max(status, width < em * 18 ? side : em * 4.8F);
        // 超宽屏最多三组。以每组可用的姓名宽度为准，跨过断点时整组换列。
        const float group   = std::max(em * 19.0F, em * 14.0F + actions);
        const int   columns = std::clamp(static_cast<int>(width / group), 1, 3);
        // 紧凑宽度按比例收窄单元格留白，不从固定操作尺寸扣除。
        const float padding = std::min(em * 0.6F, width * 0.025F);
        const auto  state   = m_showRequests ? "incoming" : "accepted";
        bool        any     = false;
        // 只根据通过当前筛选的条目推进列号，隐藏项不能留下空单元格。
        for ( const auto& item : m_contacts ) {
            if ( item.m_state != state ) continue;
            // 筛选只用于已确认好友，避免遗漏新到达的申请。
            if ( !m_showRequests &&
                 item.m_name.find(m_filter.data()) == std::string::npos )
                continue;
            if ( !any ) {
                // 有命中记录才创建表格，空态保留完整的居中区域。
                // 单元格间距负责隔开相邻联系人，按钮内部的边距只负责垂直居中。
                ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,
                                    ImVec2{ padding, em * 0.5F });
                // 覆盖主题的大水平内边距，确保正方形内仍能显示完整图标。
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                    ImVec2{ em * 0.25F, (side - em) * 0.5F });
                // 表格 ID 随列数改变，禁止沿用原先列数时的宽度分配。
                ImGui::PushID(columns);
                // 水平分隔沿用主题线色，禁止持久化临时列宽，避免重新停靠后比例失效。
                any = ImGui::BeginTable("##Contacts",
                                        columns * 2,
                                        ImGuiTableFlags_BordersInnerH |
                                            ImGuiTableFlags_NoSavedSettings);
                // 表格不可见时没有对应的结束调用，仍需释放外层 ID
                // 和两项局部样式。
                if ( !any ) {
                    ImGui::PopID();
                    ImGui::PopStyleVar(2);
                    return;
                }
                // 每组资料的伸缩权重一致，末行即使不满也能和前一行对齐。
                for ( int i = 0; i < columns; ++i ) {
                    ImGui::TableSetupColumn(
                        "##Identity", ImGuiTableColumnFlags_WidthStretch, 1.0F);
                    ImGui::TableSetupColumn(
                        "##Action", ImGuiTableColumnFlags_WidthFixed, actions);
                }
            }
            // 两列始终同步推进。姓名过长时公共资料组件自行裁剪并提供完整提示。
            // 使用公开标识而非当前列索引，申请处理后后续条目移位也不会串用反馈。
            ImGui::PushID(item.m_id.c_str());
            if ( ImGui::TableNextColumn() )
                manager.drawPublicCreatorIdentity(
                    item.m_id, {}, item.m_name.c_str(), side);
            // 左侧资料被裁剪时仍需独立推进操作列，不能在上一列提前跳到下一条记录。
            if ( ImGui::TableNextColumn() ) drawActions(manager, item, side);
            ImGui::PopID();
        }
        // 表格结束后恢复上层按钮间距，避免本页临时样式泄漏到其他停靠标签。
        if ( any ) {
            ImGui::EndTable();
            ImGui::PopID();
            ImGui::PopStyleVar(2);
            // 有表格就代表至少有一条筛选命中，不再绘制空态占位。
            return;
        }
        // 查询未完成、服务错误和真正空列表互斥，避免展示相互矛盾的提示。
        if ( m_listFailed || m_presence.empty() || m_lookupJob.valid() ||
             m_notFound || hasApplicationTarget() )
            return;
        // 申请不参与好友搜索，空态也按当前分类解释。
        const auto* message = m_showRequests
                                  ? TR_CACHE("ui.friends.no_requests").data()
                                  : TR_CACHE("ui.friends.empty").data();
        const auto* icon    = m_showRequests ? ICON_MMM_INBOX : ICON_MMM_USERS;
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
    /// @brief 最近一次成功快照中的在线与已确认好友数，首个回执前为空。
    std::string m_presence;
    /// @brief 收到但尚未处理的申请数，不计入主动发出的申请。
    std::string m_pending;
    /// @brief 是否正在查看新朋友列表。
    bool m_showRequests = false;
    /// @brief 保留上一列表时提示最近一次刷新失败。
    bool m_listFailed = false;
    /// @brief 服务端尚有未加载的联系人，未命中不代表无关系。
    bool m_hasMore = true;
    /// @brief 来自资料页的公开标识，仅约束本次精确查询。
    std::string m_profileId;
    /// @brief 从资料页读取的当前用户名，不能复用历史搜索词。
    std::string m_profileName;
    /// @brief 最近一次用户名查找没有可用目标。
    bool m_notFound = false;
    /// @brief 最近一次关系更新未获确认。
    bool m_updateFailed = false;
    /// @brief 主动打开或应答后置位，由后台计时器确认接收后复位。
    bool m_refreshContacts = false;
    /// @brief 完整用户名的 UTF-8 输入上限。
    std::array<char, 129> m_filter{};
    /// @brief 当前账号最近确认的关系列表。
    std::vector<Contact> m_contacts;
    /// @brief 查找或从资料选中的目标。
    Contact m_target;
    /// @brief 正在提交的发件目标，旧回执不能修改新搜索结果。
    std::string m_sentTo;
    /// @brief 服务确认的收件申请数，搜索筛选与标签切换不改变它。
    int m_pendingCount = 0;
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

/// @brief 优先采用已登录用户的关系快照，再考虑单独查找的结果。
/// @param creatorId 公开资料对应的稳定标识，改名不改变匹配结果。
/// @return 已确认的关系或空视图。空视图只能提供中性导航入口。
/// @details 查询和列表回执相互独立，已确认的好友优先于旧的待办信息。
/// 服务端未返回完整列表时，由用户点击后执行带身份校验的查询。
/// @warning 公开资料可见时每帧调用，返回文本借用当前快照，不做网络查询。
std::string_view CreatorFriendsView::contactState(
    std::string_view creatorId) const
{
    const auto& contacts = m_impl->m_contacts;
    const auto  it = std::ranges::find(contacts, creatorId, &Contact::m_id);
    if ( it != contacts.end() ) return it->m_state;
    // 发出申请后，精确查询的目标可能先于下一次列表更新收到确认。
    if ( m_impl->m_target.m_id == creatorId ) return m_impl->m_target.m_state;
    // 未加载、读取失败、存在下页时都无法根据缺席推断关系。
    if ( m_impl->m_presence.empty() || m_impl->m_listFailed ||
         m_impl->m_hasMore )
        return {};
    return "none";
}

/// @brief 只有处理申请或重新同步关系才会改变气泡，不因查看页面消失。
/// @warning 侧栏每帧借用 UI 已发布的计数，不访问后台信箱。
int CreatorFriendsView::pendingRequests() const
{
    return m_impl->m_pendingCount;
}

/// @brief 从工作区入口聚焦好友页，来自资料的目标直接在该页确认。
/// @param creatorId 可选的公开标识，空值表示仅聚焦好友工作区。
/// @param username 资料页当前显示的用户名，只与给定标识一起使用。
/// @note 从侧栏重复进入时保留已有的搜索词和分类选择。
void CreatorFriendsView::open(std::string_view creatorId,
                              std::string_view username)
{
    m_isOpen = m_impl->m_focus = true;
    // 仅标记需要尽早刷新，由下一次界面更新统一检查网络槽。
    m_impl->m_refreshContacts = true;
    if ( !creatorId.empty() ) {
        // 从资料直接打开时撤下旧搜索提示，避免同时显示目标与“未找到”。
        m_impl->m_notFound = false;
        const auto state   = contactState(creatorId);
        // 从收件人的资料进入直接切换到申请列表，不再重复绘制一条搜索结果。
        m_impl->m_showRequests   = state == "incoming";
        m_impl->m_filter.front() = '\0';
        m_impl->m_profileId =
            m_impl->m_showRequests ? std::string{} : std::string(creatorId);
        // 保留精确查找所需的原名。输入框仅负责本地筛选，不能覆盖这一副本。
        m_impl->m_profileName = username;
        m_impl->m_target      = {};
        // 旧查找涉及另一创作者，后到回执不可覆盖资料传入的新目标。
        m_impl->m_lookupJob = {};
    }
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
    // 提醒是账号级窗口，好友页从未打开、后台停靠或已经关闭都不影响应答。
    m_impl->m_invitations.drawPopup(*manager);
    if ( !m_isOpen ) return;

    // 主 DockSpace 提交后再解析中心节点，避免先打开好友时形成独立浮窗。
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
    const bool visible =
        ImGui::Begin(TR_CACHE("ui.friends.window").data(), &m_isOpen);
    FeedbackCurrentWindowCloseButton(wasOpen, &m_isOpen);
    // 隐藏的标签仍要完成窗口配对，避免影响后续停靠窗口的绘制。
    if ( visible && m_isOpen ) m_impl->draw(*manager);
    ImGui::End();
}
}  // namespace MMM::UI
