#pragma once

#include <nlohmann/json_fwd.hpp>

#include <filesystem>
#include <stop_token>

namespace MMM::UI::Agent
{
/// @brief 在后台读取获准音频并提取节奏与有界的强起音摘要。
/// @param audio 用户明确提供的本机音频路径。
/// @param stop 取消标记，解码块之间检查。
/// @return 返回时长、起音摘要及可测得的 BPM，失败时包含 error。
/// @warning 可能执行完整音轨解码，必须运行在任务线程，不得在绘制路径调用。
nlohmann::json analyzeAgentAudio(const std::filesystem::path& audio,
                                 std::stop_token              stop);
}  // namespace MMM::UI::Agent
