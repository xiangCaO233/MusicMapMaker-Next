#pragma once

#include "ui/Icons.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

namespace MMM::UI
{
/// @brief 在列表底部绘制谱面管理器和展览馆共用的加号入口。
/// @param size 按钮的完整点击尺寸。调用方负责为固定页脚留出空间。
/// @return 由统一反馈控件确认本帧点击时返回真。
/// @details 手绘底色以获得与整行悬浮反馈相同的边界，不额外生成输入区域。
/// 保留统一的音效、键盘反馈及可访问宽度。
/// 页脚不依赖列表的缩进或滚动位置，坐标由调用方提供。
/// 加号是统一的 UI 字形，功能差异由调用方的悬浮提示说明。
/// @warning 在可见列表的每帧调用，仅使用当前窗口样式和绘制队列。
inline bool fullWidthAddButton(const ImVec2& size)
{
    const auto&  style = ImGui::GetStyle();
    const ImVec2 pos   = ImGui::GetCursorScreenPos();
    const ImVec2 end{ pos.x + size.x, pos.y + size.y };

    // 先画弱背景，再让透明按钮叠加悬浮及按下样式。
    // 弱背景从主题颜色取得，深浅主题都保留原有的对比关系。
    ImVec4 background = style.Colors[ImGuiCol_FrameBg];
    // 整个目标矩形都给出悬浮反馈，包括加号周围的空白。
    background.w *= ImGui::IsMouseHoveringRect(pos, end) ? 0.75F : 0.5F;
    ImGui::GetWindowDrawList()->AddRectFilled(
        pos,
        end,
        ImGui::ColorConvertFloat4ToU32(background),
        style.FrameRounding);

    ImGui::PushStyleColor(ImGuiCol_Text, style.Colors[ImGuiCol_TextDisabled]);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1, 1, 1, 0.1F));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1, 1, 1, 0.2F));
    // 固定尺寸样式把图标对齐到可点击区域中央。
    Utils::pushFixedButtonStyleVars();
    const bool pressed = FeedbackButton(ICON_MMM_PLUS, size);
    // 局部样式在返回前恢复，随后可用同一控件绘制悬浮提示。
    Utils::popFixedButtonStyleVars();
    ImGui::PopStyleColor(4);
    return pressed;
}
}  // namespace MMM::UI
