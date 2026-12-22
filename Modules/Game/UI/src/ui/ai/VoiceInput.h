#pragma once

#include <chrono>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <vector>

struct SDL_AudioStream;
namespace MMM::UI::Agent
{
/// @brief 显式开始和停止的单次麦克风采集，原始音频仅保留在内存。
class VoiceInput
{
public:
    /// @brief 关闭视图之外的最后一道资源保护。
    ~VoiceInput();
    /// @brief 打开默认录音设备并请求单声道采样。
    /// @return 实际启动成功时返回 true。
    bool start();
    /// @brief 随帧检查上限，不在渲染线程读取采样。
    /// @warning 仅在录音期间比较单调时钟。
    bool expired() const;
    /// @brief 停止并取回有界的 WAV；取消时直接丢弃。
    std::string stop(bool discard);

private:
    /// @brief SDL 一体化流同时持有录音设备。
    SDL_AudioStream* m_stream{};
    /// @brief 上限用于防止长时间隐藏窗口积累数据。
    std::chrono::steady_clock::time_point m_deadline;
};
/// @brief 在工作线程读取用户明确选择的媒体，不将路径发往模型。
/// @param message 当前正在准备的模型消息。
/// @param paths 用户从选择器加入的附件路径。
/// @param audio 转写专用的内存 WAV，不能与普通聊天附件混用。
/// @return 空字符串表示所有附件均已编码，失败时调用方丢弃整条请求。
std::string attach(nlohmann::json&                 message,
                   const std::vector<std::string>& paths,
                   const std::string&              audio);
}  // namespace MMM::UI::Agent
