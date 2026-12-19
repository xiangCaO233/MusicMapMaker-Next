#pragma once

#include <memory>

struct GLFWwindow;

namespace MMM::Graphic
{
class IWindowFrameAdapter;

/// @brief 检查当前 GLFW 是否提供自绘窗框所需的 Wayland 原生接口。
/// @details 仅在确认使用 Wayland 后查询，不创建额外显示连接。
[[nodiscard]] bool hasWaylandFrameSupport();

/// @brief 为已映射的正式主窗口创建 Wayland 交互适配器。
/// @param window GLFW 拥有的主窗口，必须晚于适配器销毁。
/// @return 无法获取顶层句柄时返回空，调用方应恢复系统装饰。
std::unique_ptr<IWindowFrameAdapter> createWaylandWindowAdapter(
    GLFWwindow* window);
}  // namespace MMM::Graphic
