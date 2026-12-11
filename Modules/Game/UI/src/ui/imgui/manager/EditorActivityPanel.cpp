#include "EditorActivityPanel.h"

#include "EditorActivityCalendar.h"
#include "EditorActivityClock.h"
#include "EditorActivityOutbox.h"

#include "EditorAccountAvatar.h"
#include "EditorAccountForm.h"
#include "EditorAccountSessionStore.h"
#include "EditorCloudSettingsSync.h"

#include "config/AppConfig.h"
#include "config/AppPaths.h"
#include "config/CreatorAvatarPlacement.h"
#include "config/CreatorIdentity.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "log/colorful-log.h"
#include "network/EditorActivityClient.h"
#include "network/GalleryClient.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>
#include <implot.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace MMM::UI
{
namespace
{
/// @brief 断网后降低上传频率，避免持续在后台尝试连接。
/// @details 队列积压且上一笔成功时另用短间隔补传，失败时恢复正常间隔。
/// @details 连接失败不能妨碍本地写盘，网络和磁盘分别由独立任务处理。
constexpr double UPLOAD_INTERVAL = 15.0;
/// @brief 即使不编辑也用常规周报维持账号会话，周期与服务端续期节流对应。
constexpr double SIGNED_IN_REFRESH_INTERVAL = 60.0;
/// @brief 仅在资料页可见时低频刷新年度聚合，避免占用周报和补传的请求槽。
constexpr double CALENDAR_REFRESH_INTERVAL = 300.0;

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

/// @brief 一次周报查询的日期范围，保存发起请求时今天对应的下标。
struct LocalActivityWeek {
    /// @brief 从本地周一到次周周一的八个 UTC 日界线。
    std::array<std::int64_t, 8> m_boundaries{};
    /// @brief 周一为零；所有设备使用同一 UTC 存储但可按不同本地日期查询。
    std::size_t m_today = 0;
};

/// @brief 生成本地周一至次周周一的 UTC 界线，独立转换每天的夏令时。
/// @return 本周范围和今天下标，本地时间转换失败时日界线全部为零。
/// @details 服务端存储统一时间基准，同一账户仍可按查看设备所在时区显示周报。
LocalActivityWeek localWeek()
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
    LocalActivityWeek week;
    week.m_today = static_cast<std::size_t>(sinceMonday);
    auto& days   = week.m_boundaries;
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
    return week;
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

/// @brief 构建具有统一行距和列比例的统计明细表。
/// @return 表格打开时为真，调用方用 endStatisticsTable 恢复行样式。
/// @warning 只在统计页每帧调用，不对数据执行排序。
/// @param id 区分概览、平台小计和里程碑，隔离 ImGui 内部状态。
/// @details 两列宽度和行填充统一，印出完整 64 位秒数时仍能在窄栏折行。
bool beginStatisticsTable(const char* id)
{
    const auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                       ImGuiTableFlags_SizingStretchSame |
                       ImGuiTableFlags_NoSavedSettings |
                       ImGuiTableFlags_PadOuterX;
    // 表格没有外框时默认可能省略两侧留白。显式启用外边缘填充，
    // 让贴行左对齐的标签和靠列右对齐的时长都至少留出同样的距离。
    // 水平边距跟随字体缩放，字号变大时文字不会重新贴边。
    // 保留原有垂直边距，明细行与设置里其他控件的高度保持协调。
    const auto padding = ImGui::GetStyle().CellPadding;
    ImGui::PushStyleVar(
        ImGuiStyleVar_CellPadding,
        { std::max(padding.x, ImGui::GetFontSize() * 0.75F), padding.y });
    if ( ImGui::BeginTable(id, 2, flags) ) return true;
    // 父窗口裁剪整张表时没有 EndTable 调用，立即恢复样式。
    ImGui::PopStyleVar();
    return false;
}

/// @brief 在整张表绘制结束后恢复调用方的单元格边距。
/// @warning 每个可见统计表末尾调用，避免表格内边距传播到相邻图表。
void endStatisticsTable()
{
    ImGui::EndTable();
    ImGui::PopStyleVar();
}

/// @brief 用两列分别显示指标和值，窄栏允许各自换行。
/// @warning 在已打开的明细表内每帧调用，只布局本行文字。
/// @param label 该行指标名，允许使用本地化长文本。
/// @param value 已格式化的值，函数返回后可释放调用者的缓冲。
/// @pre 当前已有打开的两列统计表。
void drawStatistic(const char* label, const char* value)
{
    // 两列各自使用表格的文字可用范围，而不是按固定像素假设设置栏宽度。
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::TextWrapped("%s", label);
    ImGui::TableSetColumnIndex(1);
    // 右对齐便于纵向比较同单位数据。内容过长时保持从列左侧自然换行。
    const auto space = ImGui::GetContentRegionAvail().x;
    const auto width = ImGui::CalcTextSize(value).x;
    if ( space > width )
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + space - width);
    ImGui::TextWrapped("%s", value);
}

/// @brief 格式化准确到秒的时长，历史累计小时不按日取模。
/// @warning 只在设置正文显示时调用，使用定长缓冲。
/// @param duration 服务端已确认的非负秒数。
/// @param chinese 为真时按简体中文显示时、分、秒单位。
/// @return 账号概览和统计详情部件共用的零结尾时长文本。
std::array<char, 80> formatDuration(std::int64_t duration, bool chinese)
{
    const auto           total = static_cast<long long>(duration);
    std::array<char, 80> value{};
    std::snprintf(
        value.data(),
        value.size(),
        chinese ? "%lld 小时 %02lld 分 %02lld 秒" : "%lld h %02lld m %02lld s",
        total / 3600,
        (total / 60) % 60,
        total % 60);
    return value;
}

/// @brief 以同一格式绘制详细统计的时长值。
/// @warning 只在可见明细表布局该行，不会访问网络或改变统计状态。
void drawDuration(const char* label, std::int64_t duration, bool chinese)
{
    drawStatistic(label, formatDuration(duration, chinese).data());
}

/// @brief 从已确认的周报读取历史累计秒数，供一级页和详情共享。
/// @return 明确的零秒有效，缺失或非法字段返回空值。
/// @warning 设置绘制时只访问报告中的一个字段，不处理原始活动区间。
std::optional<std::int64_t> lifetimeDuration(const nlohmann::json& report)
{
    const auto total = report.find("lifetimeSeconds");
    if ( total == report.end() || !total->is_number_integer() )
        return std::nullopt;
    // 早期服务端可能没有累计字段。拒绝负数，包括越过有符号范围的无符号值。
    const auto duration = total->get<std::int64_t>();
    if ( duration < 0 ) return std::nullopt;
    return duration;
}

/// @brief 渲染周报总览；一天的显示单位为小时，累计值按秒保存。
/// @param week 最近成功读取的服务端报告，日数组顺序对应查询边界。
/// @param chinese 是否使用简体中文的界面标签。
/// @warning 只在创作者设置正文可见时绘制，使用已确认的内存快照。
/// @param today 独立按本地午夜校验的当日秒数，过期时可以为空。
/// @details 明细固定分为概览、周趋势、平台和里程碑。
/// 日均继续使用服务端周报计算结果，显示布局变化不会改变统计口径。
/// 周趋势的悬浮详情沿用明细表的时长格式，从日数组直接读取秒数。
void drawWeek(const nlohmann::json& week, std::optional<int> today,
              bool chinese)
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
    // 用同一份按小时换算的结果绘制柱子和最活跃日，避免两处显示单位不同。
    for ( std::size_t day = 0; day < hours.size(); ++day ) {
        hours[day] = seconds((*days)[day]) / 3600.0;
    }
    // 指标与值通过表格分列。移动端和分屏能借用当前卡片宽度，
    // 桌面则能沿同一右边界扫描时长，不受中英文指标名字长短影响。
    ImGui::SeparatorText(chinese ? "创作概览" : "Creation overview");
    if ( beginStatisticsTable("##CreationOverview") ) {
        if ( today )
            drawDuration(
                chinese ? "今日创作" : "Creation today", *today, chinese);
        // 历史总计与周报来自同一快照，缺失的历史字段不拿本周数字替代。
        if ( const auto lifetime = lifetimeDuration(week) )
            drawDuration(TR_CACHE("ui.creator.activity.total").data(),
                         *lifetime,
                         chinese);
        drawDuration(chinese ? "本周创作时间" : "This week",
                     static_cast<std::int64_t>(
                         seconds(week.value("totalSeconds", nlohmann::json{}))),
                     chinese);
        // 日均按整周七天计算。只在显示成秒时四舍五入，图表保持原值。
        drawDuration(chinese ? "本周日均" : "Daily average this week",
                     std::llround(seconds(
                         week.value("dailyAverageSeconds", nlohmann::json{}))),
                     chinese);

        // 峰值与其他概览指标共享同一行样式，只在同一处格式化星期和小时数。
        const auto* peakLabel = chinese ? "最活跃日" : "Most active day";
        const auto  peak      = week.find("mostActiveDay");
        if ( peak != week.end() && peak->is_number_integer() && *peak >= 0 &&
             *peak < 7 ) {
            const auto           index = peak->get<std::size_t>();
            std::array<char, 80> value{};
            std::snprintf(value.data(),
                          value.size(),
                          chinese ? "%s · %.2f 小时" : "%s · %.2f h",
                          labels[index],
                          hours[index]);
            drawStatistic(peakLabel, value.data());
        } else {
            // 服务端用 -1 表示真实空周，保留一个明确的空值。
            drawStatistic(peakLabel, "—");
        }
        endStatisticsTable();
    }
    ImGui::Spacing();
    // 趋势图维持独立区域，图高不支配账号概览的位置或滚动范围。
    ImGui::SeparatorText(chinese ? "本周趋势" : "This week’s activity");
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
        // 绘制和命中共用柱宽，并以绘制时的星期刻度作为中心。
        constexpr double BAR_WIDTH = 0.67;
        ImPlot::PlotBars("##Hours",
                         ticks.data(),
                         hours.data(),
                         static_cast<int>(hours.size()),
                         BAR_WIDTH);
        // 禁用图表平移和缩放时，ImPlot 不更新自身的悬浮状态。
        // 用当前设置窗口过滤遮挡，再将鼠标换算到绘图坐标以适应缩放。
        if ( ImGui::IsWindowHovered() ) {
            const auto mouse = ImPlot::GetPlotMousePos();
            // 只在柱体内部显示详情，零时长、柱间空隙和柱顶上方不触发。
            // 一次悬浮最多命中一根柱子，只格式化对应当天的时长。
            for ( std::size_t day = 0; day < ticks.size(); ++day ) {
                if ( std::abs(mouse.x - ticks[day]) <= BAR_WIDTH / 2.0 &&
                     mouse.y > 0.0 && mouse.y <= hours[day] ) {
                    // 直接格式化原始秒数，避免从小时换算回来时丢失一秒。
                    const auto duration = std::llround(seconds((*days)[day]));
                    ImGui::SetTooltip("%s\n%s",
                                      labels[day],
                                      formatDuration(duration, chinese).data());
                    break;
                }
            }
        }
        ImPlot::EndPlot();
    }

    // 同时写谱的不同设备在各自平台列分别显示，周总计已经由服务端去重。
    const auto platforms = week.find("platformSeconds");
    // 平台汇总为可独立缺省的节。旧响应缺少该节时已经绘制的周图仍保留。
    if ( platforms == week.end() || !platforms->is_object() ) return;
    ImGui::SeparatorText(chinese ? "各平台创作时间"
                                 : "Creation time by platform");
    if ( beginStatisticsTable("##EditorActivityPlatforms") ) {
        // 固定平台顺序与概览共用行样式。零时长的平台仍保留对应行。
        for ( const auto* os :
              { "Windows", "Linux", "macOS", "Android", "iOS" } ) {
            const auto value = seconds(platforms->value(os, nlohmann::json{}));
            drawDuration(os, static_cast<std::int64_t>(value), chinese);
        }
        endStatisticsTable();
    }
    // 首次活动时间存在时才有里程碑；它不要求本周数组内也有记录。
    // 历史平台数按协议支持的平台数校验，避免显示与可用平台矛盾的计数。
    const auto milestones = week.find("milestones");
    if ( milestones != week.end() && milestones->is_object() &&
         milestones->value("firstActiveAt", nlohmann::json{})
             .is_number_integer() ) {
        ImGui::SeparatorText(chinese ? "创作里程碑" : "Creation milestones");
        if ( beginStatisticsTable("##CreationMilestones") ) {
            // 里程碑复用同样的标签与值对齐。计数缺失不影响首次活动提示。
            drawStatistic(chinese ? "首次创作" : "First creation activity",
                          chinese ? "已记录" : "Recorded");
            const auto used =
                milestones->value("platformCount", nlohmann::json{});
            if ( used.is_number_integer() && used >= 1 && used <= 5 ) {
                std::array<char, 20> value{};
                std::snprintf(value.data(),
                              value.size(),
                              chinese ? "%d 个" : "%d",
                              used.get<int>());
                drawStatistic(chinese ? "累计使用平台" : "Platforms used",
                              value.data());
            }
            endStatisticsTable();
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
    if ( error == "invalid_username" )
        return chinese ? "请输入 1 至 32 个字符，用户名首尾不能留空格。"
                       : "Use 1 to 32 characters with no leading or trailing "
                         "spaces.";
    if ( error == "username_unavailable" )
        return chinese ? "这个用户名不可用。" : "This username is unavailable.";
    // 密码和头像分别走认证与资料更新流程，失败时提示应修正的具体字段。
    if ( error == "invalid_password" )
        return chinese ? "密码至少需要 4 个字符。"
                       : "Use at least 4 characters.";
    if ( error == "invalid_credentials" )
        return chinese ? "创作者名称或密码不正确。"
                       : "Incorrect creator name or password.";
    // 保持登录和改密错误文案独立，后者始终对应当前会话的账号。
    if ( error == "invalid_current_password" )
        return TR_CACHE("ui.creator.reset.invalid_current_password").data();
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
/// @note 关闭周报仍会运行；设备会话可恢复，统计授权仍按已有本机设置处理。
class EditorActivityPanel::Impl
{
public:
    /// @brief 从设备凭据恢复已有身份，首帧再异步联系原服务器。
    /// @details 构造阶段只加载一次签发信息，网络请求由会话统一调度。
    /// 未保存凭据时保持登录表单，首次对账号服务发送的请求仍需用户操作。
    Impl()
    {
        if ( auto saved = loadEditorAccountSession(m_sessionDirectory) ) {
            // 绑定签发者；当前协作地址的改动不能改发旧令牌。
            m_server.address       = std::move(saved->m_host);
            m_server.signalingPort = saved->m_port;
            m_server.useTls        = saved->m_tls;
            startSession(std::move(saved->m_token),
                         std::move(saved->m_username),
                         std::move(saved->m_activityName),
                         0.0);
        }
    }

    /// @brief 当前独占的请求用途，回复根据此值更新 UI 或出队。
    /// @details 与唯一 future 一同由 UI 线程更新。完成前不能以另一种操作覆盖。
    /// @note 统计和初始资料离线后重试；登录和更改头像只响应显式请求。
    enum class Operation {
        Challenge,
        Authenticate,
        /// @brief 处理重置确认，成功后只返回登录页。
        PasswordReset,
        /// @brief 确认规范用户名已改变，继续使用原会话和离线出站箱。
        ChangeUsername,
        Profile,
        Avatar,
        AvatarDisplay,
        Week,
        Calendar,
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

        // 这里仅追加内存草稿。磁盘发布和账户切换都由出站箱协调。
        // 已登录会话断网时仍可保存区间，统计窗口是否可见不影响采集。
        // 保留原始端点，不能从格式化后的总数反向推导时间。
        m_outbox.record(*interval);
    }

    /// @brief 提交串行请求，仅值捕获服务器快照、请求和会话凭据。
    /// @param operation 供 UI 线程识别应答用途的类型。
    /// @param request 单次请求的协议字段，提交时加入本次会话凭据。
    /// @note 已有任务时保持旧任务及其用途，调用方在下一次空闲时重新调度。
    /// @details 恢复资料可收到另一设备改过的名称。仍使用登录时的原始归属
    /// 核对回复后再更新凭据文件，使旧文件也可以通过原令牌验证新名称。
    /// 固定名和原显示名只在本机比对，服务端从认证过的账户记录读取身份。
    /// 首次登录从回应取得新令牌，改名时继续保存本设备已持有的令牌。
    /// @warning UI 线程提交，不等待网络或凭据文件写入；完成后再由轮询采纳。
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
            [server  = m_server,
             request = std::move(request),
             operation,
             previousName  = m_profileName,
             activityName  = m_activityName,
             token         = m_token,
             saveDirectory = operation == Operation::Authenticate ||
                                     operation == Operation::Profile ||
                                     operation == Operation::ChangeUsername
                                 ? m_sessionDirectory
                                 : std::filesystem::path{}]() mutable {
                auto reply =
                    Network::requestEditorActivity(server.address,
                                                   server.signalingPort,
                                                   server.useTls,
                                                   std::move(request));
                // 已有令牌只在服务端确认改名后重写；普通资料刷新无需写磁盘。
                if ( !saveDirectory.empty() && !reply.contains("error") ) {
                    // 持久化在请求任务中完成，表单不承担文件写入。
                    auto       name  = stringField(reply, "username");
                    auto       owner = stringField(reply, "activityName");
                    const bool authenticating =
                        operation == Operation::Authenticate;
                    // 只认可与出站箱现有归属相同的改名，避免恢复时把另一个账号落盘。
                    // 名字与上次一致时，旧版文件也足以恢复同一出站箱，
                    // 因此首次查询资料不必为了补填一个等值字段而重写磁盘。
                    if ( authenticating ||
                         (name != previousName && owner == activityName) ) {
                        if ( authenticating )
                            token = stringField(reply, "token");
                        if ( !token.empty() &&
                             Config::isCreatorIdentityValid(name) &&
                             !saveEditorAccountSession(saveDirectory,
                                                       { server.address,
                                                         server.signalingPort,
                                                         server.useTls,
                                                         std::move(name),
                                                         std::move(token),
                                                         std::move(owner) }) )
                            XWARN("Could not persist the creator session");
                    }
                }
                return reply;
            });
    }

    /// @brief 登录或启动恢复共用的设备身份。只在登录边沿重置活动归属。
    /// @param token 服务端生成的不透明令牌，不参与创作时间所有者标识。
    /// @param username 认证时确认的规范名称，用于界面和默认署名。
    /// @param activityName 出站箱的固定名称；旧服务和旧文件用用户名向后兼容。
    /// @param now 调度基准。构造阶段尚没有 ImGui 时钟，用零即可在首帧触发。
    /// @details 本地身份使离线采集连续；所有远端操作仍需通过服务端校验。
    void startSession(std::string token, std::string username,
                      std::string activityName, double now)
    {
        m_token       = std::move(token);
        m_profileName = std::move(username);
        m_activityName =
            activityName.empty() ? m_profileName : std::move(activityName);
        // 离线数据仍归原服务端账号。文件中的身份来自前一次成功登录。
        // 绑定时沿用既有出站箱分区规则，服务端使用原始名称即可读取改名前的分区。
        // 同一账号在不同服务器上的数据还由地址、端口和 TLS 方式隔离。
        m_outbox.bind(EditorActivityOutbox::ownerKey(m_server.address,
                                                     m_server.signalingPort,
                                                     m_server.useTls,
                                                     m_activityName));
        // 登录及启动恢复是新编辑进程的操作锚点。不能把重启之前的空闲算作创作。
        m_activityClock.reset();
        m_serverNow    = -1;
        m_refreshAt    = now;
        m_calendarAt   = now;
        m_uploadAt     = now;
        m_profileAt    = now;
        m_fetchProfile = true;
        ++m_sessionGeneration;
        publishCreatorName();
        m_challenge.clear();
    }

    /// @brief 将已验证名称同步到默认署名和账号设置表单。
    /// @details
    /// 谱面已有的作者字段由编辑命令管理。此处只更新新编辑所用的默认值。
    /// 回到资料页也会清掉旧表单的草稿和敏感输入，避免关闭后留存。
    /// @warning 仅在登录、恢复或改名确认时调用，不在每帧重置表单。
    void publishCreatorName()
    {
        Config::AppConfig::instance().setAccountCreator(m_profileName);
        m_form.reset(m_profileName);
    }

    /// @brief 应用服务端确认的账号外观，旧服务缺少字段时保留当前值。
    /// @details 资料、局部更改确认和周报均提供同一对字段。请求槽串行处理，
    /// 旧周报不能在新的外观更改确认之后覆盖界面状态。
    void acceptAvatarDisplay(const nlohmann::json& reply)
    {
        using Placement     = Config::CreatorAvatarPlacement;
        const auto position = reply.find("avatarPlacement");
        const auto circular = reply.find("avatarCircular");
        // 只有完整且合法的快照才能同时替换预览和工作区外观。
        if ( position != reply.end() && position->is_number_integer() &&
             *position >= static_cast<int>(Placement::Hidden) &&
             *position <= static_cast<int>(Placement::ToolbarBottom) &&
             circular != reply.end() && circular->is_boolean() )
            Config::AppConfig::instance().setCreatorAvatarDisplay(
                static_cast<Placement>(position->get<int>()),
                circular->get<bool>());
    }

    /// @brief 按当前日历边界查询服务端周报。
    /// @pre 由已登录路径调用，服务端仍会校验凭据和日界线。
    void refresh()
    {
        // 发出后保留请求日历，不能用应答抵达时的日期直接索引旧周报。
        if ( m_job.valid() ) return;
        m_requestedWeek = localWeek();
        // 每次查询重新计算本地周，保持跨过午夜或系统更改时区后的刷新正确。
        // 请求给出日界线，分日去重仍由服务端完成。客户端无须拉取明细活动。
        send(Operation::Week,
             { { "type", "activity_week" },
               { "dayBoundaries", m_requestedWeek.m_boundaries } });
    }

    /// @brief 清除登录凭据与内存中的账号视图，隔离不同账号的出站队列。
    /// @note
    /// 用户退出、密码重置或服务端拒绝会话后调用，后续需要重新登录。
    /// @details 立即停止采集并清除报告视图，已累计的时段仍归原账号。
    void clearSession()
    {
        m_cloudSettings.reset();
        // 登录身份只覆盖运行时默认署名，离线设置值始终由 AppConfig 保存。
        if ( !m_profileName.empty() )
            Config::AppConfig::instance().setAccountCreator({});
        Config::AppConfig::instance().setCreatorAvatarDisplay(
            Config::CreatorAvatarPlacement::Hidden, false);
        // 清除的内容只属于当前账户，未保存的上传不能留到下一次登录。
        m_profileName.clear();
        m_activityName.clear();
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
        // 登录失效与显式退出都终止采集。暂时断网不会走到这里。
        // 文件任务独立于令牌，旧草稿在解除绑定时封存，已确认批次仍可完成清理。
        // 退出必须撤掉原凭据文件，不能在下次启动时从旧文件自动登录。
        // 正常关闭应用不会走此入口；只有账户退出、改密或失效才删除设备凭据。
        // 原账号的出站数据与令牌分开维护，因此恢复原账号后还能重传。
        if ( !m_token.empty() &&
             !forgetEditorAccountSession(m_sessionDirectory) )
            XWARN("Could not remove the stored creator session");
        m_token.clear();
        m_fetchProfile    = false;
        m_logoutRequested = false;
        m_outbox.bind({});
        m_activityClock.reset();
        m_report = {};
        // 已缓存的日历属于原账号。退出或会话失效后立即丢弃。
        m_calendar             = {};
        m_statisticsOpen       = false;
        m_profileOpenRequested = false;
        m_calendarVisible      = false;
        m_serverNow            = -1;
        // 账号切换必须立即清除状态栏的时长，避免向另一个账号展示旧汇总。
        m_todaySeconds.reset();
    }

    /// @brief 消费已完成的网络结果；错误上传保留队首供重试。
    /// @param reply 已完成任务移交的应答，在 UI 线程解析和接纳。
    /// @param now 当前 ImGui 单调时间，用于设置重试或重新查询的截止点。
    /// @pre 当前 future 的值已取出，低频的账号边沿允许移除失效凭据。
    void accept(nlohmann::json reply, double now)
    {
        // 日历请求有独立状态。旧服务器拒绝它时仍能正常完成周报和补传。
        // 年度报告只影响账号概览的日历，不改变补传使用的时钟锚点。
        // 过期会话仍必须按其他自有请求的规则清除，包括出站箱归属仍留在原账号。
        if ( m_operation == Operation::Calendar ) {
            if ( reply.contains("error") && reply["error"] == "unauthorized" ) {
                m_error = "unauthorized";
                clearSession();
                return;
            }
            const bool regularRefresh = m_calendar.accept(reply);
            m_calendarAt = now + (regularRefresh ? CALENDAR_REFRESH_INTERVAL
                                                 : SIGNED_IN_REFRESH_INTERVAL);
            return;
        }
        m_error = stringField(reply, "error");
        if ( m_operation == Operation::Logout ) {
            // 开始吊销前已确认所有待同步时段。即使吊销应答丢失，也完成本机退出。
            clearSession();
            return;
        }
        // 过期令牌只清除在线会话，所有未确认的文件留给原账号。
        if ( m_error == "unauthorized" && !m_token.empty() ) clearSession();
        if ( !m_error.empty() ) {
            // 应答可能在持久化成功后丢失，不能因为一次错误就释放时间段。
            // 恢复后重复投递同样的端点，由服务端做幂等并集。
            if ( m_operation == Operation::Upload ) {
                // 错误时不会删除出站文件。网络恢复后的第一步是重新拉取远端基线。
                m_serverNow = -1;
                m_refreshAt = now + UPLOAD_INTERVAL;
                m_uploadAt  = now + UPLOAD_INTERVAL;
            } else if ( m_operation == Operation::Week ) {
                // 保留最后成功周报，未建立或重建基线前不会发送新批次。
                m_serverNow = -1;
                m_refreshAt = now + UPLOAD_INTERVAL;
            } else if ( m_operation == Operation::Profile ) {
                // 只在服务器明确拒绝令牌时退出；断网继续等原服务器恢复。
                m_profileAt = now + UPLOAD_INTERVAL;
            }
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
            // 已登录重置会撤销包括本机在内的全部令牌，保留原账号的离线批次。
            if ( !m_token.empty() ) clearSession();
            m_form.reset(username);
            m_challenge.clear();
            m_passwordResetCompleted = true;
            break;
        }
        case Operation::Authenticate: {
            // 只采用服务端在验证密码或邮件后返回的规范用户名，不以表单文本署名。
            // 新会话使用已确认的规范用户名关联署名与待同步时段。
            // 无法取得用户名的应答不具备发布 Creator 的前置条件。
            // 没有固定名表示旧协议。若带有固定名，则必须同样符合已有出站箱的约束。
            auto token    = stringField(reply, "token");
            auto username = stringField(reply, "username");
            auto owner    = stringField(reply, "activityName");
            if ( token.empty() || !Config::isCreatorIdentityValid(username) ||
                 (!owner.empty() && !Config::isCreatorIdentityValid(owner)) ) {
                m_error = "invalid_response";
                break;
            }
            startSession(
                std::move(token), std::move(username), std::move(owner), now);
            break;
        }
        case Operation::ChangeUsername: {
            const auto username = stringField(reply, "username");
            // 拒绝不完整回执，保留当前会话和用户草稿供重试。
            if ( !Config::isCreatorIdentityValid(username) ||
                 stringField(reply, "activityName") != m_activityName ) {
                m_error = "invalid_response";
                break;
            }
            // 改名不重置计时或重绑待同步批次；只替换已经确认的显示名。
            // 会话代次也继续有效，本机改名不应使同一账号的其他异步工作过期。
            m_profileName = username;
            publishCreatorName();
            break;
        }
        case Operation::Profile:
        case Operation::Avatar: {
            // 服务端只给当前会话返回自己的资料。旧服务仍按原有显示名比对，
            // 支持改名的版本还要核对固定名，避免名称变更后混用头像或离线批次。
            // 磁盘里的名字用于连接前展示，服务端完整资料才可更新本地署名。
            const auto username = stringField(reply, "username");
            const auto owner    = stringField(reply, "activityName");
            if ( username != m_profileName ||
                 (!owner.empty() && owner != m_activityName) ) {
                // 另一台设备可能已改名。完整资料应答只有匹配固定名称时才可更新本机。
                if ( m_operation == Operation::Avatar ) {
                    // 头像可能已上传成功，补取完整资料来核对当前规范名。
                    m_fetchProfile = true;
                    m_profileAt    = now;
                    break;
                }
                // 固定名不符时，即使昵称恰好一致也不能接管本机的历史数据。
                // 退出只收回正在使用的身份，未确认批次仍保存在原来的出站分区。
                if ( owner != m_activityName ||
                     !Config::isCreatorIdentityValid(username) ) {
                    clearSession();
                    m_error = "invalid_response";
                    break;
                }
                m_profileName = username;
                publishCreatorName();
            }
            m_fetchProfile = false;
            acceptAvatarDisplay(reply);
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
        // 更新只改样式。保留原图的页和 GPU 资源，避免为两个标量重复上传。
        case Operation::AvatarDisplay: acceptAvatarDisplay(reply); break;
        case Operation::Week: {
            // 业务响应还要有整周的各日时间，成功发送请求并不等于读取到统计。
            // 需要真实周报结构作为基线，一般成功消息不足以准许上传。
            const auto days = reply.find("days");
            if ( days == reply.end() || !days->is_array() ||
                 days->size() != 7 ) {
                m_error     = "invalid_response";
                m_serverNow = -1;
                m_refreshAt = now + UPLOAD_INTERVAL;
                break;
            }
            // 将整组统计当作同一远端基线。旧服务仍可显示周报，但暂不接收新批次。
            // 服务端给出的时间决定可接受范围；不能拿较快的本机时钟替代它。
            // 老版本仍能显示周报，直到支持新协议前，本机批次保持待传。
            // 基线和周报在同一应答更新。刷新失败时仍能显示上次确认的数字。
            const auto remoteTime = reply.find("serverNow");
            m_serverNow =
                remoteTime != reply.end() && remoteTime->is_number_integer()
                    ? remoteTime->get<std::int64_t>()
                    : -1;
            // 采用请求时间的星期索引，日界线已由服务端用于切分区间。
            const auto today = m_requestedWeek.m_today;
            // 用周期周报更新跨设备的头像选项，无需反复传输图像。
            acceptAvatarDisplay(reply);
            m_todayStart = m_requestedWeek.m_boundaries[today];
            m_todayEnd   = m_requestedWeek.m_boundaries[today + 1];
            // 解析一次供状态栏使用。有效的零秒与尚未加载须能区分。
            const auto& value = (*days)[today];
            m_todaySeconds.reset();
            // 限制为该本地日的实际长度，夏令时切换日不固定为 24 小时。
            const double duration = seconds(value);
            if ( value.is_number() && m_todayEnd > m_todayStart )
                m_todaySeconds = static_cast<int>(std::min(
                    duration, static_cast<double>(m_todayEnd - m_todayStart)));
            // 如果网络应答跨过午夜，这一帧就校验它的日期归属。
            m_dayCheckAt = now;
            m_reportAt   = now;
            m_report     = std::move(reply);
            m_refreshAt  = now + SIGNED_IN_REFRESH_INTERVAL;
            // 老服务返回的周报可能缺少批量同步所需的时钟，等待升级或取消退出。
            if ( m_logoutRequested && m_serverNow < 0 ) {
                m_error     = "invalid_response";
                m_refreshAt = now + UPLOAD_INTERVAL;
            }
            break;
        }
        case Operation::Upload:
            // 请求写入失败或应答丢失时不移除磁盘批次，远端并集保证重复投递幂等。
            if ( reply.value("recorded", nlohmann::json{}) != true ) {
                m_error     = "invalid_response";
                m_serverNow = -1;
                m_refreshAt = now + UPLOAD_INTERVAL;
                break;
            }
            // 只确认明确完成的一个批次。其它账号或正在写盘的文件不受影响。
            m_outbox.acknowledge();
            // 让远端重算包含本批的总量，而非客户端直接把累计数字相加。
            // 统计页关闭也保留刷新标志，下一次打开能够直接读到合并后的结果。
            m_refreshAt = std::min(m_refreshAt, now + 2.0);
            m_calendarAt =
                std::min(m_calendarAt, now + SIGNED_IN_REFRESH_INTERVAL);
            m_uploadAt = now + 0.2;
            break;
        case Operation::Calendar:
        case Operation::Logout: break;  // 独立结果已在前面处理。
        }
    }

    /// @brief 上传一次已落盘且可被服务端时间接受的批次。
    /// @pre 调用时已有账号会话和与之匹配的远端时钟。
    /// @param batch 由出站箱借出，当前数据和磁盘源在确认前均保留。
    /// @details 每次请求只发送时间端点和采样平台。服务端按区间并集去重，
    /// 响应丢失或退出取消时可安全重发同一批。
    /// @warning 仅有可发送批次才构造请求；网络和持久化都不在 UI 线程等待。
    void uploadActivity(const EditorActivityOutbox::Batch& batch)
    {
        // 平台随落盘时段恢复，移动配置目录也不会改变这些记录的统计归属。
        nlohmann::json spans = nlohmann::json::array();
        for ( const auto& span : batch.m_intervals )
            spans.push_back({ { "platform", batch.m_platform },
                              { "start", span.m_start },
                              { "end", span.m_end } });
        send(Operation::Upload,
             { { "type", "record_activity_batch" },
               { "intervals", std::move(spans) } });
    }

    /// @brief 优先同步退出前的最后一批，并在队列清空后吊销令牌。
    /// @param now 当前 UI 单调时间，用于网络退避。
    /// @pre 已停止采集，当前会话仍有效，网络请求槽空闲。
    /// @details 收到同步确认后仍由出站箱清理文件并重新扫描，避免仅清空
    /// 当前内存批次就误判整个队列已经结束。网络失败沿用同一份待传数据。
    /// @warning 帧末推进一个步骤，不等待磁盘或网络。
    void finishLogout(double now)
    {
        // 要等后台重新扫描，空的内存缓冲不足以证明磁盘没有未同步数据。
        if ( m_outbox.flushed() ) {
            send(Operation::Logout, { { "type", "logout" } });
            return;
        }
        // 先用只存在于本机的批次判断要不要查询周报。没有数据的退出
        // 不触发额外的周报请求，已存在的积压则需要远端校准时间。
        const auto* batch = m_outbox.pending();
        if ( !batch ) return;
        if ( m_serverNow < 0 ) {
            if ( now >= m_refreshAt ) refresh();
            return;
        }
        if ( now >= m_uploadAt ) uploadActivity(*batch);
    }

    /// @brief 只在 UI 帧接管完成的 future，每轮至多提交一个批次。
    /// @details 切走设置页后照常上传、刷新已登录用户的统计并维持会话。
    /// @note 本轮可以没有活动输入；已经确认的时段仍按正常节流补传。
    /// 此处既不读活动时钟，也不会将定时唤醒作为连续性的依据。
    /// @warning 热路径不等待网络；工作线程不会访问画布和 UI 表单。
    void tick()
    {
        // 请求调度使用 ImGui 时间，和记录上传所需的 UTC 端点互不依赖。
        const auto now = ImGui::GetTime();
        // 设置页离开或切进统计详情后，本帧不再为资料页安排年度查询。
        const bool calendarVisible = std::exchange(m_calendarVisible, false);
        // 零时限探测避免在渲染线程等待网络，准备完成的任务应先释放槽位再调度。
        if ( m_job.valid() && m_job.wait_for(std::chrono::seconds{ 0 }) ==
                                  std::future_status::ready ) {
            accept(m_job.get(), now);
        }
        // 先处理登入登出回执，旧会话的同步结果不得在清理之后应用。
        if ( !m_token.empty() && !m_logoutRequested ) m_cloudSettings.poll();
        if ( m_todaySeconds && now >= m_dayCheckAt ) {
            // 用本地午夜区间判断日期，墙钟只低频采样，午夜前后的有效时长不混用。
            // 清除缓存只触发一次提前刷新，失败后沿用已有退避，不逐帧请求。
            m_dayCheckAt    = now + 1.0;
            const auto wall = std::time(nullptr);
            if ( wall < m_todayStart || wall >= m_todayEnd ) {
                m_todaySeconds.reset();
                m_refreshAt = std::min(m_refreshAt, now);
            }
        }
        // 无网络、令牌或远端基线时仍照常保存；只禁止加载新的待传批次。
        // 负值表示尚无可验证的远端基线，也用于区分旧服务和新服务。
        // 用单调 UI 时间前推服务端时钟，不把本机壁钟回拨传播到网络调度。
        const auto latestEnd =
            m_token.empty() || m_serverNow < 0
                ? -1
                : m_serverNow + static_cast<std::int64_t>(
                                    std::max(0.0, now - m_reportAt));
        // 文件任务不共用邮件、头像与认证槽，任一网络请求超时仍可在本机保存。
        m_outbox.tick(now, latestEnd, m_logoutRequested);
        // 即使网络请求占用槽位，磁盘仍可先把本次退出封存的草稿写出。
        // 待传的内存视图由出站箱保留至服务端确认，注销不会与上传并行。
        // 登录状态与统计采集开关、周报显示和当前表单无关。
        // 长期停在改密页也要维持账号会话，实际改密请求在途时仍独占请求槽。
        if ( m_job.valid() || m_token.empty() ) return;
        if ( m_logoutRequested ) {
            finishLogout(now);
            return;
        }
        // 自动恢复不调用登录接口，也不会保存新的密码或向用户发验证邮件。
        // 首次资料请求会验证身份并续期。未到重试时间仍允许正常周报检查。
        if ( m_fetchProfile && now >= m_profileAt ) {
            send(Operation::Profile, { { "type", "profile" } });
            return;
        }
        // 头像仍是显式操作，优先取得网络槽，避免后台补传影响用户交互。
        if ( !m_avatarPath.empty() ) {
            uploadSelectedAvatar();
            return;
        }
        // 状态栏与创作者页共用当前周报；切换设置标签不改变刷新节奏。
        // 刷新到期优先于下一批补传，避免大量积压长期挡住当天时长。
        if ( now >= m_refreshAt ) {
            refresh();
            return;
        }
        // 既有资料、显式头像更新和周报优先；年度扫描只在账号概览可见时占用一个槽位。
        // 短期重复打开账号页直接显示缓存，下一次请求到期才会再次访问服务端。
        if ( calendarVisible && now >= m_calendarAt ) {
            m_calendarAt = now + CALENDAR_REFRESH_INTERVAL;
            auto request = m_calendar.request();
            // 构造日期失败时保留最后一组数据，等待低频重试。
            if ( request.is_null() )
                m_calendar.accept(request);
            else {
                // 已完成的周报错误不能因请求类型切换而挂到账号资料区。
                if ( isStatisticsRequest() ) m_error.clear();
                send(Operation::Calendar, std::move(request));
                return;
            }
        }
        // 改密期间不争抢槽位进行补传，持久化队列会在返回后继续推进。
        if ( m_form.page() != EditorAccountForm::Page::Login ) return;
        // 首次、重连或上传失败时只有最新的远端基线能授权补传。
        if ( m_serverNow < 0 ) return;
        // 数据落盘后才能发包，应用退出或重启不影响待传文件。
        // 不要求创作者页保持开启，已登录会话自动逐批追上。
        if ( const auto* batch = m_outbox.pending();
             batch && now >= m_uploadAt )
            uploadActivity(*batch);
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
        if ( !allowsEditorAccountServer(host, m_server.useTls) ) {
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
        // 已登录时始终使用当前会话的服务器。未登录时一旦收到挑战，重发也保持
        // 原地址，避免将会话或验证码发送到设置中途改选的服务器。
        if ( m_token.empty() && m_challenge.empty() &&
             !prepareAccountRequest() )
            return;
        m_error.clear();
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

    /// @brief 立即停止采集，然后安排同步与注销；重复点击不能启动第二次同步。
    /// @details 计时只承认已经发生的有效写谱区间，点击退出不补记空闲尾段。
    /// 出站箱在原账号下封存草稿，令牌保留到最后一批确认。若用户取消退出，
    /// 后续编辑从新的锚点开始，可继续沿用已写出的批次。
    void beginLogout()
    {
        m_logoutRequested = true;
        m_activityClock.reset();
        m_outbox.prepareFlush();
        // 仍保留原令牌用于上传，临时失败由原有退避和重试机制处理。
        m_error.clear();
        m_refreshAt = m_uploadAt = ImGui::GetTime();
    }

    /// @brief 判断当前或刚完成的请求是否属于创作统计。
    /// @warning 每帧只读请求枚举，供同页的账号与统计区域分别呈现状态。
    bool isStatisticsRequest() const
    {
        return m_operation == Operation::Week ||
               m_operation == Operation::Upload;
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
        using Action = EditorAccountForm::Action;
        m_calendarVisible =
            !m_token.empty() && m_form.page() == EditorAccountForm::Page::Login;
        const bool busy =
            m_job.valid() || m_choosingAvatar || m_logoutRequested;
        const bool revoking = m_job.valid() && m_operation == Operation::Logout;
        // 退出期间保留资料和提示，用户能区分正在结算、暂时失败和吊销会话。
        const char* status = nullptr;
        if ( revoking )
            status = zh ? "正在退出登录…" : "Signing out…";
        else if ( m_logoutRequested ) {
            const bool retrying =
                !m_error.empty() || m_outbox.persistenceFailed();
            status = retrying ? (zh ? "创作时间同步失败，正在重试…"
                                    : "Could not sync creation time. Retrying…")
                              : (zh ? "正在同步创作时间…"
                                    : "Syncing creation time…");
        } else if ( m_choosingAvatar ||
                    (m_job.valid() && !isStatisticsRequest() &&
                     m_operation != Operation::Calendar) )
            status = zh ? "正在处理…" : "Working…";
        else if ( !m_error.empty() && !isStatisticsRequest() )
            status = errorText(m_error, zh);
        // 错误和在途状态优先；成功提示仅在等待用户以新密码登录时可见。
        else if ( m_passwordResetCompleted )
            status = TR_CACHE("ui.creator.reset.completed").data();
        // 资料页与统计页读同一已确认快照。周报刷新或同步失败时沿用最后一次确认值，
        // 退出时现有的报告清理同时收回这里的摘要，避免显示其他账号的时长。
        const auto lifetime  = lifetimeDuration(m_report);
        const auto totalText = formatDuration(lifetime.value_or(0), zh);
        // 只根据同一份已确认的秒数查等级，不受格式化、跨午夜或本周范围影响。
        // 缺少时长时不显示摘要，表单收到秒数后才按本地等级门槛绘制徽标。
        const auto action = m_form.draw(zh,
                                        busy,
                                        { m_profileName,
                                          m_profileEmail,
                                          m_hasAvatar,
                                          lifetime ? totalText.data() : nullptr,
                                          lifetime.value_or(0) },
                                        m_avatar,
                                        m_calendar,
                                        status);
        // 仍在结算时允许取消，恢复计时从下一次编辑开始。吊销请求发出后则无法撤回。
        if ( m_logoutRequested && !revoking &&
             FeedbackButton(zh ? "取消退出" : "Cancel sign-out") ) {
            m_logoutRequested = false;
            m_error.clear();
        }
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
        case Action::ChangeUsername:
            // 改名使用同一个请求槽，采集器仍按原账号累计当前编辑时段。
            // 请求尚未确认时保留现有默认署名，服务器可能因名称已被占用拒绝修改。
            // 表单只提供目标名称，当前设备凭据由统一请求入口附加。
            // 其余设备可在下次请求完整资料时取得更新后的身份。
            m_error.clear();
            send(Operation::ChangeUsername,
                 { { "type", "change_username" },
                   { "username", m_form.username() } });
            break;
        case Action::Verify: {
            // 确认密码不离开表单；只有经过本地比对的第一个输入进入请求。
            // 旧密码方式借当前令牌定位账号，不使用邮箱挑战。
            m_error.clear();
            if ( m_form.page() == EditorAccountForm::Page::ChangePassword ) {
                // 两个密码只送给当前会话服务器，确认输入不会写入 JSON。
                send(Operation::PasswordReset,
                     { { "type", "change_password" },
                       { "currentPassword", m_form.currentPassword() },
                       { "password", m_form.password() } });
                break;
            }
            // 邮件挑战按用途分别兑换。重置成功后回到登录页，不取得新会话。
            const bool recovering =
                m_form.page() == EditorAccountForm::Page::ResetPassword;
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
        // 两种点击是独立的更新意图；只发送变更的字段。
        // 完整快照由服务器返回，使两台设备分别改位置与形状时都能保留。
        case Action::AvatarPlacement:
            send(Operation::AvatarDisplay,
                 { { "type", "set_avatar_display" },
                   { "avatarPlacement", m_form.avatarPlacement() } });
            break;
        case Action::AvatarShape:
            send(Operation::AvatarDisplay,
                 { { "type", "set_avatar_display" },
                   { "avatarCircular", m_form.avatarCircular() } });
            break;
        case Action::Logout: beginLogout(); break;
        // 切换内容不会退出账号、取消同步或清空任何已加载统计。
        case Action::OpenStatistics:
            m_statisticsOpen  = true;
            m_calendarVisible = false;
            ImGui::SetScrollY(0.0F);
            break;
        case Action::None: break;
        }
    }

    /// @brief 绘制登录后的独立统计正文，返回是否请求回到资料页。
    /// @warning 每帧只读取已确认报告。交互只安排后台刷新。
    /// @return 用户点击返回资料时为真，卡片作用域在返回前已结束。
    /// @pre 设置正文正在绘制，已登录且导航已打开本页。
    /// @details 返回和刷新留在标题区域，下面按主题分组呈现已确认的报告。
    bool drawStatistics(bool zh)
    {
        const CreatorSettingsCard card("EditorCreationStatistics");
        if ( !card.visible() ) return false;
        const auto* back = TR_CACHE("ui.creator.activity.back").data();
        const auto* refreshLabel =
            TR_CACHE("ui.creator.activity.refresh").data();
        ImGui::TextUnformatted(TR_CACHE("ui.creator.activity.open").data());
        // 返回只改变导航状态，不取消在途请求，保留已经验证的周报数据。
        if ( FeedbackButton(back) ) return true;
        // 空间足够时右侧放刷新，窄窗口自然换行并复用账号卡片间距。
        const auto width = ImGui::CalcTextSize(refreshLabel).x +
                           ImGui::GetStyle().FramePadding.x * 2.0F;
        const auto right =
            ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const auto left = ImGui::GetItemRectSize().x +
                          ImGui::GetStyle().ItemSpacing.x +
                          ImGui::GetCursorPosX();
        if ( right - width >= left ) ImGui::SameLine(right - width);
        // 刷新与账号操作共享请求槽，期间继续展示原数据。
        // 账号退出结算期间同样不能发起一轮手动周报刷新。
        ImGui::BeginDisabled(m_job.valid() || m_logoutRequested);
        if ( FeedbackButton(refreshLabel) ) refresh();
        ImGui::EndDisabled();
        ImGui::Spacing();

        // 刷新期间沿用上次确认的报告，避免切换标签或定时更新时图表闪烁。
        // 账号反馈已经显示退出结算，常规周报和补传的进度则归统计区显示。
        // 共享请求槽可能正在处理头像或改密，这些操作不算统计更新。
        if ( !m_logoutRequested && isStatisticsRequest() ) {
            if ( m_job.valid() )
                ImGui::TextDisabled(
                    "%s", zh ? "正在同步统计…" : "Syncing statistics…");
            else if ( !m_error.empty() )
                ImGui::TextWrapped("%s", errorText(m_error, zh));
        }
        // 兼容未提供对时数据的服务端，仍显示可用的周报与本机保存状态。
        if ( m_report.is_object() && !m_report.contains("serverNow") )
            ImGui::TextWrapped(
                "%s",
                zh ? "账户服务升级后可同步离线创作时间，本机记录已保留。"
                   : "Offline creation time is saved and will sync after the "
                     "account server is updated.");
        // 文件异常与网络错误分开反馈，避免误报已经落盘的时段。
        if ( m_outbox.persistenceFailed() )
            ImGui::TextWrapped("%s",
                               zh ? "暂时无法保存创作时间，正在重试。"
                                  : "Could not save creation time. Retrying.");
        // 未得到有效报告时不画空图；返回的真实零时长仍可完整显示。
        if ( !m_report.is_object() ) {
            ImGui::TextDisabled(
                "%s",
                zh ? "尚未取得创作统计" : "Statistics are not available yet");
            return false;
        }
        // 跨日后状态栏会清除旧日值，二级页也直接复用已校验的当日值。
        drawWeek(m_report, m_todaySeconds, zh);
        return false;
    }

    /// @brief 退出结算中暂停采集，保留会话直至待传区间确认。
    /// @details 状态归 UI 线程所有，从用户操作持续到账号清理或明确取消，
    /// 与单个网络请求的占用状态分开，以覆盖写盘、退避与接连上传。
    bool m_logoutRequested = false;
    /// @brief 本机持久化队列独立于账号会话；文件确认前不会因退出而清理。
    /// @details 配置根不属于某个谱面项目，关谱面或切换项目都不删除统计。
    EditorActivityOutbox m_outbox{
        Config::AppPaths::configRootPath() / "editor-activity", platform()
    };
    /// @brief 已确认报告的服务端时钟；负值时必须先拉取基线再上传。
    /// @details 一旦失去有效会话或重试上传，该时间待重新拉取后才生效。
    std::int64_t m_serverNow = -1;
    /// @brief 接收远端基线时的 UI 单调时刻，用来估计目前可接纳的时段上界。
    double m_reportAt = 0.0;
    /// @brief 当前在途周报发送的日期范围，用于接收后定位今天的一列。
    LocalActivityWeek m_requestedWeek;
    /// @brief 状态栏展示的已确认秒数，远端并集避免跨设备或补传的重复计时。
    std::optional<int> m_todaySeconds;
    /// @brief 已确认日数据对应的两个本地午夜，按 Unix 秒存储。
    std::int64_t m_todayStart = 0;
    std::int64_t m_todayEnd   = 0;
    /// @brief 下次用于检查跨日或时钟回拨的 UI 单调时间。
    double m_dayCheckAt = 0.0;
    /// @brief 有效操作的前一时刻，仅保留到退出账户或停止采集。
    /// @details 在前一次和当前操作都有效时判定是否产生区间。
    /// 它只保存时间值，不持有窗口或谱面对象。
    /// 客户端只上传已经结算的区间，不上传最后一次操作的时刻。
    EditorActivityClock m_activityClock;
    /// @brief 下一次允许上传的 ImGui 单调时钟值。
    double m_uploadAt = 0.0;
    /// @brief 共享周报与状态栏的下次刷新时间，确认上传后可以提前。
    double m_refreshAt = 0.0;
    /// @brief 当前账号的只读年度日历，独立于供状态栏使用的周报。
    EditorActivityCalendar m_calendar;
    /// @brief 当前 UI 帧是否绘制了登录后的资料概览。
    bool m_calendarVisible = false;
    /// @brief 下次允许为可见日历发起低频请求的 UI 时钟值。
    double m_calendarAt = 0.0;
    /// @brief 已登录创作者是否进入统计二级页。登出时回到默认页面。
    bool m_statisticsOpen = false;
    /// @brief 工作区头像请求定位资料页，由设置正文消费并重新定位滚动条。
    bool m_profileOpenRequested = false;
    // 以下字段属于会话，不参与画布热路径的活动计数。
    /// @brief 账号表单独立保留掩码输入及发码按钮状态。
    EditorAccountForm m_form;
    /// @brief 本次认证返回的规范账号名，用于资料显示和默认 Creator。
    /// @brief 当前规范登录名及显示名，服务端确认后才替换。
    std::string m_profileName;
    /// @brief 本机活动批次的固定归属，改名时保持原值。
    std::string m_activityName;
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
    /// @brief 独立持有云设置同步的确认和任务，不占用统计与账号操作的槽位。
    EditorCloudSettingsSync m_cloudSettings;
    /// @brief 邮件挑战随机 ID，验证完成后清除。
    std::string m_challenge;
    /// @brief 找回成功后在登录页提示用户使用新密码，下一次登录或换页时清除。
    /// @details 与登录令牌无关，密码重置不会触发资料获取、周报或统计授权。
    bool m_passwordResetCompleted = false;
    /// @brief 活动设备令牌，私有持久化与通用配置隔离。
    std::string m_token;
    /// @brief 本机凭据的专用目录，只在启动、登录和退出时访问。
    /// 登录资料保存完毕后才接纳后台任务结果；通用配置快照不会包含此记录。
    /// 原服务器不可达时保持原归属，不能改连用户新配置的协作服务器。
    /// @details 凭据不属于通用编辑器配置快照。文件只保存原签发服务的认证状态。
    /// 该目录首次没有记录时，构造会直接进入普通登录状态。
    const std::filesystem::path m_sessionDirectory =
        Config::AppPaths::configRootPath() / "creator-session";
    /// @brief 恢复或登录后等待服务器核对头像和已验证邮箱。
    bool m_fetchProfile = false;
    /// @brief 资料请求失败后的下次重试时刻。
    /// @details 存在远端故障时只调整此期限，既不重置令牌也不误关本地采集。
    double m_profileAt = 0.0;
    /// @brief 最近一次失败原因，转成本地化文本显示。
    std::string m_error;
    /// @brief 账户使用的服务器快照，生命周期与会话绑定。
    /// @details
    /// 换页后首次发码冻结地址；重发、兑换、上传和登出均继续使用原目的地。
    Config::CollaborationServerSettings m_server;
    /// @brief 最新确认的统计汇总。
    /// @details 没有成功报告时保持空值，绘制层据此区分未加载与全零有效报告。
    nlohmann::json m_report;
    /// @brief 区分账户操作、回传数据和查询结果。
    Operation m_operation = Operation::Challenge;
    /// @brief 请求线程不访问面板成员，析构仅在应用关闭时等待。
    /// @details 句柄有效表示任务槽被占用，即使已就绪也要先由 UI 帧接管。
    std::future<nlohmann::json> m_job;
};

/// @brief 启动时建立本机创作统计，离线采集无需先打开周报。
EditorActivityPanel::EditorActivityPanel() : m_impl(std::make_unique<Impl>()) {}
/// @brief 回收本次应用的会话和缓冲，并在销毁时收束尚未完成的网络任务。
/// @warning std::async 的 future 可能在此等待，只在面板随应用销毁时发生。
EditorActivityPanel::~EditorActivityPanel() = default;

/// @brief 查询本地是否持有创作者会话，供状态栏和采集入口共用。
/// @warning UI 每帧调用，只读本线程的会话状态。
bool EditorActivityPanel::isSignedIn() const
{
    return !m_impl->m_token.empty();
}

/// @brief 从同一会话获取展览任务的独立副本。
/// @details 网络操作只借用任务持有的副本，凭据不进入 UI 字符串或日志。
std::optional<Network::GallerySession>
EditorActivityPanel::gallerySession() const
{
    if ( !isSignedIn() ) return std::nullopt;
    // 从同一份会话读取入口和令牌，任务不会把旧签发者的凭据送往新地址。
    const auto& server = m_impl->m_server;
    return Network::GallerySession{
        server.address, server.signalingPort, server.useTls, m_impl->m_token
    };
}

/// @brief 借用当前已确认的当日累计，避免在状态栏重读周报 JSON。
/// @warning 每帧只复制可空标量，空值由状态栏使用占位符显示。
std::optional<int> EditorActivityPanel::todaySeconds() const
{
    return m_impl->m_todaySeconds;
}

/// @brief 供帧循环判断本账号是否授权收集本机编辑活动。
/// @return 已登录且本机开关开启、尚未开始退出结算时为真。
/// @warning 每帧调用，只读取 UI 线程独占的字段。
bool EditorActivityPanel::isTracking() const
{
    // 本机偏好和会话都是 UI 线程内存；暂时的网络不可用不改变登录状态。
    return isSignedIn() && !m_impl->m_logoutRequested &&
           m_impl->m_outbox.tracking();
}

/// @brief 由主界面结算本帧来自用户的有效操作。
/// @warning 仅操作帧读时钟；跨编辑窗口仍使用同一个时间锚点。
void EditorActivityPanel::recordOperation()
{
    if ( isTracking() ) m_impl->observe();
}

/// @brief 推进账号会话和统计同步，独立于当前设置页是否显示。
/// @warning 帧末调用。正常帧不得阻塞等待请求或读取磁盘。
void EditorActivityPanel::update()
{
    // 确认网络应答后再调度下一批，持续封存本地记录并推进远端确认。
    // 绘制入口可以暂时不可见，帧末依然负责会话续期和所需的后台刷新。
    m_impl->tick();
}

/// @brief 在设置窗口已有的内容区域绘制账号与登录后的统计。
/// @warning 每帧读取内存快照，显式交互才会安排手动刷新。
/// @details 账号概览和统计二级页共享设置滚动容器，由导航切换正文。
void EditorActivityPanel::drawAccountSettings()
{
    const bool zh =
        Config::AppConfig::instance().getEditorSettings().language == "zh_cn";
    if ( std::exchange(m_impl->m_profileOpenRequested, false) ) {
        // 滚动属于正在绘制的设置正文，头像窗只提交意图。
        ImGui::SetScrollY(0.0F);
        m_impl->m_statisticsOpen = false;
        if ( m_impl->m_form.page() != EditorAccountForm::Page::Login ) {
            // 与从凭据页返回资料一致，放弃表单输入与其本地验证码上下文。
            m_impl->m_form.reset();
            m_impl->m_challenge.clear();
            m_impl->m_error.clear();
            m_impl->m_passwordResetCompleted = false;
        }
    }
    // 详情占用相同的设置正文，与资料页互斥；两页共用一个报告缓存。
    // 清除会话时丢弃子页状态，下一位创作者不会打开之前的详情。
    if ( isSignedIn() && m_impl->m_statisticsOpen ) {
        if ( m_impl->drawStatistics(zh) ) {
            m_impl->m_statisticsOpen = false;
            // 当前已返回外层设置容器，卡片不拥有自己的纵向滚动。
            // 切回较短的账号资料前重置旧详情页的滚动位置。
            ImGui::SetScrollY(0.0F);
        }
        return;
    }
    m_impl->drawAccount(zh);
    // 仅在已登录的资料正文提供入口。注册和编辑身份表单仍各自保留完整空间。
    if ( isSignedIn() && !m_impl->m_logoutRequested &&
         m_impl->m_form.page() == EditorAccountForm::Page::Login )
        m_impl->m_cloudSettings.draw(m_impl->m_server, m_impl->m_token);
}

/// @brief 取当前账户头像像素，供带作者署名的 PNG 使用。
/// @details 使用账号原始拼写比对谱面作者，避免把自己的头像贴给其他人。
/// @warning 只在显式导出时调用；返回值可在随后切换账户后独立存活。
std::shared_ptr<const ImagePixels> EditorActivityPanel::avatarFor(
    std::string_view author) const
{
    if ( !isSignedIn() || m_impl->m_profileName != author ) return {};
    return m_impl->m_avatar.snapshot();
}

/// @brief 在已登录的工作区栏位绘制头像按钮并记录资料定位请求。
/// @param side 工作区栏位计算的正方形边长。
/// @return 头像在本帧被激活，需要打开创作者设置时为真。
/// @warning UI 每帧借用当前纹理，只有激活时更新一次导航标记。
bool EditorActivityPanel::drawAvatar(float side)
{
    if ( !isSignedIn() || !m_impl->m_avatar.drawButton(side) ) return false;

    // 设置正文可能在下一帧才绘制，保留请求直至进入正确的滚动容器。
    m_impl->m_profileOpenRequested = true;
    return true;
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
