#pragma once

#include "logic/ecs/components/TimelineComponent.h"

#include <algorithm>

namespace MMM::Logic
{
/// @brief 用于判断同类型时间线范围冲突的值快照。
/// @details 范围仅依赖已写的起点和曲线时长。STOP 的效果参数是播放冻结时间，
/// 不占用可编辑曲线范围；普通时间点也不占长度。
struct TimelinePlacement {
    /// @brief 只有同类事件互斥。
    TimingEffect m_effect;
    /// @brief 事件的绝对谱面秒数。
    double m_start;
    /// @brief 有曲线时为曲线结束时间；普通点等于段首。
    double m_end;
    /// @brief 区分普通点和曲线，以保留边界接续语义。
    bool m_hasCurve;
};

/// @brief 从真实组件拷贝范围，不复制格式元数据或曲线缓存。
inline TimelinePlacement timelinePlacement(const TimelineComponent& point)
{
    // 曲线时长已以秒表示，ECS 与外部预览采用同一单位。
    const double duration =
        point.m_interpolation ? point.m_interpolation->m_duration : 0.0;
    return { point.m_effect,
             point.m_timestamp,
             point.m_timestamp + duration,
             point.m_interpolation.has_value() };
}

/// @brief 判断两个范围是否违反时间线互斥约束。
/// @details 同类曲线的内部不能包含普通点，也不能与另一条曲线重叠。
/// 不同效果可以并行生效，段首或段尾可以有独立锚点。
/// @warning 仅编辑验证调用，单次不遍历会话。
inline bool timelineRangesConflict(TimelinePlacement left,
                                   TimelinePlacement right)
{
    if ( left.m_effect != right.m_effect ) return false;
    // 容差与编辑器端点贴合规则一致，允许由浮点计算产生的微小重叠。
    if ( left.m_hasCurve && right.m_start > left.m_start + 1e-9 &&
         right.m_start < left.m_end - 1e-9 )
        return true;
    if ( right.m_hasCurve && left.m_start > right.m_start + 1e-9 &&
         left.m_start < right.m_end - 1e-9 )
        return true;
    // 相同起点和一个范围包含另一个也算重叠，因此最后核对整个交集。
    return left.m_hasCurve && right.m_hasCurve &&
           std::min(left.m_end, right.m_end) -
                   std::max(left.m_start, right.m_start) >
               1e-9;
}

/// @brief 当前编辑入口持有组件时直接验证，不自行推导范围。
/// @param left 待放置或已经修改的事件。
/// @param right 同一最终时间线中的另一个事件。
inline bool timelineRangesConflict(const TimelineComponent& left,
                                   const TimelineComponent& right)
{
    return timelineRangesConflict(timelinePlacement(left),
                                  timelinePlacement(right));
}
}  // namespace MMM::Logic
