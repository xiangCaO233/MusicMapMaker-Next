#include "logic/ChartReadService.h"

#include "logic/BeatmapSession.h"
#include "logic/EditorEngine.h"
#include "logic/SessionTypes.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/note/NoteType.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace MMM::Logic
{
namespace
{
/// @brief 类型名与 C++ 枚举的整数表示独立。
/// @param type 编辑器当前物件类型。
/// @return 传输无关的值名。扩展类型尚未登记时保留 unknown。
std::string_view typeName(NoteType type)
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

/// @brief 记录最近观察到的谱面所有权，用于区分重新加载。
/// @warning 在会话注册表锁下调用，弱引用不延长谱面生命周期。
/// @param beatmap 在当前注册表事务中借用的活谱面。
/// @return 进程内最近观察对象的代次，切换快照不能视作延续。
std::uint64_t generationFor(const std::shared_ptr<BeatMap>& beatmap)
{
    // 只记录前次观察，关闭会话后不会因读取服务留下谱面的强引用。
    static std::weak_ptr<BeatMap> previous;
    static std::uint64_t          generation = 0;
    // 使用控制块比较，即使释放后重用原地址也产生不同的公开代次。
    // 同一对象的标题或音符更新不改变本次打开身份。
    if ( previous.owner_before(beatmap) || beatmap.owner_before(previous) ) {
        previous = beatmap;
        ++generation;
    }
    return generation;
}
}  // namespace

/// @brief MCP 和 Lua 均从一次低频的编辑器读取捕获同一领域 DTO。
/// @details 活动物件来自 ECS 的时间索引。保存器和源文件无需参与。
/// @param offset 当前时间索引中的零基位置，允许落在末尾之外。
/// @param limit 最大条目数；元数据调用使用零。
/// @details 只在锁内读短小值。Lua 表、JSON 和网络 I/O 都发生在返回之后。
/// @warning 读取前已由 MCP 或插件动作完成各自入口授权。
std::optional<Editor::ChartSnapshot> readActiveChart(std::size_t offset,
                                                     std::size_t limit)
{
    // 公共服务仍检查上限，以便新入口不能绕过适配器约束。
    if ( limit > Editor::MAX_CHART_PAGE_SIZE ) return std::nullopt;
    // 只获取既有编辑器单例，不为单次请求创建新谱面或会话。
    const auto& engine = EditorEngine::instance();
    // Session 更新和注册表切换共用此锁，避免错配活动索引、标题和 ECS 状态。
    const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    // 逻辑更新正在写时立即让出，本次访问不会主动延长 UI 的线程等待。
    if ( !lock.owns_lock() ) return std::nullopt;
    // 活跃项与会话注册表在同一锁下读取。不会借用快照外可能被替换的条目。
    const auto* entry = engine.getSessionEntry(engine.getActiveSessionIndex());
    // 欢迎画布的占位物件不是用户可读取的谱面数据。
    if ( !entry || !entry->session || entry->isLogoPlaceholder )
        return std::nullopt;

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
    snapshot.m_context.m_playerLaneCount =
        static_cast<std::uint32_t>(std::max(0, ctx.trackCount));
    // 对象数按索引口径统计，包含草稿与子节点。客户端使用逐项标志区分。
    snapshot.m_objectCount = notes.size();
    // 脏状态采用编辑器撤销栈的保存点语义，不读文件时间。
    snapshot.m_dirty = ctx.actionStack.isDirty();

    // 先限制起点再做差，超出末尾返回空页，极端偏移也不会溢出。
    // 这是当前位置的读取，不将偏移映射为可长期重用的对象标识。
    const auto begin = std::min(offset, notes.size());
    const auto count = std::min(limit, notes.size() - begin);
    // 页空间分配一次；上限保证持锁期间复制量有界。
    snapshot.m_objects.reserve(count);
    // 只访问所需区间，末端空页仍可返回与查询同代的元数据。
    for ( std::size_t i = 0; i < count; ++i ) {
        // 安全读取组件，已撤销实体不会作为裸句柄进入公共 API。
        if ( const auto* note =
                 ctx.noteRegistry.try_get<NoteComponent>(notes[begin + i]) ) {
            // 时间取 ECS 统一秒坐标，避免使用磁盘格式的毫秒字段。
            // 不复制注释、采样路径或可修改的 ECS 对象。
            snapshot.m_objects.push_back({ typeName(note->m_type),
                                           note->m_timestamp,
                                           note->m_duration,
                                           note->m_trackIndex,
                                           note->m_isSubNote,
                                           note->m_isDraft });
        }
    }
    // 所有字符串和条目均已脱离当前会话。调用者得到结果后可以独立编码。
    return snapshot;
}
}  // namespace MMM::Logic
