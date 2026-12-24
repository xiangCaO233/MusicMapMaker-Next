#pragma once

#include "ui/imgui/menu/interfaces/IMainMenuToggleItemActionHandler.h"

#include <memory>

namespace MMM::UI
{

/// @name 视图菜单开关动作工厂
/// @{
/// @brief 创建时间线窗口显示开关处理器。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createTimelineWindowToggleAction();

/// @brief 创建预览窗口显示开关处理器。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createPreviewWindowToggleAction();

/// @brief 创建主画布批注详情显示开关处理器。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createAnnotationDetailsToggleAction();

/// @brief 创建工具按钮文本显示开关处理器。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createToolLabelsToggleAction();

/// @brief 创建固定工具窗口开关处理器。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createFixedToolWindowToggleAction();

/// @brief 创建管理器标签显示开关处理器。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createManagerLabelsToggleAction();
#ifndef MMM_MOBILE
/// @brief 创建持有智能体停靠窗口的可见性开关。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createAgentWindowToggleAction();
#endif
/// @}

}  // namespace MMM::UI
