#pragma once

namespace MMM::Config
{
/// @brief 读取 AppConfig 持久化的本机 MCP 启用意愿。
/// @warning 用于渲染主循环；只执行宽松原子读，不等待文件或配置锁。
[[nodiscard]] bool mcpEnabled() noexcept;

/// @brief 更新独立的客户端开关。普通设置保存入口负责持久化。
/// @param enabled 为真时允许编辑器启动本机监听。
void setMcpEnabled(bool enabled) noexcept;
}  // namespace MMM::Config
