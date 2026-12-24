#include "AgentAudioAnalysis.h"

#include "config/Utf8Path.h"
#include "ui/imgui/menu/actions/tools/BpmAutoDetector.h"

#include <ice/config/config.hpp>
#include <ice/manage/AudioBuffer.hpp>
#include <ice/manage/dec/IDecoderInstance.hpp>
#include <ice/manage/dec/ffmpeg/FFmpegDecoderFactory.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

/// @file AgentAudioAnalysis.cpp
/// @brief 对已授权的本地音频进行节奏和强起音分析。
/// @details 使用独立 FFmpeg 解码器，不借用播放器状态，也不联网。
/// 保留有界的单声道 PCM 供既有 BPM 检测器分析，同时仅缓存固定数量的起音点。
namespace MMM::UI::Agent
{
namespace
{
/// @brief 对解码器或输入失败统一返回机器可读的错误。
nlohmann::json failure(const char* reason)
{
    return { { "error", reason } };
}

/// @brief 在约百毫秒的能量窗口内选择明显强于局部背景的起音。
/// @details 候选间距和总数量均受限，长音乐不会产生无限大的工具响应。
std::vector<double> strongOnsets(const std::vector<float>& samples,
                                 std::uint32_t sampleRate, std::stop_token stop)
{
    constexpr std::size_t WINDOW_MS  = 100;
    constexpr std::size_t MAX_ONSETS = 256;
    // 使用 size_t 参与乘法，采样率先经过调用方范围校验。
    // 因此窗口大小既不会因整数溢出变成零，也不会超出有界音频样本。
    const auto window = std::max<std::size_t>(1, sampleRate * WINDOW_MS / 1000);
    // 每个能量点对应原始音频时间轴上一个固定宽度窗口。
    // 保留全长的轻量双精度标量，后续统计需要回看整段而不保存波形副本。
    std::vector<double> energy;
    energy.reserve(samples.size() / window + 1);
    for ( std::size_t begin = 0; begin < samples.size(); begin += window ) {
        if ( stop.stop_requested() ) return {};
        // 最后一个块可以不足 100 ms，除以真实样本数得到平均绝对幅度。
        // 空音频已由外层拒绝，故这里的 end 始终大于 begin。
        const auto end = std::min(samples.size(), begin + window);
        double     sum = 0.0;
        for ( auto i = begin; i < end; ++i )
            sum += std::abs(static_cast<double>(samples[i]));
        energy.push_back(sum / static_cast<double>(end - begin));
    }
    // 两阶段先收集整首候选，再做均匀抽样。若一开始达到上限就停止，
    // 留下的时间点会全挤在曲首，无法代表后续段落的节奏密度。
    std::vector<std::size_t> candidates;
    candidates.reserve(std::min(MAX_ONSETS * 4, energy.size()));
    // 能量分布随录音增益和曲风变化，不使用跨文件固定绝对阈值。
    // 复制的是每百毫秒一个标量，最多约十二万个值，排序成本有明确上界。
    auto ordered = energy;
    std::ranges::sort(ordered);
    // 采用上四分位作为响度基准，静音背景不会压低音乐段的检测门槛。
    const double threshold = ordered[ordered.size() * 3 / 4];
    // 第一格没有前一窗口可比较，因而从第二格开始识别上升边沿。
    for ( std::size_t i = 1; i < energy.size(); ++i ) {
        if ( stop.stop_requested() ) return {};
        // 分位阈值去除低音背景，邻窗倍率再抑制延音里的重复命中。
        // 同时满足全局响度与局部上升，抑制强持续音的平直部分。
        // 使用窗口编号保存位置，最后才转换成秒，避免积累浮点误差。
        if ( energy[i] >= threshold && energy[i] > energy[i - 1] * 1.35 )
            candidates.push_back(i);
    }
    std::vector<double> result;
    result.reserve(std::min(MAX_ONSETS, candidates.size()));
    // 均匀抽取覆盖整个候选时间轴，保留固定上限供模型上下文安全使用。
    for ( std::size_t i = 0; i < std::min(MAX_ONSETS, candidates.size());
          ++i ) {
        const auto index = i * candidates.size() / MAX_ONSETS;
        result.push_back(static_cast<double>(candidates[index] * WINDOW_MS) /
                         1000.0);
    }
    return result;
}
}  // namespace

/// @brief 对音频解码一次并组合 BPM、拍号与强起音摘要。
/// @details BPM 使用编辑器自动测量相同算法。不可测时省略节奏字段，避免
/// 把猜测值伪装成分析结果。起音摘要采用能量突增近似，不声称是音源分离。
/// @warning 低频后台任务；最多保留 20 分钟单声道样本，超长文件返回错误。
nlohmann::json analyzeAgentAudio(const std::filesystem::path& audio,
                                 std::stop_token              stop)
{
    constexpr std::size_t MAX_SECONDS  = 20 * 60;
    constexpr std::size_t BLOCK_FRAMES = 32768;
    // 取消检查放在创建解码器之前，避免取消任务仍打开用户选择的文件。
    // 后续所有失败路径都直接返回，不发布未完成的分析快照。
    if ( stop.stop_requested() ) return failure("Cancelled.");
    const ice::FFmpegDecoderFactory factory;
    auto decoder = factory.create_instance(Config::pathToUtf8(audio),
                                           ice::ICEConfig::internal_format);
    if ( !decoder ) return failure("Unable to decode the selected audio file.");
    const auto format = decoder->get_source_format();
    // 拒绝异常格式，避免把恶意或损坏的采样率乘进内存预算。
    // 标准音频采样率通常落在该范围内，极低或极高值均无法可靠估拍。
    if ( format.samplerate < 8000 || format.samplerate > 384000 ||
         format.channels == 0 || format.channels > 32 )
        return failure("Audio has an unsupported sample format.");
    // 格式已被限定到可支持范围，转换与后续乘法都不会越界。
    const auto sampleRate = static_cast<std::uint32_t>(format.samplerate);
    // 20 分钟的单声道 float 是主要内存成本，容量约 220 MiB（48 kHz）。
    // 长文件在此边界停止解码，并通过 analysisTruncated 明确告知模型。
    // 高采样率音源还受内存预算约束，避免 384 kHz 的长音频占用数 GiB。
    // 截断以实际分析区间为准，后续起音位置仍使用源采样率转换。
    constexpr std::size_t MAX_SAMPLES = 48000 * MAX_SECONDS;
    const auto            limit       = std::min(
        MAX_SAMPLES, static_cast<std::size_t>(sampleRate) * MAX_SECONDS);
    std::vector<float> mono;
    const auto         hint = decoder->get_source_total_frames();
    // 只按采样上限预留，不接受元数据里未经验证的巨大帧数作为分配大小。
    // 缺少时长信息时只预留一个短片段，避免极短音频也先占用完整分析预算。
    mono.reserve(std::min(
        limit, hint > 0 ? static_cast<std::size_t>(hint) : sampleRate * 10U));
    ice::AudioBuffer buffer(format, BLOCK_FRAMES);
    // 分块读盘避免音频库一次性构造整首多声道副本。
    // 单声道降混只保留一份样本，解码器缓冲仍由固定 block 大小限定。
    while ( mono.size() < limit ) {
        // 低频检查点让大文件和不可预测解码速度下也能及时响应取消。
        if ( stop.stop_requested() ) return failure("Cancelled.");
        const auto frames = decoder->read(
            buffer.raw_ptrs(), std::min(BLOCK_FRAMES, limit - mono.size()));
        if ( decoder->last_read_error() != 0 )
            return failure("Audio decoding failed.");
        if ( frames == 0 ) break;
        const auto channels = buffer.raw_ptrs();
        // 所有声道取算术平均，以单声道分析器现有输入约定进行降混。
        // 不改变设备音量、声道平衡或项目音频资源。
        for ( std::size_t i = 0; i < frames; ++i ) {
            double sum = 0.0;
            for ( std::size_t ch = 0; ch < format.channels; ++ch )
                sum += channels[ch][i];
            mono.push_back(static_cast<float>(sum / format.channels));
        }
    }
    // 解码结束后再检查取消，丢弃已累积结果，避免返回半途计算的假成功。
    // 后续的时长、起音和 BPM 都建立在同一份完整分析窗口之上。
    if ( stop.stop_requested() ) return failure("Cancelled.");
    // durationSeconds 对应 PCM 中已实际读取的样本，不依据不可靠的时长标签填充。
    // sourceDurationSeconds 可供上层展示元数据声明的完整音轨长度。
    const double analyzedDuration =
        static_cast<double>(mono.size()) / static_cast<double>(sampleRate);
    if ( mono.empty() ) return failure("Audio contains no samples.");
    // 解码被 20 分钟预算截断时 durationSeconds 明确表示已分析部分，
    // 而不是误报整首长度；可信的帧数元数据另列源时长供规划使用。
    // 帧数可能缺失或由压缩容器估算。抵达上限后仅再探测一帧，
    // 区分准确结束和仍有数据，额外样本不会进入节拍检测。
    const bool truncated =
        mono.size() == limit && decoder->read(buffer.raw_ptrs(), 1) > 0;
    nlohmann::json result = { { "durationSeconds", analyzedDuration },
                              { "analysisTruncated", truncated },
                              { "onsetSeconds",
                                strongOnsets(mono, sampleRate, stop) } };
    if ( hint > 0 )
        result["sourceDurationSeconds"] =
            static_cast<double>(hint) / static_cast<double>(sampleRate);
    if ( stop.stop_requested() ) return failure("Cancelled.");
    // 由既有检测器决定最低长度和置信行为；检测失败时不添加猜测 BPM。
    // 起音和时长仍然有用，保留其它有效分析结果返回给用户。
    if ( const auto tempo = BpmAutoDetector::detect(mono, sampleRate) ) {
        result["bpm"]      = tempo->bpm;
        result["offsetMs"] = tempo->offsetMs;
        result["meter"]    = tempo->signature;
    }
    return result;
}
}  // namespace MMM::UI::Agent
