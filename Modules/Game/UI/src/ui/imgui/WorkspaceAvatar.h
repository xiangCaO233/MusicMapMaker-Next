#pragma once

#include "ui/UIManager.h"

#include <imgui.h>

#include <algorithm>

namespace MMM::UI
{
/// @brief 放置独立头像窗，剩余窄栏矩形由侧边栏或工具栏继续使用。
/// @param manager 当前账号会话的头像只在本次绘制中借用。
/// @param railPos 原窄栏的屏幕左上坐标；头像置顶时会向下移动。
/// @param railSize 原窄栏的宽高；分离的头像与间距只从高度中扣除。
/// @param top 为真贴近标题栏，否则贴近状态栏。
/// @param side 首选头像正方形边长，超出栏宽时取栏宽。
/// @param gap 头像与栏之间保留的可见间距。
/// @details 在原本的栏宽内居中，四个位置共享一个跨帧窗口 ID。
/// 一次只会命中一处，切换位置后不保留旧窗口。
/// @warning 帧内只计算固定几何并复用现有头像，必须在设置栏自身窗口参数前调用。
inline void drawDetachedWorkspaceAvatar(UIManager& manager, ImVec2& railPos,
                                        ImVec2& railSize, bool top, float side,
                                        float gap)
{
    side               = std::min(side, railSize.x);
    const float extent = side + gap;
    // 极小窗口优先让原来的栏位至少容下一个工具，避免产生零高窗口。
    if ( side <= 0.0F || railSize.y < extent + side ) return;
    const ImVec2 position{ railPos.x + (railSize.x - side) * 0.5F,
                           top ? railPos.y : railPos.y + railSize.y - side };
    // 窗口紧贴头像的正方形按钮，接受点击但没有底板。
    // 圆形之外的像素由工作区背景透出，窗口不会参与停靠或 ini 恢复。
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowPos(position);
    ImGui::SetNextWindowSize({ side, side });
    // 单格不使用主题默认窗口尺寸和内边距，避免纹理绘制区域跑出屏幕。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 0.0F, 0.0F });
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, { 1.0F, 1.0F });
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0F);
    constexpr auto FLAGS =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground |
        ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoFocusOnAppearing;
    if ( ImGui::Begin("###WorkspaceCreatorAvatar", nullptr, FLAGS) )
        manager.drawEditorAccountAvatar(side);
    ImGui::End();
    ImGui::PopStyleVar(3);

    // 位置和大小同时改变，底端和顶端的缩减都只影响选择的这一条栏。
    if ( top ) railPos.y += extent;
    railSize.y -= extent;
}
}  // namespace MMM::UI
