#include "ui/ChartCreationAutomation.h"

#include "config/Utf8Path.h"
#include "logic/ChartCreationService.h"
#include "ui/imgui/menu/actions/tools/BpmAutoDetector.h"

#include <ice/config/config.hpp>
#include <ice/manage/AudioBuffer.hpp>
#include <ice/manage/dec/IDecoderInstance.hpp>
#include <ice/manage/dec/ffmpeg/FFmpegDecoderFactory.hpp>

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <vector>

/// @file ChartCreationAutomation.cpp
/// @brief 将后台新建谱面接到既有节奏分析器。
/// @details 音频解码器属于单次请求，不复用播放器的音源、速率和混音开关。
/// 检测器返回的时间以原声零点计量，和新谱面 BGM 的默认放置一致。
namespace MMM::UI
{
namespace
{
/// @brief 用曲首的有限样本运行 BPM 测量工具使用的同一检测器。
/// @param source 已校验归属的源音轨；不借用编辑器播放、分轨选择或实时解码游标。
/// @return 节奏和相位；失败不能用虚构默认值悄悄写入文件。
/// @warning 完整 PCM 预处理和 FFT 必须在宿主后台路径执行。
std::optional<Logic::ChartDetectedTempo> detectChartTempo(
    const std::filesystem::path& source)
{
    // 分析从音源零点开始，测得相位不需要补偿窗口起始时间。
    // 单声道缓存的上界由实际采样率和固定窗口决定。
    constexpr std::size_t MAX_SECONDS  = 120;
    constexpr std::size_t BLOCK_FRAMES = 32768;
    // 独立工厂只接触已验证的工程文件，不启动全局播放器或设备。
    // 请求内部 PCM 格式可复用 BPM 测量工具支持的采样率。
    const ice::FFmpegDecoderFactory factory;
    auto decoder = factory.create_instance(Config::pathToUtf8(source),
                                           ice::ICEConfig::internal_format);
    if ( !decoder ) return std::nullopt;
    // 按实际解码格式分配声道平面，单声道没有隐藏的第二个平面。
    const auto format = decoder->get_source_format();
    if ( format.samplerate == 0 || format.channels == 0 ) return std::nullopt;
    const auto limit =
        static_cast<std::size_t>(format.samplerate) * MAX_SECONDS;
    // 只缓存单声道前缀，解码多声道缓冲固定大小，长音轨不会扩大资源预算。
    std::vector<float> mono;
    // 总帧数是预分配提示，不用于决定自然文件尾。
    // 实际读取数才决定送入检测器的 PCM 样本长度。
    const auto frameHint = decoder->get_source_total_frames();
    if ( frameHint > 0 ) mono.reserve(std::min(limit, frameHint));
    ice::AudioBuffer buffer(format, BLOCK_FRAMES);
    // 失败和自然文件尾分开处理。损坏流不能靠解码前缀伪装为成功估算。
    // 每次最多读取一个固定块，长轨道是否包含尾部静音不影响峰值采样量。
    while ( mono.size() < limit ) {
        const auto frames = decoder->read(
            buffer.raw_ptrs(), std::min(BLOCK_FRAMES, limit - mono.size()));
        if ( decoder->last_read_error() != 0 ) return std::nullopt;
        // 自然文件尾允许较短输入，检测器有独立最小秒数门限。
        if ( frames == 0 ) break;
        const auto channels = buffer.raw_ptrs();
        // 同向导分析使用声道平均；原声相位仍以文件的零点计量。
        for ( std::size_t i = 0; i < frames; ++i ) {
            double sum = 0.0;
            for ( std::size_t ch = 0; ch < format.channels; ++ch )
                sum += channels[ch][i];
            mono.push_back(static_cast<float>(sum / format.channels));
        }
    }
    // 用和手动测 BPM 相同的估算及吸附算法，后台创建不重定义节奏模型。
    // 首拍可位于零点之前，为真实节拍相位保留有符号精度。
    const auto estimated = BpmAutoDetector::detect(mono, format.samplerate);
    if ( !estimated ) return std::nullopt;
    return Logic::ChartDetectedTempo{ estimated->bpm,
                                      estimated->offsetMs,
                                      estimated->signature };
}
}  // namespace

/// @brief 提供共享的结构化创建结果，不进行窗口或播放控制。
/// @param arguments 已从 MCP 或 Lua 拷贝的值对象。
/// @return 只含应用结果的通用工具回包，可直接放入 Lua 后台槽。
/// @warning 从工作线程调用，读取音源和持久化过程不能在 UI 绘制中执行。
Editor::ProjectMediaResult createChartFromTools(const nlohmann::json& arguments)
{
    return { Logic::createProjectChart(arguments, detectChartTempo), {} };
}
}  // namespace MMM::UI
