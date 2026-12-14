#include "mmm/editor/ChartTimeline.h"

#include "mmm/editor/ChartBeatLocation.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ChartRead.h"
#include "mmm/metadata/TimingMetadata.h"
#include "mmm/timing/BpmNormalization.h"
#include "mmm/timing/Timing.h"
#include "mmm/timing/TimingInterpolationAlgorithms.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <iterator>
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
/// @note 反向拍位也用此积分求物件到红线的相对拍数。累积整拍编号由
/// connectTempo 决定，不能把相邻段的浮点拍数直接相加作为全谱编号。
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

/// @brief 正反向共用的拍号锚点。相同拍号的红线不重开小节。
/// @details 段首拍与段首小节都是单调递增的，可以从任一坐标安排二分查找。
/// 红线的相位重置负责推进全局拍号，拍号锚点决定如何把这些拍分到小节。
struct MeasureSection {
    double m_firstBeat{ 1 };        ///< 当前小节段首拍的全局编号。
    double m_firstMeasure{ 1 };     ///< 此次拍号变化所在小节。
    int    m_beatsPerMeasure{ 4 };  ///< 此段生效的每小节拍数。
};

/// @brief 从有序 BPM 行建立稀疏小节索引，只记录拍号变化。
/// @param rows BPM 投影结果，已经按时间排序并补齐每条红线的全局编号。
/// @return 至少含一个锚点，即使没有可用红线也能按默认四拍编号。
/// @note 每个锚点起效到下一锚点之前，截短小节的剩余拍号没有时间坐标。
/// @details 截短的小节仍计入，重合红线中只有生效的一条能改变拍号。
std::vector<MeasureSection> measureSections(
    const std::vector<ChartTimelineRow>& rows)
{
    std::vector<MeasureSection> sections(1);
    for ( const auto& row : rows ) {
        const auto& point    = row.m_point;
        const auto& tempo    = *row.m_tempo;
        const auto& previous = sections.back();
        if ( !point.m_beatsPerMeasure ||
             *point.m_beatsPerMeasure == previous.m_beatsPerMeasure ||
             (tempo.m_endTime && *tempo.m_endTime <= point.m_time) )
            continue;
        // 新拍号从新小节起算。ceil 同时处理旧段完整与截断的小节。
        const auto firstBeat = tempo.m_firstBeat;
        const auto measures  = std::ceil((firstBeat - previous.m_firstBeat) /
                                         previous.m_beatsPerMeasure);
        if ( measures == 0 ) {
            // 第一条生效红线给出非默认拍号时，覆盖第 1 小节的默认锚点。
            sections.back().m_beatsPerMeasure = *point.m_beatsPerMeasure;
        } else {
            sections.push_back({ firstBeat,
                                 previous.m_firstMeasure + measures,
                                 *point.m_beatsPerMeasure });
        }
    }
    return sections;
}

/// @brief 只标注实际命中常见网格的分数，按最小分母优先识别。
/// @param position 已具有连续拍内偏移的结果，以额外字段承载识别结果。
/// @note 分母顺序与任何设备的网格设置无关，重复的有理数总得到相同字符串。
/// @details BPM 与曲线运算的误差允许在百万分之一拍内匹配；
/// 未命中时拍内偏移仍照原值返回，不替物件选择一个最近网格。
void identifySubdivision(ChartObjectBeatPosition& position)
{
    constexpr double TOLERANCE = 1e-6;
    // 先检查编辑器常见组合的 1–24 细分，再检查较密的常用细分。
    for ( const int denominator :
          { 1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14,
            15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 32, 48, 64 } ) {
        const double scaled    = position.m_beatOffset * denominator;
        const double numerator = std::round(scaled);
        // 拍尾不能表述为当前拍的 1/1，拍首以唯一的 0/1 表示。
        // 在乘分母后的域比较时同比放大容差，各候选对应同一拍数精度。
        if ( numerator >= denominator ||
             std::abs(scaled - numerator) > TOLERANCE * denominator )
            continue;
        position.m_numerator   = static_cast<std::uint8_t>(numerator);
        position.m_denominator = static_cast<std::uint8_t>(denominator);
        return;
    }
}

/// @brief 在时间与小节两个索引上定位时刻，不随用户切换显示网格而变化。
/// @param rows 同次快照的有序 BPM 段，曲线的采样密度不参与测量。
/// @param sections 同一组 BPM 段派生的小节编号，由本次请求的各时刻共享。
/// @param fallbackBpm 没有红线时使用已经规范化的谱面首选速度。
/// @param time 物件端点或时间线事件的源时间，单位为秒。
/// @details 段内才计算拍内偏移，避免先把小数加到很大的全局拍号再相减。
/// 首条红线之前不构造与正向接口不兼容的零或负小节。
/// @return 时刻位于编号范围外，或不足以解释为有效拍位时为空。
std::optional<ChartObjectBeatPosition> beatPositionAt(
    const std::vector<ChartTimelineRow>& rows,
    const std::vector<MeasureSection>& sections, double fallbackBpm,
    double time)
{
    if ( !std::isfinite(time) ) return std::nullopt;
    const auto next = std::upper_bound(
        rows.begin(), rows.end(), time, [](double value, const auto& row) {
            return value < row.m_point.m_time;
        });
    // 左闭右开：同秒红线取最后一条。没有红线时，零秒是第一拍。
    // 选中的红线拥有起点，它前面的长短拍已由投影中的 firstBeat 计数。
    if ( rows.empty() ? time < 0 : next == rows.begin() ) return std::nullopt;
    const auto*  row   = rows.empty() ? nullptr : &*std::prev(next);
    const double first = row ? row->m_tempo->m_firstBeat : 1.0;
    double local = row ? beatSpan(row->m_point, time - row->m_point.m_time)
                       : time * fallbackBpm / 60.0;
    if ( !std::isfinite(local) || local < 0 ) return std::nullopt;
    const double integer = std::round(local);
    // 整拍附近只清理浮点往返误差。旧段的尾部不得提前跨入下一条红线。
    const auto last = row ? row->m_tempo->m_lastBeat : std::nullopt;
    if ( local < integer && integer - local <= 1e-9 &&
         (!last || first + integer <= *last) )
        local = integer;
    const double localWhole = std::floor(local);
    const double whole      = first + localWhole;
    // 红线编号可能容忍极短的重叠；无法用旧段拍号往返的位置保留原始秒值。
    // 限制在双精度能逐一表示整数的范围内，Lua 与 JSON 使用相同编号。
    // 小节用全局整拍定位，余数给出小节内拍号；原小数仍在对应拍内。
    // 整数编号在此才转为无符号类型，整数余数避免小节尾部的浮点误判。
    if ( (last && whole > *last) || whole >= 0x1p53 ) return std::nullopt;
    const auto& section = *std::prev(std::upper_bound(
        sections.begin(),
        sections.end(),
        whole,
        [](double beat, const auto& item) { return beat < item.m_firstBeat; }));
    const auto  elapsed =
        static_cast<std::uint64_t>(whole - section.m_firstBeat);
    const auto meter = static_cast<std::uint64_t>(section.m_beatsPerMeasure);
    ChartObjectBeatPosition position{
        static_cast<std::uint64_t>(section.m_firstMeasure) + elapsed / meter,
        static_cast<std::uint32_t>(elapsed % meter) + 1,
        local - localWhole
    };
    identifySubdivision(position);
    return position;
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
    // 左段若包含短拍，该拍仍占一个编号；秒数的右边界不会因为编号取整而提前。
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
    // effects 允许独立事件与红线的派生效果混排，不为这些投影分配拍号。
    // 排序前排除不可定位事件，确保比较器始终面对可排序的时间。
    std::erase_if(points, [tempo](const auto& point) {
        const bool red = point.m_effect == TimingEffect::BPM;
        // 红线也可能携带 kiai 等 osu! 效果，此时它在 effects 中有独立投影。
        // 同时保留附带清除效果的绿线，使相同时间的切换不会从结果中消失。
        return !std::isfinite(point.m_time) ||
               (!red && !std::isfinite(point.m_value)) || (tempo && !red);
    });
    // 同刻先应用红线，再应用同一时间的独立特效，与编辑器滚动缓存顺序一致。
    // 反向拍位基于这个排序结果。同刻的多个 BPM
    // 行都正常投影，但只选取最后一条生效行。 同类点保持模型或 ECS
    // 的遍历次序，每条已写红线仍可单独读取。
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

/// @brief 在一次时间线读取中用同版红线为输出行生成实际拍位。
/// @param points 真实时间点的副本，红线需要包含重合点和原始曲线。
/// @param kind 决定返回的数据行，效果的位移和冻结不参与拍位映射。
/// @param fallbackBpm 无红线时从零秒起算的节拍速度，已由读取端规范化。
/// @return 顺序与原投影相同的查询结果，无法编号的点继续提供秒坐标。
std::vector<ChartTimelineRow> projectChartTimelineWithBeatPositions(
    std::vector<ChartTimingPoint> points, ChartTimelineKind kind,
    double fallbackBpm)
{
    std::vector<ChartTimingPoint> bpmPoints;
    if ( kind == ChartTimelineKind::Effects ) {
        // 普通红线会在效果投影中被滤除，先保留用于节拍映射的锚点。
        // 保持同类点的输入顺序，便于在双方结果中解释同一时刻的红线覆盖关系。
        std::copy_if(points.begin(),
                     points.end(),
                     std::back_inserter(bpmPoints),
                     [](const ChartTimingPoint& point) {
                         return point.m_effect == TimingEffect::BPM;
                     });
    }
    auto rows = projectChartTimeline(std::move(points), kind);
    // 无输出时不必计算小节索引和红线之间的曲线积分。
    if ( rows.empty() ) return rows;

    // 红线查询直接复用投影结果。定位只读段的时间和拍号，与写入的派生拍位无关。
    const auto effectTempo =
        projectChartTimeline(std::move(bpmPoints), ChartTimelineKind::Bpm);
    const auto& bpmRows  = kind == ChartTimelineKind::Bpm ? rows : effectTempo;
    const auto  sections = measureSections(bpmRows);
    // 效果查询与物件查询复用左闭右开的规则，时间相等时在新段内定位。
    for ( auto& row : rows )
        row.m_beatPosition =
            beatPositionAt(bpmRows, sections, fallbackBpm, row.m_point.m_time);
    return rows;
}

/// @brief 查找小节所处的拍号段，并验证它未越过截断边界。
/// @param rows 已投影的红线，拍号边界与物件的反向查询共用。
/// @param position 包含小节与拍号的定位请求；这里不消费 subdivision。
/// @return 可由红线解释的全局整拍号，无红线仍支持零秒起算的默认拍号。
/// @note 下一个锚点既是新拍号的起始位置，同时也是旧小节编号的上界。
/// 起点拍号仍在红线侧约束，定位任意分拍的时间由后续曲线反解负责。
std::optional<double> chartWholeBeat(const std::vector<ChartTimelineRow>& rows,
                                     const ChartBeatPosition& position)
{
    const auto sections = measureSections(rows);
    const auto next =
        std::upper_bound(sections.begin(),
                         sections.end(),
                         static_cast<double>(position.m_measure),
                         [](double measure, const auto& section) {
                             return measure < section.m_firstMeasure;
                         });
    if ( next == sections.begin() || position.m_beat == 0 ) return std::nullopt;
    const auto& section = *std::prev(next);
    if ( position.m_beat >
         static_cast<std::uint32_t>(section.m_beatsPerMeasure) )
        return std::nullopt;
    const double whole = section.m_firstBeat +
                         (position.m_measure - section.m_firstMeasure) *
                             section.m_beatsPerMeasure +
                         position.m_beat - 1;
    // 截短小节缺失的拍不能借用新小节的时间坐标。
    if ( next != sections.end() && whole >= next->m_firstBeat )
        return std::nullopt;
    return whole;
}

/// @brief 反查单个时刻时，同样按红线的半开区间和稀疏小节索引定位。
/// @details 查询使用完整的 BPM 投影，避免把效果点或画布吸附当作节奏锚点。
std::optional<ChartObjectBeatPosition> resolveChartBeatPosition(
    const std::vector<ChartTimelineRow>& rows, double fallbackBpm, double time)
{
    // 单次定位在锁外构建小节索引；批量查询继续共享一次构建的索引。
    return beatPositionAt(rows, measureSections(rows), fallbackBpm, time);
}

/// @brief 每页建立一次红线和拍号索引，逐项标注时不重算段落积分。
/// @param snapshot 仅修改各返回项的拍位，时间、时长和轨道保留各自原值。
/// @param points 已脱离会话的红线值，可按本次查询的时间顺序排序。
/// @param fallbackBpm 调用方在读取该快照时确定的首选速度。
/// @details 页内查找的成本取决于红线和返回物件数，无须遍历网格或前置小节。
/// 长条首尾各自定位，尾点跨越红线时重新选段。折线路径按各子段的实际几何定位。
/// @note 部分导入格式允许负时长 Hold。尾点时间可早于头部，两个端点仍分别定位。
/// 只有端点本身无法映射时才缺省拍位。非法时间由统一定位函数拒绝。
void annotateChartObjectBeatPositions(ChartSnapshot&                snapshot,
                                      std::vector<ChartTimingPoint> points,
                                      double                        fallbackBpm)
{
    if ( snapshot.m_objects.empty() ) return;
    const auto rows =
        projectChartTimeline(std::move(points), ChartTimelineKind::Bpm);
    const auto sections = measureSections(rows);
    const auto beatAt   = [&](double time) {
        return beatPositionAt(rows, sections, fallbackBpm, time);
    };
    for ( auto& object : snapshot.m_objects ) {
        // 按现有分页顺序标注，跨出可见区的尾点和子段仍在同一个对象内。
        object.m_beatPosition = beatAt(object.m_time);
        // 直接用保存的有符号时长，不能用播放或视野筛选得到的区间末端代替。
        if ( object.m_type == "hold" )
            object.m_endBeatPosition =
                beatAt(object.m_time + object.m_duration);
        for ( auto& segment : object.m_segments ) {
            // 旧谱面可能存在不连续路径。段首按自身秒值定位，不能沿用上一段尾点。
            segment.m_beatPosition = beatAt(segment.m_time);
            // Flick 在源谱面中不占时长，横向端点使用段首时间。
            if ( segment.m_type == NoteType::HOLD )
                segment.m_endBeatPosition =
                    beatAt(segment.m_time + segment.m_duration);
        }
    }
}

/// @brief 按接口契约省略无法识别的分数，仍提供可分析的连续偏移量。
/// @param json 可同时用于 MCP 响应以及 Lua 普通表的中间值。
/// @param position
/// 可定位的物件端点或时间线事件。无法定位时由调用者省略对应字段。
/// @details 归一化分数和连续拍内偏移同时提供。位置分析可以使用偏移保留微时序，
/// 编辑器可以使用分数重建已知分拍。两者均不会覆盖源时间。
/// @note 采用与正向接口一致的分数字符串，客户端可以回填而无需拆字段。
void to_json(nlohmann::json& json, const ChartObjectBeatPosition& position)
{
    json = { { "measure", position.m_measure },
             { "beat", position.m_beat },
             { "beatOffset", position.m_beatOffset } };
    if ( position.m_denominator )
        json["subdivision"] = std::to_string(position.m_numerator) + "/" +
                              std::to_string(position.m_denominator);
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
        // 首条红线之前等不可定位的事件继续保留原始秒坐标。
        // 由外部协议统一解释缺字段，Lua 客户端读取时等同于 nil。
        if ( row.m_beatPosition ) value["beatPosition"] = *row.m_beatPosition;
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
