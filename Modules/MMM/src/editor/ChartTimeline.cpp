#include "mmm/editor/ChartTimeline.h"

#include "mmm/metadata/TimingMetadata.h"
#include "mmm/timing/BpmNormalization.h"
#include "mmm/timing/Timing.h"
#include "mmm/timing/TimingInterpolationAlgorithms.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <system_error>
#include <utility>

namespace MMM::Editor
{
namespace
{
/// @brief 取已保存的 osu! 整数字段；原生或其他格式没有字段时不猜测。
/// @param metadata 时间点的格式来源记录；内容仅在本次读取中借用。
/// @param field 所需的固定格式键，调用者不会传入任意查询表达式。
/// @return 缺失或非法时为空；零值与没有该来源是两种情况。
std::optional<int> osuTimingNumber(const TimingMetadata& metadata,
                                   std::string_view      field)
{
    // 来源命名空间分隔了含义不同的同名字段。
    const auto osu = metadata.timing_properties.find(TimingMetadataType::OSU);
    if ( osu == metadata.timing_properties.end() ) return std::nullopt;
    const auto found = osu->second.find(field);
    if ( found == osu->second.end() ) return std::nullopt;
    // 旧的元数据可手动编辑，必须完整验证十进制文本。
    const auto& text   = found->second;
    int         value  = 0;
    const auto  end    = text.data() + text.size();
    const auto  parsed = std::from_chars(text.data(), end, value);
    if ( parsed.ec != std::errc{} || parsed.ptr != end ) return std::nullopt;
    return value;
}

/// @brief 使用与编辑器红线积分相同的方式求前一段内的实际拍数。
/// @param point 已归一化的 BPM 红线，可能带有有效的连续曲线。
/// @param elapsed 到下一条红线的秒数，连续曲线可提前结束。
/// @return 未取整拍数，用于计算相对相位和段长。
double beatSpan(const ChartTimingPoint& point, double elapsed)
{
    // 曲线积分包括曲线之后的常量尾段，分段计数不受导出采样密度影响。
    return point.m_interpolation
               ? integrateTimingInterpolation(
                     *point.m_interpolation, point.m_value, elapsed) /
                     60.0
               : elapsed * point.m_value / 60.0;
}

/// @brief BPM 曲线在段末先完成求值，再比较新红线的节奏。
/// @pre 曲线段已由领域模型验证，持续时间为正且 BPM 曲线只使用时间轴。
double effectiveBpm(const ChartTimingPoint& point, double elapsed)
{
    // 求值接口使用归一化进度；积分接口则直接接收实际秒数。
    return point.m_interpolation
               ? evaluateTimingInterpolation(
                     *point.m_interpolation,
                     point.m_value,
                     elapsed / point.m_interpolation->m_duration)
               : point.m_value;
}

/// @brief 将上一段的终点分成纯速度、纯相位与复合切换。
/// @param speedChanged 切换前后的瞬时 BPM 超过相对容差。
/// @param offBeat 切换点未落在上一段的整拍边界。
/// @return 稳定的查询文本，客户端可据此过滤节奏突变。
std::string_view transitionName(bool speedChanged, bool offBeat)
{
    if ( speedChanged )
        return offBeat ? "tempo_and_phase_change" : "tempo_change";
    return offBeat ? "phase_reset" : "continuous";
}

/// @brief 完成左段范围，并计算右段的拍号与速度、相位衔接。
/// @pre 两个事件均为红线，当前事件时间不小于上一条，且已有节奏结构。
/// @param previous 已经累积段首拍号的上一行，将补齐右端数据。
/// @param current 新段首，将根据上一段表现确定衔接类别。
/// @details BPM 曲线结束后沿用曲线终值。重合红线的经过拍数为零。
/// @note 按编辑器网格的编号方式，完整拍后被切断的尾部仍分配一个拍号。
void connectTempo(ChartTimelineRow& previous, ChartTimelineRow& current)
{
    // 整拍容差以拍计量，在快慢不同的段落使用相同相位精度。
    constexpr double BEAT_TOLERANCE = 1e-6;
    // BPM 导入与曲线求值可能产生末位差异，使用相对容差避免虚假突变。
    // 速度容差只决定分类，不会修改回包中的有效 BPM。
    constexpr double BPM_RELATIVE_TOLERANCE = 1e-9;
    auto&            old                    = *previous.m_tempo;
    auto&            next                   = *current.m_tempo;
    const auto       end                    = current.m_point.m_time;
    const double     elapsed                = end - previous.m_point.m_time;
    const double     beats = beatSpan(previous.m_point, elapsed);
    old.m_endTime          = end;
    old.m_beatSpan         = beats;
    // 向上取整用于编号，原始小数拍数仍保留给需要按精确相位分析的客户端。
    const double advanced =
        elapsed > 0 ? std::max(1.0, std::ceil(beats - BEAT_TOLERANCE)) : 0.0;
    // 零长度段保留确切的时间边界，但不声明占有任何拍号。
    if ( advanced > 0 ) old.m_lastBeat = old.m_firstBeat + advanced - 1;
    // 新红线总是从自身的整拍开始，不能延续上一段的小数相位。
    next.m_firstBeat    = old.m_firstBeat + advanced;
    const double oldBpm = effectiveBpm(previous.m_point, elapsed);
    const double newBpm = current.m_point.m_value;
    next.m_previousBpm  = oldBpm;
    // 有符号偏差可以定位切换在最近整拍之前或之后，不受小节分组影响。
    next.m_previousBeatOffset = beats - std::round(beats);
    // 位于容差内仍提供原始浮点偏差，调用者可自己采用更严格阈值。
    const bool offBeat = std::abs(*next.m_previousBeatOffset) > BEAT_TOLERANCE;
    // 对比上一段切换瞬时值，不能用上一段起始 BPM 误判连续曲线。
    const bool speedChanged = std::abs(newBpm - oldBpm) >
                              BPM_RELATIVE_TOLERANCE * std::max(newBpm, oldBpm);
    next.m_transition       = transitionName(speedChanged, offBeat);
}

/// @brief 序列化派生节奏信息，只有存在右端或前驱时才生成相应字段。
/// @param json 已有事件类别和时间的结果行。
/// @param tempo 当前段的有效范围及前驱关系。
void appendTempo(nlohmann::json& json, const ChartTempoSegment& tempo)
{
    json["beatLengthSeconds"] = tempo.m_beatLength;
    json["firstBeat"]         = tempo.m_firstBeat;
    json["transition"]        = tempo.m_transition;
    // 编号和时间采用不同边界表示：编号是包含式的，时间右端不含。
    // 末段持续到后续谱面内容，不能用最后一个音符杜撰下一条红线。
    if ( tempo.m_endTime ) json["endTimeSeconds"] = *tempo.m_endTime;
    if ( tempo.m_beatSpan ) json["beatSpan"] = *tempo.m_beatSpan;
    if ( tempo.m_lastBeat ) json["lastBeat"] = *tempo.m_lastBeat;
    // 首红线没有上一段，调用方据此区别初始位置和实际节奏突变。
    if ( tempo.m_previousBpm ) json["previousBpm"] = *tempo.m_previousBpm;
    if ( tempo.m_previousBeatOffset )
        json["previousBeatOffset"] = *tempo.m_previousBeatOffset;
}
}  // namespace

/// @brief 固定公开名称，保证两种调用入口拒绝相同的无效类别。
std::optional<ChartTimelineKind> parseChartTimelineKind(std::string_view name)
{
    // 只接收协议发布的小写值，同时用于 Lua 插件的参数校验。
    if ( name == "bpm" ) return ChartTimelineKind::Bpm;
    if ( name == "effects" ) return ChartTimelineKind::Effects;
    return std::nullopt;
}

/// @brief 限定元数据范围，公开小节拍数和效果位而非原始属性容器。
/// @param time 由调用者转换为秒的原始谱面位置。
/// @param value 由已知效果类型解释的原始参数。
/// @param effect 决定元数据和参数的解释方式。
/// @param metadata 原始数值格式属性，只读取公共接口承诺的字段。
/// @param interpolation 可选的不可变曲线内容，后续计算无须回看 ECS。
/// @return 拥有读取所需字段且不持有谱面模型的点。
ChartTimingPoint makeChartTimingPoint(
    double time, double value, TimingEffect effect,
    const TimingMetadata&                     metadata,
    const std::optional<TimingInterpolation>& interpolation)
{
    ChartTimingPoint point{ time, value, effect, {}, {}, interpolation };
    // osu! 绿线 meter 字段无效，只有红线可以定义每小节的拍数。
    if ( effect == TimingEffect::BPM ) {
        const auto meter = osuTimingNumber(metadata, "beat");
        if ( meter && *meter > 0 ) point.m_beatsPerMeasure = meter;
    }
    // 位掩码在红绿线均有含义，和小节拍数的来源约束不同。
    const auto effects = osuTimingNumber(metadata, "effect");
    // 文件有有符号八位历史表示；转为同义的无符号位掩码。
    if ( effects ) point.m_osuEffects = static_cast<unsigned char>(*effects);
    // 格式属性在此复制为整数，不让接口持有源属性表的引用。
    return point;
}

/// @brief 生成按时序排列的原始点，并对 BPM 衔接进行一次线性扫描。
/// @param points 同一次谱面观察复制的值，可从编辑器也可从保存文件取得。
/// @param kind 为 BPM 保留所有红线，为效果保留实际写入的事件与 osu! 效果。
/// @return 排序后的完整类别结果，空向量表示当前谱面没有该类数据。
/// @warning 在编辑器锁外调用；排序和相邻红线积分不应进入每帧路径。
std::vector<ChartTimelineRow> projectChartTimeline(
    std::vector<ChartTimingPoint> points, ChartTimelineKind kind)
{
    // 类型先固定，再判断原始点可否进入相应结果。
    const bool tempo = kind == ChartTimelineKind::Bpm;
    // 排序前排除不可定位事件，确保比较器始终面对可排序的时间。
    std::erase_if(points, [tempo](const auto& point) {
        const bool red = point.m_effect == TimingEffect::BPM;
        // 红线也可能携带 kiai 等 osu! 效果，此时它在 effects 中有独立投影。
        // 同时保留附带清除效果的绿线，使相同时间的切换不会从结果中消失。
        return !std::isfinite(point.m_time) ||
               (!red && !std::isfinite(point.m_value)) || (tempo && !red);
    });
    // 同刻先应用红线，再应用同一时间的独立特效，与编辑器滚动缓存顺序一致。
    // 同类点保持模型或 ECS 的遍历次序，每条已写红线仍可单独读取。
    std::stable_sort(
        points.begin(), points.end(), [](const auto& a, const auto& b) {
            if ( a.m_time != b.m_time ) return a.m_time < b.m_time;
            return a.m_effect == TimingEffect::BPM &&
                   b.m_effect != TimingEffect::BPM;
        });
    // 一条输入最多形成一行，在已知上界预留空间，构造阶段不需要二次扫描。
    std::vector<ChartTimelineRow> rows;
    rows.reserve(points.size());
    // 只有效果查询使用这个 osu! 状态，跨格式的普通速度点不改动它。
    bool osuKiai = false;
    // 只在已确定时间顺序后追踪效果状态，避免源文件的行顺序改变清除行为。
    for ( auto& point : points ) {
        if ( !tempo && point.m_osuEffects ) {
            // 绿线总是发布其效果位。红线的零值只在明确清除已有 kiai 时保留。
            const int  flags     = *point.m_osuEffects;
            const bool clearKiai = osuKiai && (flags & 1) == 0;
            osuKiai              = (flags & 1) != 0;
            if ( point.m_effect == TimingEffect::BPM && flags == 0 &&
                 !clearKiai )
                continue;
        } else if ( !tempo && point.m_effect == TimingEffect::BPM ) {
            continue;
        }
        ChartTimelineRow row{ std::move(point), {} };
        if ( tempo ) {
            // 每条真实红线都独立开始一段；最终段的右端保持缺省。
            row.m_point.m_value  = normalizeBpmValue(row.m_point.m_value);
            auto& segment        = row.m_tempo.emplace();
            segment.m_beatLength = 60.0 / row.m_point.m_value;
            if ( !rows.empty() ) connectTempo(rows.back(), row);
        }
        // 保留实际事件而非把同刻不同点归并；位置相同仍可对应多个效果。
        rows.push_back(std::move(row));
    }
    return rows;
}

/// @brief 拼接会话代次与实体版本。读写接口都按此次打开的谱面解释。
std::string chartTimingId(std::string_view generation, std::uint32_t entity)
{
    return std::string(generation) + ":" + std::to_string(entity);
}

/// @brief 序列化时间点的基础字段，供 BPM、效果查询和前后态复用。
/// @details 绝对秒、参数单位和格式来源与实际事件一致，不计算红线派生拍号。
/// 作为 osu! 效果出现的红线没有独立的编辑身份或曲线，避免指向不存在的点。
nlohmann::json chartTimingPointJson(const ChartTimingPoint& point, bool osuOnly)
{
    nlohmann::json item{ { "type",
                           osuOnly ? "osu_effect"
                                   : timingEffectToString(point.m_effect) },
                         { "timeSeconds", point.m_time } };
    if ( !osuOnly ) {
        if ( point.m_effect == TimingEffect::BPM ) {
            item["bpm"] = point.m_value;
            if ( point.m_beatsPerMeasure )
                item["beatsPerMeasure"] = *point.m_beatsPerMeasure;
        } else {
            item["value"] = point.m_value;
        }
        // 曲线沿用原生定义，虚拟采样点没有对应的实际时间线组件。
        if ( point.m_interpolation )
            item["interpolation"] = *point.m_interpolation;
        if ( !point.m_timingId.empty() ) item["timingId"] = point.m_timingId;
    }
    // 显式为零的效果位可清除先前状态，不按真假值过滤。
    if ( point.m_osuEffects ) item["osuEffects"] = *point.m_osuEffects;
    return item;
}

/// @brief 将基本身份、类别和实际事件投影为稳定字段。
/// @param json 同时供 MCP 和 Lua 消费的结构化值。
/// @param snapshot 已离开会话的读取结果，不为编码回查编辑器。
/// @details 公开协议沿用原生曲线结构，方便客户端完整理解相位与效果。
/// @note 没有该类事件时仍返回空数组，和上层无法读取的错误区分。
void to_json(nlohmann::json& json, const ChartTimelineSnapshot& snapshot)
{
    // 类别名称与查询参数一致，元数据不依赖工具传输所用的类型。
    const auto kind =
        snapshot.m_kind == ChartTimelineKind::Bpm ? "bpm" : "effects";
    // 启动时还没有条目也使用数组形状，避免 Lua 将空结果解释为缺字段。
    auto points = nlohmann::json::array();
    for ( const auto& row : snapshot.m_rows ) {
        const auto& point = row.m_point;
        const bool  osuOnly =
            !row.m_tempo && point.m_effect == TimingEffect::BPM;
        // 真实事件可以作为批量目标；附带效果行只用于展示红线 kiai 状态。
        auto value = chartTimingPointJson(point, osuOnly);
        // 预览冻结的是实际点，只有完整红线查询计算相邻段的衔接。
        if ( row.m_tempo ) appendTempo(value, *row.m_tempo);
        points.push_back(std::move(value));
    }
    // 结果自带用户选择的键，即使随后切换焦点也不会改变返回的谱面归属。
    json = { { "schemaVersion", 1 },
             { "chartId", snapshot.m_chartId },
             { "projectKey", snapshot.m_projectKey },
             { "title", snapshot.m_title },
             { "source", snapshot.m_source },
             { "kind", kind },
             { "points", std::move(points) } };
    // 文件页面没有活动会话，因此不给出可以用于提交的修订身份。
    if ( !snapshot.m_generation.empty() ) {
        json["generation"] = snapshot.m_generation;
        json["revision"]   = snapshot.m_revision;
    }
}
}  // namespace MMM::Editor
