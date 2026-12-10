#include "logic/ChartCreationService.h"

#include "common/LogicCommands.h"
#include "config/AppConfig.h"
#include "config/EditorConfig.h"
#include "config/Utf8Path.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectCommandService.h"
#include "logic/ProjectController.h"
#include "logic/ProjectMediaService.h"
#include "logic/ProjectResourceService.h"
#include "logic/ProjectUiState.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/project/Project.h"
#include "mmm/timing/BpmNormalization.h"
#include "mmm/timing/Timing.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/// @file ChartCreationService.cpp
/// @brief 自动化工具的新建谱面准备和持久化入口。
/// @details 输入先依据不可变工程的目录键解析；从源谱面复制值和独立音频分析
/// 不读取或改变播放图。准备完成后再次检查工程代次、协作许可与资源身份。
/// 只在最终写入时进入项目生命周期锁，使用既有谱面文件生成和登记边界。
/// 既不启动向导，也不创建编辑会话或捕获当前工作区。
namespace MMM::Logic
{
namespace
{
/// @brief API 请求和结果统一以值穿过传输和 Lua 的调用边界。
using Json = nlohmann::json;
/// @brief API 允许显式覆盖模板的文本字段，路径和资源关联不能通过这些字段导入。
/// @details 拷贝的是通用文本，而非保存路径、外部媒体引用或格式私有字段。
/// 只有此列表的字段可以从请求逐项覆盖，源谱面若有额外字段不会隐式泄入。
constexpr std::array TEXT_FIELDS{
    std::pair{ "name", &BaseMapMeta::name },
    std::pair{ "title", &BaseMapMeta::title },
    std::pair{ "titleUnicode", &BaseMapMeta::title_unicode },
    std::pair{ "artist", &BaseMapMeta::artist },
    std::pair{ "artistUnicode", &BaseMapMeta::artist_unicode },
    std::pair{ "album", &BaseMapMeta::album },
    std::pair{ "author", &BaseMapMeta::author },
    std::pair{ "version", &BaseMapMeta::version },
};

/// @brief 返回和其他共享媒体工具一致的错误值。
/// @param message 公开错误原因，避免返回内部项目绝对路径或临时路径。
/// @return 可由媒体工具和 Lua 槽统一判断的失败对象。
Json failure(const char* message)
{
    return { { "error", message } };
}

/// @brief 从选择参数读取非空的不透明键。
/// @param args 当前创建参数对象，所有键均来自工具公开定义。
/// @param name 字段名，调用后不跨越请求寿命保留字符串视图。
/// @return 非空字符串键，省略、空值和类型错误不参与匹配。
std::optional<std::string_view> key(const Json& args, const char* name)
{
    // 缺失和错误类型均返回空。调用方可用 contains 区分可选字段省略和写错。
    // 不把资源键做路径拆解；它之后仅参与工程目录匹配。
    const auto field = args.find(name);
    if ( field == args.end() || !field->is_string() ) return std::nullopt;
    const auto& value = field->get_ref<const std::string&>();
    if ( value.empty() ) return std::nullopt;
    return value;
}

/// @brief 安全解析配置允许的文本；文件名中的 NUL 和控制字符均拒绝。
/// @param value 当前候选字段的 UTF-8 字节，既可能来自源谱面也可能是输入。
/// @return 不含 ASCII 控制字节时为真。文件名分隔符由既有创建事务统一规范化。
bool validText(std::string_view value)
{
    return std::ranges::none_of(
        value, [](unsigned char c) { return c < 32 || c == 127; });
}

/// @brief 只复制基础展示字段，不复制源图路径、音频绑定、物件或格式扩展。
/// @param target 新谱面私有元数据，失败时不会发布该副本。
/// @param source 经过实际打开代次验证的谱面数据；无继承时是缺省值。
/// @param args 可选覆盖项，显式空文本不会回退到来源。
/// @return 可以交付创建事务的名称以及合法玩家轨道数。
/// @note 缺省轨道数继承可用的源值，空白创建使用四轨。
bool prepareMetadata(BaseMapMeta& target, const BaseMapMeta& source,
                     const Json& args)
{
    // 仅按稳定字段复制，禁止选定 Main 音轨之后又经由模板改变绑定。
    // 只允许字符串而非自动转换；无效字段在生成谱面文件前终止。
    for ( const auto& [name, member] : TEXT_FIELDS ) {
        const auto input = args.find(name);
        if ( input != args.end() && !input->is_string() ) return false;
        target.*member =
            input == args.end() ? source.*member : input->get<std::string>();
        // 继承自旧格式的异常字段也会影响文件名，因此采用同样的控制字节规则。
        if ( !validText(target.*member) ) return false;
    }
    // 兼容仅填写歌曲标题的自动流程；文件名和展示标题仍可分别指定。
    if ( target.name.empty() ) target.name = target.title;
    // 允许应用为新图生成创作者默认值，但不从已有资源读取文件名或标题。
    if ( target.name.empty() ) return false;
    if ( target.title.empty() ) target.title = target.name;
    const auto tracks = args.find("trackCount");
    // 导入的旧格式可能保存无效轨道数，明确使用向导的四轨缺省值。
    // 已有正值先维持相同键数，再遵循向导可支持的上限。
    if ( tracks == args.end() ) {
        target.track_count =
            source.track_count > 0 ? std::clamp(source.track_count, 1, 32) : 4;
        return true;
    }
    if ( !tracks->is_number() ) return false;
    const auto value = tracks->get<double>();
    // Lua 数字可为整值 double；不允许截断不完整轨道数。
    if ( !(value >= 1 && value <= 32 && std::trunc(value) == value) )
        return false;
    target.track_count = static_cast<std::int32_t>(value);
    return true;
}

/// @brief 确定源谱面里选定歌曲的有效零点，拒绝多次错位播放导致的不明确对齐。
/// @param project 与源和目标音轨共同匹配的工程目录快照。
/// @param source 源谱面的元数据与 BGM 放置来自同一次观察。
/// @param mainId 已从不透明资源键核对的真实 Main 资源 ID。
/// @return 有效原声音轨零点，单位毫秒；不匹配或对齐歧义时为空。
/// @note Legacy 歌曲提示只在不存在可定位的实际 Main 放置时作为退路。
std::optional<double> sourceAudioStart(const Project&               project,
                                       const ChartSettingsSnapshot& source,
                                       std::string_view             mainId)
{
    // 与 chart_settings 复用旧格式资源引用解析，实际放置优先于文件提示。
    const auto hint =
        source.m_base.song_file_hint_cleared
            ? std::string{}
            : Config::pathToUtf8(source.m_base.song_file_hint.empty()
                                     ? source.m_base.main_audio_path
                                     : source.m_base.song_file_hint);
    std::vector<std::string_view> refs;
    refs.reserve(source.m_audio.size() + 1);
    // 轨道顺序保留在投影里；合并绑定时只关注有效源音频的时间原点。
    for ( const auto& placement : source.m_audio )
        refs.push_back(placement.m_reference);
    // 批量解析确保播放事件和旧版歌曲提示使用同一套 ID 及相对路径规则。
    // 资源表保持不可变直到本函数返回，解析出的指针无需保留到提交阶段。
    refs.push_back(hint);
    const auto resolved =
        ProjectResourceService::resolveAudioResourceReferences(
            project, source.m_base.map_path, refs);
    // 如果同一音轨被连续重复，无法推断哪个播放实例代表要复制的节奏。
    // 多个轨道在同一秒叠加相同音轨则共享零点，仍可确定映射。
    std::optional<double> anchor;
    bool                  hasMain = false;
    const auto            players =
        static_cast<std::uint32_t>(std::max(0, source.m_base.track_count));
    const auto bgm =
        static_cast<std::uint32_t>(std::max(0, source.m_base.bgm_track_count));
    for ( std::size_t i = 0; i < source.m_audio.size(); ++i ) {
        const auto* resource  = resolved[i];
        const auto& placement = source.m_audio[i];
        // 只有有效 BGM 区的 Main 放置可以推断音频原点。
        if ( !resource || resource->m_type != AudioTrackType::Main ||
             placement.m_track < players ||
             (bgm != 0 && placement.m_track - players >= bgm) )
            continue;
        hasMain = true;
        // 只比较资源身份，歌曲标题、文件名和已有 BPM 都不能证明是同一首原声。
        if ( resource->m_id != mainId ) continue;
        // 偏移是播放位置上的有符号毫秒，不是文件 seek 时间。
        // 新谱面把歌曲放在零秒，因此原曲这一时刻会映射到新谱面的原点。
        const auto start =
            placement.m_timeSeconds * 1000.0 + placement.m_offsetMs;
        if ( !std::isfinite(start) || (anchor && *anchor != start) )
            return std::nullopt;
        anchor = start;
    }
    // 可信的播放位置优先，旧元数据可能指向历史封包中的音频。
    if ( anchor ) return anchor;
    // 老格式只有歌曲提示时，沿用原声从零秒播放的契约。
    const auto* configured = resolved.back();
    if ( !hasMain && configured && configured->m_type == AudioTrackType::Main &&
         configured->m_id == mainId )
        return 0.0;
    return std::nullopt;
}

/// @brief 消除源谱面的播放偏移，保留绿线、曲线和原始 Timing 元数据。
/// @param cmd 只借用创建命令的本地副本，既有谱面与事件不被重排。
/// @param anchorMs 源歌曲零点与源谱面零点的差。
/// @param fallback 源元数据首选 BPM，显式红线优先。
/// @return 有可传给正式保存器的时间线时为真。
/// @note 平移是刚性的，曲线持续时间与控制点在段内的定义不需要变换。
bool alignImportedTiming(CmdCreateBeatmap& cmd, double anchorMs,
                         double fallback)
{
    // 保留音频之前的红线；它们可能定义谱面零秒处已经生效的节奏。
    // 校验后排序，防止非有限时间破坏比较器的顺序契约。
    for ( auto& point : cmd.initialTimings ) {
        point.m_timestamp -= anchorMs;
        if ( !std::isfinite(point.m_timestamp) ||
             !std::isfinite(point.m_timingEffectParameter) )
            return false;
    }
    // 同刻事件维持源顺序，复制红线附带的效果和独立绿线时不可随意重排。
    // ECS 只存效果参数；先恢复各时点的 BPM 和拍长，再交给文件序列化。
    std::ranges::stable_sort(cmd.initialTimings, {}, &Timing::m_timestamp);
    auto bpm =
        fallback > 0 ? normalizeBpmValue(fallback) : DEFAULT_NORMALIZED_BPM;
    bool firstBpm = true;
    for ( auto& point : cmd.initialTimings ) {
        if ( point.m_timingEffect == TimingEffect::BPM ) {
            bpm = normalizeBpmValue(point.m_timingEffectParameter, bpm);
            point.m_timingEffectParameter = bpm;
            // 首条显式红线作为新谱面的参考 BPM，后面的变速不覆写该字段。
            if ( firstBpm ) {
                cmd.baseMeta.preference_bpm = bpm;
                firstBpm                    = false;
            }
        }
        // 兼容格式字段与正式效果参数分别保存，快照源于文件或实时会话时一致。
        // 歌曲锚点只平移绝对时刻，不缩放拍长或曲线长度。
        point.m_bpm         = bpm;
        point.m_beat_length = point.m_timingEffect == TimingEffect::BPM
                                  ? 60000.0 / bpm
                                  : point.m_timingEffectParameter;
    }
    // 纯效果时间线采用源参考 BPM，不创建一个源图没有定义的红线。
    if ( firstBpm ) cmd.baseMeta.preference_bpm = bpm;
    return !cmd.initialTimings.empty();
}

/// @brief 写入检测的原声相位或用户给定的恒定 BPM。
/// @param cmd 尚未写入文件的创建请求。
/// @param tempo 音源测得的 BPM、相位以及可用时的拍号。
/// @return 检测数值适合保存时为真；拒绝异常数值而不是写入猜测值。
/// @note 手动固定 BPM 也走此入口，相位为零且不猜测拍号。
bool addInitialTempo(CmdCreateBeatmap& cmd, const ChartDetectedTempo& tempo)
{
    if ( !std::isfinite(tempo.m_bpm) || tempo.m_bpm < MIN_NORMALIZED_BPM ||
         tempo.m_bpm > MAX_NORMALIZED_BPM || !std::isfinite(tempo.m_offsetMs) )
        return false;
    // 参考 BPM 和首个实写红线来自同一份检测结果。
    cmd.baseMeta.preference_bpm   = tempo.m_bpm;
    auto& point                   = cmd.initialTimings.emplace_back();
    point.m_timestamp             = tempo.m_offsetMs;
    point.m_timingEffectParameter = tempo.m_bpm;
    point.m_bpm                   = tempo.m_bpm;
    point.m_beat_length           = 60000.0 / tempo.m_bpm;
    // 拍号使用谱面时间线目前支持的持久化键，查询与导出仍可读到它。
    // 没有有效拍号时保留谱面网格的缺省行为。
    // 只创建首条 Timing，不生成每拍一条的标记列表。
    if ( tempo.m_meter > 0 )
        point.m_metadata.timing_properties[TimingMetadataType::OSU]["beat"] =
            std::to_string(tempo.m_meter);
    return true;
}
}  // namespace

/// @brief 准备新谱面后只更新当前工程目录，不打开会话或派发向导事件。
/// @param args 必须指定同一工程的 Main，元数据源和时间线源可独立指定。
/// @param detectTempo 在背景线程调用的检测入口；仅自动模式访问 PCM。
/// @return 保存路径的项目相对表示、可继续查询的谱面键和工程配置保存状态。
/// @details 失败于准备阶段时没有文件、副实体或空标签产生。
/// 已保存的新谱面即使清单失败也保留，结果须明确指出部分成功以避免重复重试。
nlohmann::json createProjectChart(const Json&        args,
                                  ChartTempoDetector detectTempo)
{
    if ( !args.is_object() ) return failure("Provide a chart creation object.");
    // 调用端不能提交任意宿主路径，也不能通过未知扩展字段启用焦点切换。
    // 显式列出的字段才允许参与项目准备，读取和写入保持同一 schema。
    for ( const auto& [field, value] : args.items() ) {
        static_cast<void>(value);
        if ( field != "resourceKey" && field != "metadataFrom" &&
             field != "timelineFrom" && field != "bpm" &&
             field != "trackCount" &&
             std::ranges::none_of(TEXT_FIELDS, [&](const auto& item) {
                 return field == item.first;
             }) )
            return failure("Unknown chart creation field.");
    }
    // 不把空字符串视为省略：选择键写错时返回错误，不自动改用另一来源。
    const auto main        = key(args, "resourceKey");
    const auto metadataKey = key(args, "metadataFrom");
    const auto timingKey   = key(args, "timelineFrom");
    if ( !main || (args.contains("metadataFrom") && !metadataKey) ||
         (args.contains("timelineFrom") && !timingKey) ||
         (timingKey && args.contains("bpm")) )
        return failure(
            "Choose a Main resourceKey and either timelineFrom, bpm, or "
            "automatic BPM.");

    // 准备阶段只使用发布值，模板和资源不保留当前可变工程引用。
    auto& projects = ProjectController::instance();
    // 保留用于解析来源的工程快照，后台准备不访问可变用户工作区。
    const auto project = projects.uiSnapshot();
    if ( !project || project->m_isTemporaryProject ||
         projects.isLocalProjectOpeningBlockedByCollaboration() )
        return failure("No writable local project is open.");
    // 资源身份与路径校验使用相同目录版本；目录以外的音频即使存在也不能采用。
    // 不依赖当前谱面的 BGM 或播放器选择，任何登记为 Main 的有效条目均可用。
    const auto track = readMainAudioResourceIdentity(*project, *main);
    const auto audio = resolveProjectMainAudio(*project, *main);
    if ( !track || audio.empty() )
        return failure("Main audio is no longer available.");

    // 两个来源可分别取值。相同源时观察一次，避免未保存编辑在两次读取间发生变化。
    // 只选择源元数据时不复制事件；只选择时间线时不继承其标题和作者。
    ChartSettingsSnapshot source;
    CmdCreateBeatmap      cmd;
    if ( metadataKey && (!timingKey || *metadataKey != *timingKey) &&
         !readChartCreationSource(*metadataKey, source, nullptr) )
        return failure("Metadata source unavailable.");
    // 原始 Timing 与实际 BGM 起点一起读取，避免把另一帧的音频偏移用于平移。
    ChartSettingsSnapshot timingSource;
    if ( timingKey && !readChartCreationSource(
                          *timingKey, timingSource, &cmd.initialTimings) )
        return failure("Timeline source unavailable.");
    // 元数据先继承并覆盖，再独立绑定目标音轨；任何源字段都不能替换这一选择。
    const auto& base = metadataKey && timingKey && *metadataKey == *timingKey
                           ? timingSource.m_base
                           : source.m_base;
    if ( !prepareMetadata(cmd.baseMeta, base, args) )
        return failure(
            "Provide valid metadata, a non-empty name or title and 1–32 player "
            "lanes.");
    // 文件路径来自已授权资源，而不是调用者提供的任意宿主路径。
    cmd.baseMeta.song_file_hint = Config::utf8ToPath(track->m_path);

    // 回包描述实际采用的时标来源，工具不能自动切换成另一种模式掩盖读入失败。
    std::string_view tempoMode = "auto";
    // 导入保留完整时间线。检测和手动输入只产生一条红线。
    // 共享校验在创建前完成，任何一个来源不合法都不回退到静默写入。
    if ( timingKey ) {
        const auto anchor =
            sourceAudioStart(*project->m_details, timingSource, track->m_id);
        // 不同主音轨或同一音轨在多个起始位置是确定性输入错误。
        if ( !anchor )
            return failure(
                "Timeline source must use the chosen Main audio with an "
                "unambiguous start.");
        // 只有所有时间点有效时才进入持久化，失败不会生成半份模板谱面。
        if ( !alignImportedTiming(
                 cmd, *anchor, timingSource.m_base.preference_bpm) )
            return failure("Source timeline is empty or invalid.");
        tempoMode = "imported";
    } else if ( const auto bpm = args.find("bpm"); bpm != args.end() ) {
        if ( !bpm->is_number() ||
             !addInitialTempo(cmd, { bpm->get<double>(), 0.0, 0 }) )
            return failure("Invalid BPM.");
        tempoMode = "manual";
    } else {
        // 音频解码和估算主要耗时留在文件工作线程，当前播放不会被接管。
        // 分离的解码路径只消耗原声帧，不暂停正在播放的谱面。
        // 估计不到 BPM 时不写一个看似成功但未测量的 120。
        const auto tempo = detectTempo ? detectTempo(audio) : std::nullopt;
        if ( !tempo || !addInitialTempo(cmd, *tempo) )
            return failure(
                "Automatic BPM detection failed. No chart was created.");
    }

    // 生命周期切换与既有向导创建使用同一会话锁；只在最后发布时获取。
    const auto& engine = EditorEngine::instance();
    // 只在作者缺省时冻结当前账号名，退出或切换账号不能改变正在写入的身份。
    // 这里不依赖项目快照中的账号信息，也不会把账号名写回用户设置。
    std::string creator;
    if ( cmd.baseMeta.author.empty() ) {
        creator = Config::AppConfig::instance().getAccountCreator();
        if ( creator.empty() ) {
            // 离线回退需要已发布的配置。UI 文本框可能正在编辑本地作者。
            creator = engine.getEditorConfig().settings.defaultCreator;
        }
    }
    // 身份快照已独立拥有，获取会话锁时不会嵌套身份锁。
    const std::lock_guard lock(engine.getSessionMutex());
    // 同一根目录可以多次打开，必须使用代次辨认准备工作的原始工程。
    // 准备过程中用户可切换工程，旧结果不会跨过这里的生命周期检查。
    const auto current = projects.uiSnapshot();
    if ( !current || current->m_generation != project->m_generation ||
         current->m_isTemporaryProject ||
         projects.isLocalProjectOpeningBlockedByCollaboration() )
        return failure(
            "The writable project changed during chart preparation.");
    // 同代工程也可重命名、删除或转换资源。确认仍是相同路径的 Main。
    // 目录变化与真正写入使用同一临界区，不能把旧文件的估算写给新登记。
    const auto selected = readMainAudioResourceIdentity(*current, *main);
    if ( !selected || selected->m_id != track->m_id ||
         selected->m_path != track->m_path )
        return failure("The Main resource changed during chart preparation.");

    // 复用正式创建事务：保存 .mmm 后才登记，也会为新谱面物化零秒 BGM。
    // 此处不调用 EditorEngine::handleCreateBeatmap，避免捕获工作区和创建标签。
    // 只有此事务借用可变工程，释放会话锁后不存在仍在使用的工程指针。
    // 模板和已检测出的值在此之前均已冻结。
    auto* target = projects.currentProject();
    if ( !target ) return failure("The writable project is no longer open.");
    // 复用项目的命名冲突避让和首条 BGM 自动采样逻辑。
    // 不需要临时文件向导，也不调用会话建立或焦点事件。
    auto created = ProjectCommandService{}.createBeatmap(*target, cmd, creator);
    if ( !created.m_created || !created.m_beatmap )
        return failure("Unable to save the chart.");
    // 仅项目清单持久化。用户当前谱面的视口、选区、播放和未保存内容均不参与。
    // 标准保存通知目录观察者刷新列表，结果不发起加载新图的事件。
    // 清单失败时仍可辨认已存在的文件，调用者无需盲目重复创建。
    const bool projectSaved = projects.saveProject();
    // 新谱面拥有目录键但没有打开会话代次；现有活动画布仍由编辑器拥有。
    const auto& path = created.m_beatmap->m_baseMapMetadata.map_path;
    // 回包不公开宿主绝对路径；新图可以用 projectKey 查询，保持关闭。
    return { { "state", "created" },
             { "projectKey", chartCreationProjectKey(*current, path) },
             { "relativePath", Config::pathToUtf8(path) },
             { "resourceKey", *main },
             { "open", false },
             { "projectSaved", projectSaved },
             { "tempoMode", tempoMode },
             { "bpm", cmd.baseMeta.preference_bpm },
             { "timingCount", cmd.initialTimings.size() } };
}
}  // namespace MMM::Logic
