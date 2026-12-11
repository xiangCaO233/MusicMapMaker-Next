#include "EditorCreationProficiency.h"

#include "config/skin/translation/Translation.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>
#include <implot.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace MMM::UI
{
namespace
{
/// @brief 创作熟练度的最低时长与对应翻译入口。
/// @details 门槛与显示名成对维护。首次取得时长后才显示等级，累计零小时是新手。
/// 排名属于客户端展示，同一个已确认累计值在资料页和图中使用同一个条目。
/// 小时下限是包含端点的整数，避免曲线或格式化舍入改变选级结果。
struct CreationProficiency {
    /// @brief 整小时下限，达到该值时即进入本级。
    int m_hours;
    /// @brief 返回当前语言下的稳定字符串，按需取得单个徽标的译文。
    const char* (*m_title)();
    /// @brief 深色背景提供白字的可读对比，与皮肤颜色无关。
    std::uint32_t m_fill;
    /// @brief 描边用于表现颜色等级，并勾勒深色主题中的黑色徽标。
    std::uint32_t m_border;
};

/// @brief 按从低到高排列的八个指数分级整点。
/// @details 等级使用明确的整点门槛，客户端不计算浮点曲线或利用显示值反推等级。
/// 外边缘采用同色系的较亮色，深色底板保留正文对比度。
/// 配色与门槛放在同一个条目中，调整方案时不需要同步另一份等级顺序。
/// 译文切换只影响标签的测量宽度，等级颜色保持稳定。
constexpr std::array<CreationProficiency, 8> CREATION_PROFICIENCY{ {
    // 低段由绿经黄绿过渡到暗金，避免相邻段都呈同一种深绿色。
    { 0,
      [] { return TR_CACHE("ui.creator.proficiency.novice").data(); },
      IM_COL32(28, 101, 66, 255),
      IM_COL32(75, 169, 111, 255) },
    { 20,
      [] { return TR_CACHE("ui.creator.proficiency.beginner").data(); },
      IM_COL32(71, 99, 35, 255),
      IM_COL32(140, 170, 66, 255) },
    { 60,
      [] { return TR_CACHE("ui.creator.proficiency.skilled").data(); },
      IM_COL32(113, 91, 23, 255),
      IM_COL32(199, 158, 58, 255) },
    // 中段依次增加橙红色，维持底色与白色等级文字的对比。
    { 100,
      [] { return TR_CACHE("ui.creator.proficiency.professional").data(); },
      IM_COL32(145, 78, 22, 255),
      IM_COL32(226, 142, 58, 255) },
    { 150,
      [] { return TR_CACHE("ui.creator.proficiency.expert").data(); },
      IM_COL32(155, 58, 29, 255),
      IM_COL32(240, 117, 67, 255) },
    { 230,
      [] { return TR_CACHE("ui.creator.proficiency.veteran").data(); },
      IM_COL32(158, 38, 53, 255),
      IM_COL32(238, 98, 109, 255) },
    // 大师使用酒红，最高一档底板转黑并保留清晰的红色轮廓。
    { 350,
      [] { return TR_CACHE("ui.creator.proficiency.master").data(); },
      IM_COL32(105, 28, 50, 255),
      IM_COL32(205, 84, 113, 255) },
    { 500,
      [] { return TR_CACHE("ui.creator.proficiency.divine").data(); },
      IM_COL32(24, 15, 20, 255),
      IM_COL32(235, 69, 88, 255) },
} };

/// @brief 用服务端累计秒数找出已达到的最高等级。
/// @param duration 预先验证的非负累计秒数。
/// @return 对应的门槛与显示名入口，最高级没有时长上限。
/// @warning 每帧至多查找一次固定大小的表，不读取账户或网络状态。
constexpr const CreationProficiency& creationProficiencyAt(
    std::int64_t duration)
{
    // 秒数向下取整即可比较整小时门槛。门槛前一秒仍属于上一级。
    // 首个门槛为零，已校验的秒数总能取得至少一项。
    // 超过末项门槛时，查找指向表尾，前一项仍是最高级。
    // 使用投影比较记录内的门槛，记录顺序同时决定图的横轴等级。
    const auto higher = std::ranges::upper_bound(CREATION_PROFICIENCY,
                                                 duration / 3600,
                                                 {},
                                                 &CreationProficiency::m_hours);
    return *std::prev(higher);
}

// 编译时覆盖每个门槛与刚好差一秒的情况，并检查超过最高门槛后的等级。
// 保证零小时落在第一项，且取上界的前一项不会越过表首。
static_assert(CREATION_PROFICIENCY.front().m_hours == 0);
// 同时比较每个等级前后相邻秒，防止边界处理改成严格大于。
static_assert([] {
    // 若出现相同门槛，较低一档将无法独立取得，
    // 正好达到门槛的断言也会随之失败。
    // 测试直接从表取边界，修改门槛时保持对新分界前后一秒的覆盖。
    for ( std::size_t index = 0; index < CREATION_PROFICIENCY.size();
          ++index ) {
        const auto& tier     = CREATION_PROFICIENCY[index];
        const auto  boundary = tier.m_hours * 3600;
        if ( &creationProficiencyAt(boundary) != &tier ) return false;
        // 首档以下没有可传入的时长，只有其他档需要验证回退。
        if ( index > 0 && &creationProficiencyAt(boundary - 1) !=
                              &CREATION_PROFICIENCY[index - 1] )
            return false;
    }
    // 最高级没有下一门槛，验证超过表尾后仍选中最后一项。
    return &creationProficiencyAt(501 * 3600) == &CREATION_PROFICIENCY.back();
}());

/// @brief 徽标弹层的内部标识，语言与当前等级变更时保持不变。
/// @details 标识与绘制中的可见标题分开，使 Esc 和外部点击由 ImGui 处理，
/// 无需向账号状态追加持久化开关。
constexpr auto DETAILS_POPUP = "##CreatorProficiencyDetails";

/// @brief 按当前字体及可用宽度确定徽标大小，供按钮与图上节点使用。
/// @param title 本地化的徽标文字。
/// @param width 最大占位宽度。图表空间由调用方保证，按钮可在窄栏换行。
/// @return 包含上下和两侧留白的屏幕尺寸。
/// @pre 当前 ImGui 字体和皮肤样式已设置，宽度为正。
/// @details 当宽度足以容纳文字时，绘图和按钮会得到相同的自然宽度；
/// 同一套规则在资料被停靠到窄栏时也保留完整的换行高度。
/// @warning 每个可见徽标只测量一段短标签。
ImVec2 badgeSize(const char* title, float width)
{
    // 水平内边距取字号比例，极窄时为空间有限的译文让位。
    const float insetX   = std::min(ImGui::GetFontSize() * 0.5F, width * 0.2F);
    const float wrap     = std::max(1.0F, width - 2.0F * insetX);
    const auto  textSize = ImGui::CalcTextSize(title, nullptr, false, wrap);
    // CalcTextSize 可能向上取整，不能让尺寸经舍入后越过栏宽。
    return { std::min(width, textSize.x + 2.0F * insetX),
             textSize.y + 2.0F * ImGui::GetStyle().FramePadding.y };
}

/// @brief 在徽标底板内绘制文字和描边，两处显示使用同一圆角与颜色。
/// @param draw 已具有正确裁剪范围的按钮或图表绘制列表。
/// @param min 徽标左上角屏幕坐标。
/// @param max 徽标右下角屏幕坐标。
/// @param title 当前等级的译文，沿用测量阶段的换行宽度。
/// @param border 等级的独立描边色，保证黑底最高档在暗色皮肤上可辨识。
/// @param rounding 与当前已绘制底板相同的圆角。
/// @details 按钮底板由 FeedbackButton 绘制，折线节点的底板由绘图区绘制。
/// @warning 每帧只对已布局的徽标写入当前绘制列表。
void drawBadgeLabel(ImDrawList& draw, ImVec2 min, ImVec2 max, const char* title,
                    std::uint32_t border, float rounding)
{
    const float width  = max.x - min.x;
    const float insetX = std::min(ImGui::GetFontSize() * 0.5F, width * 0.2F);
    // 纵向遵循 FramePadding，使白字可同时对齐资料行的按钮基线。
    const float insetY = ImGui::GetStyle().FramePadding.y;
    draw.AddRect(min, max, ImGui::GetColorU32(border), rounding);
    // 深色底板提供对比度，图上等级和资料按钮均使用同一白色正文。
    draw.AddText(ImGui::GetFont(),
                 ImGui::GetFontSize(),
                 { min.x + insetX, min.y + insetY },
                 ImGui::GetColorU32(IM_COL32(255, 255, 255, 255)),
                 title,
                 nullptr,
                 std::max(1.0F, width - 2.0F * insetX));
}

/// @brief 在图的折点绘制一个完整的徽标，附带准确的小时门槛。
/// @param center 由 ImPlot 将等级与门槛换算得到的屏幕坐标。
/// @param draw 当前图表的裁剪区域内使用的绘制列表。
/// @param size 节点已测量的屏幕尺寸，须能容纳完整等级译文。
/// @param title 本地化节点名称，只在弹层帧内借用。
/// @param tier 用于绘制底板和标注坐标的同一个等级条目。
/// @param current 当前账号是否已处在此等级。
/// @pre ImPlot 已完成坐标轴设置并启用图表裁剪。
/// @warning 仅在详情展开时执行，在绘图区做固定数量的提交和悬停检查。
void drawPlotBadge(ImDrawList& draw, ImVec2 center, ImVec2 size,
                   const char* title, const CreationProficiency& tier,
                   bool current)
{
    // 以节点几何中心对齐折点，文字宽度的差异不影响各级位置。
    const ImVec2 min{ center.x - size.x * 0.5F, center.y - size.y * 0.5F };
    const ImVec2 max{ center.x + size.x * 0.5F, center.y + size.y * 0.5F };
    const float  rounding =
        std::min(ImGui::GetStyle().FrameRounding, size.y * 0.5F);
    if ( current ) {
        // 用第二道轮廓标示当前等级，仍保留等级自身的配色。
        // 轮廓画在徽标外缘，附加标记不会改变节点的底板或挡住文字。
        constexpr float halo = 3.0F;
        draw.AddRect({ min.x - halo, min.y - halo },
                     { max.x + halo, max.y + halo },
                     ImGui::GetColorU32(ImGuiCol_Text),
                     rounding + halo);
    }
    // 底板遮住折线经过节点的部分，保持等级字样清晰。
    draw.AddRectFilled(min, max, ImGui::GetColorU32(tier.m_fill), rounding);
    drawBadgeLabel(draw, min, max, title, tier.m_border, rounding);

    // 单位由纵轴提供，节点下方保留简短的精确整数，悬停时补充当前级提示。
    // 固定缓冲可容纳整数门槛；直接传入尾指针，避免场景绘制分配字符串。
    std::array<char, 16> value{};
    const char*          end =
        std::to_chars(value.data(), value.data() + value.size(), tier.m_hours)
            .ptr;
    // 数字与徽标分别居中，不随长短译名改变门槛所对应的横坐标。
    const float textWidth = ImGui::CalcTextSize(value.data(), end).x;
    draw.AddText({ center.x - textWidth * 0.5F, max.y + 4.0F },
                 ImGui::GetColorU32(ImGuiCol_Text),
                 value.data(),
                 end);
    // 先检查当前图是否可交互，横向滚动裁去的节点不可触发提示。
    if ( ImPlot::IsPlotHovered() && ImGui::IsMouseHoveringRect(min, max) ) {
        if ( current )
            ImGui::SetTooltip(
                "%s · %d h\n%s",
                title,
                tier.m_hours,
                TR_CACHE("ui.creator.proficiency.current").data());
        else
            ImGui::SetTooltip("%s · %d h", title, tier.m_hours);
    }
}

/// @brief 展示静态的分级示意，每级以徽标作为折线的标记。
/// @param current 从已确认时长选出的表内条目，用于判断哪个节点应高亮。
/// @details 横轴等距排列等级，纵轴的实际门槛来自与资料徽标共用的等级表。
/// 没有分级页的独立业务状态。关闭弹层后，分级图不处理输入或读取翻译。
/// 当前等级改变时，轮廓跟随下一帧的数据，弹层的打开状态保持稳定。
/// @warning 只在弹层内遍历八项。图数据大小固定，与写谱记录数量无关。
void drawDetails(const CreationProficiency& current)
{
    // 与调用点使用同一 ID 栈，并在弹层关闭时跳过图表布局。
    if ( !ImGui::IsPopupOpen(DETAILS_POPUP) ) return;
    // 横轴的数字是等级编号；门槛从唯一数据表获取，不由节点坐标推算。
    constexpr std::array<double, CREATION_PROFICIENCY.size()> levels{ 1, 2, 3,
                                                                      4, 5, 6,
                                                                      7, 8 };
    // 秒数只参与选级；绘线的数据本身只取可审阅的整时门槛。
    constexpr auto hours = [] {
        std::array<double, CREATION_PROFICIENCY.size()> values{};
        for ( std::size_t index = 0; index < values.size(); ++index )
            values[index] = CREATION_PROFICIENCY[index].m_hours;
        return values;
    }();

    // 按当前字体确定节点占位。超宽译文和窄窗口使用横向滚动，保留完整徽标。
    const float                            fontSize = ImGui::GetFontSize();
    std::array<const char*, levels.size()> titles{};
    std::array<ImVec2, levels.size()>      sizes{};
    float                                  widest = 0.0F;
    // 译文仅用在本帧，切换语言不会留下旧宽度。
    // 先测量完再定宽，末级文本的标点也能获得完整的占位。
    for ( std::size_t index = 0; index < sizes.size(); ++index ) {
        titles[index] = CREATION_PROFICIENCY[index].m_title();
        sizes[index]  = badgeSize(
            titles[index], ImGui::CalcTextSize(titles[index]).x + fontSize);
        widest = std::max(widest, sizes[index].x);
    }
    // 用最长徽标计算等距列宽。预留独立的坐标轴和端点留白，防止标签互相遮挡。
    const float chartWidth =
        (widest + fontSize * 0.8F) * levels.size() + fontSize * 4.0F;
    // 以工作区为上限，独立于当前设置停靠栏的宽度，避免弹层被挤出窗口。
    const auto* viewport = ImGui::GetMainViewport();
    const float popupWidth =
        std::min(chartWidth + fontSize * 3.0F, viewport->WorkSize.x * 0.94F);
    // 高度随字体放大，并给标题、窗口边距和关闭按钮留下可见空间。
    const float chartHeight =
        std::min(fontSize * 21.0F, viewport->WorkSize.y * 0.70F);
    // 只在打开时居中；后续帧仍根据工作区尺寸限制弹层大小。
    ImGui::SetNextWindowPos(
        viewport->GetWorkCenter(), ImGuiCond_Appearing, { 0.5F, 0.5F });
    ImGui::SetNextWindowSize({ popupWidth, 0.0F }, ImGuiCond_Always);
    if ( !ImGui::BeginPopup(DETAILS_POPUP) ) return;

    ImGui::SeparatorText(TR_CACHE("ui.creator.proficiency.details").data());
    // 只让画布横向滚动。标题与底部关闭入口始终在可见宽度内。
    // 需要滚动条才预留条高，避免把节点底部标注挤出可视区。
    const bool scroll = chartWidth > ImGui::GetContentRegionAvail().x;
    if ( ImGui::BeginChild(
             "##CreatorProficiencyChart",
             { 0.0F,
               chartHeight +
                   (scroll ? ImGui::GetStyle().ScrollbarSize : 0.0F) },
             ImGuiChildFlags_None,
             ImGuiWindowFlags_HorizontalScrollbar) ) {
        // 显式固定图宽，ImPlot 不会自动缩小节点间距。子窗口负责裁剪和滚动。
        const float width =
            std::max(chartWidth, ImGui::GetContentRegionAvail().x);
        if ( ImPlot::BeginPlot("##CreatorProficiencyLevels",
                               { width, chartHeight },
                               ImPlotFlags_NoLegend | ImPlotFlags_NoInputs |
                                   ImPlotFlags_NoMenus |
                                   ImPlotFlags_NoMouseText) ) {
            // 两端留出屏幕上的徽标占位。负值范围仅作留白，刻度从零开始。
            // 纵轴采用整百参考线，每个节点另带精确数字。
            // 读图时无需依靠网格去估算较小的时长差。
            constexpr double hourTicks[]{ 0, 100, 200, 300, 400, 500 };
            ImPlot::SetupAxes(TR_CACHE("ui.creator.proficiency.level").data(),
                              TR_CACHE("ui.creator.proficiency.hours").data());
            ImPlot::SetupAxesLimits(levels.front() - 0.65,
                                    levels.back() + 0.65,
                                    -80.0,
                                    hours.back() + 65.0,
                                    ImPlotCond_Always);
            // 坐标轴配置在绘线前完成；像素换算只使用本次绘图锁定的坐标轴。
            ImPlot::SetupAxisTicks(
                ImAxis_X1, levels.data(), static_cast<int>(levels.size()));
            ImPlot::SetupAxisTicks(ImAxis_Y1, hourTicks, 6);
            // 样式明确关闭内建标记，令彩色徽标成为可见的折线节点。
            ImPlot::PlotLine("##Thresholds",
                             levels.data(),
                             hours.data(),
                             static_cast<int>(levels.size()),
                             ImPlotSpec(ImPlotProp_Marker, ImPlotMarker_None));
            // 在 ImPlot 的裁剪矩形内叠画徽标，节点始终与折线使用同一坐标变换。
            ImPlot::PushPlotClipRect();
            auto& draw = *ImPlot::GetPlotDrawList();
            for ( std::size_t index = 0; index < levels.size(); ++index ) {
                // 比较表内条目的身份，避免当前等级与浮点图坐标的等值判断。
                const auto& tier = CREATION_PROFICIENCY[index];
                drawPlotBadge(draw,
                              ImPlot::PlotToPixels(levels[index], hours[index]),
                              sizes[index],
                              titles[index],
                              tier,
                              &tier == &current);
            }
            // 恢复图表裁剪后再结束绘图，后续控件不继承坐标轴边界。
            ImPlot::PopPlotClipRect();
            ImPlot::EndPlot();
        }
    }
    ImGui::EndChild();
    // 保留可点击的关闭入口，触屏上也能返回原来的资料与滚动位置。
    if ( FeedbackButton(TR_CACHE("ui.common.close").data()) )
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}
}  // namespace

/// @brief 在账号资料的累计时间旁绘制带详情入口的熟练度徽标。
/// @param timeText 已格式化且非空的累计时长。
/// @param duration 同一报告的非负累计秒数。
/// @warning 资料可见时每帧调用，仅使用界面状态和当前报告。
void drawCreationProficiency(const char* timeText, std::int64_t duration)
{
    // 按原始时长选级，先不处理其他七级的翻译和布局。
    const auto& tier  = creationProficiencyAt(duration);
    const auto* title = tier.m_title();
    const auto* label = TR_CACHE("ui.creator.activity.total").data();
    const auto& style = ImGui::GetStyle();
    const float width = std::max(1.0F, ImGui::GetContentRegionAvail().x);
    const auto  size  = badgeSize(title, width);

    // 先保证累计时长可按原宽度换行，空间不够时把徽标放在下一行。
    const float timeWidth   = ImGui::CalcTextSize(label).x +
                              ImGui::CalcTextSize("  ").x +
                              ImGui::CalcTextSize(timeText).x;
    const bool  inlineBadge = timeWidth + style.ItemSpacing.x + size.x <= width;
    // 横排时采用按钮的文本基线，换行则保留常规资料行的高度。
    if ( inlineBadge ) ImGui::AlignTextToFramePadding();
    ImGui::TextWrapped("%s  %s", label, timeText);
    if ( inlineBadge ) ImGui::SameLine();

    // 保留统一的键盘焦点、鼠标反馈和点击音效，使用匿名文字让等级改变时 ID
    // 保持稳定。
    const float rounding = std::min(style.FrameRounding, size.y * 0.5F);
    // 悬停颜色在深色底板基础上提亮，分级配色和描边仍可区分。
    const auto   fill = ImGui::ColorConvertU32ToFloat4(tier.m_fill);
    const ImVec4 hovered{
        fill.x + 0.08F, fill.y + 0.08F, fill.z + 0.08F, fill.w
    };
    // 仅替换本按钮的色彩，悬停渐变的时序由统一反馈入口维护。
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hovered);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                          ImGui::ColorConvertU32ToFloat4(tier.m_border));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, rounding);
    const bool opened = FeedbackButton("##CreatorProficiencyBadge", size);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(3);

    // 使用实际按钮矩形安放多行译文，绘制沿用资料页当前的裁剪状态。
    drawBadgeLabel(*ImGui::GetWindowDrawList(),
                   ImGui::GetItemRectMin(),
                   ImGui::GetItemRectMax(),
                   title,
                   tier.m_border,
                   rounding);
    // 提示和按钮共用最后一个 ImGui 项，鼠标与键盘焦点都对应这个徽标。
    ImGui::SetItemTooltip("%s",
                          TR_CACHE("ui.creator.proficiency.details").data());
    // 只在激活帧发起打开，后续由 ImGui 维护详情的显示和退出。
    if ( opened ) FeedbackOpenPopup(DETAILS_POPUP);
    drawDetails(tier);
}
}  // namespace MMM::UI
