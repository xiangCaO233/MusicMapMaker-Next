#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace MMM::Mcp
{
/// @brief 某次已授权的当前谱面读取结果。
/// @details 字段来自同一版会话快照，以免标题、轨数与修订指向不同状态。
/// 编辑器在交付此值之前完成授权检查，协议线程无需接触可变会话。
struct ChartContext {
    /// @brief 谱面公开标识，由编辑器提供，不依赖本机路径。
    std::string m_chartId;
    /// @brief 此次打开实例的标识，关闭重开后由编辑器重新分配。
    std::string m_generation;
    /// @brief 快照所属修订；首次接入期间可缺省，不能用作写入基线。
    std::optional<std::uint64_t> m_revision;
    /// @brief 当前快照中的谱面标题，允许为空。
    std::string m_title;
    /// @brief 玩家轨道总数，轨道从零编号。
    std::uint32_t m_playerLaneCount = 0;
};
}  // namespace MMM::Mcp
