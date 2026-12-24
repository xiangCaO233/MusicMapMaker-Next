#include "AgentChatWidgets.h"

#include "config/skin/SkinConfig.h"
#include "config/skin/translation/Translation.h"
#include "ui/Icons.h"
#include "ui/ai/EditorAgent.h"
#include "ui/imgui/markdown/MarkdownRenderer.h"
#include "ui/utils/UIWidgetUtils.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string>
#include <string_view>

/// @file AgentChatWidgets.cpp
/// @brief 聊天窗口的消息排版与紧凑工具控件。
/// @details 所有坐标均来自当前停靠窗口，字高来自当前皮肤。
/// 自绘部分只提交图元，交互与导航仍由编辑器的反馈控件处理。
/// 调用方按会话和消息建立 ID 作用域，同一操作可以安全地用于多条消息。
namespace MMM::UI::Agent::Chat
{
namespace
{
/// @brief 使用固定的强调蓝，搭配高对比前景。普通控件沿用当前皮肤。
constexpr ImVec4 ACCENT{ .15F, .40F, .81F, 1.F };
/// @brief 标题和按钮只覆盖当前控件的样式，悬停与点击仍经统一反馈入口。
/// @param primary 仅用于发送和停止；禁用时 ImGui 仍负责降低不透明度。
/// @warning 每帧绘制，返回后允许调用方读取最后一项矩形。
/// @param id 隐藏标签，不能使用模型文本或文件名生成。
/// @param width 调用者已分配的像素宽度，包含左右留白。
/// @return 仅当反馈控件被激活时返回真。
/// @post 颜色和圆角恢复到父窗口状态，后续消息渲染不继承按钮样式。
bool flat(const char* id, float width, bool primary = false)
{
    const float size = buttonSize();
    // 半径取高度的一半，同一套绘制可用于圆形图标和胶囊形标题。
    // 去掉主题默认描边，避免透明按钮在空闲时仍显示一个矩形轮廓。
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, size * .5F);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.F);
    // 普通操作仅在悬停和按下时显出底色。
    // 主操作始终有底色，图标可以稳定使用白色前景。
    ImGui::PushStyleColor(ImGuiCol_Button, primary ? ACCENT : ImVec4{});
    ImGui::PushStyleColor(
        ImGuiCol_ButtonHovered,
        primary ? ImVec4{ .25F, .51F, .94F, 1.F } : surface(.13F));
    ImGui::PushStyleColor(
        ImGuiCol_ButtonActive,
        primary ? ImVec4{ .1F, .32F, .70F, 1.F } : surface(.19F));
    const bool clicked = FeedbackButton(id, { width, size });
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar(2);
    return clicked;
}

/// @brief 上箭头、麦克风用等比例线条绘制，无需额外安装字体。
/// @param center 按钮中心，避免文字基线使图形偏下。
/// @warning 图元提交到当前绘制列表，不创建图像资源。
/// @param id 发送和停止共享一个槽，其他无字形调用表示麦克风。
/// @param color 由按钮当前禁用状态及文本颜色合成，使用打包的顶点色。
/// @pre 调用者已提交可点击区域；本函数不改变布局或最后一项。
void symbol(std::string_view id, ImVec2 center, ImU32 color)
{
    auto& d = *ImGui::GetWindowDrawList();
    // 按点击目标缩放图形，留出圆形边缘的安全距离。
    // 低缩放时线宽至少为一个像素，防止箭头斜边消失。
    const float r     = buttonSize() * .22F;
    const float w     = std::max(1.F, r * .22F);
    const auto [x, y] = center;
    if ( id == "##AgentSend" ) {
        // 和停止方块共用同一个按钮位置，传输状态切换时周围控件保持稳定。
        d.AddLine({ x, y - r }, { x, y + r }, color, w);
        d.AddLine({ x - .83F * r, y - .15F * r }, { x, y - r }, color, w);
        d.AddLine({ x + .83F * r, y - .15F * r }, { x, y - r }, color, w);
    } else if ( id == "##AgentStop" ) {
        // 停止图标按对角线限制大小，四角不会触及圆形按钮边缘。
        // 使用实心图形以区别于下方带弧线的录音状态。
        d.AddRectFilled({ x - r * .74F, y - r * .74F },
                        { x + r * .74F, y + r * .74F },
                        color,
                        w);
    } else {
        // 麦克风的收音弧与底座之间留一段直线，低缩放仍能识别。
        d.AddRect({ x - .38F * r, y - 1.18F * r },
                  { x + .38F * r, y + .22F * r },
                  color,
                  r * .38F);
        // 屏幕纵坐标向下增长，零到半圈正好是下半弧。
        // 路径必须在提交下一段线条前描边并清空。
        d.PathArcTo(
            { x, y - .13F * r }, .75F * r, 0.F, std::numbers::pi_v<float>);
        d.PathStroke(color);
        d.AddLine({ x, y + .6F * r }, { x, y + 1.12F * r }, color, w);
    }
}

/// @brief 测量用户输入及本轮文件名形成一个气泡，宽度不超过当前列的八成。
/// @details 原始用户文本不经 Markdown 解释；文件名中含有 ## 也完整显示。
/// @warning 每帧只测量当前消息。裁剪区外只提交占位，不为长消息生成顶点。
/// @param entry 用户消息快照，附件仅含已记录的文件名。
/// @pre 已提交的消息至少有一段文字或一个附件。
/// @post 最后一项是整个气泡的矩形，供复制按钮推导命中区域。
void userBubble(const AgentMessage& entry)
{
    const float em    = ImGui::GetFontSize();
    const float width = ImGui::GetContentRegionAvail().x;
    // 先扣除左右内边距，再用剩余宽度对正文折行。
    // 分栏拖动时可用宽度可能短暂趋近零，零值会让文本测量关闭换行。
    const float wrap = std::max(1.F, width * .82F - 1.6F * em);
    const float gap  = .32F * em;
    ImVec2      text{};
    // 两遍使用同一个遍历顺序和换行宽度，避免用估算字符数裁切宽字形。
    // 同时支持纯附件和附带提示词两种消息。
    // 各段独立折行，不拼接长字符串，也不用换行符充当文件分隔符。
    const auto parts = [&](auto visit) {
        for ( const auto& file : entry.m_attachments ) visit(file);
        if ( !entry.m_text.empty() ) visit(entry.m_text);
    };
    parts([&](const std::string& line) {
        // 文件名和正文不是控件标签，因此保留井号之后的内容。
        // 最宽一段决定背景宽度，不能把多段宽度相加。
        const auto size =
            ImGui::CalcTextSize(line.c_str(), nullptr, false, wrap);
        text.x = std::max(text.x, size.x);
        text.y += size.y + gap;
    });
    // 测量时每段都计入了间隔，末段下方只应保留内边距。
    // 右对齐只消费剩余的正空间，防止单个宽字形把起点推到列外。
    const ImVec2 size{ text.x + 1.6F * em, text.y + 1.12F * em - gap };
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         std::max(0.F, width - size.x));
    // 占位同时负责推动布局与建立裁剪范围。
    // 即使这条消息在屏幕外，滚动条仍要计入其完整高度。
    ImGui::Dummy(size);
    if ( !ImGui::IsItemVisible() ) return;
    auto* draw = ImGui::GetWindowDrawList();
    auto  pos  = ImGui::GetItemRectMin();
    draw->AddRectFilled(pos,
                        ImGui::GetItemRectMax(),
                        ImGui::GetColorU32(ImVec4{ .09F, .24F, .47F, 1.F }),
                        em * 1.15F);
    // 背景先铺在整个占位框内，正文坐标再退回到内边距。
    // 文字直接提交绘制列表，避免多段文本重复推进窗口光标。
    pos.x += .8F * em;
    pos.y += .56F * em;
    parts([&](const std::string& line) {
        draw->AddText(ImGui::GetFont(),
                      em,
                      pos,
                      IM_COL32_WHITE,
                      line.c_str(),
                      nullptr,
                      wrap);
        pos.y +=
            ImGui::CalcTextSize(line.c_str(), nullptr, false, wrap).y + gap;
    });
}
}  // namespace

/// @brief 保证图标具有接近两行字高的点击目标，不取决于实际字形宽度。
/// @warning 不跨帧保存控件尺寸。
/// @return 已向上取整的像素值，布局预算和命中测试共用。
/// @note 控件内边距较大的皮肤仍保留其原生行高。
float buttonSize()
{
    return std::ceil(
        std::max(ImGui::GetFrameHeight(), ImGui::GetFontSize() * 1.88F));
}

/// @brief 使用窗口底色和正文色之间的小幅过渡，保持不透明以遮住下层内容。
/// @warning 不借用样式引用到下一帧。
/// @param amount 前景所占比例，调用端限制在零到一之间。
/// @return 可直接作为子窗背景使用的 RGBA 颜色。
ImVec4 surface(float amount)
{
    // 从主题的两端插值，使亮色主题的悬停颜色也有反差。
    // 不叠加原窗口透明度，防止停靠底图穿过输入区。
    const auto& bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    const auto& fg = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    return { bg.x + (fg.x - bg.x) * amount,
             bg.y + (fg.y - bg.y) * amount,
             bg.z + (fg.z - bg.z) * amount,
             1.F };
}

/// @brief 既支持皮肤中已有的字体图标，也支持发送和录音的线性图形。
/// @warning 仅对当前项使用绘制坐标；不要在反馈按钮与图标之间插入其他项。
/// @param id 同一工具条内唯一的按钮标识。
/// @param glyph 非空时来自皮肤字体，空值选择几何图形。
/// @param hint 可选提示；传空值时由上层根据设备状态给出说明。
/// @param primary 为真时使用强调色及白色图标。
/// @return 对应点击动作，不在此处执行请求或打开对话框。
bool icon(const char* id, const char* glyph, const char* hint, bool primary)
{
    const float size    = buttonSize();
    const bool  clicked = flat(id, size, primary);
    const auto  pos     = ImGui::GetItemRectMin();
    // 绘制列表使用最终颜色，显式经当前样式换算才能继承禁用透明度。
    // 中心按实际提交的命中框定位，和文本基线无关。
    const auto color =
        ImGui::GetColorU32(primary ? ImVec4{ 1, 1, 1, 1 }
                                   : ImGui::GetStyleColorVec4(ImGuiCol_Text));
    const ImVec2 center{ pos.x + size * .5F, pos.y + size * .5F };
    if ( glyph ) {
        // 正文字体可能只覆盖中英文。优先借用皮肤的图标字库，测量与绘制
        // 使用同一字体大小，否则侧栏缩放会让图标在按钮里偏移。
        auto* font = Config::SkinManager::instance().getFont("pure_icons");
        if ( font ) ImGui::PushFont(font, font->LegacySize);
        const auto dim = ImGui::CalcTextSize(glyph);
        ImGui::GetWindowDrawList()->AddText(
            { center.x - dim.x * .5F, center.y - dim.y * .5F }, color, glyph);
        if ( font ) ImGui::PopFont();
    } else
        symbol(id, center, color);
    // 禁用状态也需要解释麦克风或附件为何不可用。
    // 提示按普通字符串传入，翻译文本中的百分号不作格式符。
    if ( hint && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) )
        ImGui::SetTooltip("%s", hint);
    return clicked;
}

/// @brief 可变标题占用实际文本宽度，保留两侧内边距以及下拉标识。
/// @warning 通过绘制裁剪限制单行，用户标题不会成为控件 ID。
/// @param id 与菜单关联的固定标识。
/// @param title 当前会话名或模型显示名，允许包含用户文本。
/// @param maxWidth 已扣除相邻固定按钮后的空间。
/// @return 调用方是否应在当前帧打开弹出层。
bool dropdown(const char* id, const char* title, float maxWidth)
{
    const auto em = ImGui::GetFontSize();
    // 短标题只占文字和箭头的宽度，空白区域不拦截鼠标。
    // 极窄布局保留正宽度，避免负值被解释为从右侧计算大小。
    const float width = std::max(
        1.F, std::min(maxWidth, ImGui::CalcTextSize(title).x + 2.F * em));
    const bool hit = flat(id, width);
    const auto p   = ImGui::GetItemRectMin();
    const auto end = ImGui::GetItemRectMax();
    const auto y   = (p.y + end.y) * .5F;
    const auto x   = end.x - .72F * em;
    auto*      d   = ImGui::GetWindowDrawList();
    // 标题末尾截断只影响绘制，鼠标悬停仍能查看原始模型名或完整标题。
    // 裁剪与父窗口取交集，不能越过停靠区或滚动边界。
    // 不足以同时容纳文字和箭头时优先保留菜单入口。
    if ( width > 2.F * em ) {
        d->PushClipRect(p, { end.x - 1.28F * em, end.y }, true);
        d->AddText({ p.x + .5F * em, y - em * .5F },
                   ImGui::GetColorU32(ImGuiCol_Text),
                   title);
        d->PopClipRect();
    }
    // 箭头在文本裁剪区域之外单独提交。
    // 两侧斜线使用同一中心点，标题长短不会改变指示符朝向。
    const auto color = ImGui::GetColorU32(ImGuiCol_Text, .76F);
    d->AddLine(
        { x - .24F * em, y - .11F * em }, { x, y + .13F * em }, color, 1.4F);
    d->AddLine(
        { x + .24F * em, y - .11F * em }, { x, y + .13F * em }, color, 1.4F);
    if ( ImGui::IsItemHovered() ) ImGui::SetTooltip("%s", title);
    return hit;
}

/// @brief 单个圆环代替整行用量条，指针悬停可核对输入、输出和上限。
/// @warning 不根据草稿长度猜测用量；模型未报告上限时仅画空环。
/// @param agent 最近一次提供方报告的计量快照。
/// @details 圆弧仅表示输入占窗口上限的比例。输出量另列，
/// 避免把不同服务返回的生成计数重复计入上下文。
void usage(const AgentState& agent)
{
    const float side = buttonSize();
    const auto  pos  = ImGui::GetCursorScreenPos();
    // 环本身很小，悬停目标仍占用与相邻按钮相同的面积。
    // 只占位不响应点击，查询用量时不会误开模型列表。
    ImGui::Dummy({ side, side });
    const ImVec2 center{ pos.x + side * .5F, pos.y + side * .5F };
    const float  r = side * .184F;
    auto*        d = ImGui::GetWindowDrawList();
    d->AddCircle(center, r, ImGui::GetColorU32(ImGuiCol_Text, .24F), 24, 2.F);
    // 未知上限与零输入均保留底环，避免除零或绘制退化路径。
    // 用浮点数计算扇区，不能在除法后才转换整型结果。
    if ( agent.m_contextLimit > 0 && agent.m_inputTokens > 0 ) {
        const float ratio = std::clamp(
            float(agent.m_inputTokens) / float(agent.m_contextLimit), 0.F, 1.F);
        // 从十二点钟方向顺时针累计，上限之外仍在提示中保留原始数字。
        constexpr float PI = std::numbers::pi_v<float>;
        d->PathArcTo(center, r, -PI * .5F, PI * (2.F * ratio - .5F));
        d->PathStroke(ImGui::GetColorU32(ImGuiCol_Text), 0, 2.F);
    }
    // 按需构造提示，模型没有提供上限时不拼出虚假的百分比。
    // 保留输入输出原始计数，方便核对不同请求的开销。
    if ( ImGui::IsItemHovered() ) {
        ImGui::BeginTooltip();
        ImGui::Text("%s  %d / %d",
                    TR_CACHE("ui.agent.tokens").data(),
                    agent.m_inputTokens,
                    agent.m_outputTokens);
        if ( agent.m_contextLimit > 0 ) {
            ImGui::TextDisabled("%s", TR_CACHE("ui.agent.usage_hint").data());
            ImGui::Text("%d / %d", agent.m_inputTokens, agent.m_contextLimit);
        }
        ImGui::EndTooltip();
    }
}

/// @brief 空会话在可用空间中呈现简短引导，未配置提供源时给出设置入口。
/// @warning 每帧仅绘制固定长度的波形和本地化提示，不预取模型。
/// @param setup 仅在尚未配置任何连接时请求设置入口。
/// @return 用户是否点击了设置，具体导航由拥有工作区的调用者执行。
bool welcome(bool setup)
{
    const auto  area = ImGui::GetContentRegionAvail();
    const auto  x    = ImGui::GetCursorPosX();
    const float em   = ImGui::GetFontSize();
    // 不同语言下标题和按钮的宽度并不一致，分别居中。
    // 记录初始缩进，防止第二个控件重复叠加前一个控件的偏移。
    const auto center = [&](float width) {
        ImGui::SetCursorPosX(x + std::max(0.F, (area.x - width) * .5F));
    };
    // 小高度停靠区域优先呈现提示，不让装饰挤掉设置入口。
    if ( area.y > em * 10.F ) {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                             (area.y - em * 9.F) * .45F);
        auto                 p = ImGui::GetCursorScreenPos();
        constexpr std::array heights{
            .34F, .65F, 1.10F, .52F, .86F, .44F, .24F
        };
        for ( int i = 0; i < 7; ++i ) {
            // 七条波形以中间一条为原点，上下对称绘制。
            // 这里不读取录音数据，空会话也无需打开麦克风。
            const float mid = p.x + area.x * .5F + (i - 3) * em * .39F;
            const float h   = heights[i] * em;
            ImGui::GetWindowDrawList()->AddRectFilled(
                { mid - .115F * em, p.y + 1.2F * em - h },
                { mid + .115F * em, p.y + 1.2F * em + h },
                ImGui::GetColorU32(ImGuiCol_Text, .85F),
                em * .12F);
        }
        ImGui::Dummy({ 0, em * 3.F });
    }
    // 标题宽于侧栏时从左边界换行。
    // 已配置来源的空会话只保留引导，输入栏可直接选模型。
    const auto label = TR_CACHE("ui.agent.welcome").data();
    center(ImGui::CalcTextSize(label).x);
    ImGui::TextWrapped("%s", label);
    if ( !setup ) return false;
    const auto settings = TR_CACHE("ui.agent.settings").data();
    const auto width =
        std::min(area.x, ImGui::CalcTextSize(settings).x + 2.F * em);
    center(width);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, buttonSize() * .5F);
    const bool open = FeedbackButton(settings, { width, buttonSize() });
    ImGui::PopStyleVar();
    return open;
}

/// @brief 助手公开摘要可独立展开，正文沿用编辑器的 Markdown 链接处理。
/// @warning 仅显式点击才复制文本，不跟随流式输出改动剪贴板。
/// @param entry 当前页的一条快照，流式响应可能只有摘要或部分正文。
/// @pre 外层已按消息建立独立 ID，避免折叠状态在不同回复之间共享。
/// @details 复制使用原始文本，保留 Markdown 语法但不拼接推理摘要。
void message(const AgentMessage& entry)
{
    const bool user = entry.m_role == "user";
    if ( user ) {
        userBubble(entry);
        // 用户消息通常很短。把复制入口放在气泡左侧的留白中，悬停时显示，
        // 既不永久多占一行，也不在鼠标移向按钮时改变气泡的高度。
        const auto   p   = ImGui::GetItemRectMin();
        const auto   end = ImGui::GetItemRectMax();
        const ImVec2 control{ p.x - buttonSize(), p.y };
        // 整段悬停范围包含按钮本身，指针移出蓝色背景后仍能点击。
        // 仅含附件时不提供复制，避免用空串覆盖系统剪贴板。
        if ( !entry.m_text.empty() &&
             ImGui::IsMouseHoveringRect(control, end) ) {
            // 悬浮按钮不占历史行高，绘制后恢复气泡结束时的布局位置。
            // 如果不恢复，长消息下方的回复会移到气泡顶部。
            const auto next = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(control);
            if ( icon("##Copy",
                      ICON_MMM_COPY,
                      TR_CACHE("ui.agent.copy").data()) )
                ImGui::SetClipboardText(entry.m_text.c_str());
            ImGui::SetCursorScreenPos(next);
        }
    } else {
        // 摘要在正文前，折叠它时仍可正常阅读正在生成的文本。
        if ( !entry.m_reasoning.empty() &&
             ImGui::TreeNode("AgentReasoning",
                             "%s",
                             TR_CACHE("ui.agent.reasoning").data()) ) {
            ImGui::TextWrapped("%s", entry.m_reasoning.c_str());
            ImGui::TreePop();
        }
        // 不从模型返回的图片地址自动发起下载。
        if ( !entry.m_text.empty() )
            renderMarkdown(entry.m_text, { .images = nullptr });
    }
    // 助手正文可能包含链接和代码，提供独立复制行，不遮挡正文交互。
    // 空增量或仅有摘要的帧不创建无内容的复制操作。
    if ( !user && !entry.m_text.empty() ) {
        ImGui::PushStyleColor(ImGuiCol_Text,
                              ImGui::GetColorU32(ImGuiCol_Text, .60F));
        if ( icon("##Copy", ICON_MMM_COPY, TR_CACHE("ui.agent.copy").data()) )
            ImGui::SetClipboardText(entry.m_text.c_str());
        ImGui::PopStyleColor();
    }
    ImGui::Dummy({ 0, ImGui::GetFontSize() * .38F });
}
}  // namespace MMM::UI::Agent::Chat
