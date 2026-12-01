#pragma once

#include <string>

namespace MMM::UI
{
/// @brief 软件设置展示的 MCP 实例阶段。
enum class McpConnectionPhase { Disabled, Starting, Ready, Stopping, Failed };

/// @brief 运行态连接信息，组合根只在主线程发布。
struct McpConnectionInfo {
    /// @brief 当前监听状态，避免已关闭的实例继续展示凭据。
    McpConnectionPhase phase{ McpConnectionPhase::Disabled };
    /// @brief Ready 时公开的 IPv4 回环连接地址。
    std::string endpoint;
    /// @brief 本次监听的临时密钥，仅通过明确的复制动作交给系统剪贴板。
    std::string token;
};

/// @brief 主线程接收运行时状态，不访问配置文件或监听句柄。
void publishMcpConnection(McpConnectionInfo info);

/// @brief 在软件设置绘制开关与连接控件；仅开关变更时返回 true。
/// @warning UI 热路径，只读主线程状态，复制和设置提交仅由显式点击触发。
bool drawMcpConnectionSettings(bool& enabled);
}  // namespace MMM::UI
