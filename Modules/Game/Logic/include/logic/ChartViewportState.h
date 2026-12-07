#pragma once

#include <entt/entity/fwd.hpp>

#include <cstdint>
#include <optional>
#include <vector>

namespace MMM::Logic
{
/// @brief 主画布最近一次渲染的查询视野，保存在会话音符注册表的 context 中。
/// @warning
/// 只在既有会话锁下读写。渲染端交换已生成的候选容器，不复制或排序物件。
struct ChartViewportState {
    /// @brief 轨道矩形在未动画缩放的卷轴空间中的投影。
    /// @details 反解可命中多个滚动段，留到低频工具查询，避免每帧新增区间扫描。
    struct ScrollWindow {
        /// @brief 画布底边在卷轴坐标中的位置。
        double m_bottomY{};
        /// @brief 画布顶边在同一卷轴坐标中的位置。
        double m_topY{};
        /// @brief 计算投影用的积分缓存修订；变化时等待下一有效渲染。
        std::uint64_t m_revision{};
    };
    /// @brief 用于拒绝切换或重新载入后残留的上一份视野。
    std::uintptr_t m_beatmapInstanceId{};
    /// @brief 主画布谱面区域的卷轴窗口，无有效投影时为空。
    std::optional<ScrollWindow> m_window;
    /// @brief 渲染器的候选根物件，已遵守草稿和自动判定显示规则。
    std::vector<entt::entity> m_candidates;
};
}  // namespace MMM::Logic
