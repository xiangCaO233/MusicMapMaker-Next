#pragma once
#include <imgui.h>

namespace MMM::UI
{
struct AgentMessage;
struct AgentState;
namespace Agent::Chat
{
/// @brief 统一圆形工具入口的边长，随字体和控件内边距缩放。
/// @warning 每帧根据当前样式计算，不缓存上一个显示器的缩放。
float buttonSize();
/// @brief 点击区域与图标分离，ID 不依赖语言或当前状态。
/// @warning 每帧绘制；提示只在悬停时产生。
bool icon(const char* id, const char* glyph, const char* hint,
          bool primary = false);
/// @brief 只有标题过长时截断，尾部始终保留弹出菜单的箭头。
/// @warning 每帧测量短标题，不访问完整对话。
bool dropdown(const char* id, const char* title, float maxWidth);
/// @brief 展示最近一次真实输入占比；未知上限时不估算百分比。
/// @warning 每帧只读取三个计量值。
void usage(const AgentState& agent);
/// @brief 在历史留白中居中展示引导；返回用户是否希望打开设置。
/// @warning 仅空对话绘制，不创建来源或发送内容。
bool welcome(bool setup);
/// @brief 用户消息靠右着色，助手输出保留可点击的 Markdown 正文。
/// @warning 只传入已分页的单条消息，不从对话附件读取外部文件。
void message(const AgentMessage& entry);
/// @brief 按主题混合面板与文字颜色，让输入区域在浅色和深色下都有层次。
/// @warning 每帧计算，避免换肤后保留旧的底色。
ImVec4 surface(float amount);
}  // namespace Agent::Chat
}  // namespace MMM::UI
