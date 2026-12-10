#include "ui/interaction/EditorActivityInput.h"

#include <imgui.h>

#include <utility>

namespace MMM::UI::EditorActivity
{
namespace
{
/// @brief 只有 UI 帧的有效输入窗口内才接受事件；任务线程的默认状态始终关闭。
thread_local bool s_enabled = false;
/// @brief 同一帧可经过多条提交路径；重复报告不会增加时长或引入多次读时钟。
thread_local bool s_hasOperation = false;
}  // namespace

/// @brief 进入应用自己的 ImGui 帧后开启收集，且只在用户授权后启用。
/// @warning 每帧调用，只更新 UI 线程本地状态。
void beginFrame(bool enabled)
{
    // 与 ImGui 帧同步初始化，让菜单、辅助窗口和画布共享唯一采集边界。
    // 上一帧的输入不再写入下一帧，延迟到达的后台结果也不能补记。
    s_enabled      = enabled;
    s_hasOperation = false;
}

/// @brief 关闭统计或退出当前帧后跳过全部命令分析。
/// @warning 热路径读取线程本地状态，不加锁。
bool isCollecting()
{
    return s_enabled && !s_hasOperation;
}

/// @brief 按钮、菜单或离散选项成功触发时才记录。
/// @warning 每帧复用原有触发结果，不重复检查鼠标键状态。
bool action(bool activated)
{
    if ( activated ) record();
    return activated;
}

/// @brief 标记一个来自本机用户的有效操作。
/// @warning 操作热路径只写线程本地标志，不访问会话、磁盘或系统时钟。
void record()
{
    if ( s_enabled ) s_hasOperation = true;
}

/// @brief UI 提取输入标志后结束采集，后续网络回调不能成为操作。
/// @warning 每帧调用，不访问跨线程状态。
bool finishFrame()
{
    s_enabled = false;
    return std::exchange(s_hasOperation, false);
}

/// @brief 复用控件的单次绘制结果，并识别没有改动文本的光标操作。
/// @warning 控件热路径已采集本帧后直接返回，无需重复解析键盘状态。
bool editControl(bool changed)
{
    // 时间线表格可能含大量输入框。本帧结算过或未授权时，连输入状态也不用查询。
    if ( !s_enabled || s_hasOperation ) return changed;

    // 字段已不活跃时仍可能在这一帧提交新值；其他输入必须由该字段持有。
    // 字符和步进由控件返回结果报告；导航不改文本，单独读取光标操作。
    // 方向键支持重复，而鼠标挪动必须先进入字段所属的拖选手势。
    // 文本框即使保持焦点，也不会因空闲、闪动的光标或程序刷新而累计。
    // macOS 的全选走 Super，其他平台通常走 Control。
    // 多窗口共享此函数，只有最后提交的活跃控件能把键盘输入归到当前字段。
    if ( changed || (ImGui::IsItemActive() &&
                     (ImGui::IsItemClicked() ||
                      ImGui::IsMouseDragging(ImGuiMouseButton_Left) ||
                      ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_RightArrow, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_UpArrow, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_DownArrow, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_Home, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_End, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_PageUp, true) ||
                      ImGui::IsKeyPressed(ImGuiKey_PageDown, true) ||
                      ((ImGui::GetIO().KeyCtrl || ImGui::GetIO().KeySuper) &&
                       ImGui::IsKeyPressed(ImGuiKey_A)))) )
        record();
    return changed;
}
}  // namespace MMM::UI::EditorActivity
