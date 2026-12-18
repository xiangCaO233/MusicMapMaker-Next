#pragma once

#include "ui/Icons.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

#include <algorithm>

namespace MMM::UI
{
/// @brief 为附件行和原生正文输入绘制同一个、随内容增高的背景。
/// @details 只扩展外观，不创建子窗口或新控件。输入 ID、输入法、选区与
/// 撤销历史始终归原文本框，粘贴后改变布局也能继续输入。
/// @warning 可见草稿每帧绘制，尺寸由调用方提前测量，不查询纹理。
class MessageInputFrame
{
public:
    /// @brief 从当前光标覆盖指定大小的区域，不占用布局空间。
    /// @param width 包含缩略图与正文在内的可见宽度。
    /// @param height 包含两者间距的高度，不能覆盖下方独立操作行。
    MessageInputFrame(float width, float height)
    {
        // 底板须先于缩略图绘制，使用调用者当前窗口的裁剪区域。
        // 此处不提交 Dummy，避免截走调用者下一项的键盘聚焦请求。
        const auto pos = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled(
            pos,
            { pos.x + width, pos.y + height },
            ImGui::GetColorU32(ImGuiCol_FrameBg),
            ImGui::GetStyle().FrameRounding);
        // 仅消除内层背景和边框，保留选择高亮、光标和滚动条的主题色。
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4{});
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0F);
    }

    /// @brief 发送按钮等外部控件须恢复主题的正常边框。
    ~MessageInputFrame()
    {
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }

    /// @brief 样式栈按当前绘制作用域成对出入，不转让所有权。
    MessageInputFrame(const MessageInputFrame&)            = delete;
    MessageInputFrame& operator=(const MessageInputFrame&) = delete;
};

/// @brief 在上一张预览的右上角覆盖移除入口，调用者为多图分配独立 ID。
/// @return 只报告点击，原始字节和待处理任务由对应草稿释放。
/// @warning 每帧只访问最后一个控件的几何信息，必须紧接缩略图调用。
/// @param tooltip 仅供悬停或键盘聚焦时解释移除动作，不占用正文行宽。
inline bool removePreviewButton(const char* tooltip)
{
    const auto start = ImGui::GetItemRectMin();
    const auto size  = ImGui::GetItemRectSize();
    const auto side  = std::min({ ImGui::GetFrameHeight(), size.x, size.y });
    // 在图片内定位，避免右端多出一列挤压窄栏正文。
    ImGui::SetCursorScreenPos({ start.x + size.x - side, start.y });
    // 图片的明暗与主题无关，小叉使用独立遮底，防止在浅色截图上消失。
    // 按钮落在预览内部，窄栏的可点区域不应超过缩略图本身。
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(.06F, .06F, .08F, .80F));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2{});
    // 继续使用统一反馈控件，使禁用状态、悬停和音效与发送入口一致。
    const bool remove = FeedbackButton(ICON_MMM_CLOSE, { side, side });
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    // 提示挂在按钮上，必须在恢复布局所需的占位项之前登记。
    ImGui::SetItemTooltip("%s", tooltip);
    // 恢复整张预览占用的矩形；下一张的 SameLine 不能以小叉为基准。
    ImGui::SetCursorScreenPos(start);
    ImGui::Dummy(size);
    return remove;
}
}  // namespace MMM::UI
