#include "ui/McpConnectionSettings.h"

#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

#include <utility>

/// @file McpConnectionSettings.cpp
/// @brief 桌面软件设置的本机服务小节。
/// @details UI 只修改期望状态，显示组合根发布的监听信息；
/// 复制凭据需要用户主动点选，正常绘制不显示令牌。
namespace MMM::UI
{
namespace
{
/// @brief 组合根和设置页都在 UI 线程，运行任务不得写此快照。
McpConnectionInfo connection;
}  // namespace

/// @brief 一次替换完整连接信息，避免端口沿用另一轮监听的令牌。
/// @param info 表示一个完整阶段；非 Ready 状态不携带上轮凭据。
void publishMcpConnection(McpConnectionInfo info)
{
    // 状态和数据替换在同一个主线程回调内完成，绘制无需跨线程加锁。
    connection = std::move(info);
}

/// @brief 软件设置中的桌面回环 MCP 区域。
/// @param enabled 保存的启停意愿，启动中的实际状态优先由快照表示。
/// @warning 每帧绘制只读状态，不发起网络握手或等待关闭。
bool drawMcpConnectionSettings(bool& enabled)
{
    // 折叠只改可见性。设置页关闭时后台继续服务或完成启停。
    if ( !ImGui::CollapsingHeader("本机 MCP 服务",
                                  ImGuiTreeNodeFlags_DefaultOpen) )
        return false;
    // 仅用户实际更改时保存。后台失败不会重写用户保存的启用意愿。
    const bool changed = FeedbackCheckbox("启用本机 MCP", &enabled);
    // 状态与开关分开显示，避免把后台退出过程或端口冲突误报为已经可用。
    // 开关在转换期间保持可操作，主循环按用户最新选择完成启停。
    switch ( connection.phase ) {
    case McpConnectionPhase::Starting:
        // 等取得实际监听端口后才提供可连接的地址和复制控件。
        ImGui::TextUnformatted("正在启动…");
        break;
    case McpConnectionPhase::Ready:
        // 关闭动作本帧即隐藏凭据；主循环下一轮发起停止。
        if ( enabled ) {
            // 地址可直接阅读；认证令牌只放入明确请求的剪贴板项。
            ImGui::TextUnformatted(connection.endpoint.c_str());
            if ( FeedbackButton("复制连接地址") )
                ImGui::SetClipboardText(connection.endpoint.c_str());
            ImGui::SameLine();
            // 令牌和地址分别复制，支持客户端把 URL 与请求头放在不同配置中。
            if ( FeedbackButton("复制访问令牌") )
                ImGui::SetClipboardText(connection.token.c_str());
            ImGui::TextWrapped(
                "客户端选择 Streamable HTTP，并添加 Authorization: Bearer "
                "<令牌>。");
        }
        break;
    case McpConnectionPhase::Stopping:
        // 已开始的工具调用可能需要收尾，保持可见阶段直到工作线程退出。
        ImGui::TextUnformatted("正在停止…");
        break;
    case McpConnectionPhase::Failed:
        // 用户取消勾选后立即隐藏上一轮失败信息。
        if ( enabled )
            ImGui::TextWrapped(
                "启动失败。请检查端口和启动配置，关闭后重新开启。");
        break;
    case McpConnectionPhase::Disabled:
        // 关闭后保留复选框；没有可连接地址时不显示操作按钮。
        break;
    }
    ImGui::Spacing();
    // 状态变化不写配置，只由设置页持久化开关的实际改动。
    return changed;
}
}  // namespace MMM::UI
