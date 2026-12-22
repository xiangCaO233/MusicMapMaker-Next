#pragma once

#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::AI
{
struct Request;
struct Callbacks;
/// @brief 只允许 ChatGPT 登录与官方 OpenAI 模型提供商的 Codex 参数。
std::vector<std::string> subscriptionCodexArguments();
/// @brief 验证官方 Claude Code 当前真正使用 claude.ai 登录，而非 API 凭据。
bool subscriptionClaudeAuthenticated(const nlohmann::json& status);
/// @brief 构造官方 Claude Code 的无原生工具参数，用于离线检查隔离策略。
/// @details 仅模型设置进入 argv，用户上下文全部通过 stdin 发送。
std::vector<std::string> subscriptionClaudeArguments(const Request& request);
/// @brief 构造只有宿主动态工具的临时 Codex 会话。
/// @details 此请求不包含用户谱面；只有响应确认隔离后才发送聊天内容。
nlohmann::json subscriptionThread(const Request& request);
/// @brief 只有官方 ChatGPT 登录可用于订阅来源，拒绝 API 和云平台计费。
bool subscriptionChatGpt(const nlohmann::json& result);
/// @brief 在模型发现响应中精确匹配模型并读取其声明的音频能力。
/// @details 缺失 inputModalities 不默认启用，不能从模型名称猜测。
bool subscriptionAudioModel(const nlohmann::json& result,
                            std::string_view      model);
/// @brief 检查本轮附件是否包含音频，以决定是否需要查询模型能力。
bool subscriptionHasAudio(const Request& request);
/// @brief 检查 CLI 是否明确确认动态工具隔离，旧版本不能默认为支持。
bool subscriptionIsolated(const nlohmann::json& response);
/// @brief 将编辑器对话编码成当前临时会话的输入，不注入文件系统路径。
/// @return 不支持或未授权的媒体返回空数组和错误，避免静默丢弃上下文。
nlohmann::json subscriptionInput(const Request& request, std::string& error,
                                 bool audioEnabled = false);
/// @brief 处理已知流通知，只公开服务端提供的推理摘要。
/// @return 结束通知返回 true；其余事件不改变传输生命周期。
bool subscriptionEvent(const nlohmann::json& event, const Callbacks& callbacks);
}  // namespace MMM::AI
