#include "EditorActivityCalendar.h"

#include "config/skin/translation/Translation.h"

#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <span>

namespace MMM::UI
{
namespace
{
/// @file
/// @brief 创作者日历的协议日期转换、快照校验与设置页绘制。
/// @details 服务端已有逐秒活动记录，不在客户端重新合并各设备的原始时间段。
/// 日期坐标和 UTC
/// 映射分开处理。前者用于月、周、日标签，后者用于查询正确的秒区间。
/// 查不到数据和确认当天为零秒有不同的显示状态，避免离线时误报用户没有创作。

/// @brief 混合当前皮肤的两种颜色，调用者保证权重介于零和一之间。
/// @param base 零时长格或较暗色阶所在的皮肤底色。
/// @param accent 当前主题强调色或正文色。
/// @param weight accent 在结果中的线性权重。
/// @return ImGui 绘制列表使用的颜色值，遵循全局透明度。
/// @warning 资料页每帧只生成五种固定颜色，不读取外部资源。
ImU32 blend(ImVec4 base, ImVec4 accent, float weight)
{
    // 主题色可能作为半透明控件底色使用。日历格彼此相邻，
    // 应先算不透明色阶，再由 ImGui 统一应用父视图的透明度。
    return ImGui::GetColorU32({ std::lerp(base.x, accent.x, weight),
                                std::lerp(base.y, accent.y, weight),
                                std::lerp(base.z, accent.z, weight),
                                1.0F });
}

/// @brief 以绝对时长确定色阶，保持刷新和跨设备查看时的颜色含义一致。
/// @param seconds 经过日长校验的非负秒数。
/// @return 零为无活动，正值分为短于 15 分钟、短于 1 小时、短于 3 小时和至少 3
/// 小时。
/// @warning 每帧按日格调用，仅比较有固定单位的已确认秒数。
std::size_t intensity(int seconds)
{
    // 单独保留零档，哪怕只写谱几秒，也与完全空白的一天区分。
    if ( seconds == 0 ) return 0;
    if ( seconds < 15 * 60 ) return 1;
    if ( seconds < 60 * 60 ) return 2;
    return seconds < 3 * 60 * 60 ? 3 : 4;
}

/// @brief 布局星期为行、周为列。区间外的前后空白不占活跃格子。
/// @param first 与秒数数组第一个元素对应的当地公历日期。
/// @param seconds 从旧到新的逐日数据；调用者保证整个区间已被确认。
/// @param colors 五档由少至多的颜色，与日历外的图例共享。
/// @param chinese 决定简体中文的月、星期、时长单位。
/// @details
/// 只要日历可见，就从当前尺寸重新计算格距。日期与秒数的顺序不依赖像素宽度。
/// @warning 每帧在一个绘制列表中提交有界的格子，无每格 ImGui 控件。
void drawCalendar(std::chrono::sys_days first, std::span<const int> seconds,
                  const std::array<ImU32, 5>& colors, bool chinese)
{
    using namespace std::chrono;
    constexpr int ROWS = 7;
    // std::chrono 星期编码从周日开始，界面使用周一起始。
    const int offset = (weekday{ first }.c_encoding() + 6) % ROWS;
    // 列数同时包含首周的占位索引。绘制只遍历实际覆盖的日期，
    // 因此首列星期一之前或末列今天之后不会出现虚假的零时长。
    const int columns = (offset + static_cast<int>(seconds.size()) + 6) / ROWS;
    const float line  = ImGui::GetTextLineHeight();
    const float label = ImGui::CalcTextSize(chinese ? "周三" : "Wed").x +
                        ImGui::GetStyle().ItemInnerSpacing.x;
    // 星期标签使用当前字体度量。文字放大后，周列与标签之间仍保留间距，
    // 缩窄到最小格距后才引入横向滚动，优先显示整个区间。
    const float gap = std::max(1.0F, line * 0.14F);
    const float pitch =
        std::clamp((ImGui::GetContentRegionAvail().x - label) / columns,
                   line * 0.56F,
                   line * 1.05F);
    const float side  = pitch - gap;
    const float width = label + pitch * columns;
    // 顶部单独留给月标，七行网格始终使用同样的步长。
    // 把滚动条的高度计入子区域，使窄栏仍可以看到最下面的一行。
    // 纵向将七行完整登记到父窗口，正常宽度下卡片底部没有额外空白。
    const float height = line + gap + pitch * ROWS;
    // 较窄的设置栏保留可辨认的格子尺寸，只让日历横向滚动。
    const float scroll = width > ImGui::GetContentRegionAvail().x + 1.0F
                             ? ImGui::GetStyle().ScrollbarSize
                             : 0.0F;
    if ( ImGui::BeginChild("##CreatorActivityCalendar",
                           { 0.0F, height + scroll },
                           ImGuiChildFlags_None,
                           ImGuiWindowFlags_HorizontalScrollbar |
                               ImGuiWindowFlags_NoBackground |
                               ImGuiWindowFlags_NoScrollWithMouse) ) {
        // Dummy 登记实际内容尺寸，也给日历提供一个整体悬浮区域。
        // 直接绘制的矩形由同一个子窗口裁剪，未出现数百个可聚焦元素。
        const auto origin = ImGui::GetCursorScreenPos();
        ImGui::Dummy({ width, height });
        const ImVec2 grid{ origin.x + label, origin.y + line + gap };
        auto*        drawList = ImGui::GetWindowDrawList();
        const auto   labelColor =
            blend(ImGui::GetStyleColorVec4(ImGuiCol_FrameBg),
                  ImGui::GetStyleColorVec4(ImGuiCol_Text),
                  0.66F);
        // 仅标注三行，格子仍覆盖每一周的七个当地日。
        const auto weekdays = chinese ? std::array{ "周一", "周三", "周五" }
                                      : std::array{ "Mon", "Wed", "Fri" };
        for ( std::size_t i = 0; i < weekdays.size(); ++i )
            drawList->AddText(
                { origin.x, grid.y + pitch * (2 * i) + (side - line) * 0.5F },
                labelColor,
                weekdays[i]);

        // 月份名称使用短格式，避免设置页稍窄就让标记与相邻月份重叠。
        // 年份信息仍在悬浮日期的完整公历文本中。
        const auto months =
            chinese ? std::array{ "1月", "2月", "3月", "4月",  "5月",  "6月",
                                  "7月", "8月", "9月", "10月", "11月", "12月" }
                    : std::array{ "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        // 月标使用日历日期，从首月跳到下个月，跨年和闰年无需单独处理。
        // 第一列可能只覆盖首月的一部分。以首日和月初中较晚的日期定位标记。
        const auto firstCivil = year_month_day{ first };
        auto       month      = firstCivil.year() / firstCivil.month();
        const auto end        = first + days{ seconds.size() };
        float      labelEnd   = grid.x;
        // 逐月向前最多十三次，按真实公历边界处理二月长度和闰年。
        for ( ; sys_days{ month / 1 } < end;
              month += std::chrono::months{ 1 } ) {
            const auto  day     = std::max(sys_days{ month / 1 }, first);
            const auto  index   = static_cast<int>((day - first).count());
            const auto  columnX = grid.x + pitch * ((offset + index) / ROWS);
            const auto* title =
                months[static_cast<unsigned>(month.month()) - 1];
            const auto textWidth = ImGui::CalcTextSize(title).x;
            const auto x = std::min(columnX, origin.x + width - textWidth);
            // 最末月可能只有一个星期格。将月份文字约束在图内，再检查与上一标签的间距。
            if ( x >= labelEnd ) {
                drawList->AddText({ x, origin.y }, labelColor, title);
                labelEnd = x + textWidth + gap;
            }
        }
        // 圆角只体现设置主题。所有天都使用同样的面积，
        // 不会因为某天有多个平台记录而得到更大的绘制区域。
        // 数组以日期为序，按周分组时仍使用同一个从首日开始的下标，
        // 避免视觉列上的日期因星期偏移而读取相邻格的时长。
        for ( std::size_t index = 0; index < seconds.size(); ++index ) {
            const int    slot = offset + static_cast<int>(index);
            const ImVec2 cell{ grid.x + pitch * (slot / ROWS),
                               grid.y + pitch * (slot % ROWS) };
            drawList->AddRectFilled(cell,
                                    { cell.x + side, cell.y + side },
                                    colors[intensity(seconds[index])],
                                    side * 0.18F);
        }

        // 一个命中区域足以定位日期。过滤月标、格间隙和首尾未覆盖日期。
        if ( ImGui::IsItemHovered() ) {
            const auto  mouse = ImGui::GetMousePos();
            const float x     = mouse.x - grid.x;
            const float y     = mouse.y - grid.y;
            // 先判断在矩形范围内，避免负坐标截断后被误识别成首列。
            // 命中逻辑复用绘制的 offset、pitch 和 side 三个量。
            if ( x >= 0 && y >= 0 && x < columns * pitch && y < ROWS * pitch ) {
                const int column = static_cast<int>(x / pitch);
                const int row    = static_cast<int>(y / pitch);
                const int index  = column * ROWS + row - offset;
                if ( index >= 0 && index < static_cast<int>(seconds.size()) &&
                     x - column * pitch < side && y - row * pitch < side ) {
                    // 仅在一个完整日格命中时转换日期并格式化秒数。
                    // 使用公历日数回推，夏令时切换不会改变显示日期。
                    const year_month_day date{ first + days{ index } };
                    const int            elapsed = seconds[index];
                    ImGui::SetTooltip(
                        chinese ? "%04d-%02u-%02u\n%d 小时 %02d 分 %02d 秒"
                                : "%04d-%02u-%02u\n%d h %02d m %02d s",
                        static_cast<int>(date.year()),
                        static_cast<unsigned>(date.month()),
                        static_cast<unsigned>(date.day()),
                        elapsed / 3600,
                        elapsed / 60 % 60,
                        elapsed % 60);
                }
            }
        }
    }
    ImGui::EndChild();
}

/// @brief 将相同的五档配色作为日历的右对齐图例。
/// @param colors 使用网格的五个色阶，顺序从零到最高强度。
/// @details 图例留在卡片正文，即使日历内容可滚动也能随时查看颜色含义。
/// @warning 资料页每帧只布局两个文本标签和一条固定长度的色阶。
void drawLegend(const std::array<ImU32, 5>& colors)
{
    const auto* less       = TR_CACHE("ui.creator.activity.less").data();
    const auto* more       = TR_CACHE("ui.creator.activity.more").data();
    const auto  gap        = ImGui::GetStyle().ItemInnerSpacing.x;
    const auto  side       = ImGui::GetTextLineHeight() * 0.60F;
    const auto  stripWidth = colors.size() * (side + 2.0F) - 2.0F;
    const float width      = ImGui::CalcTextSize(less).x +
                             ImGui::CalcTextSize(more).x + gap * 2 + stripWidth;
    // 以实际标签宽度计算可用空间，给较长的翻译留出完整宽度。
    const auto available = ImGui::GetContentRegionAvail().x;
    // 极窄时保留日历的完整行高和悬浮信息，不为图例引入第二条横向滚动条。
    if ( available < width ) return;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + available - width);
    ImGui::TextDisabled("%s", less);
    ImGui::SameLine(0.0F, gap);
    // 颜色色带由绘制列表提交，未生成用于点击或键盘导航的控件。
    // Dummy 占用完整字行高度，使右侧说明和左侧说明共享同一基线。
    const auto start    = ImGui::GetCursorScreenPos();
    auto*      drawList = ImGui::GetWindowDrawList();
    // 图例不受日历内横向滚动影响，两处始终使用同一组主题色。
    const float y = start.y + (ImGui::GetTextLineHeight() - side) * 0.5F;
    for ( std::size_t i = 0; i < colors.size(); ++i ) {
        const auto x = start.x + i * (side + 2.0F);
        drawList->AddRectFilled(
            { x, y }, { x + side, y + side }, colors[i], side * 0.18F);
    }
    ImGui::Dummy({ stripWidth, ImGui::GetTextLineHeight() });
    ImGui::SameLine(0.0F, gap);
    ImGui::TextDisabled("%s", more);
}
}  // namespace

/// @brief 逐日转换当地午夜，日长随时区和夏令时变化。
/// @return 适配控制帧上限的查询对象，不能构造当地日历时返回空 JSON。
/// @details 只提交该设备一次取样所得的当日范围。
/// 时间显示使用公历序号，服务端根据每一天的 UTC 界线聚合实际时长。
/// @details 本地日历坐标只用于显示；协议只传首个 UTC 秒和紧凑的逐日长度。
nlohmann::json EditorActivityCalendar::request()
{
    using namespace std::chrono;
    // 此方法由限频请求调度调用，系统日历转换不放在每帧绘制里。
    const auto now = std::time(nullptr);
    std::tm    local{};
    // 安全的本地时间接口写入调用方缓冲，避免传统 localtime 静态存储的竞争。
    // 转换失败时不提交查询，调用方可以保留最近一次成功快照。
#if defined(_WIN32)
    if ( ::localtime_s(&local, &now) != 0 ) return nullptr;
#else
    if ( !::localtime_r(&now, &local) ) return nullptr;
#endif
    // 系统本地日历只在请求起点读取一次。构造查询跨过午夜也不改变显示标签。
    // sys_days 只表示公历日期，实际 UTC 日界另用 mktime 生成。
    const auto today      = sys_days{ year{ local.tm_year + 1900 } /
                                      (local.tm_mon + 1) / local.tm_mday };
    m_requestedStart      = today - days{ DAY_COUNT - 1 };
    std::int64_t start    = 0;
    std::int64_t previous = 0;
    // 365 个日期对应 366 个当地午夜。循环最后一项只用于计算末日长度。
    // 先把当地日期各自归一化，再用相邻 UTC 值相减，避免跨月手算天数。
    for ( std::size_t i = 0; i <= DAY_COUNT; ++i ) {
        auto day    = local;
        day.tm_hour = day.tm_min = day.tm_sec = 0;
        day.tm_mday += static_cast<int>(i) - static_cast<int>(DAY_COUNT - 1);
        // 复用当地日期的时区规则，不把今天的夏令时标记复制到所有边界。
        day.tm_isdst = -1;
        // 允许 mktime 归一化超出当月的日号，调用端无需计算某月有几天。
        // 负结果不能作为合法的 UTC 秒，失败时不发送部分边界。
        const auto boundary = static_cast<std::int64_t>(std::mktime(&day));
        if ( boundary < 0 ) return nullptr;
        // 只发送一次完整的 UTC 起点。后续日长至多五位数，
        // 365 项和账号令牌一起仍低于既有 4 KiB 控制帧。
        if ( i == 0 ) {
            start = boundary;
        } else {
            const auto length = boundary - previous;
            // 与周报和服务端保持相同的可接纳范围。
            // 验证失败后不发送部分结果，下一次调用会重新生成所有边界。
            if ( length < 23 * 3600 || length > 25 * 3600 ) return nullptr;
            m_requestedLengths[i - 1] = static_cast<int>(length);
        }
        previous = boundary;
    }
    return { { "type", "activity_calendar" },
             { "start", start },
             { "dayLengths", m_requestedLengths } };
}

/// @brief 只接纳与当前请求日序相符的完整数组。
/// @param reply 当前账号请求返回的服务端对象或传输错误。
/// @return 数据可用或服务端缺少能力时为真，暂时失败可更早重试。
/// @details 只在调用者取出单个在途请求后执行，期间日期边界不被下一次刷新改写。
/// @details 暂时断网或收到不完整数据时，不用一组空格覆盖旧快照。
bool EditorActivityCalendar::accept(const nlohmann::json& reply)
{
    // 旧服务返回 unknown_action 时仍能响应周报。用独立状态展示日历能力，
    // 不让兼容性错误覆盖账号和本周统计的状态。
    if ( reply.contains("error") && reply["error"] == "unknown_action" ) {
        m_state = State::Unsupported;
        return true;
    }
    m_state = State::Failed;
    // 旧服务可能返回不同的数据形状，缺失日期不会被补成已确认的零。
    // 只在结构和长度都正确后读取数组。
    const auto found = reply.find("days");
    if ( found == reply.end() || !found->is_array() ||
         found->size() != DAY_COUNT )
        return false;
    // 在独立快照上完成全量校验；即使最后一天无效，也保留原来完整的 365 天。
    Snapshot snapshot;
    snapshot.m_firstDay = m_requestedStart;
    for ( std::size_t i = 0; i < DAY_COUNT; ++i ) {
        // 用请求时冻结的当地日长防止越界转换，长日仍能展示完整时长。
        const auto& value = (*found)[i];
        if ( !value.is_number_integer() || value < 0 ||
             value > m_requestedLengths[i] )
            return false;
        // 已校验本地日长上界，所有格子可以安全按整数秒展示。
        snapshot.m_seconds[i] = value.get<int>();
    }
    // 所有日格都有效才一次性发布，绘制不会观察到一半旧数据和一半新数据。
    m_snapshot = snapshot;
    m_state    = State::Available;
    return true;
}

/// @brief 公开图使用服务端的自然日索引，不套用本机时区或私人日历的日期。
/// @details 仅在主页应答到达时调用。服务端固定日长，不发生夏令时偏移。
bool EditorActivityCalendar::acceptPublic(const nlohmann::json& reply)
{
    const auto first = reply.find("firstDay");
    // 有界公历范围避免日期标签在异常数据下溢出，末日也须有合法年份。
    using namespace std::chrono;
    constexpr auto LAST_START =
        sys_days{ year{ 9999 } / December / 31 } - days{ DAY_COUNT - 1 };
    if ( first == reply.end() || !first->is_number_unsigned() ||
         *first > LAST_START.time_since_epoch().count() )
        return false;
    m_requestedStart = sys_days{ days{ first->get<int>() } };
    m_requestedLengths.fill(86400);
    // 保留原有的整页长度及每格时长校验，不接受只传来一部分的图表。
    return accept(reply) && m_state == State::Available;
}

/// @brief 首次加载显示状态，已确认快照使用当前设置页皮肤着色。
/// @param chinese 确定日期标签和时长单位的显示方式。
/// @details 配色取当前主题而非缓存时的主题，切换皮肤不用重查日历。
/// @warning 每帧只读取会话内存。只在图格被悬停时格式化当天数据。
void EditorActivityCalendar::draw(bool chinese) const
{
    ImGui::TextUnformatted(TR_CACHE("ui.creator.activity.calendar").data());
    // 没有有效响应时列出加载、离线或版本状态，不绘制一块可能被误读成零活跃的网格。
    if ( !m_snapshot ) {
        const auto* message = TR_CACHE("ui.creator.activity.loading").data();
        if ( m_state == State::Unsupported )
            message = TR_CACHE("ui.creator.activity.unsupported").data();
        else if ( m_state == State::Failed )
            message = TR_CACHE("ui.creator.activity.unavailable").data();
        ImGui::TextWrapped("%s", message);
        return;
    }
    // 沿用皮肤的输入底色和链接强调色。按钮或表头激活色可能仍接近背景，
    // 链接色本身需要具备可读的前景对比，适合作为日历的时长色阶。
    // 输入底色表示没有活动。同值日期在换主题后仍使用相同等级。
    // 最高档借用对比鲜明的正文色，与中间的选中态区分开。
    const auto       empty  = ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
    const auto       accent = ImGui::GetStyleColorVec4(ImGuiCol_TextLink);
    const auto       text   = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    const std::array colors{ blend(empty, accent, 0.0F),
                             blend(empty, accent, 0.42F),
                             blend(empty, accent, 0.68F),
                             blend(empty, accent, 1.0F),
                             blend(accent, text, 0.50F) };
    drawCalendar(
        m_snapshot->m_firstDay, m_snapshot->m_seconds, colors, chinese);
    // 数据先于图例绘制，日历仍在加载时不会出现一条难以解释的孤立色带。
    drawLegend(colors);
}
}  // namespace MMM::UI
