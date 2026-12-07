#pragma once

#include "mmm/annotation/BeatmapAnnotation.h"

#include <memory>
#include <optional>
#include <string>

namespace MMM::Logic
{
class IEditorAction;

/// @brief 建立单条谱面批注的可撤销动作，供界面与复合编辑共同使用。
/// @param before 新建时为空，否则保存包含作者和目标的完整旧值。
/// @param after 删除时为空，否则保存完整新值。
/// @param name 动作在历史中的显示名称。
/// @pre 两侧至少一侧有值；有两侧时它们必须使用同一个稳定 ID。
/// @note 构造动作不写入会话，由调用者在完成所有校验后统一提交。
std::unique_ptr<IEditorAction> makeBeatmapAnnotationAction(
    std::optional<BeatmapAnnotation> before,
    std::optional<BeatmapAnnotation> after, std::string name);
}  // namespace MMM::Logic
