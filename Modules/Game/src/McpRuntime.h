#pragma once

#include "mcp/LoopbackServer.h"
#include "ui/McpConnectionSettings.h"

#include <future>

namespace MMM::Game
{
/// @brief 管理单个桌面编辑器的 MCP 生命周期，配置与实际监听状态分开。
class McpRuntime
{
public:
    /// @brief 装配领域读写入口；构造时不开放监听。
    McpRuntime();

    /// @brief 按设置变化提交启停，在主线程接收完成信息。
    /// @warning 每帧调用。普通帧只查看标量；有任务时零等待检查。
    void update(bool enabled);

    /// @brief 回收未完成的启停和服务，在编辑器领域对象关闭之前调用。
    /// @warning 只在退出路径等待，设置切换不得调用。
    void stop();

private:
    /// @brief 在后台执行一次启动，任何失败均不发布地址或凭据。
    UI::McpConnectionInfo start();

    /// @brief 隔离监听、协议状态和连接的生命周期。
    Mcp::LoopbackServer m_server;
    /// @brief 启停串行消费，工作线程不直接访问设置或 ImGui。
    std::future<UI::McpConnectionInfo> m_transition;
    /// @brief 上一次提交的设置边沿，失败时不自动重复启动。
    bool m_requested{ false };
};
}  // namespace MMM::Game
