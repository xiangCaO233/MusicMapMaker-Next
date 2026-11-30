#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace MMM::Editor
{
/// @brief 项目目录中的一张谱面，可附带已打开的编辑器状态。
struct ProjectChartEntry {
    /// @brief 项目登记的文件显示名。
    std::string m_name;
    /// @brief 相对于项目根的路径；无法确认归属时留空。
    std::string m_relativePath;
    /// @brief 当前项目实例内可传回 chart_query 的目录键。
    std::string m_projectKey;
    /// @brief 来源文件扩展名，不含点。
    std::string m_format;
    /// @brief 已打开时使用 chart_context 同口径的画布标识。
    std::optional<std::string> m_chartId;
    /// @brief 此条目是否对应编辑器当前活动谱面。
    bool m_focused = false;
    /// @brief 已载入后的真实显示标题。
    std::optional<std::string> m_title;
    /// @brief 已载入后的玩家轨道数。
    std::optional<std::uint32_t> m_playerLaneCount;
    /// @brief 已载入会话的未保存状态；关闭状态没有此值。
    std::optional<bool> m_dirty;
};

/// @brief 一次只读项目目录查询，所有字符串都独立于会话。
struct ProjectChartCatalog {
    /// @brief 项目显示标题。
    std::string m_projectTitle;
    /// @brief 活动谱面对应的 chartId；欢迎页或未匹配目录时为空。
    std::optional<std::string> m_focusedChartId;
    /// @brief 按项目目录原顺序提供所有登记条目。
    std::vector<ProjectChartEntry> m_charts;
};
}  // namespace MMM::Editor
