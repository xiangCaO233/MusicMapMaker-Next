#include "logic/ChartNoteService.h"

#include "common/LogicCommands.h"
#include "logic/BeatmapSession.h"
#include "logic/ChartReadService.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectController.h"
#include "logic/ProjectUiState.h"
#include "logic/SessionTypes.h"
#include "logic/ecs/components/TimelineComponent.h"
#include "logic/session/NoteAction.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ChartTimeline.h"


#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

/// @file ChartNoteService.cpp
/// @brief 将外部查询和写命令接入现有编辑事务。
/// @details 公开参数不会变成文件路径或实体句柄。只读入口沿用工程目录键，
/// 写入入口使用已打开会话的代次，命令不引用接收请求的 JSON 或虚拟机。
/// 处理顺序由会话队列维护，写入回执只反映本地执行，不替代协作服务器回执。
namespace MMM::Logic
{
namespace
{
/// @brief MCP 与 Lua 使用相同的结构化值，格式化留给各自入口。
using Json = nlohmann::json;

/// @brief 允许短时轮询近期结果，同时限制会话积压和结果保留数量。
constexpr std::size_t MAX_NOTE_RECEIPTS = 64;

/// @brief 锁外读取一条写入回执。命令写入结果后单向发布完成。
/// @details 登记者写标识和轨道，逻辑线程或命令析构路径写终态。
/// 回执表可以在写请求结束后继续服务轮询，旧记录无权再次执行命令。
struct NoteReceipt {
    std::string m_id;       ///< 对外字符串避免客户端数字精度限制。
    int         m_lane{};   ///< 已验证的玩家轨道，提交后不可修改。
    double      m_time{};   ///< 逻辑线程实际写入的秒值。
    const char* m_error{};  ///< 静态出错文本，成功时为空。
    /// @warning 仅操作提交、低频回执查询和执行边沿访问；release/acquire
    /// 发布上述结果。
    std::atomic<bool> m_done{ false };
};

/// @brief 回执地址独立于 Session 和传输请求；查询不接触可变谱面。
/// @details 尚未执行的回执不能逐出，否则客户端无法区分排队与丢失。
/// 同启停或切谱无绑定关系，但保留的是普通结果值，不持有谱面或资源引用。
/// 绑定到 MCP 偏好开关的是 TCP 监听，Lua 调用仍可在本机使用此表。
/// 不留谱面标题、绝对路径或实体句柄，回执里只有接受操作的必要结果。
struct NoteReceipts {
    std::mutex m_mutex;  ///< 只保护登记、查找、终态回收，不在动作执行期间持有。
    std::deque<std::shared_ptr<NoteReceipt>>
                  m_items;   ///< 先淘汰最早的终态结果。
    std::uint64_t m_next{};  ///< 进程内单调操作编号，由目录锁保护。
};

/// @brief 低频工具入口共用进程内的小型回执表。
/// @return 多个本机入口观察同一有界目录。会话身份由命令独立验证。
NoteReceipts& noteReceipts()
{
    static NoteReceipts receipts;
    return receipts;
}

/// @brief 公共错误以相同字段交付给 MCP 和 Lua。
/// @param reason 当前工具请求的失败原因，生命周期为静态文本。
/// @return 与执行失败回执不同，本次请求本身无法接受时返回 error。
Json fail(const char* reason)
{
    return { { "error", reason } };
}

/// @brief 合法选择键和操作 ID 均用非空字符串，不作数字转换。
/// @param args 被传输层一次性解析的参数对象。
/// @param field 固定工具字段名称，不接受路径求值或脚本访问。
/// @return 借用 args 的字符串，作用域不得越过当前工具调用。
std::string_view text(const Json& args, const char* field)
{
    const auto found = args.find(field);
    return found != args.end() && found->is_string()
               ? std::string_view(found->get_ref<const std::string&>())
               : std::string_view{};
}

}  // namespace

/// @brief 将当前时间线复制为可用于查询端和写入端的统一红线输入。
/// @warning 只在一条已出队的拍位写入命令执行时调用。
/// @param ctx 正由逻辑线程持有的会话上下文。
/// @return 原始 BPM 定义的值列表，可安全排序而不重排 ECS。
/// @note 消费时直接看当前命令序列已经应用的红线，不能借用一帧前的画布数据。
std::vector<Editor::ChartTimingPoint> captureChartTempoPoints(
    const SessionContext& ctx)
{
    const auto view = ctx.timelineRegistry.view<const TimelineComponent>();
    std::vector<Editor::ChartTimingPoint> points;
    // 预留实际事件的上界；曲线只复制定义，后续不会合成逐帧采样表。
    points.reserve(view.size());
    for ( const auto entity : view ) {
        // 读取 ECS 值而不是 BeatMap 持久化列表，因为后者可能仍待当前帧同步。
        const auto& timing = view.get<const TimelineComponent>(entity);
        // 使用已写红线，画布曲线的采样点不能成为额外的节拍起点。
        if ( timing.m_effect == TimingEffect::BPM )
            points.push_back(
                Editor::makeChartTimingPoint(timing.m_timestamp,
                                             timing.m_value,
                                             timing.m_effect,
                                             timing.m_metadata,
                                             timing.m_interpolation));
    }
    return points;
}

/// @brief 先从小节坐标定位拍号，再在所在 BPM 段反解时间。
/// @details 拍号取 chart_timeline 的半开分段；拍号变化在同一拍号域内连续。
/// 小节拍数变化处另起小节，旧小节不足整小节也计入编号。
/// @param rows 投影生成的有序 BPM 行，调用方不会传入效果时间线。
/// @param fallbackBpm 若缺少红线，使用调用方从同一谱面观察到的首选值。
/// @param position 已验证分母和小节编号的整数坐标。
/// @return 目标秒数；输入指向截断区间或不可表示位置时返回空。
/// @note BPM 段内的拍号由已有投影累计，本函数不重新发明相位取整规则。
/// @warning 显式调用才扫描红线，渲染、鼠标吸附和普通 update 不调用此函数。
std::optional<double> resolveChartBeatTime(
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm,
    const Editor::ChartBeatPosition& position)
{
    // 不假设所有格式都携带拍号，缺省规则只在已有数据不能确定时使用。
    constexpr int DEFAULT_METER = 4;
    // 用拍号范围跳过整段小节，不逐小节迭代，也不累加浮点时间。
    double meterAnchorBeat    = 1;
    double meterAnchorMeasure = 1;
    int    meter              = DEFAULT_METER;
    // 仅在查询命中被截短的小节时需要保留下一次改拍号的边界。
    // 小节锚点和拍号锚点都用整数值推进，后者由现有投影给出。
    std::optional<double> nextMeterBeat;
    for ( const auto& row : rows ) {
        const auto& segment = *row.m_tempo;
        // 同刻较早的红线不占拍，既不能改变有效拍速，也不能重置小节。
        if ( (segment.m_endTime && *segment.m_endTime <= row.m_point.m_time) ||
             !row.m_point.m_beatsPerMeasure )
            continue;
        // 缺字段继承当前拍号。重复写同一拍号的红线只重置拍内相位。
        // 重置相位不会凭空新增小节，因此原拍号跨普通 BPM 切换保留。
        const auto nextMeter = *row.m_point.m_beatsPerMeasure;
        if ( nextMeter == meter ) continue;
        if ( segment.m_firstBeat > meterAnchorBeat ) {
            // 小节已经写过一部分时，该小节仍占一个编号。
            // 整小节边界不额外加一，否则下一红线所在小节会错位。
            const double nextMeasure =
                meterAnchorMeasure +
                std::ceil((segment.m_firstBeat - meterAnchorBeat) / meter);
            // 请求在切换之前时，后续拍号不会再影响它的小节起点。
            if ( position.m_measure < nextMeasure ) {
                nextMeterBeat = segment.m_firstBeat;
                break;
            }
            meterAnchorMeasure = nextMeasure;
        }
        // 目标仍在改拍号处或之后，继续在新拍长规则下定位。
        // 新锚点以这条红线的整拍开始，避免前小节残余被带入。
        meterAnchorBeat = segment.m_firstBeat;
        meter           = nextMeter;
    }
    if ( position.m_beat > static_cast<std::uint32_t>(meter) )
        return std::nullopt;
    // 先确认小节内部拍号，再以上一个锚点推导全局整数拍位。
    // 在寻找段落前保留整数与分数，避免长谱高分母带来的舍入损失。
    const double wholeBeat = meterAnchorBeat +
                             (position.m_measure - meterAnchorMeasure) * meter +
                             position.m_beat - 1;
    // 这里是分数字段第一次做浮点除法，之后使用段内相对拍数换算。
    // 不先转换成整数毫秒，避免高分母或非整数 BPM 产生可见偏移。
    const double fraction =
        static_cast<double>(position.m_numerator) / position.m_denominator;
    if ( !std::isfinite(wholeBeat) ) return std::nullopt;
    // 无红线时沿用谱面首选 BPM，零秒视为第一小节第一拍。
    if ( rows.empty() ) return (wholeBeat - 1 + fraction) * 60.0 / fallbackBpm;
    // 最后一个 firstBeat 不大于目标者包含该拍。重合红线使用最后一条。
    const auto next = std::upper_bound(
        rows.begin(), rows.end(), wholeBeat, [](double beat, const auto& item) {
            return beat < item.m_tempo->m_firstBeat;
        });
    if ( next == rows.begin() ) return std::nullopt;
    // 上界搜索在相同拍号后结束，选择同刻真正生效的红线。
    const auto& row = *std::prev(next);
    // 拍号可能落在换拍号时截短的小节尾部，不能借用新拍号定义的下一小节。
    if ( nextMeterBeat && wholeBeat >= *nextMeterBeat ) return std::nullopt;
    // 小节定位只依赖整数拍号，时间换算才读取曲线和 BPM。
    const auto& point = row.m_point;
    const auto& tempo = *row.m_tempo;
    // 与画布吸附共用曲线反解，整数差先算再加分拍，避免消去微小分拍。
    const double localBeat = wholeBeat - tempo.m_firstBeat + fraction;
    // 曲线可能在下一条红线前结束，同一编辑器反解函数负责常量尾段。
    // 速度、Jump 和 Stop 影响画布表现，不参与此处的源谱面秒坐标。
    const auto time =
        timelineTimeAtBeat(TimelineComponent{ point.m_time,
                                              TimingEffect::BPM,
                                              point.m_value,
                                              {},
                                              point.m_interpolation },
                           localBeat,
                           fallbackBpm);
    // 在拍中段重置红线时，旧拍超过切换时间的分拍点不存在。
    if ( !std::isfinite(time) || (tempo.m_endTime && time >= *tempo.m_endTime) )
        return std::nullopt;
    return time;
}

/// @brief 写入载荷固定在指定谱面模型，不因焦点变化或重载重新寻址。
struct ChartNoteJob {
    std::weak_ptr<BeatMap>
        m_source;  ///< 仅比较控制块，不让待执行任务保活谱面。
    std::variant<double, Editor::ChartBeatPosition>
        m_position;  ///< 秒或精确拍内分数。
    std::shared_ptr<NoteReceipt>
        m_receipt;  ///< 活跃命令保活回执直到完成或拒绝。

    /// @brief 权限门禁或会话关闭使队列丢弃命令时，也发布终态。
    /// @note 入队边界和消费边界都可拒绝命令。最后一个命令引用销毁前，
    /// 不会与仍持有引用的执行器并发写同一个回执。
    ~ChartNoteJob()
    {
        if ( !m_receipt->m_done.load(std::memory_order_acquire) )
            finish(0.0, "Note was rejected or the target chart closed.");
    }

    /// @brief 单次发布实际结果；随后查询只读回执。
    /// @param time 仅成功时可用，即已交给 NoteAction 的秒值。
    /// @param error 失败的静态文本，空值表示本地编辑动作已实际执行。
    /// @pre 执行器或最终析构者仅发布一次终态。
    void finish(double time, const char* error = nullptr) const
    {
        m_receipt->m_time  = time;
        m_receipt->m_error = error;
        // 终态发布后不得再改字段，轮询线程不需要进入会话临界区。
        m_receipt->m_done.store(true, std::memory_order_release);
    }
};

/// @brief 为可读的工程谱面定位指定拍位，不改变焦点或加载状态。
/// @param args 工程目录键和 1 起点拍位，不读取任意宿主文件。
/// @return 实际时间、来源及工程键，查询失败返回 error。
/// @details 该入口既接受当前实时红线，也可解析关闭谱面；闭合来源在回包中标识。
nlohmann::json resolveChartBeat(const Json& args)
{
    const auto key = text(args, "projectKey");
    // 查询和写入共用解析入口，避免同一分数在两个适配器中有不同解释。
    const auto position = Editor::parseChartBeatPosition(args);
    if ( key.empty() || !position ||
         args.size() != (args.contains("subdivision") ? 4 : 3) )
        return fail(
            "Provide projectKey, measure, beat and optional subdivision n/d.");
    // 已打开谱面读 ECS，关闭项由既有目录查找约束到同一工程。
    const auto timeline =
        readProjectTimeline(key, Editor::ChartTimelineKind::Bpm);
    if ( !timeline ) return fail("The selected chart timeline is unavailable.");
    // 按值接收来源，时间运算不需要继续持有编辑器的会话锁。
    const auto time = resolveChartBeatTime(
        timeline->m_rows, timeline->m_fallbackBpm, *position);
    if ( !time ) return fail("Beat position does not exist in this chart.");
    return { { "projectKey", key },
             { "timeSeconds", *time },
             { "source", timeline->m_source } };
}

/// @brief 验证输入与谱面代次，成功后只提交一条编辑命令。
/// @param args 显式打开代次、零基轨道和互斥的两种坐标形状。
/// @return 已登记的操作 ID，或拒绝时的 error。accepted 不代表动作已执行。
/// @note 保存、撤销与权威协作改写仍由编辑器现有流程处理。
nlohmann::json submitChartNote(const Json& args)
{
    const auto chartId    = text(args, "chartId");
    const auto generation = text(args, "generation");
    // 工具不采纳悬停轨道、当前画笔样本或 UI 选择。
    // 轨道与会话身份一起验证，只接受正式玩家轨。
    const auto laneArg = args.find("lane");
    if ( chartId.empty() || generation.empty() || laneArg == args.end() ||
         !laneArg->is_number() )
        return fail(
            "Provide chartId, generation and a zero-based player lane.");
    // Lua 会以 double 表示整数，先检查范围再转为编辑器索引。
    const double lane = laneArg->get<double>();
    if ( !(lane >= 0 && lane <= std::numeric_limits<int>::max() &&
           std::trunc(lane) == lane) )
        return fail("Lane must be a non-negative integer.");

    // 两种定位互斥，不能在非法秒值出现时悄悄回退成拍号写入。
    // 明确保存输入选择，逻辑执行时可跳过无关的红线计算。
    std::variant<double, Editor::ChartBeatPosition> position;
    if ( const auto seconds = args.find("timeSeconds");
         seconds != args.end() ) {
        // 独立的时间输入路径原样保存秒值，禁止把输入误吸附到邻拍。
        if ( args.size() != 4 || !seconds->is_number() )
            return fail(
                "Use timeSeconds by itself or use measure, beat and "
                "subdivision.");
        // 既有存档会把秒换算到毫秒，避免序列化前出现无穷数值。
        const auto time = seconds->get<double>();
        if ( !std::isfinite(time) || time < 0 ||
             time > std::numeric_limits<double>::max() / 1000.0 )
            return fail(
                "timeSeconds must be a finite non-negative chart time.");
        position = time;
    } else {
        const auto beat = Editor::parseChartBeatPosition(args);
        if ( !beat || args.size() != (args.contains("subdivision") ? 6 : 5) )
            return fail(
                "Provide timeSeconds or measure, beat and optional subdivision "
                "n/d.");
        // 坐标留到逻辑线程按实际执行顺序换算，避免使用过期红线。
        position = *beat;
    }

    // 目标代次验证与投递保持在同一临界区；焦点变化不改变目标会话。
    // 若逻辑线程正处理可变状态，返回尚未排队的错误，调用方可安全重试。
    const auto&            engine = EditorEngine::instance();
    const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    if ( !lock.owns_lock() )
        return fail("Editor is busy. Retry this unqueued request.");
    // 临时包允许读取，写入必须遵守现有项目只读约定。
    // 提交者可能是 HTTP 线程，项目状态使用发布的快照，不借用可变工程。
    // 仅借用项目只读标志；请求的写入目标仍由谱面模型身份确定。
    const auto project = ProjectController::instance().uiSnapshot();
    if ( project && project->m_isTemporaryProject )
        return fail("Temporary projects are read-only.");
    // 目标缺失时直接报错，活动画布不作为替代写入目标。
    const auto target = openChartNoteTarget(engine, chartId, generation);
    if ( !target ) return fail("The requested chart generation is not open.");
    if ( lane >= target->getContext().trackCount )
        return fail("Lane is outside the target chart's player lanes.");

    // 用独立回执交换纯结果，客户端轮询不会走 Session 更新长锁。
    // 即使权限在 push 里就拒绝，已经返回的操作 ID 也能查询到终态。
    auto  item     = std::make_shared<NoteReceipt>();
    auto& receipts = noteReceipts();
    {
        // 回执表从不反向获取会话锁；写入与查询的锁顺序固定。
        const std::lock_guard receiptLock(receipts.m_mutex);
        // 锁内只处理回执目录，不能调用会话、文件或工具适配器。
        // 容量固定，可重用已完成的槽位，但不能提前淘汰活跃操作。
        if ( receipts.m_items.size() == MAX_NOTE_RECEIPTS ) {
            const auto old =
                std::ranges::find_if(receipts.m_items, [](const auto& entry) {
                    return entry->m_done.load(std::memory_order_acquire);
                });
            // 积压时保留所有未完成操作的状态，不接受无法跟踪的请求。
            if ( old == receipts.m_items.end() )
                return fail("Note queue is full.");
            receipts.m_items.erase(old);
        }
        // ID 不来自实体槽位，撤销或重开后不会误关联为新命令。
        item->m_id   = std::to_string(++receipts.m_next);
        item->m_lane = static_cast<int>(lane);
        receipts.m_items.push_back(item);
    }
    // 从已校验会话获取弱模型身份，不让工具回执保留旧谱面的所有权。
    auto job = std::make_shared<ChartNoteJob>(
        target->getContext().currentBeatmap, position, item);
    // 只投递到已经确认的会话，复用常规协作权限及撤销命令通道。
    target->pushCommand(CmdInsertChartNote{ std::move(job) });
    return { { "operationId", item->m_id }, { "state", "accepted" } };
}

/// @brief 查收完成时间、失败原因或尚未执行的状态。
/// @param args 之前 accepted 回包中的操作 ID。
/// @return 待处理、本地成功或最终失败；淘汰的 ID 返回错误。
/// @details 查询是幂等观察，不领取和删除结果，因此可在断线后重试。
nlohmann::json readChartNoteStatus(const Json& args)
{
    // ID 作为严格字符串查询，避免 Lua 或 JavaScript 数字舍入。
    const auto id = text(args, "operationId");
    if ( id.empty() || args.size() != 1 ) return fail("Provide operationId.");
    auto&                 receipts = noteReceipts();
    const std::lock_guard lock(receipts.m_mutex);
    // 目录数量有严格上限，低频线性查找不需要另一张索引和并发更新协议。
    const auto item =
        std::ranges::find(receipts.m_items, id, [](const auto& entry) {
            return std::string_view(entry->m_id);
        });
    if ( item == receipts.m_items.end() )
        return fail("Unknown or expired note operation.");
    // 本线程借用目录中的回执，而不读取任何正在执行的命令。
    const auto& receipt = **item;
    // 完成位先于结果读取；还在执行时不访问可能正在写的字段。
    if ( !receipt.m_done.load(std::memory_order_acquire) )
        return { { "operationId", id }, { "state", "pending" } };
    // 执行失败是可查询终态；和查询不存在 ID 的 error 不同。
    if ( receipt.m_error )
        return { { "operationId", id },
                 { "state", "failed" },
                 { "message", receipt.m_error } };
    return { { "operationId", id },
             { "state", "succeeded" },
             { "timeSeconds", receipt.m_time },
             { "lane", receipt.m_lane } };
}

/// @brief 应用前复核会话模型和轨道，正式 Note 走标准 NoteAction。
/// @param ctx 已确定的目标会话，消费阶段始终由其逻辑线程持有。
/// @param cmd 单次命令拥有的写入请求和回执，不保留 cmd 的引用。
/// @details 写入使用现有正式物件创建动作，MCP 不接触原始 registry 指针。
/// 成功回执表明本地撤销栈已应用动作；之后正常的撤销仍可移除此 Note。
void applyChartNote(SessionContext& ctx, const CmdInsertChartNote& cmd)
{
    // 空载荷只可能来自内部占位，公开入口创建完整命令后才接受。
    if ( !cmd.m_job ) return;
    const auto& job = *cmd.m_job;
    // 比较所有权而不提升旧 BeatMap 的生命周期；数据重载会更换控制块。
    if ( !ctx.currentBeatmap || job.m_source.owner_before(ctx.currentBeatmap) ||
         ctx.currentBeatmap.owner_before(job.m_source) ||
         EditorEngine::instance().isTemporaryProjectOpen() ) {
        job.finish(0.0, "The target chart changed or is read-only.");
        return;
    }
    const auto lane = job.m_receipt->m_lane;
    // 从提交到执行期间可以修改轨道布局，拒绝失效轨道而不是夹取到相邻轨。
    if ( lane >= ctx.trackCount ) {
        job.finish(0.0, "Lane is no longer present in the target chart.");
        return;
    }
    // 避免插入操作和鼠标临时交互动作共享或改变同一个撤销事务。
    // 教学模式由其用户输入状态机维护目标和评分，不接受工具旁路插入。
    if ( ctx.composeLessonInputMode != ComposeLessonInputMode::Off ||
         ctx.isDragging || ctx.isSelecting || ctx.brushState.isActive ||
         ctx.eraserState.isActive ) {
        job.finish(
            0.0,
            "The target chart has an active gesture or an editing lesson.");
        return;
    }
    // 两条解析路径只在选取秒坐标时不同；之后共用实体和历史处理。
    std::optional<double> time;
    // 传入秒值时完全跳过红线查找，避免额外量化或时间坐标舍入。
    if ( const auto* seconds = std::get_if<double>(&job.m_position) ) {
        time = *seconds;
    } else {
        // 此处看到队列内已经执行的 BPM 命令，查询、插入遵循同一换算。
        const auto rows = Editor::projectChartTimeline(
            captureChartTempoPoints(ctx), Editor::ChartTimelineKind::Bpm);
        time = resolveChartBeatTime(
            rows,
            Editor::chartBeatFallbackBpm(
                ctx.currentBeatmap->m_baseMapMetadata.preference_bpm),
            std::get<Editor::ChartBeatPosition>(job.m_position));
    }
    // 首红线可以在音频零点之前；这种位置允许查询，但正式 Note 起点不能为负。
    // 所有拒绝条件都须先于实体分配和动作提交，以免失败遗留空实体。
    if ( !time || *time < 0 ||
         *time > std::numeric_limits<double>::max() / 1000.0 ) {
        job.finish(
            0.0,
            "Beat position does not resolve to a non-negative chart time.");
        return;
    }
    // 只创建普通 Note。新实体身份、时间索引、模型同步和撤销由既有动作维护。
    NoteComponent note{};
    // 只创建点按 Note，其余属性保留既有 NoteComponent 缺省。
    // 不复制用户当前选区和剪贴板，也不改现有对象的属性。
    note.m_type       = NoteType::NOTE;
    note.m_timestamp  = *time;
    note.m_trackIndex = lane;
    // 走标准撤销动作也会触发 Note 索引、保存标记和协作观察者。
    ctx.actionStack.pushAndExecute(
        std::make_unique<NoteAction>(NoteAction::Type::Create,
                                     ctx.noteRegistry.create(),
                                     std::nullopt,
                                     note),
        ctx);
    // 只有动作返回后才成功，客户端看到的时间正是本地实体使用的值。
    // 回执中的坐标是编辑器实际存储的 double，随后 Undo 是另一笔动作。
    job.finish(*time);
}
}  // namespace MMM::Logic
