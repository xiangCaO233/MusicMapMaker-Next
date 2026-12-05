#include "logic/ChartEditService.h"

#include "common/LogicCommands.h"
#include "logic/BeatmapSession.h"
#include "logic/ChartNoteService.h"
#include "logic/ChartReadService.h"
#include "logic/EditorEngine.h"
#include "logic/ecs/components/InteractionComponent.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/session/NoteAction.h"
#include "logic/session/NoteIdentity.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ChartTimeline.h"

#include <entt/entity/entity.hpp>
#include <entt/entity/registry.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

/// @file ChartEditService.cpp
/// @brief 将已预览的外部编辑应用为单个本地历史动作。
/// @details 预览持锁复制必要的会话数据，计算拍位和生成差异均在锁外完成。
/// 线程规则为先会话后计划目录；运行时处理器不访问回执目录。
/// 收到响应可以直接断开连接，计划仍由编辑器持有并绑定原模型。
/// 计划不保活谱面，提交时复用原会话队列。回执查询不访问可变 ECS。
namespace MMM::Logic
{
namespace
{
/// @brief 工具参数与回执都由调用者在线程间按值交接。
using Json = nlohmann::json;
/// @brief 限制执行一次命令时的实体复制、索引失效及回执体积。
constexpr std::size_t MAX_OPERATIONS = 128;
/// @brief 活跃计划及近期终态共用一个有界目录。
constexpr std::size_t MAX_PLANS = 32;
/// @brief 源格式包含毫秒坐标，换算后也必须可表示。
constexpr double MAX_SECONDS = std::numeric_limits<double>::max() / 1000.0;

/// @brief 请求可以使用秒或用与单 Note 工具一致的有理拍位。
/// @details 解析阶段保留分数，避免先四舍五入到网格再计算长条尾点。
/// 变体只在预览期间使用，提交载荷以绝对秒存放，无需求值 JSON。
using Position = std::variant<double, Editor::ChartBeatPosition>;
/// @brief 计划对外只修改根音符的几何，其他属性继续由编辑器维护。
/// @details 三个值直接对应 ECS 中的时间、时长和轨道。
/// 锁内比较只读取这些字段，更新时再从当前完整组件取注释等业务值。
/// 相同值不视为一个编辑动作，以免无效批次使其他计划过期。
struct Geometry {
    /// @brief 起点秒数。
    double m_time{};
    /// @brief Note 为零，Hold 为正。
    double m_duration{};
    /// @brief 零起点玩家轨。
    int m_lane{};
    /// @brief 以实际存储的几何比对预览基线，不做容差吸附。
    bool operator==(const Geometry&) const = default;
};

/// @brief 保留未求值的请求，使 JSON 解析与节奏计算无需持有会话锁。
/// @details 字符串视图只在当前 previewChartEdit 调用中使用。
/// 捕获目标对象前先验证整个请求的字段形状，拒绝无效请求无需借用会话。
/// 删除路径只带身份，交给预览冻结前态而无需反解坐标。
struct Operation {
    /// @brief 借用本次请求中已验证的操作名。
    std::string_view m_name;
    /// @brief 新建时为空。
    std::string_view m_objectId;
    /// @brief 可选调用方关联值，不充当对象身份。
    std::string_view m_ref;
    /// @brief Note 或 Hold，由操作名决定。
    NoteType m_type{};
    /// @brief 删除无需目标坐标。
    bool m_delete{};
    /// @brief 更新时省略则沿用原轨。
    std::optional<int> m_lane;
    /// @brief 更新时省略则沿用原起点。
    std::optional<Position> m_start;
    /// @brief Hold 更新时省略则保留原长度。
    std::optional<Position> m_end;
};

/// @brief 对某个实体的冻结差异，原始实体句柄仅保留在会话内部。
/// @details 新建只有后态、删除只有前态，更新两者都存在。
/// 内部句柄只可用于所属会话；即使尚未失效也要重新核对逻辑 ID。
/// 保留原操作次序，客户端可凭 index 将预览和实际新建的 ID 对应起来。
struct Change {
    /// @brief 复核句柄仍指向同一物件。
    std::string m_objectId;
    /// @brief 回显调用方提供的关联值。
    std::string m_ref;
    /// @brief 用于预览和回执标识操作。
    std::string m_operation;
    /// @brief 新建实体直到提交都未分配。
    entt::entity m_entity{ entt::null };
    /// @brief 预览时核对种类，执行时再次核对。
    NoteType m_type{};
    /// @brief 新建时为空。
    std::optional<Geometry> m_before;
    /// @brief 删除时为空。
    std::optional<Geometry> m_after;
};

/// @brief 计划仅允许从 prepared 进入一次队列，其余状态是可查询结果。
/// @details Prepared 可以逐出，Pending 必须保留到命令执行或销毁；
/// Succeeded、Conflict、Failed 均为终态，重试提交不会再执行。
enum class EditState { Prepared, Pending, Succeeded, Conflict, Failed };

/// @brief 冻结的编辑差异及它的执行回执。
/// @details ID 在目录发布前写入，差异也在发布前冻结。
/// 会话队列与目录分别持有所有权；目录可保留已销毁会话的结果。
/// 一次排队只产生一个回执，且不会借用已关闭谱面的可变数据。
struct EditPlan {
    /// @brief 跨进程实例区分的公开编号，也是提交幂等键。
    std::string m_id;
    /// @brief 始终按显式画布寻找目标。
    std::string m_chartId;
    /// @brief 打开代次，不随焦点切换。
    std::string m_generation;
    /// @brief 仅比较所有权，不延长模型生命周期。
    std::weak_ptr<BeatMap> m_source;
    /// @brief 预览使用的编辑历史修订。
    std::uint64_t m_revision{};
    /// @brief 轨道布局改变使预览失效。
    int m_trackCount{};
    /// @brief 计划发布后只读；顺序与请求相同。
    std::vector<Change> m_changes;
    /// @warning 外部提交者发布 Pending，逻辑线程或最终析构者发布终态；
    /// acquire/release 保护下面的回执字段，常规渲染和更新不访问。
    std::atomic<EditState> m_state{ EditState::Prepared };
    /// @brief 终态失败说明，发布后只读。
    const char* m_error{};
    /// @brief 完成动作后的新修订。
    std::uint64_t m_resultRevision{};
    std::vector<std::string>
        /// @brief 按原始操作下标记录新建对象的实际身份。
        m_newIds;

    /// @brief 发布失败或成功；调用时已填妥所有回执数据。
    /// @warning 只在显式命令执行及丢弃时写，release 使轮询无需锁会话。
    void finish(EditState state, const char* reason = nullptr)
    {
        m_error = reason;
        m_state.store(state, std::memory_order_release);
    }
};

/// @brief 目录锁只管理短时计划查找、登记和从预览切换至排队。
/// @details 目录不从逻辑执行路径读取，避免外部轮询反向阻塞编辑器。
/// 批次容量与目录容量独立，分别控制单个动作和积压请求的上限。
/// 同一计划的新连接通过目录判断是否已被接受，既不重建也不重放。
struct EditPlans {
    /// @brief 不从此锁反向进入会话。
    std::mutex m_mutex;
    /// @brief 淘汰最早的非排队计划。
    std::deque<std::shared_ptr<EditPlan>> m_items;
};

/// @brief 所有连接共享目录，重复连接可以查询原提交结果。
/// @return 当前进程内的唯一目录。
/// @note 编辑器进程重启后旧 ID 不可恢复；客户端应重新查询谱面。
EditPlans& plans()
{
    static EditPlans catalog;
    return catalog;
}

/// @brief 查找仍保留的计划；调用方已持有目录锁。
/// @param catalog 受调用方已持有的短时目录锁保护。
/// @param id MCP 回传的普通字符串，不被解释为路径或对象地址。
/// @return 只在同一目录临界区内有效的迭代器，未找到时为 end。
auto findPlan(EditPlans& catalog, std::string_view id)
{
    return std::ranges::find(catalog.m_items, id, [](const auto& plan) {
        return std::string_view(plan->m_id);
    });
}

/// @brief 为拒绝接收的工具请求生成错误，与已执行的失败回执区分。
/// @param reason 领域错误说明，不包含本机绝对路径。
/// @return 工具级错误；已经排队的终态经 edit_result 风格返回。
Json fail(const char* reason)
{
    return { { "error", reason } };
}

/// @brief 从请求借用字符串，错误类型不会隐式转换。
/// @param object 从协议层解析得到的值对象。
/// @param field 固定的键名，由服务内部指定。
/// @return 借用同次 RPC 的字符串；字段缺省或不合法时为空。
std::string_view text(const Json& object, const char* field)
{
    const auto it = object.find(field);
    return it != object.end() && it->is_string()
               ? std::string_view(it->get_ref<const std::string&>())
               : std::string_view{};
}

/// @brief 与 Note 创建保持一致，坐标必须非负且可换成毫秒。
/// @param seconds 源谱面的绝对时间或计算出的尾点，单位为秒。
/// @return 保持有限且可以无溢出地转换到文件毫秒单位时为真。
/// @note 拍位解析结果也要复用此检查，首条红线可在零秒之前。
bool validSeconds(double seconds)
{
    return std::isfinite(seconds) && seconds >= 0 && seconds <= MAX_SECONDS;
}

/// @brief 解析可省略的秒或拍位坐标；同一端点只能选择一种表示。
/// @param object 一项创建或更新操作。
/// @param secondsKey 该端点接受的绝对秒数键。
/// @param beatKey 该端点接受的拍位键。
/// @return 空 optional 表示调用者省略端点，unexpected 表示提供了无效端点。
/// @note 必需端点由动作形状决定，更新没有提供端点是保留原值的指令。
std::expected<std::optional<Position>, const char*> parsePosition(
    const Json& object, const char* secondsKey, const char* beatKey)
{
    // 某一端点没有字段时仍允许更新其他几何；调用者负责验证创建的必填端点。
    // 字段存在但无效是明确错误，不能被当作留空并沿用旧坐标。
    const auto seconds = object.find(secondsKey);
    const auto beat    = object.find(beatKey);
    if ( seconds != object.end() ) {
        // 避免重叠输入让工具暗自选择其中一种坐标。
        if ( beat != object.end() || !seconds->is_number() ||
             !validSeconds(seconds->get<double>()) )
            return std::unexpected(
                "Use a finite non-negative second value or one beat position.");
        return Position(seconds->get<double>());
    }
    if ( beat == object.end() ) return std::nullopt;
    if ( !beat->is_object() ||
         beat->size() != (beat->contains("subdivision") ? 3 : 2) )
        return std::unexpected(
            "Beat position requires measure, beat and optional subdivision.");
    if ( const auto parsed = Editor::parseChartBeatPosition(*beat) )
        return Position(*parsed);
    return std::unexpected("Invalid beat position.");
}

/// @brief 校验单个操作的严格形状，拒绝不支持的字段及错误种类。
/// @param value 操作列表中的单个 JSON 项。
/// @return 已规范化的动作类别及可选几何，错误保留为本次预览的诊断。
/// @note 不用 ref 关联实体，只有读取返回的 objectId 才能定位已有对象。
/// @warning HTTP 请求线程在未获取会话锁时调用，不访问任何编辑器状态。
std::expected<Operation, const char*> parseOperation(const Json& value)
{
    if ( !value.is_object() )
        return std::unexpected("An operation must be an object.");
    Operation op;
    op.m_name     = text(value, "op");
    op.m_ref      = text(value, "ref");
    op.m_objectId = text(value, "objectId");
    if ( op.m_name.starts_with("note.") )
        op.m_type = NoteType::NOTE;
    else if ( op.m_name.starts_with("hold.") )
        op.m_type = NoteType::HOLD;
    else
        return std::unexpected("Only Note and Hold operations are supported.");
    const auto verb   = op.m_name.substr(5);
    const bool create = verb == "create";
    op.m_delete       = verb == "delete";
    if ( !create && !op.m_delete && verb != "update" )
        return std::unexpected("Use create, update or delete.");
    // 建立对象由服务分配 ID；已有对象只能通过读谱返回的标识寻址。
    if ( create ? value.contains("objectId") : op.m_objectId.empty() )
        return std::unexpected("Only update or delete requires an objectId.");
    if ( value.contains("ref") && (op.m_ref.empty() || op.m_ref.size() > 128) )
        return std::unexpected(
            "ref must be a non-empty string of at most 128 bytes.");
    const std::size_t identityFields = 1 + !op.m_ref.empty() + !create;
    // 删除仅记录原对象身份；额外的几何参数即使合法也容易误导调用者。
    // 预览稍后从实体捕获可恢复的前态，不接受客户端自行提供替代值。
    if ( op.m_delete ) {
        if ( value.size() != identityFields )
            return std::unexpected("Delete accepts no geometry fields.");
        return op;
    }
    // 这里只检查数字能否无损进入轨号类型，实际轨道数量由目标谱面确认。
    // 对没有提供轨号的更新，在锁内捕获旧值后再进行布局校验。
    if ( const auto lane = value.find("lane"); lane != value.end() ) {
        if ( !lane->is_number_integer() || lane->get<double>() < 0 ||
             lane->get<double>() > std::numeric_limits<int>::max() )
            return std::unexpected("lane must be a non-negative integer.");
        op.m_lane = lane->get<int>();
    }
    // 分开验证起尾字段允许秒与拍位混用，也能准确拒绝同一端的两种输入。
    // 旧时长的填充发生在捕获基线之后，此阶段不能从尚未读取的谱面推断。
    const auto start = parsePosition(value, "timeSeconds", "position");
    if ( !start ) return std::unexpected(start.error());
    op.m_start     = *start;
    const auto end = parsePosition(value, "endSeconds", "endPosition");
    if ( !end ) return std::unexpected(end.error());
    op.m_end = *end;
    // 严格检查形状，避免客户端误以为其他音符属性已经被更新。
    const auto geometryFields =
        op.m_lane.has_value() + op.m_start.has_value() + op.m_end.has_value();
    if ( value.size() !=
             identityFields + static_cast<std::size_t>(geometryFields) ||
         (op.m_type == NoteType::NOTE && op.m_end) ||
         (create && (!op.m_lane || !op.m_start ||
                     (op.m_type == NoteType::HOLD && !op.m_end))) ||
         geometryFields == 0 )
        return std::unexpected(
            "Invalid fields for this operation; Hold creation requires both "
            "endpoints.");
    return op;
}

/// @brief 拷贝可预览的 ECS 几何，保留原组件中的非几何属性。
/// @param note 属于预览或提交正在核对的同一 ECS 会话。
/// @return 无所有权依赖的秒、时长与轨道，可在释放锁后安全使用。
Geometry geometry(const NoteComponent& note)
{
    return { note.m_timestamp, note.m_duration, note.m_trackIndex };
}

/// @brief 正式根 Note/Hold 可编辑；草稿、子节点和其他对象保留原状。
/// @param note registry 中当前实际存在的组件。
/// @param change 预览所期待的实体类型及稳定逻辑标识。
/// @return 同一个可编辑根物件时为真；位置校验由调用者独立完成。
bool matches(const NoteComponent& note, const Change& change)
{
    return !note.m_isDraft && !note.m_isSubNote &&
           note.m_type == change.m_type &&
           note.m_collaborationId == change.m_objectId;
}

/// @brief 检查当前是否存在可能临时修改几何或接管历史的交互。
/// @param ctx 当前读取或执行的会话，调用者拥有其访问权限。
/// @return 临时移动、框选、笔刷、橡皮擦或创作教学仍活跃时为真。
/// @note 不强制结束当前交互，避免批量写入使用户正在编辑的临时几何落入历史。
bool hasActiveGesture(const SessionContext& ctx)
{
    return ctx.isDragging || ctx.isSelecting || ctx.brushState.isActive ||
           ctx.eraserState.isActive ||
           ctx.composeLessonInputMode != ComposeLessonInputMode::Off;
}

/// @brief 在会话锁内仅捕获指定对象及需要的红线，整批共享同一基线。
/// @warning 只在显式预览扫描现存对象，命令提交时直接复核已定位的实体。
/// @param plan 含请求的 chartId、generation 和 revision；输出模型身份及前态。
/// @param targets 本批指定的已有对象标识到操作下标的映射。
/// @param needsTempo 仅当请求使用拍位时捕获 BPM 定义。
/// @param tempo 承载在会话锁外使用的红线值列表。
/// @param fallbackBpm 无红线时取同一模型的首选 BPM。
/// @return 空值表示已捕获完整基线，否则返回拒绝原因。
/// @details 对象查找只走一次注册表，多个 update/delete 不重复扫描同一谱面。
/// @note 用尝试锁处理编辑繁忙；调用方仍可在同一修订上重试。
const char* captureBaseline(
    EditPlan&                                                plan,
    const std::unordered_map<std::string_view, std::size_t>& targets,
    bool needsTempo, std::vector<Editor::ChartTimingPoint>& tempo,
    double& fallbackBpm)
{
    const auto&            engine = EditorEngine::instance();
    const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    if ( !lock.owns_lock() ) return "Editor is busy. Retry this preview.";
    const auto* target =
        openChartNoteTarget(engine, plan.m_chartId, plan.m_generation);
    if ( !target ) return "The requested chart generation is not open.";
    const auto& ctx = target->getContext();
    // 所有计划仅作用于可写本地谱面，联机权威结果尚未提供批次回执。
    if ( engine.isTemporaryProjectOpen() ||
         target->isCollaborationClipboardIsolated() ||
         ctx.collaborationProject )
        return "Batch editing requires a writable local chart.";
    if ( ctx.actionStack.captureSaveRevision() != plan.m_revision )
        return "Chart revision changed. Read the chart and preview again.";
    if ( hasActiveGesture(ctx) )
        return "Finish the current gesture or editing lesson.";
    // 逻辑载荷使用模型控制块识别重载，不用文件路径或可能被复用的裸指针。
    // 保存本次轨道数量，之后即使所有操作仍在范围内也须复核布局一致。
    plan.m_source     = ctx.currentBeatmap;
    plan.m_trackCount = ctx.trackCount;
    // 只有存在拍位输入才复制红线；秒数批次不接触时间线组件。
    // 仍需绑定整张谱面修订，使客户端容易解释连续预览间的冲突。
    if ( needsTempo ) {
        // 捕获实际红线；节奏投影在释放锁之后计算。
        tempo       = captureChartTempoPoints(ctx);
        fallbackBpm = Editor::chartBeatFallbackBpm(
            ctx.currentBeatmap->m_baseMapMetadata.preference_bpm);
    }
    // 纯创建不查实体，不需要为大型谱面的无关音符付出扫描成本。
    if ( targets.empty() ) return nullptr;

    // 一次遍历定位本批所有已有身份。导入数据若存在重复 ID 则拒绝歧义。
    const auto view = ctx.noteRegistry.view<const NoteComponent>();
    for ( const auto entity : view ) {
        const auto& note  = view.get<const NoteComponent>(entity);
        const auto  found = targets.find(note.m_collaborationId);
        if ( found == targets.end() ) continue;
        // before 首次出现同步锁存该实体的句柄；再次出现同 ID 则拒绝歧义。
        // 后续不会把误匹配的草稿或折线子节点当作正式 Note/Hold。
        auto& change = plan.m_changes[found->second];
        if ( !matches(note, change) || change.m_before )
            return "Object identity is ambiguous or is not a matching root "
                   "Note/Hold.";
        change.m_entity = entity;
        change.m_before = geometry(note);
    }
    // 找不到已有对象是整批拒绝；不能让缺失项在执行时自动退化成创建。
    for ( const auto& [id, index] : targets ) {
        if ( !plan.m_changes[index].m_before )
            return "An editable object is missing from the chart.";
    }
    return nullptr;
}

/// @brief 在同一红线投影中换算两端，冻结写入时的实际秒数。
/// @param op 已通过结构校验的创建或更新操作。
/// @param before 已有物件的几何；创建无前态。
/// @param lanes 预览时捕获的玩家轨数量。
/// @param rows 由该基线上的红线计算的拍段投影。
/// @param fallbackBpm 无有效红线时的源谱面首选 BPM。
/// @return 更新后完整几何，坐标无解、越轨或长条反向时为空。
/// @note 秒和拍位允许混用于不同端点，提交时仍复核预览所使用的修订。
std::optional<Geometry> makeAfter(
    const Operation& op, std::optional<Geometry> before, int lanes,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm)
{
    const auto resolve =
        [&](const Position& position) -> std::optional<double> {
        if ( const auto* seconds = std::get_if<double>(&position) )
            return *seconds;
        return resolveChartBeatTime(
            rows, fallbackBpm, std::get<Editor::ChartBeatPosition>(position));
    };
    // 更新以真实旧值为起点，避免遗漏字段时意外将音符移到第零轨或零秒。
    // Hold 的尾点由确定后的起点换算，因而可以在一次操作内同时改动两端。
    auto after = before.value_or(Geometry{});
    if ( op.m_lane ) after.m_lane = *op.m_lane;
    if ( op.m_start ) {
        const auto start = resolve(*op.m_start);
        if ( !start ) return std::nullopt;
        after.m_time = *start;
    }
    // 尾点输入先换算为源谱面秒数，再用起点计算持续时间。
    // 只修改轨道或起点时沿用持续时间，能表达整体移动而无需重新采样尾点。
    if ( op.m_end ) {
        const auto end = resolve(*op.m_end);
        if ( !end ) return std::nullopt;
        after.m_duration = *end - after.m_time;
    }
    // 移动 Hold 的起点而不指定终点时保留长度；调整后必须仍有独立可表示的尾点。
    if ( after.m_lane < 0 || after.m_lane >= lanes ||
         !validSeconds(after.m_time) ||
         (op.m_type == NoteType::HOLD &&
          (!validSeconds(after.m_time + after.m_duration) ||
           after.m_time + after.m_duration <= after.m_time)) )
        return std::nullopt;
    return after;
}

/// @brief 把冻结几何编码为预览差异；null 表示这一侧不存在对象。
/// @param geometry 已冻结的前态或后态。
/// @return 固定字段的几何对象；输出中的 null 和省略字段语义不同。
/// @note 起点和时长均为秒，返回值无需了解谱面导出格式。
Json geometryJson(const std::optional<Geometry>& geometry)
{
    if ( !geometry ) return nullptr;
    return { { "timeSeconds", geometry->m_time },
             { "durationSeconds", geometry->m_duration },
             { "lane", geometry->m_lane } };
}

/// @brief 登记完成的预览，在容量内保留排队任务和可重连的近期结果。
/// @param plan 所有领域检查均完成的计划；函数设置它的公开 ID。
/// @return 目录有容量时发布计划；全部为 Pending 时显式拒绝本次预览。
/// @details ID 在锁内先分配后插入，其他连接不能看到半构造的计划。
bool rememberPlan(const std::shared_ptr<EditPlan>& plan)
{
    auto&                 catalog = plans();
    const std::lock_guard lock(catalog.m_mutex);
    if ( catalog.m_items.size() == MAX_PLANS ) {
        // 在途任务不可逐出，否则客户端失去已接受操作的追踪方式。
        const auto discard =
            std::ranges::find_if(catalog.m_items, [](const auto& candidate) {
                return candidate->m_state.load(std::memory_order_acquire) !=
                       EditState::Pending;
            });
        if ( discard == catalog.m_items.end() ) return false;
        catalog.m_items.erase(discard);
    }
    // 使用已有进程盐和单调计数器，旧连接在编辑器重启后不会误认新计划。
    plan->m_id = "edit-" + makeNoteCollaborationId();
    catalog.m_items.push_back(plan);
    return true;
}
}  // namespace

/// @brief 队列生命周期独立于连接；命令因关闭或权限被丢弃时结束回执。
/// @details 瞬态命令只能由逻辑线程消费一次。任务被会话权限门直接拒绝、
/// 清理命令队列或关闭谱面时，最终析构路径把同一回执从 pending 变为失败。
/// 已经完成应用的任务销毁时保持成功或冲突，查询不依赖命令对象仍存活。
struct ChartEditJob {
    /// @brief 编辑执行期间保活差异和回执。
    std::shared_ptr<EditPlan> m_plan;
    /// @brief 最后一个命令引用结束后，Pending 只能表示没有消费。
    /// @warning 仅显式命令消费或队列回收时检查原子状态；不访问目录锁或文件。
    /// @note 最后一个命令所有者释放后才运行，不会与仍在执行的命令争写结果。
    ~ChartEditJob()
    {
        if ( m_plan->m_state.load(std::memory_order_acquire) ==
             EditState::Pending )
            m_plan->finish(EditState::Failed,
                           "The target session closed or rejected this edit.");
    }
};

/// @brief 预览一组变更并分配幂等计划标识；不分配实体及历史项。
/// @param args 必填显式会话、修订及一个非空操作数组。
/// @return 冻结后的 before/after 和可提交 ID，拒绝时带明确错误。
/// @details 先解析所有请求，再捕获同次会话内的已有对象和必要红线；
/// 最后一段在会话锁外冻结坐标并序列化差异。中间阶段不更新谱面。
/// @note 有效预览仍可能被后续编辑或重载做废，提交时重新复核。
/// @warning 只供低频工具请求调用，任何阶段都不等待逻辑线程完成一帧。
Json previewChartEdit(const Json& args)
{
    // 统一校验外层协议形状，避免能被 JSON 转换但无法与历史修订比较的数字。
    // 即使没有可读取的目标谱面，也先拒绝空批次或超出执行预算的请求。
    const auto chartId    = text(args, "chartId");
    const auto generation = text(args, "generation");
    const auto revision   = args.find("baseRevision");
    const auto operations = args.find("operations");
    if ( args.size() != 4 || chartId.empty() || generation.empty() ||
         revision == args.end() || !revision->is_number_integer() ||
         (!revision->is_number_unsigned() &&
          revision->get<std::int64_t>() < 0) ||
         operations == args.end() || !operations->is_array() ||
         operations->empty() || operations->size() > MAX_OPERATIONS )
        return fail(
            "Provide chartId, generation, baseRevision and 1 to 128 "
            "operations.");

    auto plan          = std::make_shared<EditPlan>();
    plan->m_chartId    = chartId;
    plan->m_generation = generation;
    plan->m_revision   = revision->get<std::uint64_t>();
    std::vector<Operation> parsed;
    parsed.reserve(operations->size());
    plan->m_changes.reserve(operations->size());
    // 键借用仍由本次 RPC 拥有的原始字符串；真正的计划另持有独立副本。
    // 这样可以在会话锁外完成索引分配，回执在请求结束后也能独立存活。
    std::unordered_map<std::string_view, std::size_t> targets;
    bool                                              needsTempo = false;
    for ( const auto& value : *operations ) {
        const auto op = parseOperation(value);
        if ( !op )
            return { { "error", op.error() }, { "index", parsed.size() } };
        // 每个已有对象只允许一个操作，可在同一个 update 中同时修改轨道和两端。
        if ( !op->m_objectId.empty() &&
             !targets.emplace(op->m_objectId, parsed.size()).second )
            return { { "error", "Each objectId may occur only once." },
                     { "index", parsed.size() } };
        needsTempo |=
            (op->m_start &&
             std::holds_alternative<Editor::ChartBeatPosition>(*op->m_start)) ||
            (op->m_end &&
             std::holds_alternative<Editor::ChartBeatPosition>(*op->m_end));
        plan->m_changes.push_back({ std::string(op->m_objectId),
                                    std::string(op->m_ref),
                                    std::string(op->m_name),
                                    entt::null,
                                    op->m_type });
        parsed.push_back(*op);
    }
    std::vector<Editor::ChartTimingPoint> tempo;
    double                                fallbackBpm{};
    if ( const auto* reason =
             captureBaseline(*plan, targets, needsTempo, tempo, fallbackBpm) )
        return fail(reason);
    // 共用只读查询的分段规则；两端经过相同的拍号变化与曲线处理。
    // 大量依赖同一模板红线的操作共享一次排序及投影。
    const auto rows = Editor::projectChartTimeline(
        std::move(tempo), Editor::ChartTimelineKind::Bpm);
    // 几何验证使用同一份捕获的红线，更新不读取下一帧刚发生的新 BPM。
    // 物件 diff 在锁外构造；客户端可能收到已经过时的合法预览，由提交复核。
    auto diff = Json::array();
    for ( std::size_t index = 0; index < parsed.size(); ++index ) {
        const auto& op     = parsed[index];
        auto&       change = plan->m_changes[index];
        if ( !op.m_delete ) {
            // 任何一项不满足领域几何，整批都不会登记成可提交计划。
            change.m_after = makeAfter(
                op, change.m_before, plan->m_trackCount, rows, fallbackBpm);
            if ( !change.m_after || change.m_after == change.m_before )
                return { { "error",
                           "Invalid or unchanged geometry for the selected "
                           "track or beat." },
                         { "index", index } };
        }
        Json row{ { "index", index },
                  { "op", change.m_operation },
                  { "before", geometryJson(change.m_before) },
                  { "after", geometryJson(change.m_after) } };
        // 只有已有物件的 ID 已确定，新建的实际身份只能从成功回执取得。
        // ref 作为调用者自己的关联字段，不参与任何实际对象定位。
        if ( !change.m_objectId.empty() ) row["objectId"] = change.m_objectId;
        if ( !change.m_ref.empty() ) row["ref"] = change.m_ref;
        diff.push_back(std::move(row));
    }
    // 前面任何一项失败都没有可执行 ID，也不会占用有界计划目录。
    if ( !rememberPlan(plan) ) return fail("Edit queue is full.");
    return { { "state", "prepared" },
             { "planId", plan->m_id },
             { "baseRevision", plan->m_revision },
             { "changes", std::move(diff) } };
}

/// @brief 原子取得一次排队权；已排队或完成的计划重试返回同一编号。
/// @param args 仅允许已发布的 planId，不可携入一份新差异覆盖旧计划。
/// @return 接收时返回稳定操作编号；结果由 edit_result 查询。
/// @details 先用目录观察重复提交；首次提交先尝试取得会话锁，随后复核目录。
/// Pending 在队列投递前发布，其他客户端只会得到同一操作编号。
/// @warning 无阻塞等待会话；自始至终不反向持有目录锁获取会话。
Json commitChartEdit(const Json& args)
{
    const auto id = text(args, "planId");
    if ( id.empty() || args.size() != 1 ) return fail("Provide planId.");
    auto&      catalog  = plans();
    const auto accepted = [&] {
        return Json{ { "state", "accepted" }, { "operationId", id } };
    };
    {
        // 已提交的重试无需等待会话，且切谱后仍可通过原编号查询。
        const std::lock_guard lock(catalog.m_mutex);
        const auto            item = findPlan(catalog, id);
        if ( item == catalog.m_items.end() )
            return fail("Unknown or expired edit plan.");
        if ( (*item)->m_state.load(std::memory_order_acquire) !=
             EditState::Prepared )
            return accepted();
    }
    const auto&            engine = EditorEngine::instance();
    const std::unique_lock sessionLock(engine.getSessionMutex(),
                                       std::try_to_lock);
    if ( !sessionLock.owns_lock() )
        return fail("Editor is busy. Retry this unqueued commit.");

    // 指针只在会话锁保护下借用。离开目录锁后再 enqueue，避免队列析构
    // 及权限检查反向经过目录，让终态观察可以独立完成。
    std::shared_ptr<ChartEditJob> job;
    BeatmapSession*               target = nullptr;
    {
        // 计划可能已被另一连接提交或淘汰，持锁复核后再更改状态。
        const std::lock_guard lock(catalog.m_mutex);
        const auto            item = findPlan(catalog, id);
        if ( item == catalog.m_items.end() )
            return fail("Unknown or expired edit plan.");
        // 目录在尝试获取会话前曾被释放，因此这一轮状态检查决定唯一排队者。
        const auto& plan = *item;
        if ( plan->m_state.load(std::memory_order_acquire) !=
             EditState::Prepared )
            return accepted();
        target =
            openChartNoteTarget(engine, plan->m_chartId, plan->m_generation);
        if ( !target )
            return fail("The requested chart generation is no longer open.");
        if ( engine.isTemporaryProjectOpen() ||
             target->isCollaborationClipboardIsolated() )
            return fail("Batch editing requires a writable local chart.");
        job         = std::make_shared<ChartEditJob>();
        job->m_plan = plan;
        plan->m_state.store(EditState::Pending, std::memory_order_release);
    }
    // 只持会话锁投递；权限门可能立即释放载荷，此时析构会完成失败回执。
    target->pushCommand(CmdApplyChartEdit{ std::move(job) });
    return accepted();
}

/// @brief 轮询独立回执；终态下可关联新建对象和原始操作下标。
/// @param args 编辑提交返回的 operationId，与预览 ID 对应。
/// @return 当前阶段，成功时包含对象映射和执行后修订。
/// @details 快速借用目录持有的所有权，释放目录锁后再编码终态详情。
/// 支持在第一次响应未送达时重新查询，不删除回执也不触发执行。
Json readChartEditResult(const Json& args)
{
    const auto id = text(args, "operationId");
    if ( id.empty() || args.size() != 1 ) return fail("Provide operationId.");
    // 从目录提取一个强引用以完成该次响应，允许同时有新预览淘汰旧槽位。
    // 锁释放后，全量回执编码不会拖延后续提交者取得计划锁。
    const auto plan = [&]() -> std::shared_ptr<EditPlan> {
        auto&                 catalog = plans();
        const std::lock_guard lock(catalog.m_mutex);
        const auto            item = findPlan(catalog, id);
        return item == catalog.m_items.end() ? nullptr : *item;
    }();
    if ( !plan ) return fail("Unknown or expired edit operation.");
    Json result{ { "operationId", id } };
    // acquire 之后才读取执行线程写入的详情；Prepared 和 Pending 没有详情。
    switch ( plan->m_state.load(std::memory_order_acquire) ) {
    case EditState::Prepared: result["state"] = "prepared"; break;
    case EditState::Pending: result["state"] = "pending"; break;
    case EditState::Conflict:
        result["state"]   = "conflict";
        result["message"] = plan->m_error;
        break;
    case EditState::Failed:
        result["state"]   = "failed";
        result["message"] = plan->m_error;
        break;
    case EditState::Succeeded: {
        result["state"]    = "succeeded";
        result["revision"] = plan->m_resultRevision;
        auto changes       = Json::array();
        for ( std::size_t index = 0; index < plan->m_changes.size(); ++index ) {
            const auto& change = plan->m_changes[index];
            Json        row{ { "index", index },
                             { "objectId",
                               change.m_before ? change.m_objectId
                                               : plan->m_newIds[index] } };
            if ( !change.m_ref.empty() ) row["ref"] = change.m_ref;
            changes.push_back(std::move(row));
        }
        result["changes"] = std::move(changes);
        break;
    }
    }
    return result;
}

/// @brief 在会话队列上全量复核，最终只提交一个 BatchNoteAction。
/// @param ctx 会话命令当前绑定的独占逻辑上下文。
/// @param cmd 独立拥有排队状态和冻结后的变更计划。
/// @param collaborating 当前会话已经切入联机，须在逻辑消费点重新复核。
/// @details 先检查模型、修订、轨道数和每一项目标，再构造前后快照。
/// 所有合法条目交给同一个历史动作，正常编辑观察者只接受一次 Objects 变更。
/// @warning 仅处理显式出队命令；只访问本批实体，不等网络、文件或目录锁。
void applyChartEdit(SessionContext& ctx, const CmdApplyChartEdit& cmd,
                    bool collaborating)
{
    if ( !cmd.m_job ) return;
    auto& plan = *cmd.m_job->m_plan;
    // 任何检查失败时都还没有分配实体或改动历史。
    if ( collaborating || ctx.collaborationProject ||
         EditorEngine::instance().isTemporaryProjectOpen() ||
         hasActiveGesture(ctx) ) {
        plan.finish(EditState::Failed,
                    "The chart is no longer writable or has an active editing "
                    "gesture.");
        return;
    }
    // 任何已提交或已撤销的编辑都会推进修订，哪怕几何碰巧回到原值。
    // 计划不能跨过这种历史边界，否则重试可能应用到意料之外的时间线。
    if ( !ctx.currentBeatmap ||
         plan.m_source.owner_before(ctx.currentBeatmap) ||
         ctx.currentBeatmap.owner_before(plan.m_source) ||
         ctx.actionStack.captureSaveRevision() != plan.m_revision ||
         ctx.trackCount != plan.m_trackCount ) {
        plan.finish(
            EditState::Conflict,
            "The chart changed after preview; read it and preview again.");
        return;
    }
    auto& reg = ctx.noteRegistry;
    // 此轮只读，不允许边检查边分配实体。越靠后的无效项也能阻止整批应用。
    // 由冻结句柄直接访问组件，提交阶段不会为验证计划重新遍历整个谱面。
    for ( const auto& change : plan.m_changes ) {
        if ( !change.m_before ) continue;
        const auto* note = reg.try_get<const NoteComponent>(change.m_entity);
        // 修订之外再核对实体身份及几何，避免历史重建或临时替换误写旧句柄。
        if ( !note || !matches(*note, change) ||
             geometry(*note) != *change.m_before ) {
            plan.finish(EditState::Conflict,
                        "An object changed after preview; preview again.");
            return;
        }
    }

    // 全部验证后才建立动作快照，新建实体先分配空句柄以便从动作后读取真实 ID。
    // 更新从当前完整组件复制，只修改几何；删除记录选中状态供撤销准确恢复。
    std::vector<BatchNoteAction::Entry> entries;
    entries.reserve(plan.m_changes.size());
    std::vector<std::pair<std::size_t, entt::entity>> created;
    // 预留全操作下标空间，实际 ID 在身份由动作生成之后写入相同下标。
    // 逻辑线程填充时尚未发布终态，读端只能看到 Pending。
    plan.m_newIds.resize(plan.m_changes.size());
    for ( std::size_t index = 0; index < plan.m_changes.size(); ++index ) {
        const auto&            change = plan.m_changes[index];
        BatchNoteAction::Entry entry{ .entity = change.m_entity };
        if ( change.m_before ) {
            entry.before = reg.get<const NoteComponent>(change.m_entity);
        } else {
            entry.entity = reg.create();
            created.emplace_back(index, entry.entity);
        }
        // 复制完整当前组件应用更新，可保留预览不暴露的注释、采样和配色。
        // 新建走默认组件，与既有普通 Note 动作一致，不继承用户当前画笔。
        if ( change.m_after ) {
            entry.after               = entry.before.value_or(NoteComponent{});
            entry.after->m_type       = change.m_type;
            entry.after->m_timestamp  = change.m_after->m_time;
            entry.after->m_duration   = change.m_after->m_duration;
            entry.after->m_trackIndex = change.m_after->m_lane;
            // 删除会移除选择组件；撤销时用下方快照恢复，仅改几何时保持原选择。
        } else if ( const auto* interaction =
                        reg.try_get<const InteractionComponent>(
                            entry.entity) ) {
            entry.beforeSelected = interaction->isSelected;
        }
        entries.push_back(std::move(entry));
    }
    // 一个动作只推进一次编辑修订；索引、脏标记和撤销均走既有编辑器路径。
    // 无需归并多条独立历史，下一次 Undo 直接取到整个批次。
    ctx.actionStack.pushAndExecute(
        std::make_unique<BatchNoteAction>(std::move(entries),
                                          "MCP Note/Hold Edit"),
        ctx);
    // 动作已经为所有新建对象提供协作逻辑 ID，撤销与重做继续使用该身份。
    // 直接回读本批分配的实体，无需再次从排序索引推断哪个对象是本批新增。
    for ( const auto& [index, entity] : created )
        plan.m_newIds[index] =
            reg.get<const NoteComponent>(entity).m_collaborationId;
    // 回执记录动作实际入栈后的修订，不让客户端从预览修订推测执行成功。
    // 完成标志在此之后发布，查询不会读到未生成的对象映射。
    plan.m_resultRevision = ctx.actionStack.captureSaveRevision();
    plan.finish(EditState::Succeeded);
}
}  // namespace MMM::Logic
