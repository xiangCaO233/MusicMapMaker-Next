#pragma once

namespace MMM::UI::EditorActivity
{
/// @brief 开始收集这一帧内发生的本机写谱操作。
/// @warning UI 每帧只重置线程本地的标志，不访问其他线程。
void beginFrame(bool enabled);

/// @brief 是否正在收集，调用方可跳过命令分类等非必要工作。
/// @warning 命令热路径只读取 UI 帧的线程本地标志。
[[nodiscard]] bool isCollecting();

/// @brief 记录已触发的按钮或菜单项，并保留原有控件返回值。
/// @warning UI 控件热路径不查询焦点或读取时钟。
bool action(bool activated);

/// @brief 标记本帧存在有效操作，同帧多个操作共享一个时间锚点。
/// @warning 用于输入热路径，关闭统计时立即返回，不读时钟。
void record();

/// @brief 结算并关闭当前帧的收集，下一帧才能再次上报。
/// @warning UI 每帧调用，仅交换两个布尔值。
[[nodiscard]] bool finishFrame();

/// @brief 原样返回控件结果，同时记录明确属于编辑表单的输入。
/// @details 文字没有变化时，仍采集激活字段、移动插入光标和拖选文字。
/// 已激活的数值拖动在按住期间逐帧采集，即使吸附或边界使值不变。
/// @warning 必须紧接被观察的控件调用，且不得用于被动播放更新。
bool editControl(bool changed);
}  // namespace MMM::UI::EditorActivity
