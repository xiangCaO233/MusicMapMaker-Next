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

/// @brief 读取已发布的实际服务阶段，供通用设置登记可见行。
/// @warning 仅在主线程使用，不等待监听任务。
McpConnectionPhase mcpConnectionPhase();

/// @brief 在标准行的值列绘制地址，窄列显示复制按钮并在悬浮时给出完整地址。
/// @param width Clay 为值列分配的当前宽度。
/// @warning 每帧绘制，只有点击才写入剪贴板。
void drawMcpAddress(float width);

/// @brief 绘制令牌复制按钮，认证信息不作为可见文案。
/// @warning 每帧绘制，只有点击才写入剪贴板。
void drawMcpToken();

/// @brief 绘制非就绪阶段的简短状态。
/// @warning 每帧绘制，只读已经发布的阶段。
void drawMcpStatus();
}  // namespace MMM::UI
