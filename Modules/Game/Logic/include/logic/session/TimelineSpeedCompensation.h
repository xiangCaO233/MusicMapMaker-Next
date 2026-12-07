#pragma once

#include "logic/ecs/components/TimelineComponent.h"
#include "logic/session/TimelineAction.h"
#include "mmm/timing/BpmNormalization.h"
#include "mmm/timing/TimingInterpolationAlgorithms.h"

#include <entt/entity/entity.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace MMM::Logic
{
/// @brief 从旧基础速度换算出新红线下的有符号 SV。
/// @pre 两个 BPM 和参考 BPM 均已规范化。
/// @note 编辑器保速替换和区间编辑共用此比率；计算不包含缩放和 HS。
inline double compensatedScrollMultiplier(double oldBpm, double oldScroll,
                                          double oldReference, double newBpm,
                                          double newReference)
{
    // 先用扩展精度运算，避免中间乘积超出原生参数的 double 表示范围。
    // 补偿公式来自旧速度除以新单位倍率速度，保留原倍率正负号。
    // 调用方负责检查换算结果能否作为原生 SCROLL 写入。
    return static_cast<double>(
        static_cast<long double>(oldScroll) * oldBpm * newReference /
        (static_cast<long double>(oldReference) * newBpm));
}

/// @brief 捕获的一条红线或绿线，保持注册表读取次序及带版本身份。
struct SpeedTimingPoint {
    entt::entity      m_entity;     ///< 已存在事件，不以时间猜测身份。
    TimelineComponent m_component;  ///< 完整前态，含格式元数据和曲线。
};

/// @brief 规划有固定参考 BPM 的区间红线编辑，精确保留基础 BPM×SV。
/// @param points 注册表顺序的完整红绿线快照；函数不会修改快照。
/// @param start 包含的区间起点，单位为谱面秒。
/// @param end 不包含的区间终点；必要时在这里恢复旧 BPM 和 SV。
/// @param bpm 区间内统一的新 BPM，必须已经规范化。
/// @param referenceBpm 图表既有的显式参考 BPM，新旧基准相同。
/// @param budget 整批剩余的变更名额，恢复点同样占额。
/// @return 可直接加入一条历史动作的变更；失败时没有可用的部分结果。
/// @warning 仅低频预览调用。排序与域计算在释放会话锁后进行。
inline std::expected<std::vector<BatchTimelineAction::Entry>, const char*>
planBpmRangeWithScrollCompensation(std::span<const SpeedTimingPoint> points,
                                   double start, double end, double bpm,
                                   double referenceBpm, std::size_t budget)
{
    /// @brief 留存精确生效时刻；区间边界标记和曲线尾没有可编辑实体。
    struct Boundary {
        double                  m_time;    ///< 引擎实际采用的秒时间。
        TimingEffect            m_effect;  ///< 同刻先重置红线，再应用绿线。
        double                  m_value;   ///< 当前 BPM 或 SV。
        const SpeedTimingPoint* m_source;  ///< 虚拟尾点和范围标记为空。
    };
    // 两个标记保证空区间也能生成起点和恢复点。标记不携带速度参数，
    // 不冒充红绿线，和快照中的真实事件一起按时间分组。
    std::vector<Boundary> boundaries{
        { start, TimingEffect::STOP, 0, nullptr },
        { end, TimingEffect::STOP, 0, nullptr },
    };
    // 读取快照时只借用稳定的元素地址，不在排序中复制来源字段。
    // 未参与编辑的曲线尾按实际状态交接，不为它分配新实体。
    boundaries.reserve(2 + points.size());
    for ( const auto& point : points ) {
        const auto& line = point.m_component;
        if ( !std::isfinite(line.m_timestamp) || !std::isfinite(line.m_value) )
            return std::unexpected("Non-finite timing in speed baseline.");
        // 保留紧邻终点的状态变化，允许下方发现与引擎同刻容差重叠的边界。
        // 更晚的状态完全在恢复后生效，不参加区间计算。
        if ( line.m_timestamp > end + 1e-9 ) continue;
        boundaries.push_back(
            { line.m_timestamp, line.m_effect, line.m_value, &point });
        if ( !line.m_interpolation ) continue;
        const auto&  curve = *line.m_interpolation;
        const double tail  = line.m_timestamp + curve.m_duration;
        // 结束时间参与排序，非有限值或倒序会使旧状态无法按时间恢复。
        // 即使坏段落在左边界之前，也不能用未经验证的尾值推算起点。
        if ( !std::isfinite(tail) || tail <= line.m_timestamp ||
             !std::isfinite(curve.m_endValue) )
            return std::unexpected("Invalid speed interpolation baseline.");
        // 区间内的连续速度需要乘积曲线。离散近似无法保证原画布积分，
        // 因此在生成任何写入前拒绝；范围外完整结束的段只需应用尾值。
        if ( line.m_timestamp < end && tail > start )
            return std::unexpected(
                "BPM or SCROLL interpolation crosses the compensated range.");
        // 已结束的曲线中间采样不影响区间内状态。
        // 保留段首和段尾足以还原该速度分量的最终值；其它类别的重置事件仍按顺序处理。
        if ( tail <= start ) {
            // 使用与 ScrollCache 相同的段尾求值，尤其是自定义函数的实际端值
            // 可能在序列化终值的容差内略有差异，不能直接读取字段代替求值。
            const double value =
                evaluateTimingInterpolation(curve, line.m_value, 1.0);
            if ( !std::isfinite(value) )
                return std::unexpected("Invalid speed interpolation endpoint.");
            boundaries.push_back({ tail, line.m_effect, value, nullptr });
        }
    }
    // 同刻普通红线先于普通绿线，保证补偿不被新红线的格式重置吞掉。
    // 保留同类真实点的注册表顺序，最后作用的绿线才是可以复用的目标。
    // 使用精确时间进行全序比较，浮点容差只在接下来检查冲突时使用。
    std::stable_sort(boundaries.begin(),
                     boundaries.end(),
                     [](const Boundary& a, const Boundary& b) {
                         if ( a.m_time != b.m_time ) return a.m_time < b.m_time;
                         if ( a.m_effect != b.m_effect )
                             return a.m_effect == TimingEffect::BPM ||
                                    b.m_effect == TimingEffect::STOP;
                         // 同刻虚拟尾先于真实点，与 ScrollCache
                         // 的覆盖规则一致。
                         return !a.m_source && b.m_source;
                     });

    // 持续状态分别沿旧时间线和候选时间线推进。只要新的绿线足以达成等速，
    // 下一边界就从已补偿的倍率延续，不必在两个相邻点之间生成冗余事件。
    // 首红线之前，固定参考 BPM 与中性 SV 构成两条时间线上相同的基线。
    // 如果先出现普通绿线，按旧谱面的处理方式覆盖该默认倍率。
    double                                  oldBpm    = referenceBpm;
    double                                  oldScroll = 1;
    double                                  newBpm    = referenceBpm;
    double                                  newScroll = 1;
    std::vector<BatchTimelineAction::Entry> result;
    // 所有生成的条目都只有一个后态，已有实体额外附带可复核的完整前态。
    // 这个闭包不申请身份，预览失败时也不需要进入撤销栈清理。
    const auto write = [&](const SpeedTimingPoint* source,
                           double                  time,
                           TimingEffect            effect,
                           double                  value) {
        // 原地更新保留组件、选择和来源字段，新增边界没有虚构的格式信息。
        if ( source ) {
            auto after    = source->m_component;
            after.m_value = value;
            result.push_back(
                { source->m_entity, source->m_component, std::move(after) });
        } else {
            result.push_back({ entt::null,
                               std::nullopt,
                               TimelineComponent{ time, effect, value } });
        }
    };
    // 一次消费同刻组后才比较速度，避免为一组先重置后覆盖的事件生成中间倍率。
    // 群组内只保存实际生效的绿线身份；较早绿线即使同刻同类也仍由旧谱面拥有。
    for ( std::size_t next = 0; next < boundaries.size(); ) {
        const double            time         = boundaries[next].m_time;
        const bool              inside       = time >= start && time < end;
        bool                    hasBpm       = false;
        bool                    hasScroll    = false;
        const SpeedTimingPoint* activeScroll = nullptr;
        do {
            const auto& event  = boundaries[next++];
            const auto* source = event.m_source;
            if ( event.m_effect == TimingEffect::BPM ) {
                hasBpm |= source != nullptr;
                oldBpm = normalizeBpmValue(event.m_value, referenceBpm);
                // 曲线尾恰好到达左边界时仍先交接给新红线，它本身不能被更新。
                newBpm = inside && source ? bpm : oldBpm;
                // 真实非 Malody 普通红线重置 SV；曲线首尾不重置。
                if ( source && !source->m_component.m_interpolation &&
                     !source->m_component.m_metadata.timing_properties.contains(
                         TimingMetadataType::MALODY) )
                    oldScroll = newScroll = 1;
                // 范围内的每个既有红线保持原位置。全部采用相同新值才能避免
                // 同刻红线在文件往返或缓存重建时重新覆盖目标 BPM。
                if ( inside && source && event.m_value != bpm )
                    write(source, time, TimingEffect::BPM, bpm);
            } else if ( event.m_effect == TimingEffect::SCROLL ) {
                hasScroll    = true;
                activeScroll = source;
                oldScroll = newScroll = event.m_value;
            }
        } while ( next < boundaries.size() && boundaries[next].m_time == time );

        // 引擎会把相隔不到 1ns 的事件视为同刻。拒绝有歧义的组合，
        // 避免自动吸附调用方指定的边界或交换已有点的生效顺序。
        if ( next < boundaries.size() &&
             boundaries[next].m_time - time <= 1e-9 )
            return std::unexpected(
                "Timing boundaries are less than 1 ns apart.");
        // 左边界之前只还原来自旧谱面的持续状态，右边界之后由恢复的状态接续。
        // 仅读边界前后的信息不会给调用方生成范围外的分散补偿点。
        if ( time < start ) continue;
        if ( time > end ) break;
        // 端点已有真实红线时直接利用它；右端真实红线保持原值。
        // 没有红线时按需创建，避免为目标 BPM 与原 BPM 相等的起点插入多余重置。
        if ( !hasBpm && (time == start || time == end) ) {
            const double boundaryBpm = time == start ? bpm : oldBpm;
            if ( newBpm != boundaryBpm ) {
                write(nullptr, time, TimingEffect::BPM, boundaryBpm);
                newBpm = boundaryBpm;
                // 新普通红线先重置倍率；同刻已有绿线会覆盖重置。
                if ( !hasScroll ) newScroll = 1;
            }
        }
        // 参考 BPM 相同时，BPM 已恢复的边界可直接用原始 SV，避免无谓的舍入。
        // BPM 改变时保持 BPM×SV，停滚和负速都使用同一公式。
        const double target =
            oldBpm == newBpm
                ? oldScroll
                : compensatedScrollMultiplier(
                      oldBpm, oldScroll, referenceBpm, newBpm, referenceBpm);
        // 极端输入可能溢出，或者将非零速度的补偿倍率舍入为零。
        // 任一情形都无法保留原来的持续速度，返回错误交给整个批次。
        if ( !std::isfinite(target) || (target == 0 && oldScroll != 0) )
            return std::unexpected(
                "Compensated SCROLL is outside numeric range.");
        // 优先改写实际生效的旧绿线；虚拟尾值只能用一个新普通点覆盖。
        // 倍率本来相同时不写入，使停滚无需冗余绿线，原有值也无需形式上的更新。
        // 当必须补点时，仍使用当前边界的原始秒数。
        if ( target != newScroll ) {
            write(activeScroll, time, TimingEffect::SCROLL, target);
            newScroll = target;
        }
        // 整个计划仍是临时值。超预算的操作不会留下部分区间或历史。
        // 上限针对真实写入，而非区间内已符合要求的时间点数量。
        // 合并进其它编辑时，由调用方事先扣除它们的已用名额。
        if ( result.size() > budget )
            return std::unexpected("Batch exceeds 128 expanded operations.");
    }
    return result;
}
}  // namespace MMM::Logic
