#pragma once

#include "mmm/editor/ProjectMediaRead.h"

namespace MMM::UI
{
/// @brief 域服务与现有 BPM 检测器之间的工具入口。
/// @warning 后台调用。创建和分析不打开 UI 或修改当前播放器。
/// @return 与项目媒体入口同一形状，只有结构化数据，无音频响应块。
Editor::ProjectMediaResult createChartFromTools(
    const nlohmann::json& arguments);
}  // namespace MMM::UI
