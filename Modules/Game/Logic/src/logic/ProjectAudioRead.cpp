#include "logic/ProjectMediaService.h"

#include "audio/AudioManager.h"
#include "audio/AudioTimelineMixerNode.h"
#include "audio/StemAudition.h"
#include "config/Utf8Path.h"
#include "logic/ProjectController.h"
#include "logic/ProjectUiState.h"
#include "runtime/AppThreadPool.h"

#include <ice/config/config.hpp>
#include <ice/manage/AudioBuffer.hpp>
#include <ice/manage/dec/IDecoderInstance.hpp>
#include <ice/manage/dec/ffmpeg/FFmpegDecoderFactory.hpp>

/// @file ProjectAudioRead.cpp
/// @brief 为外部分析构建独立于播放头的音频切片。
/// @details 原声使用独立解码器，声部来自编辑器的当前不可变混音目录，两者共享
/// 源帧坐标。结果的帧范围按内容校验，文件长度估计不会代替真实取样。
/// PCM 在文件工作线程产生，传输编码不属于音频引擎。
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MMM::Logic
{
namespace
{
using Json = nlohmann::json;
/// @brief 和声部目录一致的有符号源帧类型。
/// @brief 帧坐标必须与播放器的 StemAudition 区间类型兼容。
using Frame = Audio::AudioTimelineFrame;

/// @brief 独立摘录与编辑器共用的源采样率；没有应用谱面的速率或偏移。
/// @details ICE 运行时负责设置采样率，因此在读取入口查询实际格式。
/// @return 当前音频图使用的每秒 PCM 帧数。
auto sourceSampleRate() noexcept
{
    return ice::ICEConfig::internal_format.samplerate;
}
/// @brief WAV 使用最常见的 16 位交错 PCM，数量以每采样字节数表示。
constexpr std::uint32_t PCM_BYTES = 2;
/// @brief 回退解码采用固定块，向后跳过长乐曲片段也保持恒定缓冲大小。
constexpr std::size_t DECODE_BLOCK = 4096;

/// @brief 保持路径、当前工程和公共键处于同一查询范围。
struct MainAudioSource {
    /// @brief 文件工作期间保活工程目录，发布结果前可检测项目切换。
    std::shared_ptr<const ProjectUiState> m_project;
    /// @brief 已校验的工程内 UTF-8 音源路径，供 ICE 和共享分轨索引使用。
    std::string m_path;
    /// @brief 仅用于关联回包，不作为路径输入。
    std::string m_key;
};

/// @brief 只接受已登记的 Main 资源，工作线程无需解释调用端路径。
/// @param args 调用参数；仅 resourceKey 可以选定主音轨。
/// @return 主音轨地址和同代登记快照。匹配失败时 m_project 为空。
/// @details 文件选择依据工程的 Main 条目，路径解析单独核对真实文件归属。
MainAudioSource selectSource(const Json& args)
{
    const auto key = args.find("resourceKey");
    // 一次读取即可固定项目来源。请求期间不从可变的编辑器会话读取音频路径。
    auto project = ProjectController::instance().uiSnapshot();
    if ( !project || !project->m_details || key == args.end() ||
         !key->is_string() )
        return {};
    // 键只与当前项目授权范围内的登记项比较。
    // 带着同一项目的所有权进入后续解码，可在返回时拒绝已切换的范围。
    const auto& id = key->get_ref<const std::string&>();
    if ( id.empty() ) return {};
    auto path = resolveProjectMainAudio(*project, id);
    if ( path.empty() ) return {};
    return { std::move(project), Config::pathToUtf8(path), id };
}

/// @brief 借用音频管理器的分轨快照；未进入音频控制器时也可恢复持久缓存。
/// @param path 与音频控制器使用同一文件身份的规范路径。
/// @return 编辑器现存的不可变分离快照；运行时未初始化则为空。
/// @warning 后台入口，首次恢复可以等待缓存 WAV 解码，不能在绘图或音频线程调用。
/// @note 恢复已有分离结果不会启动推理，也不会替换已发布的新结果。
std::shared_ptr<const Audio::StemPlaybackMix> currentStems(
    const std::string& path)
{
    // 文件任务与 PCM 解码使用不同线程池，等待时不会占住解码任务的线程。
    auto* decoder = Runtime::AppThreadPool::instance().get();
    if ( !decoder ) return {};
    const auto source =
        Audio::AudioManager::instance().getStemPlaybackSource(path);
    // 取回的共享来源允许源控制器稍后卸载。本次读取只观察被发布的值。
    if ( !source ) return {};
    // restore 在声部源自身合并并发工作，也保留用户当前的新一代结果。
    // 返回的快照保持 PCM 与 ID 同代，切换模型不会让这次摘录拿到半组。
    source->restore(path, *decoder);
    return source->mix();
}

/// @brief 统一构造错误结果，适配器不会把它当成合法的空声部。
/// @param error 可由调用方展示的错误，不包含本机绝对路径。
/// @return 与成功对象区分的错误值，不带 WAV。
Editor::ProjectMediaResult failure(std::string_view error)
{
    return { { { "error", error } }, {} };
}

/// @brief 将帧索引按公开采样率转换为原曲秒数。
/// @param frame 含左端点或排除右端点的源帧坐标。
/// @return 相对源零点的秒数，向客户端报告量化后的实际位置。
double sourceSeconds(Frame frame)
{
    return static_cast<double>(frame) / sourceSampleRate();
}

/// @brief 反序列化半开区间，分配缓冲前检查有限值、时长和整数范围。
/// @param args 必须提供数值型 startSeconds 和 endSeconds。
/// @param start 通过校验后得到包含的首帧。
/// @param end 通过校验后得到不包含的尾帧；落在同一帧的请求视为空。
/// @return 时间和取样跨度都有效时为真，实际文件长度在读取时验证。
bool parseInterval(const Json& args, Frame& start, Frame& end)
{
    const auto first = args.find("startSeconds");
    const auto last  = args.find("endSeconds");
    if ( first == args.end() || last == args.end() || !first->is_number() ||
         !last->is_number() )
        return false;
    const double begin  = first->get<double>();
    const double finish = last->get<double>();
    // 上界使用最大无符号 32 位帧坐标，可安全在 32 位构建中传入解码器。
    // 音频运行时尚未初始化时，不能将时间换算为可解码的帧区间。
    if ( sourceSampleRate() == 0U ) return false;
    const double upper =
        static_cast<double>(std::numeric_limits<std::uint32_t>::max()) /
        sourceSampleRate();
    if ( !std::isfinite(begin) || !std::isfinite(finish) || begin < 0.0 ||
         finish <= begin || finish > upper ||
         finish - begin > Editor::MAX_AUDIO_SLICE_SECONDS )
        return false;
    // 对边界分别对齐，重复切片的相邻端点会落在同一帧。
    // 先拒绝跨度，再换算整数；不会根据来自外部的浮点值创建变长栈对象。
    start = std::llround(begin * sourceSampleRate());
    end   = std::llround(finish * sourceSampleRate());
    return end > start;
}

/// @brief 定位原声的精确帧；旧后端不支持随机定位时从零顺序丢弃前缀。
/// @param decoder 单次摘录拥有的解码游标，定位和读取必须串行。
/// @param first 首个输出帧，使用解码器请求的输出采样率坐标。
/// @return 保证下次 read 从首个输出帧开始时为真。
/// @warning 文件线程入口，远距离定位不受支持时可能依次解码此前所有帧。
bool positionDecoder(ice::IDecoderInstance& decoder, std::size_t first)
{
    if ( first != 0 && decoder.seek_exact(first).value_or(false) ) return true;
    // 失败后的游标状态由解码器定义，必须从已知零点重建。
    if ( !decoder.seek(0U) ) return false;
    if ( first == 0 ) return true;
    // 不用总时长估计跳过样本。特别是压缩音频，头部估计不能证明实际可解码。
    ice::AudioBuffer scratch(decoder.get_source_format(), DECODE_BLOCK);
    if ( !scratch.raw_ptrs() || scratch.num_frames() != DECODE_BLOCK )
        return false;
    // 回退只保留一个 PCM 块。错误或 EOF
    // 提前到达时，不能返回看似完整的错位音频。
    while ( first != 0 ) {
        const auto count = std::min(first, DECODE_BLOCK);
        if ( decoder.read(scratch.raw_ptrs(), count) != count ||
             decoder.last_read_error() != 0 )
            return false;
        first -= count;
    }
    return true;
}

/// @brief 使用独立游标读取原声，系统播放头和原版/分轨切换不受影响。
/// @param path 来自已确认归属的主音轨；不由客户端直接给出。
/// @param first 源音频起始帧。
/// @param output 固定长度的项目内部 PCM 目标缓冲。
/// @return 完整读取了请求区间才为真，短读不补零。
bool readOriginal(std::string_view path, std::size_t first,
                  ice::AudioBuffer& output)
{
    const ice::FFmpegDecoderFactory factory;
    auto                            decoder =
        factory.create_instance(path, ice::ICEConfig::internal_format);
    // FFmpeg 工厂按输出协定返回解码状态；文件损坏时没有可调度的游标。
    if ( !decoder ) return false;
    const auto& format   = decoder->get_source_format();
    const auto  channels = ice::ICEConfig::internal_format.channels;
    // 单声道按现有 ICE 完整缓存契约扩展，其他布局由工厂预先转换。
    if ( format.samplerate != sourceSampleRate() ||
         (format.channels != channels && format.channels != 1U) ||
         !positionDecoder(*decoder, first) )
        return false;
    // 解码后端可能返回有效前缀和错误码。两者同时检查，避免把损坏的尾部发布给调用方。
    const auto frames = output.num_frames();
    if ( decoder->read(output.raw_ptrs(), frames) != frames ||
         decoder->last_read_error() != 0 )
        return false;
    // 源文件只有一声道时，其他平面尚未写入；用同一帧扩展保持编辑器的居中语义。
    if ( format.channels == 1U ) {
        for ( std::size_t ch = 1; ch < channels; ++ch )
            std::copy_n(output.raw_ptrs()[0], frames, output.raw_ptrs()[ch]);
    }
    return true;
}

/// @brief 以固定字节序追加 RIFF 数值，不依赖运行平台的内存布局。
/// @param wav 目的字符串，兼作二进制缓冲。
/// @param value 当前数值的无符号位模式。补码样本在调用点转换。
/// @param bytes 标准 WAV 字段宽度，目前只用两个或四个字节。
/// @details WAV 使用小端规范，独立写出字段可以跨 Windows、Linux 和 macOS 共用。
void appendLe(std::string& wav, std::uint32_t value, std::size_t bytes)
{
    for ( std::size_t i = 0; i < bytes; ++i ) {
        wav.push_back(static_cast<char>(value & 0xffU));
        value >>= 8U;
    }
}

/// @brief 将内部浮点平面编码成标准的无文件 WAV，输出长度由已验证区间决定。
/// @param pcm 已经准备完整的源片段，采用和编辑器相同的采样率和声道数。
/// @return 由头部和帧交错 PCM 组成的完整字节串。
/// @note 入口限制切片长度和引擎支持的声道数，常规 RIFF 长度字段足够容纳。
std::string encodeWave(ice::AudioBuffer& pcm)
{
    const std::uint32_t channels = ice::ICEConfig::internal_format.channels;
    const std::uint32_t block    = channels * PCM_BYTES;
    const auto  dataSize = static_cast<std::uint32_t>(pcm.num_frames()) * block;
    std::string wav;
    // 提前申请确切容量，长区间不因容器增长产生额外的 PCM 字节完整副本。
    wav.reserve(44U + dataSize);
    // RIFF 长度排除标识和长度本身，PCM 的 fmt 子块固定为 16 字节。
    wav += "RIFF";
    appendLe(wav, 36U + dataSize, 4);
    wav += "WAVEfmt ";
    appendLe(wav, 16U, 4);
    appendLe(wav, 1U, 2);
    appendLe(wav, channels, 2);
    appendLe(wav, sourceSampleRate(), 4);
    appendLe(wav, sourceSampleRate() * block, 4);
    appendLe(wav, block, 2);
    appendLe(wav, PCM_BYTES * 8U, 2);
    // data 子块只声明有效 PCM 字节，控制字段不会参与采样数量。
    // 每个帧先写各声道，消费者即可依照块对齐字段定位同一时刻的样本。
    wav += "data";
    appendLe(wav, dataSize, 4);
    // 输入平面以声道分离，输出按每帧交错；两层循环避免额外建立一份相同大小的样本集合。
    // 末帧由请求区间决定，即使声部之间实际长度不同，也不在编码阶段重算音轨结束位置。
    for ( std::size_t frame = 0; frame < pcm.num_frames(); ++frame ) {
        for ( std::size_t ch = 0; ch < channels; ++ch ) {
            const float input = pcm.raw_ptrs()[ch][frame];
            // 多个声部等增益叠加后可能越界。饱和量化防止整数回绕。
            const float sample =
                std::isfinite(input) ? std::clamp(input, -1.0F, 1.0F) : 0.0F;
            const auto word =
                std::lround(sample * (sample < 0.0F ? 32768.0F : 32767.0F));
            // 负数通过无符号转换保存低 16 位，再按 RIFF 预期顺序写出两个字节。
            appendLe(wav, static_cast<std::uint16_t>(word), PCM_BYTES);
        }
    }
    return wav;
}

/// @brief 返回调音台显示的声部标识；缓存内的实际路径属于音频管理器。
/// @param track 当前分离目录的音轨；内部 ID 用于定位 PCM。
/// @return 与界面的声部名一致的 UTF-8 ID，不包含本机缓存路径。
/// @note 列表和选择用同一投影；缓存目录变化不会改变同模型的声部名称。
std::string stemId(const Audio::StemAuditionTrack& track)
{
    // 一代分离结果的声部来自同一目录，文件名由分离后端和缓存清单共同确定。
    // 去除目录和扩展名，与调音台的显示 ID 对齐，调用方不需要知道磁盘结构。
    return Config::pathToUtf8(Config::utf8ToPath(track.id).stem());
}

/// @brief 将公开的声部标识还原为目录 ID，再用共享混音器检查重复项和范围。
/// @param catalog 调用期间保持存活的已分离声部目录。
/// @param selection 从公开声部名组成的非空数组。
/// @param first 按与原声相同的坐标解释。
/// @param output 已分配的目标缓冲，长度决定排除端点。
/// @return 成功为空，否则是可回传给脚本和 MCP 的失败原因。
const char* sampleStems(const Audio::StemAudition& catalog,
                        const Json& selection, Frame first,
                        ice::AudioBuffer& output)
{
    // 选择数不可能高于当前分离目录的声部数。先拒绝超量输入再申请 ID
    // 转换的空间。
    if ( !selection.is_array() || selection.empty() ||
         selection.size() > catalog.tracks().size() )
        return "stemIds must select one or more stems from the current "
               "catalog.";
    // 公共名称只和目录中的现有音轨匹配。未命中时没有备用路径或模糊匹配。
    std::vector<std::string> ids;
    ids.reserve(selection.size());
    // 保留选择中出现的顺序供响应核对；底层按目录顺序进行浮点求和。
    // 同名多次被底层视为错误，使用单位增益时不允许重复累加。
    for ( const auto& item : selection ) {
        if ( !item.is_string() || item.get_ref<const std::string&>().empty() )
            return "stemIds must contain only non-empty strings.";
        const auto& id     = item.get_ref<const std::string&>();
        const auto  tracks = catalog.tracks();
        const auto  match  = std::ranges::find(tracks, id, stemId);
        // 转回内部目录键只为调用现有的样本混音接口，结果不会输出这个键。
        if ( match == tracks.end() ) return "Unknown stem ID.";
        ids.push_back(match->id);
    }
    // sample 只使用指定 ID 和单位增益，不查看产品 UI 的静音或独听状态。
    const auto result = catalog.sample(ids, first, output);
    if ( result ) return nullptr;
    // 选择无效时不返回部分数据或静音。混音器可能在任何写出前拒绝区间。
    switch ( result.error() ) {
    case Audio::StemAuditionError::UnknownTrack: return "Unknown stem ID.";
    case Audio::StemAuditionError::DuplicateTrack: return "Repeated stem ID.";
    default: return "Audio interval is outside the current stem catalog.";
    }
}
}  // namespace

/// @brief 列出同主音轨、同一分离结果中的原始声部及对齐位置。
/// @param arguments 包含当前项目发出的主音轨资源键。
/// @return 已选模型的声部及状态，未分离时仍返回可读的空列表。
/// @warning 恢复缓存必须在文件任务中执行，音频回调不会访问这些值。
Editor::ProjectMediaResult readAudioStems(const Json& arguments)
{
    // 先校验源身份再接触缓存。资源移到工程外后，旧缓存仍不能用作访问入口。
    const auto source = selectSource(arguments);
    if ( !source.m_project )
        return failure(
            "Unknown, unavailable, or expired main audio resourceKey.");
    // 没有分轨不属于范围错误，调用方仍可用同一资源键切片原声。
    const auto mix = currentStems(source.m_path);
    if ( !mix ) return failure("The audio runtime is unavailable.");
    if ( ProjectController::instance().uiSnapshot() != source.m_project )
        return failure("The project changed during audio lookup.");

    // 使用显式数组表达未分离，避免让调用方把合法空集合与媒体读取失败混淆。
    auto tracks = Json::array();
    // 播放模式与分离是否完成是不同状态。已恢复目录即使未试听也允许选择。
    if ( mix->catalog ) {
        // 保持调音台的显示顺序，使用它的稳定声部 ID 和共享源时间轴。
        // 混音数据发布时校验了推子数组与声部数量；独听索引在同一代次内解释。
        std::size_t index = 0;
        for ( const auto& track : mix->catalog->tracks() ) {
            const auto last =
                track.startFrame + static_cast<Frame>(track.audio->numFrames());
            tracks.push_back(
                { { "id", stemId(track) },
                  { "startSeconds", sourceSeconds(track.startFrame) },
                  { "endSeconds", sourceSeconds(last) },
                  { "gain", mix->gains[index] },
                  { "muted", !mix->enabled[index] },
                  { "solo", mix->solo == index } });
            ++index;
        }
    }
    // 顶层携带精确项目键，调用方可回连资源目录或谱面设置。
    return { { { "schemaVersion", 1 },
               { "resourceKey", source.m_key },
               { "separated", bool(mix->catalog) },
               { "useStems", mix->useStems },
               { "modelKey", mix->cacheModelKey },
               { "modelName", mix->cacheModelName },
               { "stems", std::move(tracks) },
               { "durationSeconds",
                 mix->catalog ? Json(sourceSeconds(mix->catalog->endFrame()))
                              : Json(nullptr) } },
             {} };
}

/// @brief 从主音轨原声或同源声部目录输出固定时长的分析片段。
/// @param arguments 包含资源键、两个源秒数端点以及可选声部选择。
/// @return 回显实际帧区间与 WAV，区间错误或来源失效时只返回错误。
/// @warning 低频文件任务。一个请求独占自己的解码或离线混音缓冲。
/// @details 原声直接解码有界输出；取声部时复用常驻的编辑器目录。
Editor::ProjectMediaResult readAudioSlice(const Json& arguments)
{
    Frame first{}, last{};
    if ( !parseInterval(arguments, first, last) )
        return failure(
            "Specify a non-empty [startSeconds, endSeconds) of at most 30 "
            "seconds.");
    const auto source = selectSource(arguments);
    if ( !source.m_project )
        return failure(
            "Unknown, unavailable, or expired main audio resourceKey.");

    const auto       count = static_cast<std::size_t>(last - first);
    ice::AudioBuffer pcm(ice::ICEConfig::internal_format, count);
    // AudioBuffer 能报告实际分配结果，空平面或短容量都不能传给解码后端。
    if ( pcm.num_frames() != count || !pcm.raw_ptrs() )
        return failure("The audio buffer is unavailable.");

    // 是否传 stemIds 区分原声与分轨请求，不依赖当前调音台输入源选择。
    const auto  selected = arguments.find("stemIds");
    const bool  original = selected == arguments.end();
    std::string modelKey;
    if ( original ) {
        // 原声不触发分离，也不需要恢复声部的完整 PCM。
        // 返回要求区间内的所有帧，不用无声填充来掩盖错误的曲尾范围。
        if ( !readOriginal(
                 source.m_path, static_cast<std::size_t>(first), pcm) )
            return failure("Unable to decode the complete original interval.");
    } else {
        // 依次读取同一代次的模型键和 PCM；返回值可以辨认最终选择的模型。
        const auto mix = currentStems(source.m_path);
        if ( !mix || !mix->catalog )
            return failure(
                "No stem separation result is active for this audio.");
        if ( const auto* error =
                 sampleStems(*mix->catalog, *selected, first, pcm) )
            return failure(error);
        // 模型键来自与 PCM 同一快照，而不是用户参数或刚切换的新模型。
        modelKey = mix->cacheModelKey;
    }
    // PCM 与 WAV 所有权是请求局部的。编码完成后即可释放离线混音缓冲。
    // 采样成功后再编码，避免错误通道或输入损坏时构建可被误用的 WAV。
    auto wav = encodeWave(pcm);
    // 解码可能跨越项目关闭或切换。只允许完整且仍处在原项目范围的结果出站。
    if ( ProjectController::instance().uiSnapshot() != source.m_project )
        return failure("The project changed during audio extraction.");
    return { { { "schemaVersion", 1 },
               { "resourceKey", source.m_key },
               { "source", original ? "original" : "stems" },
               { "stemIds", original ? Json::array() : *selected },
               { "modelKey", std::move(modelKey) },
               { "startSeconds", sourceSeconds(first) },
               { "endSeconds", sourceSeconds(last) },
               { "sampleRate", sourceSampleRate() },
               { "channels", ice::ICEConfig::internal_format.channels },
               { "frameCount", count },
               { "mimeType", "audio/wav" } },
             std::move(wav) };
}
}  // namespace MMM::Logic
