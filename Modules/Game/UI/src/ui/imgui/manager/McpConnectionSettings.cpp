#include "ui/McpConnectionSettings.h"

#include "config/skin/translation/Translation.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

#include <utility>

/// @file McpConnectionSettings.cpp
/// @brief 通用设置行中的桌面本机服务控件。
/// @details 仅提供通用设置行右列控件，排版和开关持久化由软件页负责。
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

/// @brief 在构造本帧 Clay 布局前读取实际阶段。
/// @warning 每帧读取，状态只由同一 UI 线程更新。
McpConnectionPhase mcpConnectionPhase()
{
    return connection.phase;
}

/// @brief 显示并复制当前地址，按钮宽度匹配值列。
/// @warning 每帧绘制只访问发布快照，不触发网络调用。
void drawMcpAddress(float width)
{
    // 先按当前字体和样式测量原始地址，避免窄设置栏挤出框线。
    // 就绪后回调才会进入这里，视图借用状态持有的非空地址。
    const char* address = connection.endpoint.c_str();
    const float addressWidth =
        ImGui::CalcTextSize(address).x + ImGui::GetStyle().FramePadding.x * 2;
    // 完整地址始终可通过悬浮和复制取得；宽列直接用地址作为按钮标题。
    const char* label =
        addressWidth <= width
            ? address
            : TR_CACHE("ui.settings.software.mcp.copy_address").data();
    // 控件独占值列，按钮在两种显示状态都使用同一复制动作。
    // 完整值用于提示和剪贴板，不因缩窄面板而截断。
    if ( FeedbackButton(label, { width, 0 }) ) ImGui::SetClipboardText(address);
    Utils::renderTooltip(address);
}

/// @brief 根据明确的用户动作复制令牌，并提示客户端认证格式。
/// @warning 每帧绘制不会访问系统剪贴板，只有点击时才写入。
void drawMcpToken()
{
    // 提示只说明请求头格式，令牌不会被绘制或加入搜索文本。
    if ( FeedbackButton(
             TR_CACHE("ui.settings.software.mcp.copy_token").data()) )
        ImGui::SetClipboardText(connection.token.c_str());
    Utils::renderTooltip(
        TR_CACHE("ui.settings.software.mcp.client_hint").data());
}

/// @brief 在标准设置行显示启停反馈，错误处理说明放入提示以免挤压值列。
/// @warning 每帧绘制只读状态，不等待后台任务。
void drawMcpStatus()
{
    // 使用框内文本基线，使当前状态与同组的按钮和复选框对齐。
    ImGui::AlignTextToFramePadding();
    switch ( connection.phase ) {
    case McpConnectionPhase::Starting:
        // 等待监听成功之前，不显示任何地址和复制按钮。
        ImGui::TextUnformatted(
            TR_CACHE("ui.settings.software.mcp.starting").data());
        break;
    case McpConnectionPhase::Stopping:
        // 已在处理的请求可能仍在收尾，保留状态直到工作线程退出。
        ImGui::TextUnformatted(
            TR_CACHE("ui.settings.software.mcp.stopping").data());
        break;
    case McpConnectionPhase::Failed:
        // 单行状态在窄列中仍能阅读，排查说明由悬浮提示补充。
        ImGui::TextUnformatted(
            TR_CACHE("ui.settings.software.mcp.failed").data());
        Utils::renderTooltip(
            TR_CACHE("ui.settings.software.mcp.failed_hint").data());
        break;
    // 关闭时只需要开关，就绪时显示地址与凭据两行。
    // 软件页正常不会为这两个状态登记状态行。
    case McpConnectionPhase::Disabled:
    case McpConnectionPhase::Ready: break;
    }
}
}  // namespace MMM::UI
