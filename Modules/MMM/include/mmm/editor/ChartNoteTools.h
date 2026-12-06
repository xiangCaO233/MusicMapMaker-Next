#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>

namespace MMM::Editor
{
/// @brief 限制量化网格每拍的格数，供协议发现和执行共用。
inline constexpr int MAX_CHART_QUANTIZE_DIVISIONS = 192;

/// @brief 单次新建或替换路径可提交的段数，与工具发现的 schema 共用。
inline constexpr std::size_t MAX_CHART_POLYLINE_SEGMENTS = 128;

/// @brief 从元数据选择无红线谱面的有效 BPM。
/// @details 缺失、负值哨兵和非有限值沿用 120，正值使用领域 BPM 范围。
double chartBeatFallbackBpm(double preference) noexcept;

/// @brief 小节和拍从一开始，分拍为拍内偏移，使用整数分子和分母。
/// @details 保持分数直到服务器最终换算，不把浮点相位作为 API 输入。
/// 拍号可以在截短小节或相位重置附近无效；具体位置由当前红线决定。
struct ChartBeatPosition {
    std::uint32_t m_measure{};         ///< 首条红线所在小节为 1。
    std::uint32_t m_beat{};            ///< 小节内的拍号。
    std::uint32_t m_numerator{};       ///< 拍内偏移的分子，小于分母。
    std::uint32_t m_denominator{ 1 };  ///< 拍内偏移的分母。
};

/// @brief 读取 measure、beat 和可选的 subdivision 字符串（例如 1/16）。
/// @details 只接受可无损表示的小节和拍号，无分拍字段表示拍首。
std::optional<ChartBeatPosition> parseChartBeatPosition(
    const nlohmann::json& arguments);

/// @brief 共同的传输入口值。成功返回数据，失败返回含 error 的对象。
/// @note 回调仅读取参数对象，连接和虚拟机句柄不进入领域服务。
using ChartNoteTool = nlohmann::json (*)(const nlohmann::json&);

/// @brief 桌面实例注入的读、写与写入结果查询。
/// @details Lua 的单 Note 入口继续复用领域服务；批次三项由 MCP 成组发现。
/// 任意批次回调缺失时，测试宿主仍可以提供既有的单物件查询和写入。
struct ChartNoteTools {
    ChartNoteTool m_resolveBeat{};  ///< 读取指定谱面的拍号坐标。
    ChartNoteTool m_addNote{};      ///< 提交单个普通 Note 的写入请求。
    ChartNoteTool m_noteStatus{};   ///< 观察提交的实际应用结果。
    ChartNoteTool m_previewEdit{};  ///< 冻结一组校验过的 Note/Hold 差异。
    ChartNoteTool m_commitEdit{};   ///< 将同一计划至多投递一次。
    ChartNoteTool m_editResult{};   ///< 查询整批修改的实际应用结果。
};
}  // namespace MMM::Editor
