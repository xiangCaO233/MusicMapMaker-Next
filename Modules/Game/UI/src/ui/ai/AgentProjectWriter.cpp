#include "AgentProjectWriter.h"

#include "config/Utf8Path.h"
#include "logic/ProjectStorage.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/project/Project.h"
#include "mmm/timing/BpmNormalization.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

/// @file AgentProjectWriter.cpp
/// @brief 将智能体的完整候选谱面写入独立的新项目目录。
/// @details 请求先在内存完成格式和几何校验，再原子地占用目标目录。
/// 主音频和谱面写完后才保存项目入口；失败或取消只回收本次独占的新目录。
/// 存储使用原生领域序列化，播放轨道和音频提示遵循项目的统一 BGM 语义。
namespace MMM::UI::Agent
{
namespace
{
/// @brief 请求与结果以 JSON 值跨后台任务边界。
using Json = nlohmann::json;
/// @brief 对单次生成的实体和折线子段使用共同上限。
constexpr std::size_t MAX_OBJECTS = 65536;
/// @brief 限制异常模型时间戳，最长允许七天的原声坐标。
constexpr double MAX_SECONDS = 7 * 24 * 60 * 60;

/// @brief 构造可供工具调用者直接传播的失败结果。
/// @param message 工具层可直接展示的错误，不保留 JSON 解析器的引用。
/// @return 与编辑器其他工具相同的 error 对象，调用方无需捕获异常。
Json failure(std::string message)
{
    return { { "error", std::move(message) } };
}

/// @brief 读取必需或可选的有限实数，不接受数字字符串或布尔值。
/// @param fallback 缺失时的默认值，必需字段由调用方先检查存在性。
/// @param args 已检查为对象的单次工具参数。
/// @param key 公开字段名，输入缺失与数值为零按不同语义处理。
/// @return 数值有限时返回值，否则由上层拒绝整个创建请求。
std::optional<double> number(const Json& args, const char* key, double fallback)
{
    const auto item = args.find(key);
    if ( item == args.end() ) return fallback;
    if ( !item->is_number() ) return {};
    // 整数与浮点数共用有限值校验。
    // JSON 的非有限浮点和巨大指数不能进入谱面序列化。
    const auto value = item->get<double>();
    if ( !std::isfinite(value) ) return {};
    return value;
}

/// @brief 元数据仅接受有界的 UTF-8 文本，拒绝控制字节和类型隐式转换。
/// @details 文件名固定，因此标题中的分隔符不会成为磁盘路径。
/// @param args 当前请求，不从用户偏好或工作区隐式继承文本。
/// @param key 对应谱面或项目元数据的字段名。
/// @param out 省略字段时保持调用方准备的默认值。
/// @return 错误类型、过长文本和控制字节均返回假。
bool text(const Json& args, const char* key, std::string& out)
{
    const auto item = args.find(key);
    if ( item == args.end() ) return true;
    if ( !item->is_string() ) return false;
    const auto& value = item->get_ref<const std::string&>();
    // 控制字符会破坏后续 UI 文本与日志，空字符串则按字段语义由上层决定。
    // 标题、作者和难度版本共享同一长度预算。
    if ( value.size() > 4096 || std::ranges::any_of(value, [](unsigned char c) {
             return c < 32 || c == 127;
         }) )
        return false;
    out = value;
    return true;
}

/// @brief 按整数语义验证零基轨道号，不允许截断小数。
/// @param args 物件或折线子段的独立对象。
/// @param key 起点或终点轨道的字段名。
/// @param lanes 先前已验证的玩家轨道总数。
/// @return 轨道落在玩家区时返回零基索引，拒绝 BGM 区的对象。
std::optional<std::uint32_t> lane(const Json& args, const char* key, int lanes)
{
    const auto item = args.find(key);
    if ( item == args.end() || !item->is_number_integer() || *item < 0 ||
         *item >= lanes )
        return {};
    return item->get<std::uint32_t>();
}

/// @brief 构造普通物件或折线子物件，返回其稳定的 deque 内引用。
/// @details 只支持新建几何，删除或更新必须通过现有谱面的预览事务完成。
/// @param previous 折线的前一段，用于验证交替类型、连续时间与轨道。
/// @param map 仅本次创建拥有的候选谱面。
/// @param args 独立物件参数，既可能来自 operations 也可能来自 segments。
/// @param kind 已由完整操作名称解析的几何类型。
/// @param lanes 所有起终点均遵守的玩家区边界。
/// @param sub 为真时只允许长条和滑键。
/// @return 无效几何返回空，调用者随后丢弃整个局部谱面。
Note* appendPrimitive(BeatMap& map, const Json& args, std::string_view kind,
                      int lanes, bool sub, const Note* previous = nullptr)
{
    if ( !args.is_object() ) return nullptr;
    const auto track = lane(args, "lane", lanes);
    const auto time  = number(args, "timeSeconds", -1);
    if ( !track || !time || *time < 0 || *time > MAX_SECONDS ) return nullptr;
    // 折线每段必须接上上一段终点，不能用近似吸附修正模型的断裂路径。
    // 转为毫秒后再比较，与真正存入领域模型的数值保持一致。
    const auto stamp = *time * 1000;
    // 连续性仅容许双精度单位转换产生的亚纳秒舍入误差。
    // 检查不修改输入坐标，无法接上的段不能变成另一种几何。
    if ( previous ) {
        const auto end =
            previous->m_type == NoteType::HOLD
                ? previous->m_timestamp +
                      static_cast<const Hold*>(previous)->m_duration
                : previous->m_timestamp;
        const auto endLane =
            previous->m_type == NoteType::FLICK
                ? static_cast<int>(previous->m_track) +
                      static_cast<const Flick*>(previous)->m_dtrack
                : static_cast<int>(previous->m_track);
        if ( std::abs(end - stamp) > 1e-6 ||
             endLane != static_cast<int>(*track) ||
             (previous->m_type == NoteType::HOLD) == (kind == "hold") )
            return nullptr;
    }
    // 只有校验通过的具体类型才追加实体。
    // 任何后续失败都不会把此局部对象发布给当前编辑器。
    Note* out = nullptr;
    if ( kind == "note" && !sub ) {
        out = &map.m_noteData.notes.emplace_back();
    } else if ( kind == "hold" ) {
        // 长条必须有严格靠后的尾点，零长度不能偷换为普通单点。
        // 差值乘千后保存毫秒，避免起终点分别四舍五入。
        const auto end = number(args, "endSeconds", -1);
        if ( !end || *end <= *time || *end > MAX_SECONDS ) return nullptr;
        auto& hold      = map.m_noteData.holds.emplace_back();
        hold.m_duration = (*end - *time) * 1000;
        out             = &hold;
    } else if ( kind == "flick" ) {
        // 滑键的终点也必须在玩家区，禁止零位移滑键。
        // 先转有符号类型再做减法，向左滑动不能发生无符号下溢。
        const auto end = lane(args, "endLane", lanes);
        if ( !end || *end == *track ) return nullptr;
        auto& flick    = map.m_noteData.flicks.emplace_back();
        flick.m_dtrack = static_cast<int>(*end) - static_cast<int>(*track);
        out            = &flick;
    }
    if ( !out ) return nullptr;
    out->m_track     = *track;
    out->m_timestamp = stamp;
    out->m_isSubNote = sub;
    return out;
}

/// @brief 准备一个全新的局部谱面，任一操作失败时整个候选值都丢弃。
/// @param count 返回顶层玩家物件数量，折线本身计一个。
/// @details deque 增长保留元素引用，所以后追加的子段不会悬空。
/// @param map 调用者随后负责写文件的独占候选值。
/// @param operations 顶层有序操作数组，允许空数组生成空谱。
/// @param lanes 上层准备好的固定键数。
/// @return 只有整个数组都合法才允许后续文件写入。
bool buildObjects(BeatMap& map, const Json& operations, int lanes,
                  std::size_t& count)
{
    if ( !operations.is_array() || operations.size() > MAX_OBJECTS )
        return false;
    // 顶层数量与实际实体预算分别计算。
    // 折线虽然只是一条操作，也可能包含足以耗尽内存的子段列表。
    std::size_t entities = 0;
    for ( const auto& op : operations ) {
        if ( !op.is_object() ) return false;
        const auto type = op.find("op");
        if ( type == op.end() || !type->is_string() ) return false;
        const auto& name = type->get_ref<const std::string&>();
        if ( name == "polyline.create" ) {
            const auto parts = op.find("segments");
            if ( parts == op.end() || !parts->is_array() || parts->empty() ||
                 parts->size() > MAX_OBJECTS - entities )
                return false;
            // 先校验整个子段数组的预算，再开始添加引用。
            // 预算使用剩余额度比较，避免大小相加的整数溢出。
            auto&       line = map.m_noteData.polylines.emplace_back();
            const Note* last = nullptr;
            // 上一段仅在同一条折线内生效，每条新折线从空引用开始。
            // 非法请求最多污染即将丢弃的局部值，不触及其他会话。
            for ( const auto& part : *parts ) {
                if ( !part.is_object() || !part.contains("type") ||
                     !part["type"].is_string() )
                    return false;
                // 子段引用都指向本谱面的实体容器，不能引用请求 JSON 的地址。
                auto* segment =
                    appendPrimitive(map,
                                    part,
                                    part["type"].get_ref<const std::string&>(),
                                    lanes,
                                    true,
                                    last);
                if ( !segment ) return false;
                if ( segment->m_type == NoteType::HOLD )
                    line.m_subHolds.emplace_back(*static_cast<Hold*>(segment));
                else
                    line.m_subFlicks.emplace_back(
                        *static_cast<Flick*>(segment));
                line.m_subNotes.emplace_back(*segment);
                last = segment;
                ++entities;
            }
            // 父对象的锚点与第一段完全一致。
            // 它只用作选择和渲染入口，实际几何由有序子段拥有。
            line.m_timestamp = line.m_subNotes.front().get().m_timestamp;
            line.m_track     = line.m_subNotes.front().get().m_track;
        } else {
            // op 只接受完整的 create 名称，避免把未知后缀静默当作创建。
            const auto kind = name == "note.create"    ? "note"
                              : name == "hold.create"  ? "hold"
                              : name == "flick.create" ? "flick"
                                                       : "";
            if ( entities >= MAX_OBJECTS ||
                 !appendPrimitive(map, op, kind, lanes, false) )
                return false;
            ++entities;
        }
        ++count;
    }
    // 统一重建领域对象引用表，保存入口与再次加载都能看到同一组物件。
    // 此遍历只在低频创建任务执行，主渲染循环没有同步等待。
    // 父折线的子段已直接存入同一谱面的 deque，构造引用时不需要跨容器搜索。
    // sync 只更新聚合索引，不改变任何一个玩家时间戳或轨道号。
    map.sync();
    return true;
}

/// @brief 管理本次通过 create_directory 独占取得的目标目录。
/// @details 已存在目录绝不交给此对象，失败清理不会触及此前的用户项目。
/// @note 通过明确的完成标记将目录从临时所有权转成用户所有权。
/// 对象不跨线程共享，返回成功以后析构绝不再删除项目。
struct OwnedDirectory {
    std::filesystem::path m_path;  ///< 仅保存实际创建成功的目录。
    bool m_complete{};             ///< 配置持久化和取消复查都通过后才置真。
    /// @brief 正常返回之外的所有失败路径统一回收本次产物。
    ~OwnedDirectory()
    {
        if ( m_complete || m_path.empty() ) return;
        // 回收使用 error_code 重载，析构失败不会抛异常或改变工具返回值。
        // 外部原声路径从未登记在此所有者中。
        std::error_code ignored;
        std::filesystem::remove_all(m_path, ignored);
    }
};

/// @brief 以固定块复制源文件，每块之间检查取消，不改写源音频。
/// @details 独占目标目录保证输出文件尚不存在，磁盘不足通过流状态返回。
/// @param audio 已验证为普通文件的输入路径。
/// @param output 独占项目目录里的固定资源文件名。
/// @param stop 每个固定大小块开始前观察一次取消状态。
/// @return 输入完整读到末尾、输出关闭成功且未取消时为真。
bool copyAudio(const std::filesystem::path& audio,
               const std::filesystem::path& output, std::stop_token stop)
{
    std::ifstream input(audio, std::ios::binary);
    std::ofstream target(output, std::ios::binary);
    if ( !input || !target ) return false;
    // 使用固定栈缓冲控制长音频的内存占用。
    // 不能把整首歌读成字符串后再写入目标。
    std::array<char, 65536> buffer{};
    while ( input && !stop.stop_requested() ) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        target.write(buffer.data(), input.gcount());
        if ( !target ) return false;
    }
    // 显式关闭文件以观察最终刷盘错误。
    // 只有 eof 表示正常读完，权限变化或读取中断不能误报成功。
    target.close();
    return input.eof() && !input.bad() && bool(target) &&
           !stop.stop_requested();
}
}  // namespace

/// @brief 创建完整但尚未在工作区打开的原生项目。
/// @details 标题作为元数据，固定文件名避免跨平台非法字符和路径穿越。
/// 所有校验均先于占用输出目录；取消或保存失败由目录所有者统一回收。
/// @warning 磁盘和序列化调用只允许在后台任务使用，不能放入绘制路径。
/// @param audio 主音轨唯一的外部文件入口，授权由宿主完成。
/// @param destination 最终交给用户的项目根目录。
/// @param args 完整生成请求，后续不会再从活动谱面读取字段。
/// @param stop 已取消的请求在任何磁盘操作之前返回。
/// @return 返回绝对项目与谱面路径，资源引用在文件内部保持相对路径。
Json createAgentProject(const std::filesystem::path& audio,
                        const std::filesystem::path& destination,
                        const Json& args, std::stop_token stop)
{
    if ( stop.stop_requested() ) return failure("Cancelled.");
    if ( !args.is_object() || !args.contains("title") ||
         !args.contains("bpm") || !args.contains("operations") )
        return failure("Expected title, bpm and operations.");
    // 元数据和物件均先落入局部值，验证失败时目标目录仍未创建。
    // 调用路径不经过项目控制器，不改变当前打开项目的保存状态。
    BeatMap map;
    auto&   meta = map.m_baseMapMetadata;
    meta.author  = "Unknown";
    meta.version = "AI draft";
    if ( !text(args, "title", meta.title) || meta.title.empty() ||
         !text(args, "artist", meta.artist) ||
         !text(args, "creator", meta.author) ||
         !text(args, "version", meta.version) )
        return failure("Invalid project metadata.");
    // BPM 使用与编辑器一致的归一化范围，拒绝零、负数和非有限值。
    // 键数是整数语义，即便 JSON 用浮点编码也必须无小数部分。
    const auto bpm        = number(args, "bpm", 0),
               offset     = number(args, "offsetMs", 0);
    const auto lanesValue = number(args, "lanes", 4);
    if ( !bpm || *bpm < MIN_NORMALIZED_BPM || *bpm > MAX_NORMALIZED_BPM ||
         !offset || std::abs(*offset) > MAX_SECONDS * 1000 || !lanesValue ||
         *lanesValue < 1 || *lanesValue > 32 ||
         std::floor(*lanesValue) != *lanesValue )
        return failure("Invalid BPM, offset or lane count.");
    const int   lanes = static_cast<int>(*lanesValue);
    std::size_t count = 0;
    if ( !buildObjects(map, args["operations"], lanes, count) )
        return failure("Invalid note geometry or object budget exceeded.");
    // 输出只有一个根，父目录必须预先存在并由宿主授权，不能由模型递归创建。
    // create_directory 的布尔值区分已存在与新创建，禁止把别人的空目录接管。
    std::error_code ec;
    if ( !audio.is_absolute() || !destination.is_absolute() ||
         destination.filename().empty() || destination.filename() == "." ||
         destination.filename() == ".." ||
         !std::filesystem::is_regular_file(audio, ec) || ec ||
         !std::filesystem::is_directory(destination.parent_path(), ec) || ec )
        return failure(
            "Expected an existing audio file and a new absolute project "
            "directory.");
    // 复制预算基于实际源文件大小，不以模型自报大小为准。
    // 零字节文件没有可播放内容，超过预算的文件应先由用户裁切。
    const auto sourceSize = std::filesystem::file_size(audio, ec);
    if ( ec || sourceSize == 0 || sourceSize > 2ULL * 1024 * 1024 * 1024 )
        return failure("Audio file must be between 1 byte and 2 GiB.");
    // 只复用扩展名，源文件名不参与项目结构。符号链接权限由调用方统一验证。
    const auto extension = audio.extension();
    auto       ext       = Config::pathToUtf8(extension);
    for ( auto& c : ext )
        if ( c >= 'A' && c <= 'Z' ) c += 'a' - 'A';
    constexpr std::array supported{ ".wav", ".mp3", ".ogg",  ".flac",
                                    ".m4a", ".aac", ".opus", ".aiff",
                                    ".aif", ".wma", ".mp4",  ".webm" };
    if ( std::ranges::find(supported, ext) == supported.end() )
        return failure("Unsupported main audio file extension.");
    // 目录已经存在时直接返回，不尝试从空目录或同名项目继续。
    // 原子占用结果为真后才让 RAII 接管，防止误清理已有路径。
    if ( !std::filesystem::create_directory(destination, ec) || ec )
        return failure(
            "Project directory already exists or cannot be created.");
    OwnedDirectory owned{ destination, false };
    const auto     audioName = Config::utf8ToPath("main" + ext);
    if ( !copyAudio(audio, destination / audioName, stop) )
        return failure(stop.stop_requested() ? "Cancelled."
                                             : "Unable to copy main audio.");
    // 主音轨使用新项目内稳定的资源身份，与谱面的自动采样引用一致。
    // 播放从原声零点开始，BPM 相位仅作用于红线，不平移音频。
    meta.name            = meta.title;
    meta.track_count     = lanes;
    meta.bgm_track_count = 1;
    meta.preference_bpm  = *bpm;
    meta.song_file_hint  = audioName;
    meta.map_path        = "chart.mmm";
    // 红线保存原声时间坐标和恒定拍长；默认四拍由现有读取规则提供。
    // 物件时间仍是用户提供的精确秒数，不执行分拍吸附。
    // 红线类型保留 Timing 的 BPM 默认值，避免误写为继承的绿线。
    // 参数和 BPM 同时赋值，兼容编辑与时间线查询各自读取的字段。
    Timing timing;
    timing.m_timestamp             = *offset;
    timing.m_bpm                   = *bpm;
    timing.m_timingEffectParameter = *bpm;
    timing.m_beat_length           = 60000. / *bpm;
    map.m_timings.push_back(std::move(timing));
    // 主音频通过首条 BGM 轨上的自动采样播放。
    // 旧版 main_audio_path 留空，防止新旧音频绑定同时生效。
    AudioSampleEvent sample;
    sample.m_track           = static_cast<std::uint32_t>(lanes);
    sample.m_audioResourceId = "agent-main";
    map.m_audioSamples.push_back(std::move(sample));
    if ( stop.stop_requested() || !map.saveToFile(destination / "chart.mmm") )
        return failure(stop.stop_requested() ? "Cancelled."
                                             : "Unable to save chart.");
    // 项目与谱面的资源 ID 必须一致，之后重命名音频也可沿用稳定身份。
    // 项目条目路径相对于根目录，移动整个项目仍可找到文件。
    Project project;
    project.m_projectRoot       = destination;
    project.m_metadata.m_title  = meta.title;
    project.m_metadata.m_artist = meta.artist;
    project.m_metadata.m_mapper = meta.author;
    project.m_audioResources.push_back({ "agent-main",
                                         Config::pathToUtf8(audioName),
                                         AudioTrackType::Main,
                                         {} });
    project.m_beatmaps.push_back({ "chart.mmm", "chart.mmm", {} });
    project.m_settings.m_lastOpenedBeatmap = "chart.mmm";
    // 配置保存失败的信息仅回传本轮工具，项目入口没有注册到应用。
    std::string error;
    // 最后保存项目索引，读取方不会在资源和谱面尚未完整时看到成功入口。
    // 保存失败时分片和主音频同属新目录，可由目录所有者整体回收。
    if ( !Logic::ProjectStorage{}.save(project, destination, error) )
        return failure("Unable to save project configuration: " + error);
    // 取消的最后一次复查覆盖配置保存阶段。
    // 只有保存完成且仍未取消才能把新目录交给用户长期保留。
    if ( stop.stop_requested() ) return failure("Cancelled.");
    owned.m_complete = true;
    return { { "projectPath", Config::pathToUtf8(destination) },
             { "chartPath", Config::pathToUtf8(destination / "chart.mmm") },
             { "title", meta.title },
             { "notes", count } };
}
}  // namespace MMM::UI::Agent
