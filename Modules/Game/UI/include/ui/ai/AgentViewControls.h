#pragma once

namespace MMM::UI
{
/// @brief 绘制模型管理页，凭据和记忆由智能体服务统一管理。
/// @warning 设置页可见时每帧调用；仅显式操作触发查询、写入和读取。
void drawAgentSettings();

/// @brief 绘制跨提供源选择器和思考强度，选择只更新下一次请求。
/// @warning 每帧可调用；模型目录仅在下拉菜单展开时遍历。
void drawAgentModelControls();

/// @brief 获取来源的可读名称，用于无用户别名的源和来源选择。
/// @param provider 智能体服务的稳定提供方标识。
/// @return 静态显示名称，未知标识保留传入字符串。
const char* agentProviderLabel(const char* provider);
}  // namespace MMM::UI
