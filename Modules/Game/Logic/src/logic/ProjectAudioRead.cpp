#include "logic/GalleryAccess.h"
#include "logic/ProjectMediaService.h"

#include "audio/AudioTimelineMixerNode.h"
#include "audio/StemAudition.h"
#include "audio/StemPlaybackStorage.h"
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
/// @param browsingOnly 只有声部和缓存目录查询可借用展览音轨。
/// @return 主音轨地址和同代登记快照。匹配失败时 m_project 为空。
/// @details 文件选择依据工程的 Main 条目，路径解析单独核对真实文件归属。
MainAudioSource selectSource(const Json& args, bool browsingOnly)
{
    const auto key = args.find("resourceKey");
    // 一次读取即可固定项目来源。请求期间不从可变的编辑器会话读取音频路径。
    auto project = ProjectController::instance().uiSnapshot();
    // 工具校验参数期间可能已经换了工程。先固定来源再复核，避免把普通项目的
    // 提交权限用在展览同名音轨上。调用方仍需在交付前核对快照是否过期。
    if ( !browsingOnly && !currentGalleryAccess().canPersist() ) return {};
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

/// @brief 按已验证项目原曲和不透明键找到当前层，共用编辑器持久化结果。
/// @warning 在后台执行，必要时恢复祖先的磁盘缓存。
/// @param source 项目登记已校验并保活的根输入。
/// @param keys 来自先前层级目录的稳定键，空数组表示根。
/// @return 可读取的音源及其绑定对象，无法匹配父代次时为空。
std::optional<Audio::StemPlaybackTarget> selectTarget(
    const MainAudioSource& source, const std::vector<std::string>& keys)
{
    // 查询和任务使用不同的调用线程，实际解码统一由独立应用线程池提供。
    auto* decode = Runtime::AppThreadPool::instance().get();
    if ( !decode ) return std::nullopt;
    return Audio::findStemPlaybackTarget(source.m_path, keys, *decode);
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

/// @brief 将公用工具参数转成固定有界的层级选择。
/// @details 只允许短的非空键；目录查找不接受外部名称作为文件路径。
/// @param arguments MCP 或 Lua 共同提供的结构化对象。
/// @return 省略字段或空数组返回根路径；非法形状返回空 optional。
/// @details 先校验个数，再限制单项长度，避免超深或宽输入进入音频缓存恢复。
std::optional<std::vector<std::string>> parseProjectStemPath(
    const Json& arguments)
{
    // 仅从公共字段提取键。没有提供时兼容之前只读根音轨的客户端。
    const auto               path = arguments.find("stemPath");
    std::vector<std::string> keys;
    if ( path == arguments.end() ) return keys;
    if ( !path->is_array() || path->size() > Audio::MAX_STEM_BRANCH_DEPTH )
        return std::nullopt;
    keys.reserve(path->size());
    // 不做数字隐式转换。识别真实发布键由共享缓存层的精确匹配决定。
    for ( const auto& value : *path ) {
        if ( !value.is_string() ) return std::nullopt;
        // cacheKey 只由音频缓存 API 解释，显示标签不会变成本机路径。
        const auto& key = value.get_ref<const std::string&>();
        if ( key.empty() || key.size() > 32 ) return std::nullopt;
        keys.push_back(key);
    }
    return keys;
}

/// @brief 读取指定层的历史缓存及当前选中模型。
/// @param arguments 包含项目主音轨键及可选声部路径。
/// @return 返回当前层可选的模型及是否活动，空数组表示该层尚未分离。
/// @warning 后台目录扫描；缓存大小可能需要遍历各代次及后代文件。
Editor::ProjectMediaResult readAudioStemCaches(const Json& arguments)
{
    const auto source = selectSource(arguments, /*browsingOnly=*/true);
    const auto path   = parseProjectStemPath(arguments);
    if ( !source.m_project || !path )
        return failure("Invalid resourceKey or stemPath.");
    // 首先检查层级归属。工具响应只使用公开的
    // resourceKey/stemPath，实际输入路径不透出。
    const auto target = selectTarget(source, *path);
    auto*      decode = Runtime::AppThreadPool::instance().get();
    if ( !target || !decode )
        return failure("The stemPath is unavailable or stale.");
    // 目录列出当前选择而不是遍历任意非活动缓存。没有结果时仍能按同一层继续分离。
    target->source->restore(target->path, *decode);
    // 源文件身份与客户端授权以同一次选择为准，项目切换后不交付旧项目的结果。
    // 存储层既返回已完整保存的缓存，也保留损坏项的占位，调用方因此可识别不可用键。
    const auto caches = Audio::readStemPlaybackCache(target->path);
    if ( !caches ||
         ProjectController::instance().uiSnapshot() != source.m_project )
        return failure("The stem cache is unavailable.");

    // 活动状态以实际共享播放来源为准，不把内存分离误标成已持久化的结果。
    const auto active  = target->source->mix();
    auto       entries = Json::array();
    // 不公开缓存位置。空 cacheKey 是合法的旧模型缓存标识。
    // 路径、模型内部环境和源文件内容均为所有者私有，仅公开必要的选择元数据。
    // reusable 与 active
    // 独立。导入或换源后的旧结果仍可看见，但会验证是否仍可读取。
    for ( const auto& cache : *caches ) {
        entries.push_back(
            { { "cacheKey", cache.modelKey },
              { "modelName", cache.modelName },
              { "sizeBytes", cache.bytes },
              { "reusable", cache.reusable },
              { "active",
                active->catalog && !active->settingsPath.empty() &&
                    active->cacheModelKey == cache.modelKey } });
    }
    return { { { "resourceKey", source.m_key },
               { "stemPath", *path },
               { "caches", std::move(entries) } },
             {} };
}

/// @brief 切换选择后，同一父快照内的音源句柄向 UI 和实时回调发布新分离子树。
/// @param arguments 包含原曲键、层级路径及列表返回的精确 cacheKey。
/// @return 切换成功回显作用层级，工具错误保留可重试的原因。
/// @warning 后台操作。可能解码整层 PCM 并递归恢复该缓存下的子级。
Editor::ProjectMediaResult selectAudioStemCache(const Json& arguments)
{
    // MCP 与 Lua 共用业务入口，不能从只读展览提取音频或切换本机声部缓存。
    // 在解析资源前拒绝，避免读取暂存音频，查询资源列表仍正常可用。
    if ( !currentGalleryAccess().canPersist() )
        return failure("Gallery projects only support audio playback.");
    const auto source = selectSource(arguments, /*browsingOnly=*/false);
    const auto path   = parseProjectStemPath(arguments);
    // 旧版未命名的缓存使用空字符串。字段存在是要求，内容为空也是有效历史键。
    const auto cache = arguments.find("cacheKey");
    if ( !source.m_project || !path || cache == arguments.end() ||
         !cache->is_string() )
        return failure(
            "Specify the resourceKey, cacheKey and an optional stemPath.");
    const auto& key    = cache->get_ref<const std::string&>();
    auto*       decode = Runtime::AppThreadPool::instance().get();
    const auto  target = selectTarget(source, *path);
    if ( !decode || !target ||
         ProjectController::instance().uiSnapshot() != source.m_project )
        return failure("The stemPath is unavailable or stale.");
    // 祖先若刚被切走则拒绝。这样同名旧 WAV 的设置不会覆盖活动分支。
    // 目标自身随后使用现有的缓存锁，发布与手动分离使用同一事务。
    const auto parents = Audio::tryLockStemPlaybackAncestors(*target);
    if ( !parents ) return failure("An ancestor cache changed or is busy.");
    // 与手工切换共用 per-source 缓存事务；忙碌或损坏时保留现有结果。
    if ( target->source->activateCachedPlayback(target->path, key, *decode) )
        return failure("The cache is busy, missing, or invalid.");
    return { { { "resourceKey", source.m_key },
               { "stemPath", *path },
               { "cacheKey", key },
               { "selected", true } },
             {} };
}

/// @brief 列出同主音轨、同一分离结果中的原始声部及对齐位置。
/// @param arguments 包含当前项目发出的主音轨资源键。
/// @return 已选模型的声部及状态，未分离时仍返回可读的空列表。
/// @warning 恢复缓存必须在文件任务中执行，音频回调不会访问这些值。
Editor::ProjectMediaResult readAudioStems(const Json& arguments)
{
    // 先校验源身份再接触缓存。资源移到工程外后，旧缓存仍不能用作访问入口。
    const auto source = selectSource(arguments, /*browsingOnly=*/true);
    if ( !source.m_project )
        return failure(
            "Unknown, unavailable, or expired main audio resourceKey.");
    // 没有分轨不属于范围错误，调用方仍可用同一资源键切片原声。
    const auto path = parseProjectStemPath(arguments);
    if ( !path ) return failure("Invalid stemPath.");
    auto*      decode = Runtime::AppThreadPool::instance().get();
    const auto target = selectTarget(source, *path);
    if ( !decode || !target )
        return failure("The stemPath is unavailable or stale.");
    target->source->restore(target->path, *decode);
    // 分离结果只来自所选一层。工具不会隐式应用实时听感控制或追加任何祖先的声音。
    // 需要更深层时，调用者可按已发出的路径继续深入。
    const auto mix = target->source->mix();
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
            // 父代次的子键可直接追加到
            // stemPath，名称只用于显示与本层的切片选择。
            // 只有已经落盘的父 WAV 可供后代使用；根旧版缓存也遵守同一规则。
            // 本层声部的可分离名称可重复出现于不同层，选择键继续用代次隔离。
            if ( !mix->branches.empty() && mix->branches[index].source ) {
                tracks.back()["branchKey"] = mix->branches[index].key;
                tracks.back()["separated"] =
                    bool(mix->branches[index].source->mix()->catalog);
            }
            ++index;
        }
    }
    // 顶层携带精确项目键，调用方可回连资源目录或谱面设置。
    return { { { "schemaVersion", 1 },
               { "resourceKey", source.m_key },
               { "stemPath", *path },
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
    // MCP 与 Lua 共用业务入口，不能从只读展览提取音频或切换本机声部缓存。
    // 在解析资源前拒绝，避免读取暂存音频，查询资源列表仍正常可用。
    if ( !currentGalleryAccess().canPersist() )
        return failure("Gallery projects only support audio playback.");
    Frame first{}, last{};
    if ( !parseInterval(arguments, first, last) )
        return failure(
            "Specify a non-empty [startSeconds, endSeconds) of at most 30 "
            "seconds.");
    const auto source = selectSource(arguments, /*browsingOnly=*/false);
    if ( !source.m_project )
        return failure(
            "Unknown, unavailable, or expired main audio resourceKey.");

    const auto path = parseProjectStemPath(arguments);
    if ( !path ) return failure("Invalid stemPath.");
    const auto target = selectTarget(source, *path);
    if ( !target ) return failure("The stemPath is unavailable or stale.");

    const auto       count = static_cast<std::size_t>(last - first);
    ice::AudioBuffer pcm(ice::ICEConfig::internal_format, count);
    // AudioBuffer 能报告实际分配结果，空平面或短容量都不能传给解码后端。
    if ( pcm.num_frames() != count || !pcm.raw_ptrs() )
        return failure("The audio buffer is unavailable.");

    // 是否传 stemIds 区分原声与分轨请求，不依赖当前调音台输入源选择。
    const auto  selected = arguments.find("stemIds");
    const bool  original = selected == arguments.end();
    std::string modelKey;
    // 子级的原声含义是被选父声部，不是回到项目主音轨。
    // 所有片段报告相对于层级输入的时间，未选择声部时仍保持原接口的写法。
    if ( original ) {
        // 原声不触发分离，也不需要恢复声部的完整 PCM。
        // 返回要求区间内的所有帧，不用无声填充来掩盖错误的曲尾范围。
        if ( !readOriginal(target->path, static_cast<std::size_t>(first), pcm) )
            return failure("Unable to decode the complete original interval.");
    } else {
        // 依次读取同一代次的模型键和 PCM；返回值可以辨认最终选择的模型。
        auto* decode = Runtime::AppThreadPool::instance().get();
        if ( !decode ) return failure("The audio runtime is unavailable.");
        target->source->restore(target->path, *decode);
        const auto mix = target->source->mix();
        if ( !mix->catalog )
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
               { "stemPath", *path },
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
