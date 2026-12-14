#include "logic/ChartReadService.h"
#include "logic/ChartCreationService.h"
#include "logic/ChartNoteService.h"
#include "logic/ProjectMediaService.h"
#include "logic/ecs/components/SampleComponent.h"

#include "logic/BeatmapSession.h"
#include "logic/ChartViewportState.h"
#include "logic/EditorEngine.h"
#include "logic/SessionTypes.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/ecs/components/TimelineComponent.h"
#include "logic/ecs/system/ScrollCache.h"
#include "logic/session/SessionUtils.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ChartTimeline.h"
#include "mmm/note/NoteType.h"
#include "mmm/timing/Timing.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MMM::Logic
{
/// @brief 类型名与 C++ 枚举的整数表示独立。
/// @param type 编辑器当前物件类型。
/// @return 传输无关的值名。扩展类型尚未登记时保留 unknown。
std::string_view chartObjectTypeName(NoteType type)
{
    // 不要把内部枚举顺序作为客户端稳定编码。
    switch ( type ) {
    case NoteType::NOTE: return "note";
    case NoteType::HOLD: return "hold";
    case NoteType::FLICK: return "flick";
    case NoteType::POLYLINE: return "polyline";
    }
    // 保留未知物件在页中的位置，工具仍可报告其时间和轨道。
    return "unknown";
}

namespace
{
/// @brief 按谱面所有权保留进程级代次，交替查询也可识别同一打开实例。
/// @warning 只在会话注册表锁下调用；弱引用不延长谱面生命周期。
/// @param beatmap 在当前注册表事务中借用的活谱面。
/// @return 与模型所有权对应的进程内代次，重新加载后递增。
std::uint64_t generationFor(const std::shared_ptr<BeatMap>& beatmap)
{
    // 以控制块为键，即使模型释放后重用同一地址也不会继承旧代次。
    static std::map<std::weak_ptr<BeatMap>, std::uint64_t, std::owner_less<>>
        generations;
    // 计数器不随清理归零，客户端保留的旧代次不会指向新打开的谱面。
    static std::uint64_t generation = 0;
    if ( const auto entry = generations.find(beatmap);
         entry != generations.end() )
        return entry->second;
    // 仅观察到新对象时回收过期条目，不给重复翻页增加清理成本。
    std::erase_if(generations,
                  [](const auto& item) { return item.first.expired(); });
    // 编辑与翻页共享模型。打开其他谱面不会重置已有模型的身份。
    return generations.emplace(beatmap, ++generation).first->second;
}

/// @brief 在会话锁下选定焦点或指定画布，忽略欢迎画布。
/// @return 借用会话登记项，调用方必须持有注册表锁。
/// @param engine 提供会话表的应用编辑器。
/// @param chartId 空值仅表示调用者明确选择焦点入口。
const SessionEntry* findOpenChart(const EditorEngine& engine,
                                  std::string_view    chartId)
{
    // 活跃项与会话注册表在同一锁下读取。不会借用快照外可能被替换的条目。
    const auto* entry = engine.getSessionEntry(engine.getActiveSessionIndex());
    // 无显式选择时无需枚举会话，焦点查询仍走原有快速路径。
    if ( !chartId.empty() && (!entry || entry->cameraId != chartId) ) {
        entry            = nullptr;
        const auto count = engine.getSessionCount();
        // 只查打开会话，不改变焦点，也不会枚举任何物件。
        for ( std::int32_t i = 0; i < count; ++i ) {
            const auto* candidate = engine.getSessionEntry(i);
            if ( candidate && candidate->cameraId == chartId ) {
                // 注册表保持画布标识唯一，找到后即可结束查找。
                entry = candidate;
                break;
            }
        }
    }
    // 欢迎画布的占位物件不是用户可读取的谱面数据。
    if ( !entry || !entry->session || entry->isLogoPlaceholder ) return nullptr;

    return entry;
}

/// @brief 复制物件数据，接口值不引用会话组件或关联资源。
/// @param note 只在会话读取期间借用的物件。
Editor::ChartObject chartObject(const NoteComponent& note)
{
    Editor::ChartObject object{
        chartObjectTypeName(note.m_type),
        note.m_timestamp,
        note.m_duration,
        note.m_trackIndex,
        note.m_isSubNote,
        note.m_isDraft,
        // 两个轨道域都读取根身份，子投影只能从父路径寻址。
        !note.m_isSubNote ? note.m_collaborationId : std::string{},
        note.m_dtrack
    };
    // 值快照离开会话锁后才序列化，不能借用组件的字符串或资源绑定。
    // 顶层子投影公开自己的值，提交时仍以父路径上的身份寻址。
    object.m_properties = { note.m_annotation, note.m_sampleBinding };
    // 以父组件的内嵌路径为真源；采用渲染索引分页时也保留真实段顺序。
    // 编辑线程提供的子实体可能按可见性被裁掉，而客户端编辑目标是完整路径。
    // 读取根的内嵌数据保证整条折线在翻页时始终由同一对象提供。
    object.m_segments.reserve(note.m_subNotes.size());
    // 根物件的段 ID 供相应域的 edit_preview 更新复用。
    // 时间、轨和时长不在读取时吸附，保留作者保存的实际几何。
    for ( const auto& segment : note.m_subNotes ) {
        object.m_segments.push_back(
            { segment.type,
              segment.timestamp,
              segment.duration,
              segment.trackIndex,
              segment.dtrack,
              object.m_objectId.empty() ? std::string{}
                                        : segment.collaborationId,
              { segment.annotation, segment.sampleBinding } });
    }
    return object;
}

/// @brief 检查根物件的时间包络，保留跨越视口边缘的长条和折线。
/// @details 折线容器的 duration 不一定覆盖末段，全部节点参与包络计算。
/// @param range 来自同次相机渲染的闭区间。
/// @return 音符为点、长条及折线为有跨度的根物件，接触边界也计入。
bool overlapsViewport(const NoteComponent&          note,
                      const Editor::ChartTimeRange& range)
{
    // 音符没有持续时间时仍保留所在时刻；异常负值不把包络扩向过去。
    double first = note.m_timestamp;
    double last  = first + std::max(0.0, note.m_duration);
    // 子节点不保证按时间排列。单个 Hold 子段也可跨入视口。
    for ( const auto& sub : note.m_subNotes ) {
        first = std::min(first, sub.timestamp);
        last  = std::max(last, sub.timestamp + std::max(0.0, sub.duration));
    }
    return std::isfinite(first) && std::isfinite(last) &&
           first <= range.m_end && last >= range.m_start;
}

/// @brief 从同一会话的主画布发布复制根物件。
/// @param ctx 受会话锁保护的实时会话。
/// @param cameraId 选择与主画布渲染相同的积分映射。
/// @param snapshot 已写入谱面身份和全谱总量的输出。
/// @return 无有效画布视野时为 false，有视野且无物件时仍成功。
bool captureViewport(const SessionContext& ctx, const std::string& cameraId,
                     Editor::ChartSnapshot& snapshot)
{
    // 仅消费锁内已发布的数据，不能借用 UI 线程正在归还的快照池槽。
    const auto* viewport = ctx.noteRegistry.ctx().find<ChartViewportState>();
    if ( !viewport || !viewport->m_window ||
         viewport->m_beatmapInstanceId !=
             reinterpret_cast<std::uintptr_t>(ctx.currentBeatmap.get()) )
        return false;
    const auto* cache  = SessionUtils::scrollCacheForCamera(ctx, cameraId);
    const auto& window = *viewport->m_window;
    // 反解须与发布时使用同一滚动积分；刚修改时间线时拒绝混用新旧状态。
    if ( !cache || cache->getRevision() != window.m_revision ) return false;

    // getTime 接受动画坐标，先重放缓存当前倍率，内部反变换后得到原发布坐标。
    // 这样查询不会因逻辑线程进行下一步缩放补间而改变本帧的窗口。
    const double scale = cache->getAnimatedZoomScale();
    const double first = cache->getTime(window.m_bottomY * scale);
    const double last  = cache->getTime(window.m_topY * scale);
    if ( !std::isfinite(first) || !std::isfinite(last) ) return false;
    // 负滚速会交换边界顺序；输出始终为升序秒区间。
    const Editor::ChartTimeRange range{ std::min(first, last),
                                        std::max(first, last) };
    // 复用渲染器的候选集，查询只遍历画布附近的物件。
    snapshot.m_objects.reserve(viewport->m_candidates.size());
    // 可见候选已经过渲染端草稿、拖动及判定模式的过滤。
    for ( const auto entity : viewport->m_candidates ) {
        const auto* note =
            ctx.noteRegistry.try_get<const NoteComponent>(entity);
        // 会话动作可能刚撤销一个候选；过期句柄不能回传。
        if ( note && !note->m_isSubNote && overlapsViewport(*note, range) )
            snapshot.m_objects.push_back(chartObject(*note));
    }
    // 匹配数在分页前固定，与公开的全谱物件数量分别计量。
    snapshot.m_viewport.emplace(range, snapshot.m_objects.size());
    return true;
}

/// @brief 在会话锁外给筛选后的可见物件建立页顺序。
/// @details offset 在过滤之后应用，不影响视野的匹配总量。
/// @param snapshot 已经脱离实时会话的按值结果。
/// @param offset 可见集合中的零基偏移。
/// @param limit 由入口检查的最大页宽。
void pageViewport(Editor::ChartSnapshot& snapshot, std::size_t offset,
                  std::size_t limit)
{
    auto& objects = snapshot.m_objects;
    // 同时间按轨道排序。同轨的平局保留相机候选中的既有次序。
    std::stable_sort(
        objects.begin(), objects.end(), [](const auto& a, const auto& b) {
            return a.m_time != b.m_time ? a.m_time < b.m_time
                                        : a.m_lane < b.m_lane;
        });
    // 截断比较不直接把 offset 与 limit 相加，极端合法偏移也不会溢出。
    const auto first = std::min(offset, objects.size());
    const auto count = std::min(limit, objects.size() - first);
    // 先截尾再移除前缀，不另分配一份物件页。
    objects.resize(first + count);
    objects.erase(objects.begin(), objects.begin() + first);
}

/// @brief MCP 和 Lua 均从一次低频的编辑器读取捕获同一领域 DTO。
/// @details 活动物件来自 ECS 的时间索引。保存器和源文件无需参与。
/// @param offset 当前时间索引中的零基位置，允许落在末尾之外。
/// @param limit 最大条目数；元数据调用使用零。
/// @details 只在锁内读短小值。Lua 表、JSON 和网络 I/O 都发生在返回之后。
/// @warning 读取前已由 MCP 或插件动作完成各自入口授权。
std::optional<Editor::ChartSnapshot> captureOpenChart(std::string_view chartId,
                                                      std::size_t      offset,
                                                      std::size_t      limit,
                                                      bool visible = false)
{
    // 公共服务仍检查上限，以便新入口不能绕过适配器约束。
    if ( limit > Editor::MAX_CHART_PAGE_SIZE ) return std::nullopt;
    // 只获取既有编辑器单例，不为单次请求创建新谱面或会话。
    const auto& engine = EditorEngine::instance();
    // Session 更新和注册表切换共用此锁，避免错配活动索引、标题和 ECS 状态。
    std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    // 逻辑更新正在写时立即让出，本次访问不会主动延长 UI 的线程等待。
    if ( !lock.owns_lock() ) return std::nullopt;
    // 目录读取和时间线读取复用同样的画布身份与占位项拒绝规则。
    const auto* entry = findOpenChart(engine, chartId);
    // 无画布可见会话时无法提供当前视野，旧相机缓存不能替代。
    if ( !entry || (visible && !entry->isCanvasVisible) ) return std::nullopt;

    const auto& ctx = entry->session->getContext();
    // 元数据来自当前活的模型；音符来自尚未写回文件模型的编辑器 ECS。
    const auto& beatmap = ctx.currentBeatmap;
    // 载图期间未设置模型时不回退至上次读取的谱面。
    if ( !beatmap ) return std::nullopt;
    // 排序视图被标记失效时等待调用方自然重试，不在读路径重建全谱索引。
    if ( ctx.isNoteOrderDirty || ctx.isNotePruneDirty ) return std::nullopt;
    const auto&           notes = ctx.sortedNoteEntities;
    Editor::ChartSnapshot snapshot;
    // 只返回画布公开标识。源路径及项目根留在编辑器内部。
    snapshot.m_context.m_chartId = entry->cameraId;
    // 代次和脏标记作用不同，不能拿脏标记作为某次编辑的修订。
    snapshot.m_context.m_generation = std::to_string(generationFor(beatmap));
    snapshot.m_context.m_title      = beatmap->m_baseMapMetadata.name;
    // 修订与本页共用会话锁；撤销回旧内容时也不会复用先前的修订。
    snapshot.m_context.m_revision = ctx.actionStack.captureSaveRevision();
    snapshot.m_context.m_playerLaneCount =
        static_cast<std::uint32_t>(std::max(0, ctx.trackCount));
    // 对象数按索引口径统计，包含草稿与子节点。客户端使用逐项标志区分。
    snapshot.m_objectCount = notes.size();
    // 脏状态采用编辑器撤销栈的保存点语义，不读文件时间。
    snapshot.m_dirty = ctx.actionStack.isDirty();
    // 保留单一身份和状态捕获逻辑，选取后才按模式决定物件来源。
    if ( visible ) {
        if ( !captureViewport(ctx, entry->cameraId, snapshot) )
            return std::nullopt;
    } else {
        // 先限制起点再做差，超出末尾返回空页，极端偏移也不会溢出。
        // 这是当前位置的读取，不将偏移映射为可长期重用的对象标识。
        const auto begin = std::min(offset, notes.size());
        const auto count = std::min(limit, notes.size() - begin);
        // 页空间分配一次；上限保证持锁期间复制量有界。
        snapshot.m_objects.reserve(count);
        // 只访问所需区间，末端空页仍可返回与查询同代的元数据。
        for ( std::size_t i = 0; i < count; ++i ) {
            // 安全读取组件，已撤销实体不会作为裸句柄进入公共 API。
            if ( const auto* note = ctx.noteRegistry.try_get<NoteComponent>(
                     notes[begin + i]) ) {
                // 时间取 ECS 统一秒坐标，避免使用磁盘格式的毫秒字段。
                // 属性复制为值，查询结果不持有可修改的 ECS 对象或文件句柄。
                snapshot.m_objects.push_back(chartObject(*note));
            }
        }
    }

    // 时间线与物件来自同次加锁捕获，未保存的红线修改也会影响这次拍位。
    // 上下文查询和空页只返回元数据，不读取红线。
    const auto fallbackBpm =
        Editor::chartBeatFallbackBpm(beatmap->m_baseMapMetadata.preference_bpm);
    auto points = snapshot.m_objects.empty()
                      ? std::vector<Editor::ChartTimingPoint>{}
                      : captureChartTempoPoints(ctx);
    lock.unlock();
    // 视野先分页，排序和拍位计算均使用锁外的值快照。
    if ( visible ) pageViewport(snapshot, offset, limit);
    Editor::annotateChartObjectBeatPositions(
        snapshot, std::move(points), fallbackBpm);
    // 所有字符串和条目均已脱离当前会话。调用者得到结果后可以独立编码。
    return snapshot;
}
}  // namespace

/// @brief 保持焦点谱面的原有查询语义。
std::optional<Editor::ChartSnapshot> readActiveChart(std::size_t offset,
                                                     std::size_t limit)
{
    return captureOpenChart({}, offset, limit);
}

/// @brief MCP 与 Lua 使用同一查询入口，模式决定范围与可用的谱面选择。
std::optional<Editor::ChartSnapshot> readChartQuery(std::size_t      offset,
                                                    std::size_t      limit,
                                                    std::string_view projectKey,
                                                    Editor::ChartQueryMode mode)
{
    // 普通全谱查询仍走现有目录权限和文件回退路径。
    if ( mode == Editor::ChartQueryMode::All )
        return readProjectChart(offset, limit, projectKey);
    // 画布视野只能来自当前焦点，不能回退到后台或文件数据。
    if ( !projectKey.empty() ) return std::nullopt;
    return captureOpenChart({}, offset, limit, true);
}

/// @brief 从指定打开实例中捕获，目录查询不会改变焦点。
std::optional<Editor::ChartSnapshot> readOpenChart(std::string_view chartId,
                                                   std::size_t      offset,
                                                   std::size_t      limit)
{
    // 显式会话入口拒绝空标识，防止丢失选择时静默读到另一张谱面。
    if ( chartId.empty() ) return std::nullopt;
    return captureOpenChart(chartId, offset, limit);
}
/// @brief 只查找已打开谱面；重载、关闭和欢迎页都不能接收旧写入请求。
/// @param engine 调用方已锁定的会话注册表入口。
/// @param chartId 必须是已读快照的画布身份，不从当前焦点推断。
/// @param generation 已读快照的内部模型代次。
/// @return 仅当目标身份与代次都匹配才借用会话。
BeatmapSession* openChartNoteTarget(const EditorEngine& engine,
                                    std::string_view    chartId,
                                    std::string_view    generation)
{
    if ( chartId.empty() || generation.empty() ) return nullptr;
    const auto* entry = findOpenChart(engine, chartId);
    if ( !entry ) return nullptr;
    const auto& model = entry->session->getContext().currentBeatmap;
    // 比较海量数字前先复用语言无关的字符串表示，身份格式与 chart_query 一致。
    if ( !model || generation != std::to_string(generationFor(model)) )
        return nullptr;
    return entry->session.get();
}

/// @brief 从当前 ECS 复制已写时间点，包括尚未保存的编辑。
/// @warning 仅显式请求时遍历实际实体。释放锁后排序、积分和编码。
std::optional<Editor::ChartTimelineSnapshot> readOpenTimeline(
    std::string_view chartId, Editor::ChartTimelineKind kind)
{
    // 指定项缺失时不使用当前焦点作为替代。
    if ( chartId.empty() ) return std::nullopt;
    Editor::ChartTimelineSnapshot snapshot;
    // 值属于当前请求，跨线程编码不借用会话注册项。
    std::vector<Editor::ChartTimingPoint> points;
    {
        const auto& engine = EditorEngine::instance();
        // 与音符读取相同，不阻塞等待正在更新的编辑会话。
        const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
        if ( !lock.owns_lock() ) return std::nullopt;
        const auto* entry = findOpenChart(engine, chartId);
        if ( !entry ) return std::nullopt;
        // 观察当前实时会话，未保存的新增、移动或删除均源自这里。
        const auto& context = entry->session->getContext();
        // 已登记但仍未载入的画布没有可信的时间线。
        if ( !context.currentBeatmap ) return std::nullopt;
        snapshot.m_chartId = entry->cameraId;
        snapshot.m_title   = context.currentBeatmap->m_baseMapMetadata.name;
        snapshot.m_kind    = kind;
        // 同一尝试锁内捕获代次、修订与点身份，调用方不用跨两次查询拼基线。
        snapshot.m_generation =
            std::to_string(generationFor(context.currentBeatmap));
        // 修改与撤销都会刷新这个修订，旧查询无法直接写回新的谱面状态。
        snapshot.m_revision = context.actionStack.captureSaveRevision();
        // 没有显式红线时，查询端读同一会话的首选 BPM，无需重新获得锁。
        snapshot.m_fallbackBpm = Editor::chartBeatFallbackBpm(
            context.currentBeatmap->m_baseMapMetadata.preference_bpm);
        // 直接读取当前修订的时间线，不能改用可能仍是上帧的渲染快照。
        const auto view =
            context.timelineRegistry.view<const TimelineComponent>();
        // 预留按实体数计的上界，避免循环中扩容拖长锁持有。
        points.reserve(view.size());
        // 直接取真实组件，渲染为插值生成的采样点不会重复计入。
        for ( const auto entity : view ) {
            const auto& point = view.get<const TimelineComponent>(entity);
            // 查询红线时跳过所有非 BPM 点，不复制无关场景属性。
            if ( kind == Editor::ChartTimelineKind::Bpm &&
                 point.m_effect != TimingEffect::BPM )
                continue;
            // 曲线只复制不可变定义，算法计算留到锁外。
            points.push_back(
                Editor::makeChartTimingPoint(point.m_timestamp,
                                             point.m_value,
                                             point.m_effect,
                                             point.m_metadata,
                                             point.m_interpolation));
            // 完整 entt 身份包含槽位版本；导出的键不依赖时间或类型的展示值。
            points.back().m_timingId = Editor::chartTimingId(
                snapshot.m_generation, entt::to_integral(entity));
        }
    }
    // 公开值与实际 ECS 的生命周期分离，后台服务可以独立排序与计算拍号。
    // 此处不再访问任何会话字段，计算耗时不会延长持锁区。
    snapshot.m_rows = Editor::projectChartTimelineWithBeatPositions(
        std::move(points), kind, snapshot.m_fallbackBpm);
    return snapshot;
}
/// @brief 从实时会话复制未保存的设置及自动采样，资源解析留到锁外。
/// @param chartId 工程目录已关联的画布身份。
/// @return 只有画布已载入且可获得会话尝试锁时才返回值。
/// @warning 此路径在后台按请求调用。持锁只复制字段，不解析资源或执行 I/O。
/// @details 自动采样映射到轻量值，元数据持有自己的字符串，不借用会话模型。
/// @param chartId 打开会话标识，遵循原有只读设置查询限制。
/// @param timings 仅创建流程需要 Timing，省略时普通设置查询保持原成本。
/// @return 只在同次快照成功时发布基础元数据和 BGM 值。
std::optional<ChartSettingsSnapshot> captureChartSettings(
    std::string_view chartId, std::vector<Timing>* timings)
{
    const auto& engine = EditorEngine::instance();
    // 编辑更新优先，忙时报告不可用，避免返回比当前会话更早的设置。
    const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    if ( !lock.owns_lock() ) return std::nullopt;
    const auto* entry = findOpenChart(engine, chartId);
    if ( !entry ) return std::nullopt;
    const auto& context = entry->session->getContext();
    if ( !context.currentBeatmap ) return std::nullopt;

    ChartSettingsSnapshot result;
    // 采样 ID 与同一打开代次的修订一并返回，无须另查物件页拼接编辑基线。
    result.m_source     = "editor";
    result.m_chartId    = entry->cameraId;
    result.m_generation = std::to_string(generationFor(context.currentBeatmap));
    result.m_revision   = context.actionStack.captureSaveRevision();
    // 草稿来自项目侧车。读取与其它轨数使用同一次会话快照，避免把玩家键数当作草稿宽度。
    result.m_draftLaneCount = context.draftTrackCount;
    result.m_base           = context.currentBeatmap->m_baseMapMetadata;
    result.m_extra          = context.currentBeatmap->m_metadata;
    // 批注与同次读到的代次和修订绑定，调用方无需另查版本。
    if ( !timings )
        result.m_annotations = context.currentBeatmap->m_annotations;
    // 使用会话的当前轨道配置和 ECS 引用，保留偏移与锚点的独立语义。
    result.m_base.track_count     = context.trackCount;
    result.m_base.bgm_track_count = context.bgmTrackCount;
    // 静音草稿仍有位置和稳定身份，允许调用方在后续编辑中为它补上资源。
    // 提前预留上界，避免复制过程中反复扩容延长锁的持有时间。
    // 读取与 BGM 音频管理器使用相同的自动采样表，玩家命中采样仍在独立的物件表。
    const auto view = context.sampleRegistry.view<const SampleComponent>();
    result.m_audio.reserve(view.size());
    for ( const auto entity : view ) {
        const auto& sample = view.get<const SampleComponent>(entity);
        // 音频引用留给锁外解析，采样 ID 来自原事件而非轨道或时间组合。
        result.m_audio.push_back({ sample.m_audioResourceId,
                                   sample.m_timestamp,
                                   sample.m_offsetMs,
                                   sample.m_track,
                                   sample.m_volume,
                                   sample.m_collaborationId });
    }
    // 在相同会话观察中复制节拍和起播位置，避免前后两次编辑破坏音源对齐。
    // 当前 ECS 可含未保存的红线和曲线，故不可回退到模型的旧存档。
    // 只复制值，计算和文件写入在调用者处理。
    if ( timings ) {
        // ECS 是打开谱面的实时来源。复制原始元数据和插值定义，不同步或修改源
        // BeatMap。
        const auto points =
            context.timelineRegistry.view<const TimelineComponent>();
        timings->reserve(points.size());
        for ( const auto entity : points ) {
            const auto& point     = points.get<const TimelineComponent>(entity);
            auto&       timing    = timings->emplace_back();
            timing.m_timestamp    = point.m_timestamp * 1000.0;
            timing.m_timingEffect = point.m_effect;
            timing.m_timingEffectParameter = point.m_value;
            timing.m_metadata              = point.m_metadata;
            timing.m_interpolation         = point.m_interpolation;
        }
    }
    return result;
}

/// @brief 普通设置读路径与创建源共用身份和 BGM 投影，按需省略 Timing。
std::optional<ChartSettingsSnapshot> readOpenChartSettings(
    std::string_view chartId)
{
    return captureChartSettings(chartId, nullptr);
}
}  // namespace MMM::Logic
