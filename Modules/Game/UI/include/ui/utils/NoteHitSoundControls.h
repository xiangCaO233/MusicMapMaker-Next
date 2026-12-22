#pragma once

#include "config/skin/translation/Translation.h"
#include "ui/utils/UIWidgetUtils.h"

#include <algorithm>
#include <imgui.h>
#include <iterator>

namespace MMM::UI
{
/// @brief 画笔和属性面板共用的采样组、单选音色控件。
/// @param bank 组号，零表示继承，负值只用于显示多选差异。
/// @param sound 音色序号，零表示未设置，负值也用于导入的组合音。
/// @param placement 区分放置偏好和已经选中的物件，避免误改另一侧。
/// @details 调用方只传入局部副本。控件不持有配置或实体引用，
/// 画笔由调用方发布新的配置，属性面板则按发生变化的列生成批量命令。
/// @warning 窗口可见时逐帧调用，仅借用当前值和翻译，不读取会话或磁盘。
inline void renderNoteHitSoundControls(int& bank, int& sound, bool placement)
{
    // 标题与选择框分行，窄面板仍可显示完整选项。控件标识不依赖译文。
    // 两个面板使用不同的 ID 域，切换焦点时不能复用另一侧的弹层状态。
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float width =
        std::max(1.0F, (ImGui::GetContentRegionAvail().x - spacing) * 0.5F);
    const float second = ImGui::GetCursorPosX() + width + spacing;
    ImGui::PushID(placement ? "NotePlacementSound" : "SelectedNoteSound");
    ImGui::TextUnformatted(placement
                               ? TR("ui.key_sound_tool.note_bank").data()
                               : TR("ui.key_sound_tool.selected_bank").data());
    ImGui::SameLine(second);
    ImGui::TextUnformatted(TR("ui.key_sound_tool.note_sound").data());

    // 与皮肤采样槽顺序一致。显式 Normal 和继承在 Soft 时间点上会产生不同结果。
    // 文本仅用于显示，数组下标才参与持久化，不能用本地化名字拼接资源键。
    // 每帧借用当前语言的未设置提示，不缓存可能已切换的译文。
    const auto* unset    = TR("ui.key_sound_tool.unset").data();
    const char* banks[]  = { unset, "Normal", "Soft", "Drum" };
    const char* sounds[] = { unset, "HitNormal", "Whistle", "Finish", "Clap" };

    /// @brief 混合状态只用作预览，不能当作“未设置”提交给整组选区。
    /// @warning 弹层展开时仅遍历固定选项，禁止在选项中加载或试听文件。
    const auto combo = [width](const char* id, int& value, const auto& items) {
        ImGui::SetNextItemWidth(width);
        // 混合值没有对应条目，不能将负序号夹取到第一项造成清除歧义。
        const int   count   = static_cast<int>(std::size(items));
        const char* preview = value >= 0 && value < count
                                  ? items[value]
                                  : TR("ui.key_sound_tool.mixed").data();
        if ( !FeedbackBeginCombo(id, preview) ) return;
        // 只有显式点击选项才改变该列，展开或取消下拉不产生历史动作。
        // 仅为已有单选定位键盘焦点，混合状态不预选任意一个物件的值。
        for ( int i = 0; i < count; ++i ) {
            if ( FeedbackSelectable(items[i], i == value) ) value = i;
            if ( i == value ) ImGui::SetItemDefaultFocus();
        }
        FeedbackEndCombo();
    };
    // 两列独立处理。更换组号后仍允许保持导入谱面的组合音位图。
    combo("##Bank", bank, banks);
    ImGui::SameLine(second);
    combo("##Sound", sound, sounds);
    ImGui::PopID();
}
}  // namespace MMM::UI
