#pragma once

#include <memory>

struct GLFWwindow;

namespace MMM::Graphic
{
/// @brief 对接平台输入法，保留 GLFW 对普通键盘和快捷键的派发。
/// @details 由图形上下文在同一窗口线程创建、调用和销毁。
class PlatformTextInput
{
public:
    /// @brief 先撤销平台回调，再由图形上下文释放窗口。
    virtual ~PlatformTextInput() = default;

    /// @brief 只绘制尚未确认的文本，不改变编辑器选区和撤销记录。
    /// @warning 每帧在业务控件绘制后调用，不得阻塞等待输入法。
    virtual void drawPreedit() const = 0;
};

#ifdef MMM_ENABLE_WAYLAND_CLIENT
/// @brief 为当前 ImGui 上下文接入 GLFW 的 Wayland 连接。
/// @param window 正式主窗口，生命周期覆盖整个输入会话。
/// @return 缺少 Wayland 原生句柄时返回空，保留普通字符回调。
std::unique_ptr<PlatformTextInput> createWaylandTextInput(GLFWwindow* window);
#endif
}  // namespace MMM::Graphic
