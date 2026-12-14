#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>

namespace MMM::Editor
{
/// @brief 按谱面时间线解释的物件端点或时间线事件位置。
/// @details 拍内偏移保留原始值，分数识别与画布的吸附选项无关。
/// 小节编号沿用生效拍号，拍号变更前被截断的小节仍占用一个编号。
/// 无法由红线或谱面首选 BPM 定位时，调用方应省略整个位置。
struct ChartObjectBeatPosition {
    std::uint64_t m_measure{};      ///< 从 1 开始的小节号。
    std::uint32_t m_beat{};         ///< 从 1 开始的小节内拍号。
    double        m_beatOffset{};   ///< 未量化的拍内偏移，以一拍为单位。
    std::uint8_t  m_numerator{};    ///< 命中常见分拍时的最简分子。
    std::uint8_t  m_denominator{};  ///< 零表示没有匹配的常见分拍。
};

/// @brief MCP 与 Lua 共用的拍位字段，未识别分数时仍保留原始偏移。
/// @param json 输出的小节、拍号和拍内连续偏移。
/// @param position 由同次谱面读取生成的有效位置。
/// @details 分数只补充命中的网格，调用方可以始终用连续偏移进行分析。
void to_json(nlohmann::json& json, const ChartObjectBeatPosition& position);
}  // namespace MMM::Editor
