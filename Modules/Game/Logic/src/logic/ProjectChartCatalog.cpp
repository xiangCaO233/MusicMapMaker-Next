#include "logic/ChartReadService.h"

#include "config/Utf8Path.h"
#include "logic/BeatmapSession.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectController.h"
#include "logic/ProjectUiState.h"
#include "logic/SessionTypes.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/note/Hold.h"
#include "mmm/note/Polyline.h"
#include "mmm/project/Project.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace MMM::Logic
{
namespace
{
/// @brief 仅用词法规则规范路径，短锁内也不访问文件系统。
/// @param root 已发布的工程目录。
/// @param path 来自登记表或加载完成的谱面。
/// @return 用于关联会话的规范化路径，不直接向客户端输出。
std::filesystem::path chartPath(const std::filesystem::path& root,
                                const std::filesystem::path& path)
{
    // 内部登记可能已是绝对路径。相对值按各自工程根解释，不依赖进程工作目录。
    return (path.is_absolute() ? path : root / path).lexically_normal();
}

/// @brief 返回项目内部相对路径；根外路径按同一规则拒绝公开或读取。
/// @param root 应与 path 使用同样的绝对或相对形式。
/// @return 空路径表示无法确认归属；结果仅由可公开的子目录组成。
std::filesystem::path withinProject(const std::filesystem::path& root,
                                    const std::filesystem::path& path)
{
    const auto relative = path.lexically_relative(root);
    // 跨卷、相同目录和越过工程根的路径都没有可用于查询的谱面键。
    if ( relative.empty() || relative.has_root_path() || relative == "." ||
         *relative.begin() == ".." )
        return {};
    return relative;
}

/// @brief 目录键同时绑定打开代次与相对位置，重开或切换项目会废弃旧键。
/// @param path 由 withinProject 验证过的 UTF-8 相对路径。
/// @details 键的格式属于服务内部。调用者只传回完整字符串，不需要知道分隔方式。
std::string makeProjectKey(const ProjectUiState& project, std::string_view path)
{
    // 无归属的登记行仍可展示，但不为它生成可翻页的选择键。
    if ( path.empty() ) return {};
    return std::to_string(project.m_generation) + ":" + std::string(path);
}

/// @brief 从保存格式的物件恢复可供查询的持续时长。
/// @param note 已解析的根音符引用，类型与其所属持久化容器一致。
/// @return 毫秒，瞬时物件返回零。
double objectDuration(const Note& note)
{
    // 长条持续时长来自文件领域类型，而不是按相邻物件时间推断。
    if ( note.m_type == NoteType::HOLD )
        return static_cast<const Hold&>(note).m_duration;
    // 折线持续到最晚的子物件结束位置；只含滑键的结尾也参与计算。
    if ( note.m_type == NoteType::POLYLINE ) {
        double end = note.m_timestamp;
        // 只遍历当前页内的折线节点，不重新排序全谱。
        for ( const auto& sub :
              static_cast<const Polyline&>(note).m_subNotes ) {
            const auto& node = sub.get();
            // 连续轨迹只计算已解析子物件的可达终点。
            const auto duration =
                node.m_type == NoteType::HOLD
                    ? static_cast<const Hold&>(node).m_duration
                    : 0.0;
            end = std::max(end, node.m_timestamp + duration);
        }
        return end - note.m_timestamp;
    }
    return 0.0;
}

/// @brief 捕获当前会话中的只读展示信息，由目录组装阶段按路径匹配。
/// @details 同一个会话以加载路径和编辑器查重键登记，涵盖常用的路径别名。
/// @param project 调用方借用的不可变目录，共享其生命周期。
/// @return 活跃和后台会话的值副本，编辑器正更新时为空。
/// @warning 持有尝试锁只复制有限的会话元数据，不读取文件或物件表。
std::optional<
    std::unordered_map<std::filesystem::path, Editor::ProjectChartEntry>>
captureOpenCharts(const std::shared_ptr<const ProjectUiState>& project)
{
    const auto&            engine = EditorEngine::instance();
    const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    // 忙碌或项目换代时返回不可用，不把旧目录和新活动画布混在一起。
    if ( !lock.owns_lock() ||
         ProjectController::instance().uiSnapshot() != project )
        return std::nullopt;

    // 键只在同一次目录或查询调用中使用。关闭项目时不会由此留住任何会话。
    std::unordered_map<std::filesystem::path, Editor::ProjectChartEntry> opened;
    // 索引和列表在同一锁下读取，即使后台关闭标签也不会配错焦点。
    const auto active = engine.getActiveSessionIndex();
    const auto count  = engine.getSessionCount();
    for ( std::int32_t i = 0; i < count; ++i ) {
        // 得到的条目是借用值，只保留到当前注册表锁释放。
        const auto* entry = engine.getSessionEntry(i);
        // 欢迎画布不参与关联。正在加载的真实会话仍能按其登记键显示已打开。
        if ( !entry || !entry->session || entry->isLogoPlaceholder ) continue;

        Editor::ProjectChartEntry item;
        item.m_chartId      = entry->cameraId;
        item.m_focused      = i == active;
        const auto& context = entry->session->getContext();
        const auto& map     = context.currentBeatmap;

        // 同一路径有多个会话时，以焦点会话代表该条目，保持目录只列一次。
        // 保存加载路径与编辑器查重键；两者可能因规范路径别名而不同。
        const auto record = [&](const std::filesystem::path& path) {
            if ( path.empty() ) return;
            // 多个记录映射到一个路径时优先保留活动条目的实时元数据。
            auto [found, inserted] = opened.try_emplace(
                chartPath(project->m_projectRoot, path), item);
            if ( !inserted && item.m_focused ) found->second = item;
        };
        // 加载途中只发布打开标记，轨数、标题和未保存状态等待真实模型。
        if ( map ) {
            item.m_title = map->m_baseMapMetadata.name;
            item.m_playerLaneCount =
                static_cast<std::uint32_t>(std::max(0, context.trackCount));
            // 使用撤销栈的保存点语义，不能从文件时间推测打开会话是否已保存。
            item.m_dirty = context.actionStack.isDirty();
            record(map->m_baseMapMetadata.map_path);
        }
        record(Config::utf8ToPath(entry->beatmapPathKey));
    }
    // 容器里只有值，释放锁后无需再访问 ECS 或会话。
    return opened;
}
}  // namespace

/// @brief 从已发布的不可变目录读取项目条目，再合并同代会话的打开状态。
/// @details 项目表可以包含尚未载入的谱面；查询只复制登记字段，不打开谱面文件。
/// @return 按项目原顺序返回的目录，未打开项目时为空。
/// @warning 列表合并不持会话锁，目录中的关闭谱面不触发 I/O。
std::optional<Editor::ProjectChartCatalog> readProjectCharts()
{
    // 一次取得拥有权，目录条目可在锁外使用且不会被后台刷新覆盖。
    const auto project = ProjectController::instance().uiSnapshot();
    // 工程无可用登记表时无法验证目录键；活动上下文仍由原接口处理。
    if ( !project || !project->m_details ) return std::nullopt;
    // 项目切换期间拒绝合并，以免把同名旧工程的会话标到新目录。
    // 复制会话索引后马上释放注册表锁，避免调用读会话接口时重复获取同一把锁。
    const auto opened = captureOpenCharts(project);
    if ( !opened ) return std::nullopt;

    Editor::ProjectChartCatalog result;
    // 项目标题和目录来自同一次已发布的只读投影。
    result.m_projectTitle = project->m_title;
    const auto  root      = project->m_projectRoot.lexically_normal();
    const auto& charts    = project->m_details->m_beatmaps;
    result.m_charts.reserve(charts.size());
    // 目录遍历在锁外完成，项目有许多未打开文件时不会拖慢会话更新。
    for ( const auto& chart : charts ) {
        const auto path = chartPath(project->m_projectRoot,
                                    Config::utf8ToPath(chart.m_filePath));
        // 文件在工程内即保留目录行。存在会话时才叠加实时信息。
        const auto live = opened->find(path);
        auto       item =
            live == opened->end() ? Editor::ProjectChartEntry{} : live->second;
        item.m_name = chart.m_name;

        // 只返回工程内的相对路径，保留子目录以区分同名谱面。
        item.m_relativePath = Config::pathToUtf8(withinProject(root, path));
        item.m_projectKey   = makeProjectKey(*project, item.m_relativePath);
        // 目录的格式来自后缀，列出时不解码关闭谱面。
        const auto extension = Config::pathToUtf8(path.extension());
        if ( !extension.empty() ) item.m_format = extension.substr(1);
        // 顶层焦点只引用工程登记行。欢迎或不属于本项目的会话不产生虚假指示。
        if ( item.m_focused ) result.m_focusedChartId = item.m_chartId;
        result.m_charts.push_back(std::move(item));
    }
    // 保持工程顺序，避免前端在焦点变化时重新排列谱面列表。
    return result;
}
/// @brief 指定目录项优先读取活动或后台会话；关闭项解析工程内源文件。
/// @param offset 页起点，使用与当前焦点查询一致的零基索引。
/// @param limit 同样受公共页容量上限限制。
/// @param projectKey 由 project_charts 返回的当前工程实例键，缺省表示当前焦点。
/// @warning 关闭谱面沿用文件解析入口，不持有逻辑或渲染锁。
std::optional<Editor::ChartSnapshot> readProjectChart(
    std::size_t offset, std::size_t limit, std::string_view projectKey)
{
    // 旧版调用不需要先获取目录，原来针对焦点的读路径仍保持轻量。
    if ( projectKey.empty() ) return readActiveChart(offset, limit);
    // 领域服务也限制页宽，直接调用 C++ 入口时遵循同样的界限。
    if ( limit > Editor::MAX_CHART_PAGE_SIZE ) return std::nullopt;
    const auto project = ProjectController::instance().uiSnapshot();
    if ( !project || !project->m_details ) return std::nullopt;

    // 只解析目录中登记的条目。翻页时不重复构造整个目录或序列化其他谱面。
    // 先做无 I/O 的目录成员匹配，只有通过授权的单个条目才可能进入文件打开。
    const auto  lexicalRoot = project->m_projectRoot.lexically_normal();
    const auto& charts      = project->m_details->m_beatmaps;
    // 此变量只接收登记表解析后的受信路径，不接收调用方字符串的路径转换。
    std::filesystem::path selectedPath;
    for ( const auto& chart : charts ) {
        const auto path =
            chartPath(lexicalRoot, Config::utf8ToPath(chart.m_filePath));
        const auto relative = withinProject(lexicalRoot, path);
        // 公共键只与已登记条目比较，绝不解释调用方提供的文件路径。
        if ( makeProjectKey(*project, Config::pathToUtf8(relative)) ==
             projectKey ) {
            selectedPath = path;
            break;
        }
    }
    // 过期工程键或不存在的条目不会回退成焦点谱面。
    // 空路径是本次查找的哨兵，任何不存在的键都不进入会话查询。
    if ( selectedPath.empty() ) return std::nullopt;

    const auto opened = captureOpenCharts(project);
    if ( !opened ) return std::nullopt;
    if ( const auto item = opened->find(selectedPath);
         item != opened->end() && item->second.m_chartId ) {
        // 会话忙碌时报不可用，避免读到它已过期的磁盘副本。
        auto result = readOpenChart(*item->second.m_chartId, offset, limit);
        if ( !result || ProjectController::instance().uiSnapshot() != project )
            return std::nullopt;
        // 会话本身不知道项目目录键，在此补足跨页选择标识。
        result->m_projectKey = projectKey;
        return result;
    }

    // 磁盘读取发生在会话锁外。规范化后再次判断归属，项目内链接不能读到根外。
    std::error_code error;
    // 真实根和真实文件双方都完成规范化，再比较归属，避免词法判断绕过链接。
    const auto root = std::filesystem::canonical(project->m_projectRoot, error);
    if ( error ) return std::nullopt;
    // 文件可能在列举与读取之间被移动，规范化失败需要返回不可用。
    const auto path = std::filesystem::canonical(selectedPath, error);
    if ( error || withinProject(root, path).empty() ||
         // 目录、设备和其他非普通文件不会进入谱面加载入口。
         !std::filesystem::is_regular_file(path, error) || error )
        return std::nullopt;

    // 使用现有格式读取器，仅打开选定谱面。没有会话创建或文件写出。
    const auto map = BeatMap::loadFromFile(path);
    // 空加载结果和相邻的工程切换均不发布谱面信息。
    if ( map.m_baseMapMetadata.map_path.empty() ||
         ProjectController::instance().uiSnapshot() != project )
        return std::nullopt;

    Editor::ChartSnapshot result;
    // 来源明确为文件。此时不存在编辑器脏标记或会话代次。
    result.m_source     = "file";
    result.m_projectKey = projectKey;
    // 关闭谱面无画布标识，用同一目录键标识文件来源。
    // 文件结果的身份在关闭期间保持稳定；打开会话后改用编辑器标识。
    result.m_context.m_chartId         = projectKey;
    result.m_context.m_title           = map.m_baseMapMetadata.name;
    result.m_context.m_playerLaneCount = static_cast<std::uint32_t>(
        std::max(0, map.m_baseMapMetadata.track_count));
    // 总量用于客户端判断是否继续请求；它不受本页对象数量限制。
    result.m_objectCount = map.m_allNotes.size();
    // 磁盘索引包含已保存的顶层物件，时间从文件模型的毫秒转为公共契约的秒。
    // 起点在末尾外是合法空页，数量计算以已截断的索引为准。
    const auto begin = std::min(offset, map.m_allNotes.size());
    const auto count = std::min(limit, map.m_allNotes.size() - begin);
    // 只复制本页条目，临时解析模型随函数返回释放。
    // 即使解析器读入整份文件，响应的额外分配仍受页容量限制。
    result.m_objects.reserve(count);
    for ( std::size_t i = 0; i < count; ++i ) {
        // 已保存的顶层视图顺序由格式解析建立，草稿属于工程会话而非源文件物件。
        const auto& note = map.m_allNotes[begin + i].get();
        result.m_objects.push_back(
            { chartObjectTypeName(note.m_type),
              note.m_timestamp / 1000.0,
              // 持续时间与起点采用同一单位，客户端可直接求终点。
              objectDuration(note) / 1000.0,
              static_cast<int>(note.m_track),
              note.m_isSubNote,
              false });
    }
    return result;
}
}  // namespace MMM::Logic
