#include "logic/ProjectMediaService.h"

#include "config/Utf8Path.h"
#include "logic/ChartContentJson.h"
#include "logic/ProjectController.h"
#include "logic/ProjectDirectoryScanner.h"
#include "logic/ProjectResourceService.h"
#include "logic/ProjectUiState.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include "mmm/project/Project.h"

/// @file ProjectMediaService.cpp
/// @brief 从活动工程投影资源目录与谱面媒体关系。
/// @details
/// 音频资源同时具有登记身份和当前文件位置。文件扫描提供用户可见的路径，
/// 登记表提供跨格式关联和音轨类型，二者不互相推断。谱面绑定在会话锁外通过
/// 项目的现有资源解析器完成。
#include <algorithm>
#include <compare>
#include <filesystem>
#include <map>
#include <system_error>
#include <utility>

namespace MMM::Logic
{
namespace
{
/// @brief 项目读取器使用的公共结构化值。
/// @details 同一值供 Lua 与 MCP 序列化，工程文件格式维持原样。
using Json = nlohmann::json;

/// @brief 提取工程内路径；保留相对拼写用于和目录结果关联。
/// @details 用于展示，不用于有 I/O 的路径授权。
/// @param project 持有活动工程的根目录。
/// @param path 来自持久化谱面或音频登记的路径。
/// @return 根下相对路径的 UTF-8 表示；空值、项目根和无法确认归属时返回空。
/// @note 文件可能缺失，因此定位和符号链接检查由实际读取入口完成。
std::string publicPath(const ProjectUiState&        project,
                       const std::filesystem::path& path)
{
    if ( path.empty() ) return {};
    const auto root = project.m_projectRoot.lexically_normal();
    const auto absolute =
        (path.is_absolute() ? path : root / path).lexically_normal();
    const auto relative = absolute.lexically_relative(root);
    // 跨卷和根外位置不作为项目文件公开。
    if ( relative.empty() || relative.has_root_path() ||
         *relative.begin() == ".." || relative == "." )
        return {};
    return Config::pathToUtf8(relative);
}

/// @brief 生成资源查询键，仅和同代项目数据中的候选键比较。
/// @param project 当前打开实例，代次负责废弃上一个打开周期发出的键。
/// @param resource 与该实例同一份登记表中的资源。
/// @return 公开的不透明键，生命周期覆盖资源本次登记而非文件内容修订。
std::string resourceKey(const ProjectUiState& project,
                        const AudioResource&  resource)
{
    return std::to_string(project.m_generation) + ":" + resource.m_id;
}

/// @brief 项目资源目录和谱面绑定共用一份序列化形状。
/// @param project 资源归属的项目快照。
/// @param resource 项目登记项，即使文件已不存在也允许发布其记录。
/// @return 包含引用、位置、用途和持久化配置的对象。
Json audioResource(const ProjectUiState& project, const AudioResource& resource)
{
    // 空位置允许区别根外历史项，常见音轨仍可按 resourceId 查询配置。
    // 调用方遇到空路径不必重新搜索磁盘，通过类型和 resourceKey 判断可选项。
    auto path = publicPath(project, Config::utf8ToPath(resource.m_path));
    // 根外的旧资源仍能关联其 ID；只有项目内路径可以公开。
    // 登记 ID 与路径分别保存，以免调用方把改名过的路径重新解释为资源键。
    // 配置直接复用项目音轨配置的序列化，EQ 参数与本地编辑器一致。
    return { { "resourceKey", resourceKey(project, resource) },
             { "resourceId", resource.m_id },
             { "relativePath",
               path.empty() ? Json(nullptr) : Json(std::move(path)) },
             { "type",
               resource.m_type == AudioTrackType::Main ? "main" : "effect" },
             { "config", resource.m_config } };
}

/// @brief 按 UI 设置的通用字段组织元数据，名称和单位跨格式固定。
/// @param project 标准路径字段的比较基准。
/// @param base 编辑会话或已解析文件的基本设置。
/// @return 固定字段的完整设置对象，保留编辑器的缺省值和显式清除标记。
/// @details 通用设置允许保存负的 BPM/长度哨兵，不将其猜测成其他数值。
Json baseSettings(const ProjectUiState& project, const BaseMapMeta& base)
{
    // 保留原文和 Unicode 两列，确保可以区分导入格式中的不同标题。
    // 元数据的时长单位与保存格式相同；对象锚点则由放置列表转换为秒。
    // 路径字段只发布工程内的拼写，不能据此直接打开任意文件。
    // 保存模型既可能是刚打开的绝对路径，也可能是登记表中的相对路径。
    // filesystem::path 的拼接在右侧已有根时采用右侧，保持两种模型统一处理。
    const auto chartPath = project.m_projectRoot / base.map_path;
    // 外部格式可使用谱面相对路径，尤其是放在子目录中的旧谱面。
    const auto mediaPath = [&](const std::filesystem::path& path) {
        auto relative = publicPath(project, path);
        if ( relative.empty() && !path.empty() && path.is_relative() )
            relative = publicPath(project, chartPath.parent_path() / path);
        return relative;
    };
    return { { "name", base.name },
             { "title", base.title },
             { "titleUnicode", base.title_unicode },
             { "artist", base.artist },
             { "artistUnicode", base.artist_unicode },
             { "album", base.album },
             { "mapPath", publicPath(project, base.map_path) },
             { "legacyMainAudioPath", mediaPath(base.main_audio_path) },
             { "songFileHint", mediaPath(base.song_file_hint) },
             { "songFileHintCleared", base.song_file_hint_cleared },
             { "mainCoverPath", mediaPath(base.main_cover_path) },
             { "coverPath", mediaPath(base.cover_path) },
             { "coverType",
               base.cover_type == CoverType::VIDEO ? "video" : "image" },
             { "videoStartTimeMs", base.video_starttime },
             { "backgroundOffsetX", base.bgxoffset },
             { "backgroundOffsetY", base.bgyoffset },
             { "version", base.version },
             { "difficulty", base.version },
             { "author", base.author },
             { "preferredBpm", base.preference_bpm },
             { "playerLaneCount", base.track_count },
             { "bgmLaneCount", base.bgm_track_count },
             { "mapLengthMs", base.map_length } };
}

/// @brief 保留各来源格式的元数据键和值，避免合并时同名属性互相覆盖。
/// @param extra 领域层保留的来源属性表。
/// @return 只包含谱面具有的来源字段。属性值保留字符串，不代为重新解析。
/// @note 例如 osu! 的尾随文本和数字串仍与读入时相同。
Json formatSettings(const MapMetadata& extra)
{
    auto result = Json::object();
    // 来源用固定协议名称编码，避免公开可随 C++ 声明顺序变化的枚举整数。
    for ( const auto& [kind, name] : FORMAT_METADATA_SOURCES ) {
        const auto fields = extra.map_properties.find(kind);
        if ( fields != extra.map_properties.end() )
            result[std::string(name)] = fields->second;
    }
    return result;
}

/// @brief 列出项目文件，不进入根下的内部配置、备份或版本控制目录。
/// @details 不跟随符号链接，仅扫描路径与类型，不读取文件内容。
/// @param root 项目的实际根目录；不同查询不借用同一目录迭代器。
/// @param error 接收遍历首个失败，不发布可能缺项的目录。
/// @return 按文件路径排好序的目录项，不包含大小或文件正文。
/// @warning 只在 MCP 工作者或 Lua 文件池调用，整个遍历可能执行磁盘 I/O。
Json projectFiles(const std::filesystem::path& root, std::error_code& error)
{
    namespace fs = std::filesystem;
    std::vector<std::filesystem::path>     paths;
    fs::recursive_directory_iterator       it(root, error);
    const fs::recursive_directory_iterator end;
    for ( ; !error && it != end; it.increment(error) ) {
        const auto path = it->path().lexically_relative(root);
        const auto type = it->symlink_status(error).type();
        // 根下 .mmm
        // 管理目录可能含备份与草稿。递归排除它仍允许其他层级的同名目录。 .git
        // 直接根下通常不是制作资源；仓库工作树使用普通文件时也从列表排除。
        // 目录排除与类型检查均以真实条目为准，避免把链接当作普通资产。
        if ( type == fs::file_type::directory && it.depth() == 0 &&
             (path == ".mmm" || path == ".git") )
            it.disable_recursion_pending();
        // Git worktree 的根目录可以使用一个普通文件指向 Git
        // 元数据，仍属内部状态。
        if ( type == fs::file_type::regular && path != ".git" )
            paths.push_back(path);
    }
    // 在锁外排序，固定返回顺序，避免文件系统的枚举次序影响调用方。
    // 全目录仅按请求获取，在绘制、播放与逻辑更新路径不运行。
    std::ranges::sort(paths);
    auto files = Json::array();
    // 复用项目导入识别的扩展名规则。未知类型仍在目录出现，可关联媒体、分镜和文档。
    for ( const auto& path : paths ) {
        const char* kind =
            ProjectDirectoryScanner::isBeatmapFile(path) ? "chart"
            : ProjectDirectoryScanner::isAudioFile(path) ? "audio"
                                                         : "file";
        files.push_back(
            { { "relativePath", Config::pathToUtf8(path) }, { "type", kind } });
    }
    // 不建立资源扩展名白名单，背景、视频、分镜及其他普通文件都能通过该目录发现。
    return files;
}

/// @brief 生成完整 BGM 采样表，并额外按 Main 资源聚合现有主音轨结果。
/// @param project 用于旧格式路径匹配和新格式资源 ID 匹配。
/// @param chart 可修改排列的请求局部副本；排序不会改变谱面本身。
/// @param configured 接收单个歌曲设置关联；无匹配时保持 null。
/// @param samples 接收所有 BGM 区内事件，包括尚未绑定或无法解析旧引用的事件。
/// @return 实际出现在 BGM 区的 Main 资源，每组带独立的放置数组。
/// @note 元数据与 BGM 事件分开返回，编辑歌曲提示不会隐式创建一个放置。
/// 复用同一次引用解析，既不暴露未匹配的本机路径，也不丢失可修复的旧采样。
Json chartAudioTracks(const ProjectUiState&  project,
                      ChartSettingsSnapshot& chart, Json& configured,
                      Json& samples)
{
    // 对齐采样顺序后批量解析旧路径和新 ID，只建立一次工程资源索引。
    std::ranges::stable_sort(
        chart.m_audio, {}, &ChartAudioPlacement::m_timeSeconds);
    std::vector<std::string_view> refs;
    refs.reserve(chart.m_audio.size() + 1);
    for ( const auto& item : chart.m_audio )
        refs.emplace_back(item.m_reference);
    // 旧版本没有独立的歌曲提示字段。显式清除的项目也不能被兼容路径重新填回。
    const auto hint =
        chart.m_base.song_file_hint_cleared
            ? std::string{}
            : Config::pathToUtf8(chart.m_base.song_file_hint.empty()
                                     ? chart.m_base.main_audio_path
                                     : chart.m_base.song_file_hint);
    // 旧谱面可能只保存歌曲提示；它是资源关联，但本身不声明任何播放时间。
    refs.emplace_back(hint);
    // 项目解析器统一处理直接 ID、相对音频目录和旧版本引用，因此同一谱面
    // 的路径不会因从 MCP 或 Lua 访问而获得不同结果。
    const auto resolved =
        ProjectResourceService::resolveAudioResourceReferences(
            *project.m_details, chart.m_base.map_path, refs);
    // 输入始终追加一项，即使歌曲提示为空，解析结果也保留等长的最后一项。
    const auto* hintResource = resolved.back();
    // 只将 Main 类型赋给设置绑定，即使旧元数据曾指向一个音效也不列为主音轨。
    if ( hintResource && hintResource->m_type == AudioTrackType::Main )
        configured = audioResource(project, *hintResource);

    // BGM 区从玩家轨道末端开始；不把元数据提示或玩家区对象当成 BGM 放置。
    // track 是包含玩家区的统一索引。输出区内索引时只减一次玩家轨数。
    // 导入格式可以没有持久化 BGM
    // 轨数；此时自动采样所在的区间仍从玩家区之后开始。
    const auto playerLanes =
        static_cast<std::uint32_t>(std::max(0, chart.m_base.track_count));
    const auto bgmLanes =
        static_cast<std::uint32_t>(std::max(0, chart.m_base.bgm_track_count));

    auto tracks = Json::array();
    // ID 来自同一个不可变项目，索引的字符串视图只在此函数中短暂借用。
    // 多个 BGM 轨道引用同一资源时，共享目录行和配置，只增加放置记录。
    std::map<std::string_view, std::size_t> indices;
    for ( std::size_t i = 0; i < chart.m_audio.size(); ++i ) {
        const auto& item = chart.m_audio[i];
        if ( item.m_track < playerLanes ) continue;
        const auto bgmTrack = item.m_track - playerLanes;
        const auto effectiveStart =
            item.m_timeSeconds + static_cast<double>(item.m_offsetMs) / 1000.0;
        const auto* resource = resolved[i];
        // 独立表按事件返回，重合的采样或一次资源的多次放置都有自己的身份。
        // 缺少资源时仍输出锚点、偏移和增益，用户可以重新绑定或者删除该事件。
        Json row{ { "timeSeconds", item.m_timeSeconds },
                  { "effectiveStartSeconds", effectiveStart },
                  { "offsetMs", item.m_offsetMs },
                  { "bgmTrack", bgmTrack },
                  { "resourceId", resource ? Json(resource->m_id) : Json{} },
                  { "volume", item.m_gain } };
        if ( !item.m_sampleId.empty() ) row["sampleId"] = item.m_sampleId;
        samples.push_back(std::move(row));
        // 原有 Main 音轨输出保持其轨道范围和分组规则，自动采样列表展示全部
        // BGM。
        if ( !resource || resource->m_type != AudioTrackType::Main ||
             (bgmLanes != 0 && bgmTrack >= bgmLanes) )
            continue;
        // 以放置的出现顺序建立组，组内继续保持锚点顺序。
        // 越界轨道不被归到一个猜测的 BGM 槽中。
        const auto [pos, inserted] =
            indices.try_emplace(resource->m_id, tracks.size());
        if ( inserted ) {
            auto track          = audioResource(project, *resource);
            track["placements"] = Json::array();
            tracks.push_back(std::move(track));
        }
        // 有符号 offset 是放置偏移，不能解释成从文件内部跳过的时长。
        tracks[pos->second]["placements"].push_back(
            { { "timeSeconds", item.m_timeSeconds },
              { "offsetMs", item.m_offsetMs },
              { "effectiveStartSeconds", effectiveStart },
              { "track", item.m_track },
              { "bgmTrack", bgmTrack },
              { "gain", item.m_gain } });
    }
    return tracks;
}
}  // namespace

/// @brief 读取同一已发布工程的文件及登记资源，扫描遇错时不返回不完整的目录。
/// @return 活动项目的当前目录；在扫描期间发布了新项目快照时请求重试。
/// @details 资源登记和文件清单具有各自的生命周期，例如登记项可缺失文件。
/// @warning 项目扫描和结果复制都在会话锁外执行。
Editor::ProjectMediaResult readProjectResources(const Json&)
{
    const auto project = ProjectController::instance().uiSnapshot();
    if ( !project || !project->m_details )
        return { { { "error", "No project is open." } }, {} };
    std::error_code error;
    auto            files = projectFiles(project->m_projectRoot, error);
    // 目录枚举线程不长期持项目锁。扫描期间变更项目或资源登记时，返回重试请求。
    if ( error || ProjectController::instance().uiSnapshot() != project )
        return {
            { { "error",
                "Project files are unavailable or the project changed." } },
            {}
        };

    // 正常返回时只含同次登记表；空列表仍保留数组类型。
    // 文件枚举和资源登记分开，便于调用者区分已导入音效与尚未登记的项目文件。
    auto audio = Json::array();
    // 项目快照持有登记的类型和配置，磁盘扫描仅负责补充项目文件。
    for ( const auto& resource : project->m_details->m_audioResources )
        audio.push_back(audioResource(*project, resource));
    return { { { "schemaVersion", 1 },
               { "projectTitle", project->m_title },
               { "files", std::move(files) },
               { "audioResources", std::move(audio) } },
             {} };
}

/// @brief 合并当前已授权谱面值和同代工程音频资源，不对编辑模型写入。
/// @param arguments 包含 project_charts 公布的非空 projectKey。
/// @return 带来源、通用设置、格式字段和两种主音频关系的只读对象。
/// @warning 关闭谱面可能从磁盘加载。打开谱面忙时重试，不改读保存版本。
Editor::ProjectMediaResult readChartSettings(const Json& arguments)
{
    // 以协议键选定谱面，通过目录去识别具体文件，参数值不能作为文件名。
    // 只读取单谱设置；大型项目不会在每次请求时逐一打开所有谱面。
    const auto key = arguments.find("projectKey");
    if ( key == arguments.end() || !key->is_string() ||
         key->get_ref<const std::string&>().empty() )
        return { { { "error", "projectKey must be a non-empty string." } },
                 {} };
    const auto project = ProjectController::instance().uiSnapshot();
    if ( !project || !project->m_details )
        return { { { "error", "No project is open." } }, {} };
    // 只在共享的文件/实时选择器成功时组合结果，确保两种来源执行相同关联规则。
    auto chart = readSelectedChartSettings(key->get_ref<const std::string&>());
    // 避免在读取期间切换工程后将同名资源错误关联到其他谱面。
    if ( !chart || ProjectController::instance().uiSnapshot() != project )
        return {
            { { "error",
                "Chart unavailable, projectKey expired, or editor busy." } },
            {}
        };

    // 无绑定使用 null，和“已登记但未放置”不同。空的 BGM 列表仍是合法结果。
    Json configured = nullptr;
    // 元数据保留单值。实际 BGM
    // 分组使用采样引用，能表达同资源重叠播放或交替版本。
    auto samples = Json::array();
    auto tracks  = chartAudioTracks(*project, *chart, configured, samples);
    // 保存文件按时间和 ID 排序。会话中撤销删除可能把旧值追加到末尾，
    // 对外也使用相同顺序，使同一组批注重开前后的列表一致。
    // 排序的是锁外快照；不改变编辑器历史所用的实时列表索引。
    std::ranges::sort(
        chart->m_annotations,
        [](const BeatmapAnnotation& left, const BeatmapAnnotation& right) {
            // 与原生保存的全序一致，旧格式的异常时间也有确定的次序。
            if ( const auto order =
                     std::weak_order(left.m_timestamp, right.m_timestamp);
                 order != 0 )
                return order < 0;
            return left.m_id < right.m_id;
        });
    // 批注自身 ID 和目标 ID 是不同的域，这里输出原生拥有值。
    auto annotations = Json::array();
    for ( const auto& annotation : chart->m_annotations )
        annotations.push_back(chartAnnotationJson(annotation));
    Json result{ { "schemaVersion", 1 },
                 { "projectKey", chart->m_projectKey },
                 { "source", chart->m_source },
                 { "metadata", baseSettings(*project, chart->m_base) },
                 { "formatMetadata", formatSettings(chart->m_extra) },
                 { "annotations", std::move(annotations) },
                 { "configuredMainAudio", std::move(configured) },
                 { "mainAudioTracks", std::move(tracks) },
                 { "audioSamples", std::move(samples) } };
    // 编辑基线必须与这份数组一起读取。磁盘查询不携带可用于提交的身份。
    if ( chart->m_revision ) {
        result["metadata"]["draftLaneCount"] = *chart->m_draftLaneCount;
        result["chartId"]                    = std::move(chart->m_chartId);
        result["generation"]                 = std::move(chart->m_generation);
        result["revision"]                   = *chart->m_revision;
    }
    return { std::move(result), {} };
}

/// @brief 同代资源键只与项目快照中的 Main 登记项匹配。
std::optional<MainAudioResourceIdentity> readMainAudioResourceIdentity(
    const ProjectUiState& project, std::string_view key)
{
    if ( !project.m_details ) return std::nullopt;
    const auto& resources = project.m_details->m_audioResources;
    const auto  found =
        std::ranges::find_if(resources, [&](const auto& resource) {
            return resource.m_type == AudioTrackType::Main &&
                   !resource.m_id.empty() &&
                   resourceKey(project, resource) == key;
        });
    if ( found == resources.end() ) return std::nullopt;
    return MainAudioResourceIdentity{ found->m_id, found->m_path };
}

/// @brief 从已登记的主音轨解析音源键，检查实际文件仍在项目根内。
/// @param project 由调用方持有，m_details 已确认存在。
/// @param key 项目列表或谱面设置给出的不透明键。
/// @return 唯一可读取的规范化主音轨路径；无权访问或文件已不可用时为空。
/// @warning 仅后台调用，规范化路径可能访问文件系统。
std::filesystem::path resolveProjectMainAudio(const ProjectUiState& project,
                                              std::string_view      key)
{
    namespace fs     = std::filesystem;
    const auto track = readMainAudioResourceIdentity(project, key);
    if ( !track ) return {};

    std::error_code error;
    // 根采用已打开工程的实际位置；登记文件则先用编辑器的兼容路径解析。
    // 即便登记表中存在曾经解析为工程内的地址，每次解码仍独立做归属检查。
    const auto root = fs::canonical(project.m_projectRoot, error);
    if ( error ) return {};
    // 使用与编辑器相同的旧路径解析，同时拒绝根外路径、链接目标和非普通文件。
    auto path = fs::canonical(
        ProjectResourceService::resolveProjectPath(
            *project.m_details, Config::utf8ToPath(track->m_path)),
        error);
    if ( error ) return {};
    // 在 realpath 之后再次验证归属。符号链接指向项目外时即使登记存在也拒绝。
    const auto rel = path.lexically_relative(root);
    // 词法相对结果可能在跨卷时为空，也可能通过 .. 上溯到其他物理目录。
    // 类型检查拒绝设备或目录，读取端只会接触普通音频文件。
    if ( rel.empty() || rel.has_root_path() || *rel.begin() == ".." ||
         !fs::is_regular_file(path, error) || error )
        return {};
    return path;
}
}  // namespace MMM::Logic
