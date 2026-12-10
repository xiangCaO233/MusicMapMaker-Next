#include "EditorActivityPanel.h"

#include "EditorActivityClock.h"

#include "EditorAccountAvatar.h"
#include "EditorAccountForm.h"

#include "config/AppConfig.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "event/ui/UISettingsTabEvent.h"
#include "network/EditorActivityClient.h"
#include "ui/UIManager.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>
#include <implot.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <deque>
#include <future>
#include <iterator>
#include <memory>
#include <string>
#include <utility>

namespace MMM::UI
{
namespace
{
/// @brief 单笔上传接受的最大跨度，与连续操作的计时阈值彼此独立。
constexpr std::int64_t MAX_UPLOAD_SECONDS = 120;
/// @brief 暂时离线期间保留已采集的区间，直到进程结束或主动停用。
/// @details 上限按区间数计，间隔较久的离散交互也不会让缓冲持续增长。
constexpr std::size_t MAX_QUEUED_INTERVALS = 512;
/// @brief 断网后降低上传频率，避免持续在后台尝试连接。
/// @details 队列积压且上一笔成功时另用短间隔补传，失败时恢复正常间隔。
constexpr double UPLOAD_INTERVAL = 15.0;

/// @brief 各终端与服务端协议使用相同名称，移动端先于宿主兼容宏判定。
/// @return 服务端分组使用的固定拼写，用户界面语言不会改变它。
constexpr const char* platform()
{
    // iOS 同时满足 Apple 宏；若优先走桌面分支，服务端会把移动时长并到 macOS。
#if defined(MMM_IOS)
    return "iOS";
#elif defined(__ANDROID__)
    return "Android";
#elif defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#else
    return "Linux";
#endif
}

/// @brief 生成本地周一至次周周一的 UTC 界线，独立转换每天的夏令时。
/// @return 八个 Unix 时间戳描述七个半开日区间，本地时间转换失败时返回零值数组。
/// @details 服务端存储统一时间基准，同一账户仍可按查看设备所在时区显示周报。
std::array<std::int64_t, 8> localWeek()
{
    const auto now = std::time(nullptr);
    std::tm    local{};
    // 使用调用方缓冲，避免传统 localtime 的静态内容被进程中的其他线程覆盖。
    // 两个平台接口的失败约定不同，统一向上层返回不可构造的边界。
#if defined(_WIN32)
    if ( ::localtime_s(&local, &now) != 0 ) return {};
#else
    if ( !::localtime_r(&now, &local) ) return {};
#endif
    // tm_wday 以周日为零，偏移后才能使周一对应第一个查询区间。
    const int sinceMonday = (local.tm_wday + 6) % 7;
    // 周首日和次周首日都在同一份本地时间快照上计算，循环期间跨日也不会改变所选周。
    std::array<std::int64_t, 8> days{};
    for ( std::size_t i = 0; i < days.size(); ++i ) {
        // mktime 归一化跨月日号；每一天重新判定是否处于夏令时。
        auto day    = local;
        day.tm_hour = day.tm_min = day.tm_sec = 0;
        day.tm_mday += static_cast<int>(i) - sinceMonday;
        // 从当天快照复制出的夏令时标志未必适用于目标日。
        // 逐日转换本地午夜涵盖 23 或 25 小时的切换日，不能简单对 UTC 秒加
        // 86400。
        day.tm_isdst = -1;
        days[i]      = static_cast<std::int64_t>(std::mktime(&day));
    }
    return days;
}

/// @brief 从应答对象提取文本字段。
/// @param reply 本次网络任务交付的 JSON。
/// @param key 协议定义的文本字段名。
/// @return 字段的独立副本，缺失或类型不符时返回空字符串。
std::string stringField(const nlohmann::json& reply, const char* key)
{
    // 请求完成后源文档会被释放，保存的验证码挑战和会话需要持有自己的文本。
    const auto it = reply.find(key);
    return it != reply.end() && it->is_string() ? it->get<std::string>() : "";
}

/// @brief 解析周视图允许的时长范围，拒绝无穷和异常数值。
/// @param value 服务端提供的秒数，日均允许包含小数。
/// @return 可安全绘制的时长，非法字段按零时长显示。
double seconds(const nlohmann::json& value)
{
    if ( !value.is_number() ) return 0.0;
    // 上界按七个最长的当地日估算，使夏令时切换仍能正常显示。
    // 限幅也保证秒向整数时、分转换和图表轴计算保持在可表示范围。
    const auto number = value.get<double>();
    return std::isfinite(number) && number >= 0.0 && number <= 7.0 * 25 * 3600
               ? number
               : 0.0;
}

/// @brief 渲染周报总览；一天的显示单位为小时，累计值按秒保存。
/// @param week 最近成功读取的服务端报告，日数组顺序对应查询边界。
/// @param chinese 是否使用简体中文的界面标签。
/// @warning 仅在统计窗口展开时调用；只访问内存内的最近一份周报告。
void drawWeek(const nlohmann::json& week, bool chinese)
{
    // 日数组是周图横轴与峰值索引的共同基础。
    // 协议结构不完整时整段跳过，避免以七个零伪装成已确认的空周。
    const auto days = week.find("days");
    if ( days == week.end() || !days->is_array() || days->size() != 7 ) return;
    const std::array<const char*, 7> labels =
        chinese ? std::array{ "周一", "周二", "周三", "周四",
                              "周五", "周六", "周日" }
                : std::array{ "Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun" };
    // 用显式类别刻度替代 Unix 时间刻度，使夏令时切换日与常规日显示等宽。
    const std::array      ticks{ 0.0, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0 };
    std::array<double, 7> hours{};
    // 固定七格数组与本地星期标签一一对应；缺失的有效时长不改变某天的位置。
    for ( std::size_t day = 0; day < hours.size(); ++day ) {
        hours[day] = seconds((*days)[day]) / 3600.0;
    }
    // 总计与日均沿用服务端口径，避免由图中已换算、已舍入的显示值再推导。
    // 服务端按整周七天求日均，本周尚未发生的日期仍属于这七天。
    ImGui::Text(
        chinese ? "本周 %.2f 小时 · 日均 %.2f 小时"
                : "This week %.2f h · %.2f h daily average",
        seconds(week.value("totalSeconds", nlohmann::json{})) / 3600.0,
        seconds(week.value("dailyAverageSeconds", nlohmann::json{})) / 3600.0);
    // 服务端在全零时返回 -1，并负责多个日期并列时的选择。
    // 先检查类型、符号和范围，再转成数组下标，以免无效值回绕到无符号范围。
    const auto peak = week.find("mostActiveDay");
    if ( peak != week.end() && peak->is_number_integer() && *peak >= 0 &&
         *peak < 7 ) {
        const auto index = peak->get<std::size_t>();
        ImGui::Text(
            chinese ? "最活跃日 %s · %.2f 小时" : "Most active %s · %.2f h",
            labels[index],
            hours[index]);
    }
    if ( ImPlot::BeginPlot("##EditorActivityWeek",
                           ImVec2(-1.0F, 190.0F),
                           ImPlotFlags_NoLegend | ImPlotFlags_NoInputs) ) {
        // 固定横轴范围，零时长日仍占有一格，首尾柱也保留半个柱宽。
        // 纵轴从零起、保留极小范围，空周也不会形成退化坐标系。
        ImPlot::SetupAxis(ImAxis_X1, nullptr, ImPlotAxisFlags_NoGridLines);
        ImPlot::SetupAxis(ImAxis_Y1, chinese ? "小时" : "Hours");
        ImPlot::SetupAxisTicks(ImAxis_X1, ticks.data(), 7, labels.data());
        ImPlot::SetupAxisLimits(ImAxis_X1, -0.6, 6.6, ImPlotCond_Always);
        // 按实测峰值自适应纵轴，短时写谱与整周长时间写谱都能看清比例。
        const auto max = *std::ranges::max_element(hours);
        ImPlot::SetupAxisLimits(
            ImAxis_Y1, 0.0, std::max(0.25, max * 1.15), ImPlotCond_Always);
        ImPlot::PlotBars(
            "##Hours", hours.data(), static_cast<int>(hours.size()));
        ImPlot::EndPlot();
    }

    // 同时写谱的不同设备在各自平台列分别显示，周总计已经由服务端去重。
    const auto platforms = week.find("platformSeconds");
    // 平台汇总为可独立缺省的节。旧响应缺少该节时已经绘制的周图仍保留。
    if ( platforms == week.end() || !platforms->is_object() ) return;
    ImGui::SeparatorText(chinese ? "平台时长" : "Time by platform");
    if ( ImGui::BeginTable(
             "##EditorActivityPlatforms",
             2,
             ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchSame) ) {
        // 以固定平台顺序绘制，用户不会因本周没有使用某个平台而丢失对应行。
        // 平台行以时、分、秒呈现，短时活动不因周图的小时精度而变成零。
        for ( const auto* os :
              { "Windows", "Linux", "macOS", "Android", "iOS" } ) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(os);
            ImGui::TableSetColumnIndex(1);
            const auto value = seconds(platforms->value(os, nlohmann::json{}));
            ImGui::Text(
                chinese ? "%d 小时 %02d 分 %02d 秒" : "%d h %02d m %02d s",
                static_cast<int>(value / 3600),
                static_cast<int>(value / 60) % 60,
                static_cast<int>(value) % 60);
        }
        ImGui::EndTable();
    }
    // 首次活动时间存在时才有里程碑；它不要求本周数组内也有记录。
    // 历史平台数按协议支持的平台数校验，避免显示与可用平台矛盾的计数。
    const auto milestones = week.find("milestones");
    if ( milestones != week.end() && milestones->is_object() &&
         milestones->value("firstActiveAt", nlohmann::json{})
             .is_number_integer() ) {
        ImGui::SeparatorText(chinese ? "写谱里程碑" : "Charting milestones");
        ImGui::TextUnformatted(chinese ? "已记录首次写谱"
                                       : "First charting activity recorded");
        // 首次日期可与使用平台数独立绘制，计数缺失不影响首次活动提示。
        const auto used = milestones->value("platformCount", nlohmann::json{});
        if ( used.is_number_integer() && used >= 1 && used <= 5 ) {
            ImGui::Text(
                chinese ? "累计使用 %d 个平台" : "Charted on %d platform(s)",
                used.get<int>());
        }
    }
}

/// @brief 仅显示与用户操作相关的失败原因，不把传输报文或邮箱回显到界面。
/// @param error 服务端协议或本地传输返回的机器可读原因。
/// @param chinese 是否使用简体中文。
/// @return 静态本地化提示，可由 ImGui 直接读取。
const char* errorText(std::string_view error, bool chinese)
{
    // 只列出可以指导表单修正、重试或重新登录的错误。
    // 无法识别的原因统一提示服务不可用，避免暴露底层网络诊断和输入内容。
    if ( error == "invalid_code" )
        return chinese ? "验证码无效或已过期。" : "Invalid or expired code.";
    if ( error == "mail_rate_limited" )
        return chinese ? "邮件请求过于频繁。" : "Too many email requests.";
    if ( error == "account_unavailable" )
        return chinese ? "创作者名称或邮箱不可用，请检查或登录。"
                       : "Creator name or email unavailable.";
    if ( error == "invalid_account" )
        return chinese ? "请检查创作者名称和邮箱格式。"
                       : "Check the creator name and email format.";
    // 密码和头像分别走认证与资料更新流程，失败时提示应修正的具体字段。
    if ( error == "invalid_password" )
        return chinese ? "密码至少需要 4 个字符。"
                       : "Use at least 4 characters.";
    if ( error == "invalid_credentials" )
        return chinese ? "创作者名称或密码不正确。"
                       : "Incorrect creator name or password.";
    if ( error == "login_rate_limited" )
        return chinese ? "登录尝试过多，请稍后重试。"
                       : "Too many attempts. Please try again later.";
    if ( error == "invalid_avatar_file" )
        return chinese ? "无法读取头像。请选择 2048 × 2048 像素以内的 PNG 或 "
                         "JPEG，且文件不超过 40 MiB。"
                       : "Choose a PNG or JPEG within 2048 × 2048 pixels and "
                         "40 MiB.";
    if ( error == "invalid_avatar" )
        return chinese ? "服务器无法保存这张头像。"
                       : "The server could not save this avatar.";
    if ( error == "tls_required" )
        return chinese ? "账户服务需要加密连接。"
                       : "The account service requires a secure connection.";
    if ( error == "delivery_failed" )
        return chinese ? "服务端邮件投递失败。"
                       : "The server could not deliver the email.";
    if ( error == "unauthorized" )
        return chinese ? "登录已过期，请重新登录。"
                       : "Your session expired. Sign in again.";
    return chinese ? "服务暂不可用，请稍后再试。"
                   : "Service unavailable. Try again later.";
}
}  // namespace

/// @brief 将 UI 状态、在途网络任务及尚未确认的短区间绑定到当前账户服务。
/// @details 前台编辑入口在确认输入后只产生帧标记。
/// UI 帧结算两次操作之间已经发生的时间，账号处理与上传不参与判定。
/// 跨窗口编辑仍沿用同一账号锚点，是否连续由操作时间决定。
/// 没有操作的帧只处理已入队记录，避免把空闲尾部自动算入报告。
/// 网络任务持有独立的请求副本，任务线程不读写本对象。
/// @note 窗口可以关闭后继续记录；统计授权和登录状态均限于本次应用进程。
class EditorActivityPanel::Impl
{
public:
    /// @brief 当前独占的请求用途，回复根据此值更新 UI 或出队。
    /// @details 与唯一 future 一同由 UI 线程更新。完成前不能以另一种操作覆盖。
    /// @note 统计上传是唯一有重试时间表的操作，登录和头像更新只响应显式请求。
    enum class Operation {
        Challenge,
        Authenticate,
        /// @brief 处理重置确认，成功后只返回登录页。
        PasswordReset,
        Profile,
        Avatar,
        Week,
        Upload,
        Logout
    };

    /// @brief 只在已确认的写谱操作后创建上传区间。
    /// @details 用一对单调和墙钟时刻分离阈值判断与日期归档。
    /// 已确认的区间再进入上传队列，上传成功与否不反向影响活动时钟。
    /// @warning UI 操作帧调用，不访问会话锁或网络。
    void observe()
    {
        const auto now = EditorActivityClock::Clock::now();
        const auto utc =
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        const auto interval = m_activityClock.observe(now, utc);
        // 亚秒操作即使没有可上传的端点，计时器也已推进相邻间隔的锚点。
        // 超时后首次恢复编辑也没有区间，避免生成孤立的一秒。
        if ( !interval ) return;

        // 队首在途时已冻结请求端点，最多只能延长尚未提交的队尾。
        // 如果队首同时也是队尾，新区间必须排在它之后。
        // 请求失败会重试冻结区间，故不能提前扩大它的结束时间。
        if ( !m_intervals.empty() &&
             !(m_intervals.size() == 1 && m_job.valid() &&
               m_operation == Operation::Upload) ) {
            auto& tail = m_intervals.back();
            // 只拼接相邻或相交的区间。空闲产生的缺口必须保留，即使可用空间足够。
            // 120 秒是既有协议的单条请求跨度上限，独立于 45 秒操作阈值。
            // 墙钟回拨恢复后，新段也可能出现在队尾之前，此时应各自补传。
            if ( interval->m_start >= tail.m_start &&
                 interval->m_start <= tail.m_end &&
                 interval->m_end - tail.m_start <= MAX_UPLOAD_SECONDS ) {
                tail.m_end = std::max(tail.m_end, interval->m_end);
                return;
            }
        }
        // 队列满也不保留未上传的锚点差值；下一次操作只结算自己的相邻间隔。
        // 容量检查排在合并之后，避免连续区间本可以复用队尾却被丢弃。
        // 满额告警保持可见；后续有空位只记录新的两次操作，不补算旧缺口。
        if ( m_intervals.size() < MAX_QUEUED_INTERVALS )
            m_intervals.push_back(*interval);
        else
            m_bufferFull = true;
    }

    /// @brief 提交串行请求，仅值捕获服务器快照、请求和会话凭据。
    /// @param operation 供 UI 线程识别应答用途的类型。
    /// @param request 单次请求的协议字段，提交时加入本次会话凭据。
    /// @note 已有任务时保持旧任务及其用途，调用方在下一次空闲时重新调度。
    void send(Operation operation, nlohmann::json request)
    {
        // UI
        // 操作、定时刷新与补传都经这一入口，保证客户端任一时刻只有一个在途请求。
        if ( m_job.valid() ) return;
        if ( !m_token.empty() ) request["token"] = m_token;
        // 地址、端口、TLS 选择和凭据在任务创建时一起冻结。
        // Lambda 不捕获 this，关闭面板或更改配置均不改变已提交请求。
        m_operation = operation;
        m_job       = std::async(
            std::launch::async,
            [server = m_server, request = std::move(request)]() mutable {
                return Network::requestEditorActivity(server.address,
                                                      server.signalingPort,
                                                      server.useTls,
                                                      std::move(request));
            });
    }

    /// @brief 按当前日历边界查询服务端周报。
    /// @pre 由已登录路径调用，服务端仍会校验凭据和日界线。
    void refresh()
    {
        // 每次查询重新计算本地周，保持跨过午夜或系统更改时区后的刷新正确。
        // 请求给出日界线，分日去重仍由服务端完成。客户端无须拉取明细活动。
        send(Operation::Week,
             { { "type", "activity_week" }, { "dayBoundaries", localWeek() } });
    }

    /// @brief 清除凭据及其未发送的本地队列，避免跨账户归属。
    /// @note
    /// 在用户退出或服务端明确返回未授权后调用，两者都应要求重新同意采样。
    void clearSession()
    {
        // 登录身份只覆盖运行时默认署名，离线设置值始终由 AppConfig 保存。
        if ( !m_profileName.empty() )
            Config::AppConfig::instance().setAccountCreator({});
        // 清除的内容只属于当前账户，未保存的上传不能留到下一次登录。
        m_profileName.clear();
        m_profileEmail.clear();
        m_avatarPath.clear();
        m_hasAvatar = false;
        static_cast<void>(m_avatar.receive({}));
        // 原生选择可能迟于网络退出完成，代次阻止旧文件流入新账户。
        ++m_sessionGeneration;
        // 关闭账户后恢复默认登录页面，并擦除密码和验证码输入。
        m_form.reset();
        m_challenge.clear();
        m_passwordResetCompleted = false;
        // 待传记录对本会话有效；即使之后以同一邮箱登录，也不能转交旧会话的队列。
        m_token.clear();
        m_discardInFlight = false;
        m_track           = false;
        m_intervals.clear();
        // 重置活动时钟与报告，重新登录后不会显示旧账户数据或延续其计时。
        m_activityClock.reset();
        m_report     = {};
        m_bufferFull = false;
    }

    /// @brief 消费已完成的网络结果；错误上传保留队首供重试。
    /// @param reply 已完成任务移交的应答，在 UI 线程解析和接纳。
    /// @param now 当前 ImGui 单调时间，用于设置重试或重新查询的截止点。
    /// @pre 当前 future 已 get，首次验证成功时可立即发起资料请求。
    void accept(nlohmann::json reply, double now)
    {
        m_error = stringField(reply, "error");
        // 未授权优先终止会话，避免在上传失败分支继续保留已失效凭据的工作。
        if ( m_error == "unauthorized" ) clearSession();
        if ( m_operation == Operation::Upload && m_discardInFlight ) {
            // 已发出的请求可以收到成功应答；停用后的失败一律不再补传。
            // 停用后可能又开始采集，丢弃的是仍被保留的旧队首，其后的新授权区间保持不变。
            if ( !m_intervals.empty() ) m_intervals.pop_front();
            m_discardInFlight = false;
            m_uploadAt        = now;
            m_refreshAt       = now;
            return;
        }
        if ( !m_error.empty() ) {
            if ( m_operation == Operation::Upload ) {
                // 明确拒绝的过期区间不会在重试时变为有效，移除后才能恢复补传。
                // 其他失败保留原始端点，服务端按并集处理可能重复抵达的同一段。
                if ( m_error == "invalid_interval" && !m_intervals.empty() )
                    m_intervals.pop_front();
                m_uploadAt = now + UPLOAD_INTERVAL;
            }
            // 周报刷新失败不覆盖上次成功报告。推迟自动重试，避免失败时逐帧连接。
            if ( m_operation == Operation::Week ) m_refreshAt = now + 60.0;
            return;
        }
        switch ( m_operation ) {
        case Operation::Challenge:
            // 保存服务端挑战后才进入验证码阶段。旧输入可能属于前一封邮件。
            m_challenge = stringField(reply, "challenge");
            m_form.noteCodeSent(!m_challenge.empty());
            break;
        case Operation::PasswordReset: {
            // 找回应答只确认密码更新。会话和默认署名必须等用户正常登录后才发布。
            // 只采用服务端根据已验证邮箱返回的名称，不从编辑中的表单推断。
            // 缺少标识或用户名时保留原页，使未知响应无法启用账号会话。
            const auto username = stringField(reply, "username");
            if ( reply.value("passwordReset", nlohmann::json{}) != true ||
                 username.empty() ) {
                m_error = "invalid_response";
                break;
            }
            m_form.reset(username);
            m_challenge.clear();
            m_passwordResetCompleted = true;
            break;
        }
        case Operation::Authenticate:
            // 只采用服务端在验证密码或邮件后返回的规范用户名，不以表单文本署名。
            // 新会话的统计主动关闭，在资料到齐前使用已确认的规范用户名。
            // 无法取得用户名的应答不具备发布 Creator 的前置条件。
            m_token       = stringField(reply, "token");
            m_profileName = stringField(reply, "username");
            if ( m_token.empty() || m_profileName.empty() ) {
                clearSession();
                m_error = "invalid_response";
                break;
            }
            ++m_sessionGeneration;
            Config::AppConfig::instance().setAccountCreator(m_profileName);
            m_form.reset();
            m_challenge.clear();
            // 首次资料请求借用同一专用会话，对旧服务器的周报调用顺序没有影响。
            // 头像资料失败时仍可以上传替换；统计是否启动仍由用户决定。
            // 资料从此只在登录或主动更新时读取，不给编辑器运行增加轮询。
            send(Operation::Profile, { { "type", "profile" } });
            break;
        case Operation::Profile:
        case Operation::Avatar: {
            // 服务端只给当前会话返回自己的资料。保持与已发布的署名相同，
            // 防止不一致响应把别的账号头像覆盖到当前用户。
            if ( stringField(reply, "username") != m_profileName ) {
                m_error = "invalid_response";
                break;
            }
            // 邮箱只供当前用户查看。服务端允许空头像，解码端在准备阶段清理旧资源。
            // 签名状态不依赖头像文件格式或 GPU 是否成功创建预览。
            m_profileEmail    = stringField(reply, "email");
            const auto avatar = stringField(reply, "avatarBase64");
            if ( m_avatar.receive(avatar) )
                m_hasAvatar = !avatar.empty();
            else
                m_error = "invalid_avatar";
            break;
        }
        case Operation::Week:
            // 用同一次应答更新各项指标，避免新周时长与旧周平台数混合显示。
            m_report    = std::move(reply);
            m_refreshAt = now + 60.0;
            break;
        case Operation::Upload:
            // 空错误码不足以证明区间已入库，只有记录确认可以推进队首。
            if ( reply.value("recorded", nlohmann::json{}) != true ) {
                m_error    = "invalid_response";
                m_uploadAt = now + UPLOAD_INTERVAL;
                break;
            }
            // 已确认的数据尽快反映在当前报告；积压补传采用短间隔，让报告仍有机会刷新。
            m_refreshAt = std::min(m_refreshAt, now + 2.0);
            if ( !m_intervals.empty() ) m_intervals.pop_front();
            // 队列清空后回到普通节流，持续前台输入也不必在每一帧发包。
            m_uploadAt = now + (m_intervals.empty() ? UPLOAD_INTERVAL : 0.2);
            break;
        case Operation::Logout: break;  // 本地状态随用户操作立即清理。
        }
    }

    /// @brief 只在 UI 帧接管完成的 future，每轮至多提交一个区间。
    /// @details 即使窗口关闭也推进上传，自动查询报告只在窗口开启时执行。
    /// @note 本轮可以没有活动输入；已经确认的时段仍按正常节流补传。
    /// 此处既不读活动时钟，也不会将定时唤醒作为连续性的依据。
    /// @warning 热路径不等待网络；工作线程不会访问画布和 UI 表单。
    void tick()
    {
        // 请求调度使用 ImGui 时间，和记录上传所需的 UTC 端点互不依赖。
        const auto now = ImGui::GetTime();
        // 零时限探测避免在渲染线程等待网络，准备完成的任务应先释放槽位再调度。
        if ( m_job.valid() && m_job.wait_for(std::chrono::seconds{ 0 }) ==
                                  std::future_status::ready ) {
            accept(m_job.get(), now);
        }
        // 头像是用户主动操作，先于循环上传和自动周报获取可用的请求槽。
        if ( !m_job.valid() && !m_avatarPath.empty() && !m_token.empty() )
            uploadSelectedAvatar();
        // 队首保持到明确应答才移除。这里只复制时间和平台，谱面标识与修订不参与传输。
        // 请求使用队首的端点副本，网络线程不会借用可变队列。
        // 拖动期间仍按上传节流处理，操作帧数不等于请求数。
        if ( m_track && !m_token.empty() && !m_job.valid() &&
             !m_intervals.empty() && now >= m_uploadAt ) {
            const auto interval = m_intervals.front();
            send(Operation::Upload,
                 { { "type", "record_activity" },
                   { "platform", platform() },
                   { "start", interval.m_start },
                   { "end", interval.m_end } });
        }
        // 提交上传会占用共同任务槽。本帧已有上传时，周报可在以后的空闲帧查询。
        if ( m_open && !m_token.empty() && !m_job.valid() &&
             now >= m_refreshAt ) {
            refresh();
        }
    }

    /// @brief 为首次登录或发码冻结服务器设置；非加密连接仅用于本机回归。
    /// @details 初次认证捕获目的地；当前设置的后续变更不会转发已有挑战或会话。
    /// @return 已选目的地允许进行本次账户操作时为真。
    /// @warning 仅出现在显式按钮操作，不会在空闲帧刷新网络地址。
    bool prepareAccountRequest()
    {
        m_server         = Config::AppConfig::instance()
                               .getEditorSettings()
                               .collaborationServer;
        const auto& host = m_server.address;
        // 本机调试仍可用回环端口。任何远程密码或邮箱请求必须由 TLS 保护。
        if ( !m_server.useTls && host != "127.0.0.1" && host != "::1" &&
             host != "localhost" ) {
            m_error = "tls_required";
            return false;
        }
        m_error.clear();
        return true;
    }

    /// @brief 启动当前表单对应的发码流程，后续验证沿用同一个服务器地址。
    /// @details 密码与验证码一同提交，不进入发邮件的请求。
    /// 新账号不用先创建未验证身份，挑战由服务端绑定到当前用户名和邮箱。
    void sendChallenge()
    {
        // 有待兑换的挑战时重发不能改变认证目的地；切换页面后可以重新选择。
        // 登录、注册和找回页面互换时会丢弃前一个挑战。
        // 同页发送的新请求保留已选地址，不把挑战传给中途更改的服务器。
        if ( m_challenge.empty() && !prepareAccountRequest() ) return;
        if ( m_form.page() == EditorAccountForm::Page::ResetPassword ) {
            send(Operation::Challenge,
                 { { "type", "reset_password" }, { "email", m_form.email() } });
            return;
        }
        send(Operation::Challenge,
             { { "type", "register" },
               { "username", m_form.username() },
               { "email", m_form.email() },
               { "passwordRequired", true } });
    }

    /// @brief 选择头像并提交后台读取。系统选择器回调在 UI 线程交付。
    /// @warning 只响应点选操作，编码和上传均在同一个后台任务完成。
    /// @details 回调只交付选中的路径，无论文件大小都不在 UI 线程执行解码。
    /// 已有图片保留到持久化成功；选择取消不改变已确认图片。
    /// 资源转换与网络都复用同一个任务槽，避免覆盖有效应答。
    void chooseAvatar()
    {
        // 过滤器同时供桌面和移动原生选择器使用，静态存储保证异步回调期间指针有效。
        static constexpr nfdu8filteritem_t FILTERS[] = { { "PNG / JPEG",
                                                           "png,jpg,jpeg" } };
        m_choosingAvatar                             = true;
        // 旧窗口关闭或下一位用户登录后，迟到的选择结果不得进入新会话。
        NativeFileDialog::openFileAsync(
            FILTERS,
            1,
            nullptr,
            [this,
             lifetime   = std::weak_ptr<const bool>(m_pickerLifetime),
             generation = m_sessionGeneration](nfdresult_t        result,
                                               const std::string& path) {
                // 选择回调和视图销毁由 UI 帧串行调度，先验证存活再解引用 this。
                if ( lifetime.expired() ) return;
                m_choosingAvatar = false;
                if ( generation != m_sessionGeneration ) return;
                if ( result == NFD_OKAY ) {
                    m_avatarPath = path;
                } else if ( result == NFD_ERROR ) {
                    m_error = "invalid_avatar_file";
                }
            });
    }

    /// @brief 让读取、转码和上传共享在途请求槽，阻止报告并发覆盖操作结果。
    /// @pre 当前有有效会话且任务槽空闲；选中结果已检查原会话代次。
    /// @note 当前返回只接受一个结果，失败要由用户再次选择。
    /// @details 背景任务拥有独立凭据、目的地和本地路径，允许设置视图关闭。
    /// 编码与请求共享一次工作，不保存可回传路径或图片原始内容。
    void uploadSelectedAvatar()
    {
        auto path = Config::utf8ToPath(std::exchange(m_avatarPath, {}));
        m_error.clear();
        m_operation = Operation::Avatar;
        m_job       = std::async(
            std::launch::async,
            [server = m_server, token = m_token, path = std::move(path)]() {
                // 只发送经裁切与重新编码的头像，原图文件名及其私有元数据不进入请求。
                // 编码失败预先返回统一错误，不消耗账户服务器的上传预算。
                auto encoded = EditorAccountAvatar::encodeFile(path);
                if ( encoded.empty() )
                    return nlohmann::json{ { "error", "invalid_avatar_file" } };
                return Network::requestEditorActivity(
                    server.address,
                    server.signalingPort,
                    server.useTls,
                    { { "type", "set_avatar" },
                      { "token", token },
                      { "avatarBase64", std::move(encoded) } });
            });
    }

    /// @brief 立即退出本地会话，并在后台吊销原令牌。
    /// @details
    /// 离线退出仍恢复本地默认署名。网络任务已经独立持有这次要吊销的令牌。
    void logout()
    {
        // 任务开始时复制会话。设备断网后依然能退回本地用户配置，不依赖吊销完成。
        send(Operation::Logout, { { "type", "logout" } });
        clearSession();
    }

    /// @brief 绘制账号设置并将唯一按钮意图转换为协议请求。
    /// @warning 每帧仅绘制视图。得到操作才安排后台任务或打开选择器。
    /// @param zh 界面区域使用简体中文时为真。
    /// @details
    /// 网络应答在帧末处理。这里只把动作转成独立请求，不观察后台中的半成品。
    /// 单独保留表单，避免窗口变化覆盖写谱的测量边界。
    void drawAccount(bool zh)
    {
        // 选择文件也暂时禁用账户动作，防止相同账户同时报出两次用户准备请求。
        using Action    = EditorAccountForm::Action;
        const bool busy = m_job.valid() || m_choosingAvatar;
        // 进度与错误共用卡片内的状态行。网络执行时显示当前动作，结束后再显示结果。
        const char* status = nullptr;
        if ( busy )
            status = zh ? "正在处理…" : "Working…";
        else if ( !m_error.empty() )
            status = errorText(m_error, zh);
        // 错误和在途状态优先；成功提示仅在等待用户以新密码登录时可见。
        else if ( m_passwordResetCompleted )
            status = TR_CACHE("ui.creator.reset.completed").data();
        const auto action =
            m_form.draw(zh,
                        busy,
                        { m_profileName, m_profileEmail, m_hasAvatar },
                        m_avatar,
                        status);
        switch ( action ) {
        // 页面切换不向服务器撤销邮件，旧挑战仅依赖原过期和限流规则。
        case Action::ChangedPage:
            m_challenge.clear();
            m_error.clear();
            m_passwordResetCompleted = false;
            break;
        case Action::RequestCode:
            // 成功应答才替换前一个挑战，冷却时短码仍可使用。
            sendChallenge();
            break;
        // 正常密码登录只需要用户名和密码，不会提交之前用于注册的邮箱。
        // 首次认证重新读取地址，提交后的账号数据和网络配置才绑定起来。
        case Action::Login:
            // 正常登录从空认证状态开始，成功后才接管运行时默认署名。
            m_passwordResetCompleted = false;
            if ( prepareAccountRequest() )
                send(Operation::Authenticate,
                     { { "type", "login" },
                       { "username", m_form.username() },
                       { "password", m_form.password() } });
            break;
        case Action::Verify: {
            // 确认密码不离开表单；只有经过本地比对的第一个输入进入请求。
            // 两种用途分别兑换。重置成功后回到登录表单，不取得账户会话。
            const bool recovering =
                m_form.page() == EditorAccountForm::Page::ResetPassword;
            m_error.clear();
            send(
                recovering ? Operation::PasswordReset : Operation::Authenticate,
                { { "type", recovering ? "verify_password_reset" : "verify" },
                  { "challenge", m_challenge },
                  { "code", m_form.code() },
                  { "password", m_form.password() } });
            break;
        }
        case Action::ChooseAvatar: chooseAvatar(); break;
        // 持久化空头像由同一端点授权。清除后的呈现依赖服务器成功回包。
        case Action::RemoveAvatar:
            m_error.clear();
            send(Operation::Avatar,
                 { { "type", "set_avatar" }, { "avatarBase64", "" } });
            break;
        case Action::Logout: logout(); break;
        case Action::None: break;
        }
    }

    /// @brief 渲染独立周报窗口，打开、关闭不切换编辑标签。
    /// @details 表单状态由认证结果驱动，按钮仅派发请求；网络响应在 tick 接收。
    /// @warning 仅在窗口可见时绘制和排版，不直接执行请求或访问磁盘。
    /// @param manager 供未登录提示打开同一设置窗口，避免额外登录表单。
    /// 统计窗口可独立关闭，窗口可见时才定时查询周报。
    void draw(UIManager& manager)
    {
        // 可见性不等于采样授权。关闭窗口只省去绘制，队列和会话仍由帧末推进。
        if ( !m_open ) return;
        const bool zh =
            Config::AppConfig::instance().getEditorSettings().language ==
            "zh_cn";
        // 紧凑屏幕预留安全边距，完整平台表在窗口内滚动。
        const auto size = ImGui::GetMainViewport()->WorkSize;
        const auto scale =
            Config::AppConfig::instance().getWindowContentScale();
        const auto width =
            std::max(1.0F, std::min(580.0F * scale, size.x - 16.0F));
        const auto height =
            std::max(1.0F, std::min(540.0F * scale, size.y - 16.0F));
        // 初始大小取主视口的可用面积，随后保留用户调整过的 ImGui 布局。
        // 隐藏标识使中英文界面共用一个窗口状态。
        ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_FirstUseEver);
        if ( ImGui::Begin(zh ? "写谱统计###EditorActivity"
                             : "Charting activity###EditorActivity",
                          &m_open,
                          ImGuiWindowFlags_NoDocking) ) {
            if ( m_token.empty() ) {
                // 与设置分类共用创作者用语；本地化文本不参与路由身份判断。
                if ( FeedbackButton(
                         TR_CACHE("ui.creator.open_settings").data()) )
                    // 认证入口始终从账户设置处理；不会再走独立统计登录状态。
                    manager.openSettingsWindow(Event::SettingsTab::Account);
            } else {
                // 用户随时可以停止采样，即使某条已提交记录仍在等待确认。
                if ( ImGui::Checkbox(
                         zh ? "记录写谱时长" : "Track charting time",
                         &m_track) &&
                     !m_track ) {
                    // 再次开启时从首次新活动起算，不把已停用期间夹在两个采样点之间。
                    m_activityClock.reset();
                    // 保留队首直到应答，以便重开统计后不会将旧应答用于新队首。
                    if ( m_job.valid() && m_operation == Operation::Upload &&
                         !m_intervals.empty() ) {
                        // 已送出的请求不能撤回，保留它的标记但丢弃尚未发送的后续活动。
                        // 其返回错误时也不再补传。
                        m_intervals.erase(std::next(m_intervals.begin()),
                                          m_intervals.end());
                        m_discardInFlight = true;
                    } else {
                        // 没有等待确认的上传时也不需要保留队首，立即放弃全部离线区间。
                        m_intervals.clear();
                    }
                    m_bufferFull = false;
                }
                // 授权范围仅含已确认的时段与平台。
                ImGui::TextWrapped(
                    "%s",
                    zh ? "同步时段和平台。谱面内容与项目路径保留在本机。"
                       : "Syncs active intervals and platform. Chart contents "
                         "and paths stay local.");
                // 提示报告使用哪种相邻操作间隔，开关本身不会生成统计。
                ImGui::TextWrapped("%s",
                                   zh ? "只累计间隔不超过 45 秒的相邻编辑操作。"
                                      : "Counts time between editing actions "
                                        "up to 45 seconds apart.");
                // 刷新和登出都复用任务槽；它们等待现有上传完成，停用采样仍可立即操作。
                ImGui::BeginDisabled(m_job.valid());
                if ( FeedbackButton(zh ? "刷新本周" : "Refresh week") )
                    refresh();
                ImGui::SameLine();
                if ( FeedbackButton(zh ? "退出登录" : "Sign out") ) {
                    logout();
                }
                ImGui::EndDisabled();
            }
            // 请求和离线缓存分别反馈，便于辨别暂时等待与已有统计无法补齐。
            if ( m_job.valid() )
                ImGui::TextDisabled("%s",
                                    zh ? "连接服务器…" : "Contacting server…");
            if ( !m_error.empty() )
                ImGui::TextWrapped("%s", errorText(m_error, zh));
            if ( m_bufferFull )
                ImGui::TextWrapped("%s",
                                   zh ? "离线缓存已满，部分时长无法记录。"
                                      : "Offline buffer full. Some time could "
                                        "not be recorded.");
            // 无会话或报告还没成功返回时不绘图，借此区分未加载和确实没有活动。
            if ( !m_token.empty() && m_report.is_object() )
                drawWeek(m_report, zh);
        }
        // 即便窗口被折叠、Begin 未返回可绘制内容，也必须成对结束 ImGui 窗口。
        ImGui::End();
    }

    /// @brief 是否显示统计窗口。
    /// @details 窗口可见性只约束报告刷新和绘制，不控制会话或采样生命周期。
    bool m_open = false;
    /// @brief 写谱统计需本次登录后明确同意。
    bool m_track = false;
    /// @brief 暂存容量耗尽后向用户报告可能丢失的时长。
    /// @details
    /// 瞬时恢复可用容量也不会清除告警，因为期间丢失的区间无法从快照重建。
    bool m_bufferFull = false;
    /// @brief 停止采集后，未确认的请求即使失败也不再重试。
    bool m_discardInFlight = false;
    /// @brief 有效操作的前一时刻，仅保留到退出账户或停止采集。
    /// @details 在前一次和当前操作都有效时判定是否产生区间。
    /// 它只保存时间值，不持有窗口或谱面对象。
    /// 客户端只上传已经结算的区间，不上传最后一次操作的时刻。
    EditorActivityClock m_activityClock;
    /// @brief 下一次允许上传的 ImGui 单调时钟值。
    double m_uploadAt = 0.0;
    /// @brief 已打开报告的下次刷新时间，确认上传后可以提前。
    double m_refreshAt = 0.0;
    // 以下字段属于会话，不参与画布热路径的活动计数。
    /// @brief 账号表单独立保留掩码输入及发码按钮状态。
    EditorAccountForm m_form;
    /// @brief 本次认证返回的规范账号名，用于资料显示和默认 Creator。
    std::string m_profileName;
    /// @brief 当前账户资料中已验证的邮箱。
    std::string m_profileEmail;
    /// @brief 服务端当前保存的头像是否存在，供移除按钮判断。
    bool m_hasAvatar = false;
    /// @brief 原生选择器打开期间防止重复发起选择。
    bool m_choosingAvatar = false;
    /// @brief 绑定回调使用的存活标记；回调及销毁都由 UI 线程顺序执行。
    std::shared_ptr<const bool> m_pickerLifetime =
        std::make_shared<const bool>(true);
    /// @brief 拒绝错过登出边界后返回的异步选择结果。
    std::uint64_t m_sessionGeneration = 0;
    /// @brief 选择成功的本地文件，只有取得网络任务槽才会读取它。
    std::string m_avatarPath;
    /// @brief 管理单张预览的解码和 GPU 资源，不参与收集写谱活动。
    EditorAccountAvatar m_avatar;
    /// @brief 邮件挑战随机 ID，验证完成后清除。
    std::string m_challenge;
    /// @brief 找回成功后在登录页提示用户使用新密码，下一次登录或换页时清除。
    /// @details 与登录令牌无关，密码重置不会触发资料获取、周报或统计授权。
    bool m_passwordResetCompleted = false;
    /// @brief 会话仅保存在内存，不序列化到项目或设置文件。
    std::string m_token;
    /// @brief 最近一次失败原因，转成本地化文本显示。
    std::string m_error;
    /// @brief 账户使用的服务器快照，生命周期与会话绑定。
    /// @details
    /// 换页后首次发码冻结地址；重发、兑换、上传和登出均继续使用原目的地。
    Config::CollaborationServerSettings m_server;
    /// @brief 当前账户等待确认的有限区间。
    /// @details 以采集顺序补传，允许服务端按时间并集处理重叠和重试。
    std::deque<EditorActivityClock::Interval> m_intervals;
    /// @brief 最新确认的统计汇总。
    /// @details 没有成功报告时保持空值，绘制层据此区分未加载与全零有效报告。
    nlohmann::json m_report;
    /// @brief 区分账户操作、回传数据和查询结果。
    Operation m_operation = Operation::Challenge;
    /// @brief 请求线程不访问面板成员，析构仅在应用关闭时等待。
    /// @details 句柄有效表示任务槽被占用，即使已就绪也要先由 UI 帧接管。
    std::future<nlohmann::json> m_job;
};

/// @brief 创建 UI 线程独占的统计状态。只有用户首次打开统计才会构造该面板。
EditorActivityPanel::EditorActivityPanel() : m_impl(std::make_unique<Impl>()) {}
/// @brief 回收本次应用的会话和缓冲，并在销毁时收束尚未完成的网络任务。
/// @warning std::async 的 future 可能在此等待，只在面板随应用销毁时发生。
EditorActivityPanel::~EditorActivityPanel() = default;

/// @brief 重新显示报告。已有认证时尝试刷新，否则继续显示登录状态。
void EditorActivityPanel::open()
{
    m_impl->m_open = true;
    // 有正在执行的工作则由统一请求槽拒绝这次立即刷新，下一次定时刷新仍会执行。
    if ( !m_impl->m_token.empty() ) m_impl->refresh();
}

/// @brief 供帧循环判断本账号是否授权收集本机编辑活动。
/// @return 同时有会话且已显式开启采样时为真。
/// @warning 每帧调用，只读取 UI 线程独占的字段。
bool EditorActivityPanel::isTracking() const
{
    return m_impl->m_track && !m_impl->m_token.empty();
}

/// @brief 由主界面结算本帧来自用户的有效操作。
/// @warning 仅操作帧读时钟；跨编辑窗口仍使用同一个时间锚点。
void EditorActivityPanel::recordOperation()
{
    if ( isTracking() ) m_impl->observe();
}

/// @brief 推进统计状态，并用本帧已经确认的结果绘制面板。
/// @warning 帧末调用。不得阻塞等待请求或读取磁盘。
void EditorActivityPanel::update(UIManager& manager)
{
    // 先消费已完成的应答，使状态跳转与报告数据在同一帧反映到窗口。
    // 窗口关闭时 draw 早退，tick 仍负责已授权的后台补传。
    m_impl->tick();
    m_impl->draw(manager);
}
/// @brief 在设置窗口已有的内容区域绘制共享会话及其表单。
/// @warning 设置页每帧调用，交互以外不读取文件和服务器。
/// @details 外层设置视图已经负责滚动与停靠，账号页在当前内容区域排版。
/// UIManager 复用统计面板的会话，让默认 Creator 的发布只出现一次。
void EditorActivityPanel::drawAccountSettings()
{
    m_impl->drawAccount(
        Config::AppConfig::instance().getEditorSettings().language == "zh_cn");
}

/// @brief 由渲染准备阶段检查头像是否待替换。
/// @warning 每帧只读取已发布到 UI 状态的标志。
/// @details 头像变化与状态更新同在 UI 线程，资源准备可用普通布尔位。
bool EditorActivityPanel::needsAvatarUpload() const
{
    return m_impl->m_avatar.needsUpload();
}

/// @brief 在 GPU 资源安全边界消费预览更新。
/// @warning 只在头像改变后调用；替换现有纹理可能等待设备空闲。
/// @param physical Vulkan 资源上传使用的物理设备。
/// @param device 生命周期覆盖所有已创建预览的 Vulkan 设备。
/// @param commands 纹理上传命令池，复用现有的资源准备阶段。
/// @param queue 同一资源阶段的上传队列。
void EditorActivityPanel::uploadAvatar(vk::PhysicalDevice& physical,
                                       vk::Device&         device,
                                       vk::CommandPool&    commands,
                                       vk::Queue&          queue)
{
    m_impl->m_avatar.upload(physical, device, commands, queue);
}
}  // namespace MMM::UI
