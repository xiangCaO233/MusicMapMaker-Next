#include "logic/ChartCreationService.h"
#include "logic/ChartImageSource.h"
#include "logic/ChartReadService.h"
#include "logic/ProjectMediaService.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ChartTimeline.h"

#include "config/Utf8Path.h"
#include "logic/BeatmapSession.h"
#include "logic/EditorEngine.h"
#include "logic/GalleryAccess.h"
#include "logic/ProjectController.h"
#include "logic/ProjectUiState.h"
#include "logic/SessionTypes.h"
#include "logic/ecs/components/NoteColorUtils.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/note/Flick.h"
#include "mmm/note/Hold.h"
#include "mmm/note/Polyline.h"
#include "mmm/project/Project.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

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
namespace
{
/// @brief 共用目录键解析和文件归属检查，调用方只提供快照的构建方法。
/// @details 已登记画布读取失败时绝不回退到磁盘，避免隐藏未保存编辑。
/// @param projectKey 当前工程目录发出的不透明标识。
/// @param readOpen 按画布标识读取实时值，忙碌时返回空。
/// @param readFile 仅接收已确认在根目录内的文件模型。
/// @return 消费者所需快照，无权限范围或找不到当前条目时为空。
template<typename Snapshot, typename OpenReader, typename FileReader>
std::optional<Snapshot> readSelectedChart(std::string_view projectKey,
                                          OpenReader       readOpen,
                                          FileReader       readFile)
{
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
        // 比较只处理服务生成的候选键，外部值不会成为输入路径。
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
        // 由查询类型决定具体快照；此处只检查授权和选择是否仍可用。
        auto result = readOpen(*item->second.m_chartId);
        if ( !result || ProjectController::instance().uiSnapshot() != project )
            return std::nullopt;
        // 会话本身不知道项目目录键，在此补足跨页选择标识。
        // 从本次目录选择补齐键，读会话不需要再次解析项目路径。
        result->m_projectKey = projectKey;
        return result;
    }

    // 磁盘读取发生在会话锁外。规范化后再次判断归属，项目内链接不能读到根外。
    std::error_code error;
    // 真实根和真实文件双方都完成规范化，再比较归属，避免词法判断绕过链接。
    const auto root = std::filesystem::canonical(project->m_projectRoot, error);
    // 缺失工程目录时不对子路径做模糊搜索。
    if ( error ) return std::nullopt;
    // 文件可能在列举与读取之间被移动，规范化失败需要返回不可用。
    const auto path = std::filesystem::canonical(selectedPath, error);
    // 规范化后的路径必须仍属于工程，词法归属不足以约束链接。
    if ( error || withinProject(root, path).empty() ||
         // 目录、设备和其他非普通文件不会进入谱面加载入口。
         !std::filesystem::is_regular_file(path, error) || error )
        return std::nullopt;

    // 使用现有格式读取器，仅打开选定谱面。没有会话创建或文件写出。
    const auto map = BeatMap::loadFromFile(path);
    // 空加载结果和相邻的工程切换均不发布谱面信息。
    // 在文件解析期间切换工程时，结束旧请求，避免把旧项目当成现有范围。
    if ( map.m_baseMapMetadata.map_path.empty() ||
         ProjectController::instance().uiSnapshot() != project )
        return std::nullopt;

    // 只有源选择通过归属检查时，回调才收到只读的已解析谱面。
    // 立即投影成独立值；文件模型及其列表不延长至调用方。
    // 在同一选择内完成文件投影，调用方不需再次从键解析路径。
    auto result         = readFile(map);
    result.m_source     = "file";
    result.m_projectKey = projectKey;
    return result;
}

/// @brief 从指定会话复制长图需要的正式几何，不借用排序索引或渲染候选。
/// @param chartId 空值选焦点，否则只匹配指定画布。
/// @return 忙碌、正在载入或目标没有文件输出权限时为空。
/// @warning 低频整谱读取；只尝试加锁，不等待逻辑更新持有的会话锁。
std::optional<ChartImageSource> readOpenChartImageSource(
    std::string_view chartId)
{
    // 本入口不为读取启动逻辑循环，也不改变当前激活标签。
    // 已有注册表锁同时保护会话列表与 ECS，不能另用一把局部锁替代。
    const auto&            engine = EditorEngine::instance();
    const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    // 权限与目标解析放在同一次会话事务，防止切换标签借用另一个会话的权限。
    if ( !lock.owns_lock() || !currentGalleryAccess().canPersist() )
        return std::nullopt;
    const auto* entry = engine.getSessionEntry(engine.getActiveSessionIndex());
    // 显式画布标识来自目录关联，不接受文件路径，也不匹配显示名。
    // 查找只遍历会话条目；真正的全谱复制在目标唯一确定后执行。
    if ( !chartId.empty() && (!entry || entry->cameraId != chartId) ) {
        entry = nullptr;
        for ( std::int32_t i = 0; i < engine.getSessionCount(); ++i ) {
            const auto* candidate = engine.getSessionEntry(i);
            if ( candidate && candidate->cameraId == chartId ) {
                entry = candidate;
                break;
            }
        }
    }
    // 欢迎画布不是真谱面；原谱与临时对比均不能通过导出接口持久化。
    if ( !entry || !entry->session || entry->isLogoPlaceholder ||
         !galleryAccess(*entry->session).canPersist() ||
         entry->session->isCollaborationOfflineReadOnly() )
        return std::nullopt;
    // 会话可能已经登记但仍在载图，此时不能把上一张图的几何当成新来源。
    // 导出资格按目标会话复核，不以焦点会话的可编辑性代替。
    const auto& ctx = entry->session->getContext();
    if ( !ctx.currentBeatmap ) return std::nullopt;
    // 配置与物件同在锁内复制，后续缩放或主题调整不会撕裂本轮输入。
    // 返回对象没有会话拥有权，关闭画布不影响已开始的图像编码。
    ChartImageSource result;
    result.m_lanes      = ctx.trackCount;
    result.m_defaultBpm = ctx.currentBeatmap->m_baseMapMetadata.preference_bpm;
    result.m_config     = ctx.lastConfig;
    result.m_source     = "session";
    result.m_chartId    = entry->cameraId;
    // 直接读取真实组件，排序索引尚未重建也不会漏掉刚放下且尚未保存的物件。
    // 子实体只服务交互；父组件内嵌节点才是长图中的完整折线路径。
    for ( const auto& [entity, note] :
          ctx.noteRegistry.view<const NoteComponent>().each() ) {
        if ( note.m_isDraft || note.m_isSubNote || note.m_trackIndex < 0 ||
             note.m_trackIndex >= ctx.trackCount )
            continue;
        // 根组件的字符串、颜色与路径容器都按值复制。
        // 保留内嵌节点的原顺序，允许负时间和跨段长条原样参与边界计算。
        result.m_notes.push_back(note);
    }
    // BPM 必须与物件同一事务捕获，不能事后从磁盘补入旧红线。
    // 不展开插值为离散采样，拍网格可继续消费原生连续 BPM 定义。
    // 与菜单导出一致忽略非有限时间，其他值留给既有绘制规范化逻辑。
    for ( const auto& [entity, timing] :
          ctx.timelineRegistry.view<const TimelineComponent>().each() ) {
        if ( timing.m_effect == TimingEffect::BPM &&
             std::isfinite(timing.m_timestamp) )
            result.m_tempos.push_back(timing);
    }
    return result;
}

/// @brief 沿用标准载入规则，将领域叶节点投影成独立的秒域组件。
/// @param note 已通过格式读取器创建的真实领域物件。
/// @return 保留类型专属几何、元数据、采样与颜色缓存的值。
/// @details 不创建 Session 或加载音频，避免为了关闭谱面的长图改变编辑状态。
NoteComponent imageFileNote(const Note& note)
{
    NoteComponent result;
    // 文件持久化时间为毫秒，组件及内嵌路径统一为秒。
    result.m_type       = note.m_type;
    result.m_timestamp  = note.m_timestamp / 1000.0;
    result.m_trackIndex = static_cast<int>(note.m_track);
    // 附加属性直接来自源模型，不能从另一张焦点图继承颜色或采样。
    // 此处只做读取投影，不生成新的协作身份，不写回来源元数据。
    result.m_metadata        = note.m_metadata;
    result.m_annotation      = note.m_annotation;
    result.m_sampleBinding   = note.getSampleBinding();
    result.m_collaborationId = note.m_collaborationId;
    // 类型标签由领域读取器保证与实际派生对象一致。
    // Hold 时长与 Flick 轨差是不同单位，不能复用同一个几何字段。
    if ( note.m_type == NoteType::HOLD )
        result.m_duration = static_cast<const Hold&>(note).m_duration / 1000.0;
    else if ( note.m_type == NoteType::FLICK )
        result.m_dtrack = static_cast<const Flick&>(note).m_dtrack;
    // 与会话标准载入相同，绘制使用已解析缓存，不在渲染环节解析颜色字符串。
    loadNoteColorOverridesFromMetadata(result);
    return result;
}

/// @brief 将关闭谱面的正式物件和完整 BPM 投影为与实时来源相同的组件。
/// @param map 仅在本次已授权目录读取期间存在的文件模型。
/// @return 不引用文件模型、物件引用表或会话的数据副本。
ChartImageSource readFileChartImageSource(const BeatMap& map)
{
    ChartImageSource result;
    result.m_lanes      = map.m_baseMapMetadata.track_count;
    result.m_defaultBpm = map.m_baseMapMetadata.preference_bpm;
    // 关闭项没有生效中的会话配置，读取编辑器发布的线程安全值副本。
    // 不使用 AppConfig 的可变引用，以免后台查询与设置窗口同时访问。
    result.m_config = EditorEngine::instance().getEditorConfig();
    // 引用表可能包含折线子物件，只复制正式根，与菜单长图过滤保持一致。
    for ( const Note& note : map.m_allNotes ) {
        if ( note.m_isSubNote ||
             note.m_track >=
                 static_cast<std::uint32_t>(std::max(0, result.m_lanes)) )
            continue;
        // m_track 是无符号的持久化轨号；范围校验先于有符号组件转换。
        // 文件草稿不属于 m_allNotes 的正式根投影，不在此加载项目草稿组。
        auto component = imageFileNote(note);
        if ( note.m_type == NoteType::POLYLINE ) {
            const auto& path = static_cast<const Polyline&>(note).m_subNotes;
            // 路径只分配一次，但不能按可见视口裁剪内部节点。
            // 长图后续选择时间段时仍需要跨越边界的完整连接。
            component.m_subNotes.reserve(path.size());
            // 按源引用顺序保留绝对时间，不能把内部节点排序或当作独立根。
            for ( const Note& sub : path ) {
                const auto             leaf = imageFileNote(sub);
                NoteComponent::SubNote segment;
                segment.type          = leaf.m_type;
                segment.timestamp     = leaf.m_timestamp;
                segment.duration      = leaf.m_duration;
                segment.trackIndex    = leaf.m_trackIndex;
                segment.dtrack        = leaf.m_dtrack;
                segment.metadata      = leaf.m_metadata;
                segment.annotation    = leaf.m_annotation;
                segment.sampleBinding = leaf.m_sampleBinding;
                // 节点有自己的局部颜色与采样，不隐式继承父物件绑定。
                // 组件缓存与元数据同时保留，使普通画布获得与打开文件相同的外观。
                segment.customColors    = leaf.m_customColors;
                segment.collaborationId = leaf.m_collaborationId;
                component.m_subNotes.push_back(std::move(segment));
            }
        }
        result.m_notes.push_back(std::move(component));
    }
    // 插值时长在领域 Timing 中已经是秒，只有锚点时间需要毫秒换算。
    for ( const auto& timing : map.m_timings ) {
        if ( timing.m_timingEffect != TimingEffect::BPM ||
             !std::isfinite(timing.m_timestamp) )
            continue;
        // 文件事件顺序保持不变，同刻 BPM 的优先级由现有绘制入口统一决定。
        // 元数据不能被简化成一个 BPM 数字，否则会丢失有效拍号。
        result.m_tempos.push_back({ timing.m_timestamp / 1000.0,
                                    timing.m_timingEffect,
                                    timing.m_timingEffectParameter,
                                    timing.m_metadata,
                                    timing.m_interpolation });
    }
    return result;
}

/// @brief 从一次文件读取中复制时间线定义，拍位与时间线接口共用。
/// @param map 已通过工程目录校验的谱面，文件时间单位为毫秒。
/// @param kind 只查 BPM 时跳过效果事件，拍位不受滚动效果影响。
/// @return 保留文件自身的时间线顺序，由领域层稳定排序。
/// @details 同刻红线要按原始顺序交接，否则同一文件打开前后的有效拍号可能不同。
std::vector<Editor::ChartTimingPoint> fileChartPoints(
    const BeatMap& map, Editor::ChartTimelineKind kind)
{
    std::vector<Editor::ChartTimingPoint> points;
    points.reserve(map.m_timings.size());
    for ( const auto& timing : map.m_timings ) {
        if ( kind == Editor::ChartTimelineKind::Bpm &&
             timing.m_timingEffect != TimingEffect::BPM )
            continue;
        // 保留原始插值定义；仅时间戳从文件毫秒换成查询秒。
        points.push_back(
            Editor::makeChartTimingPoint(timing.m_timestamp / 1000.0,
                                         timing.m_timingEffectParameter,
                                         timing.m_timingEffect,
                                         timing.m_metadata,
                                         timing.m_interpolation));
    }
    return points;
}

/// @brief 读取关闭谱面的指定物件页，不创建画布。
/// @param map 已校验来源、只在此函数期间借用的文件模型。
/// @param offset 查询页起点。
/// @param limit 领域层已限制的页容量。
Editor::ChartSnapshot readFileObjects(const BeatMap& map, std::size_t offset,
                                      std::size_t limit)
{
    Editor::ChartSnapshot result;
    // 文件标题使用格式读取器的显示名，与打开后显示相同。
    result.m_context.m_title           = map.m_baseMapMetadata.name;
    result.m_context.m_playerLaneCount = static_cast<std::uint32_t>(
        std::max(0, map.m_baseMapMetadata.track_count));
    // 总量用于客户端判断是否继续请求；它不受本页对象数量限制。
    // 页宽限制复制量，不改变总量；关闭谱面仍可查询后续页。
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
        const auto&         note = map.m_allNotes[begin + i].get();
        Editor::ChartObject object{
            chartObjectTypeName(note.m_type),
            note.m_timestamp / 1000.0,
            // 持续时间与起点采用同一单位，客户端可直接求终点。
            objectDuration(note) / 1000.0,
            static_cast<int>(note.m_track),
            note.m_isSubNote,
            false
        };
        // 关闭谱面仍能预览已保存的属性，资源标识不依赖当前会话的播放器。
        // 此处只读文件领域值，不替旧文件推断或登记缺失音效。
        object.m_properties = { note.m_annotation, note.getSampleBinding() };
        // 关闭谱面从领域类型派生尾轨，保留已保存的左右滑动方向。
        // 轨差仍是相对值，在协议层才与起轨合成，避免改变文件层数据。
        if ( note.m_type == NoteType::FLICK ) {
            object.m_trackDelta = static_cast<const Flick&>(note).m_dtrack;
        } else if ( note.m_type == NoteType::POLYLINE ) {
            // 文件的嵌套列表即保存顺序，不与顶层列表里可能独立出现的节点混排。
            // 根对象跨页时总能一次读到所有段，客户端不用拼接其他对象页。
            const auto& path = static_cast<const Polyline&>(note).m_subNotes;
            object.m_segments.reserve(path.size());
            // 文件读取返回段几何但不提供可提交的会话段身份。
            for ( const Note& segment : path ) {
                // Hold 的持续时间和 Flick 的轨差来自不同领域类型。
                // 对旧谱面的其他段类型也回传起点，使客户端能报告坏路径。
                const int delta =
                    segment.m_type == NoteType::FLICK
                        ? static_cast<const Flick&>(segment).m_dtrack
                        : 0;
                // 父和子统一换算为源秒，避免读取关闭谱面时出现千倍时间偏差。
                // 保持实际段首，便于调用方区分合法连续段与历史文件中的断口。
                object.m_segments.push_back(
                    { segment.m_type,
                      segment.m_timestamp / 1000.,
                      objectDuration(segment) / 1000.,
                      static_cast<int>(segment.m_track),
                      delta,
                      {},
                      { segment.m_annotation, segment.getSampleBinding() } });
            }
        }
        result.m_objects.push_back(std::move(object));
    }
    // 使用同一份已解析文件，避免在文件变化时将新红线与旧物件混用。
    // 文件分页已经完成，空页无需扫描时间线，非空页只计算返回的物件。
    // 回退速度也从这次读入的模型取得，不借用当前焦点谱面的首选 BPM。
    if ( !result.m_objects.empty() )
        Editor::annotateChartObjectBeatPositions(
            result,
            fileChartPoints(map, Editor::ChartTimelineKind::Bpm),
            Editor::chartBeatFallbackBpm(map.m_baseMapMetadata.preference_bpm));
    return result;
}
}  // namespace

/// @brief 空选择保留焦点查询，显式选择复用项目目录解析。
std::optional<Editor::ChartSnapshot> readProjectChart(
    std::size_t offset, std::size_t limit, std::string_view projectKey)
{
    // 旧的物件查询允许焦点作为默认选择，目录解析只处理显式键。
    if ( projectKey.empty() ) return readActiveChart(offset, limit);
    // 即使从 C++ 调用也维持既有域层页宽限制。
    if ( limit > Editor::MAX_CHART_PAGE_SIZE ) return std::nullopt;
    // 传入页参数的只读取值，通用选取器不需要了解音符索引。
    return readSelectedChart<Editor::ChartSnapshot>(
        projectKey,
        [=](std::string_view chartId) {
            return readOpenChart(chartId, offset, limit);
        },
        [=](const BeatMap& map) {
            auto snapshot                = readFileObjects(map, offset, limit);
            snapshot.m_context.m_chartId = projectKey;
            return snapshot;
        });
}

/// @brief 整谱长图与物件分页共用项目目录授权，不创建或切换会话。
/// @warning 低频读取；会话繁忙时立即失败，关闭谱面解析在会话锁外完成。
std::optional<ChartImageSource> readChartImageSource(
    std::string_view projectKey)
{
    // 输出权限先于源读取判断，展览的原谱与临时对比都不能变成长图文件。
    if ( !currentGalleryAccess().canPersist() ) return std::nullopt;
    // 空键只有焦点语义；无焦点时失败，不猜测目录中的第一张谱面。
    // 显式键则由目录解析验证工程代次，过期键不能转成当前焦点。
    if ( projectKey.empty() ) return readOpenChartImageSource({});
    auto result = readSelectedChart<ChartImageSource>(
        projectKey, readOpenChartImageSource, [projectKey](const BeatMap& map) {
            auto source      = readFileChartImageSource(map);
            source.m_chartId = projectKey;
            return source;
        });
    // 解析关闭谱面期间可能切入展览工程，返回前再次复核输出边界。
    if ( !currentGalleryAccess().canPersist() ) return std::nullopt;
    return result;
}

/// @brief 选择实时或文件来源，为指定谱面投影同一套节奏与效果字段。
std::optional<Editor::ChartTimelineSnapshot> readProjectTimeline(
    std::string_view projectKey, Editor::ChartTimelineKind kind)
{
    // 新工具要求显式选择谱面，空键不隐式指向当前焦点。
    if ( projectKey.empty() ) return std::nullopt;
    // 与物件页共用项目选择，未打开谱面不会改变当前焦点。
    return readSelectedChart<Editor::ChartTimelineSnapshot>(
        projectKey,
        [kind](std::string_view chartId) {
            return readOpenTimeline(chartId, kind);
        },
        [=](const BeatMap& map) {
            // 关闭项没有会话标识，由同一个目录键确认回包身份。
            Editor::ChartTimelineSnapshot snapshot;
            snapshot.m_chartId = projectKey;
            snapshot.m_title   = map.m_baseMapMetadata.name;
            // 模式只决定输出，不会改变文件里的时间线。
            snapshot.m_kind = kind;
            // 空红线的文件和实时谱面使用同一首选 BPM 回退规则。
            snapshot.m_fallbackBpm = Editor::chartBeatFallbackBpm(
                map.m_baseMapMetadata.preference_bpm);
            snapshot.m_rows = Editor::projectChartTimelineWithBeatPositions(
                fileChartPoints(map, kind), kind, snapshot.m_fallbackBpm);
            return snapshot;
        });
}
/// @brief 共用目录授权和文件读取，只投影设置与主音轨绑定需要的信息。
/// @param key 原样传回工程目录给出的项目键。
/// @return 与实时读取相同形状的元数据副本；空值表示无匹配或编辑器暂不可读。
/// @warning 关闭谱面读取可能访问磁盘，路径验证和读取均由通用选择器完成。
std::optional<ChartSettingsSnapshot> captureChartSettings(
    std::string_view chartId, std::vector<Timing>* timings);

/// @brief 共用目录选择，在一次可验证的读事务中复制设置与可选 Timing。
/// @param key 来自当前目录，旧代次不能读取其他工程的模板。
/// @param timings 非空时为新图复制全部原始 Timing。
/// @return 成功后返回与可选 Timing 同版本的基础信息。
static std::optional<ChartSettingsSnapshot> readSelectedSettings(
    std::string_view key, std::vector<Timing>* timings)
{
    if ( key.empty() ) return std::nullopt;
    // 使用相同的选择器保证已打开但忙碌的会话不会被关闭谱面的文件分支取代。
    return readSelectedChart<ChartSettingsSnapshot>(
        key,
        [timings](std::string_view id) {
            return captureChartSettings(id, timings);
        },
        [timings](const BeatMap& map) {
            // 文件已有完整 Timing 表，直接复制原生表示和格式信息。
            if ( timings )
                timings->assign(map.m_timings.begin(), map.m_timings.end());
            ChartSettingsSnapshot snapshot;
            snapshot.m_base  = map.m_baseMapMetadata;
            snapshot.m_extra = map.m_metadata;
            // 关闭谱面同样可读批注；创建模板只需要设置及时间线。
            if ( !timings ) snapshot.m_annotations = map.m_annotations;
            // 文件的采样锚点为毫秒，换算后与实时读取入口对齐。
            snapshot.m_audio.reserve(map.m_audioSamples.size());
            for ( const auto& sample : map.m_audioSamples ) {
                // 保留未绑定事件的锚点和绝对轨道，以便只读查询和实时列表一致。
                // 关闭谱面不提供可提交身份；资源解析仍由统一项目投影完成。
                snapshot.m_audio.push_back({ sample.m_audioResourceId,
                                             sample.m_timestamp / 1000.0,
                                             sample.m_offsetMs,
                                             sample.m_track,
                                             sample.m_volume });
            }
            // 将读取后端缩减为值结果，调用者可以在同一接口中组合资源清单。
            return snapshot;
        });
}
/// @brief 普通设置查询不复制 Timing。
std::optional<ChartSettingsSnapshot> readSelectedChartSettings(
    std::string_view key)
{
    return readSelectedSettings(key, nullptr);
}

/// @brief 为创建流程复制元数据和可选时间线，不改变源谱面的编辑状态。
/// @param timings 由本次创建独占的目标，查询失败时丢弃其中未提交的数据。
bool readChartCreationSource(std::string_view key, ChartSettingsSnapshot& out,
                             std::vector<Timing>* timings)
{
    auto result = readSelectedSettings(key, timings);
    if ( !result ) return false;
    out = std::move(*result);
    return true;
}

/// @brief 新文件加入列表后复用目录一贯的键格式。
/// @param project 仍持有的项目代次和对应目录快照。
/// @param path 创建事务给出的工程相对路径。
/// @return 与下一次项目列表查询使用的一致标识。
std::string chartCreationProjectKey(const ProjectUiState&        project,
                                    const std::filesystem::path& path)
{
    return makeProjectKey(project, Config::pathToUtf8(path));
}
}  // namespace MMM::Logic
