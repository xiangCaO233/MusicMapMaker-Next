#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::Editor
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
/// @brief 省略 limit 时读取的物件数，区别于显式请求的最大页宽。
inline constexpr std::size_t DEFAULT_CHART_PAGE_SIZE = 65'536;
/// @brief 显式指定 limit 时允许复制的最大物件数。
inline constexpr std::size_t MAX_CHART_PAGE_SIZE = 1'000'000;

/// @brief 从逻辑注册表复制的单个物件，时间单位为秒。
struct ChartObject {
    /// @brief 对外稳定的类型名。
    std::string_view m_type;
    /// @brief 物件起始时间。
    double m_time = 0;
    /// @brief 长条及折线路径持续秒数。
    double m_duration = 0;
    /// @brief 零起点的玩家轨道，负数代表草稿轨道。
    int m_lane = 0;
    /// @brief 标记折线内部节点，避免客户端重复统计根物件。
    bool m_subNote = false;
    /// @brief 草稿物件与可导出的正式物件分别标识。
    bool m_draft = false;
};

/// @brief 单次授权读取的不可变值。跨请求重新取样，不承诺游标冻结。
struct ChartSnapshot {
    /// @brief 与物件页来自相同临界区的身份和元数据。
    ChartContext m_context;
    /// @brief 当前物件索引中的条目数，包括草稿和折线子节点。
    std::size_t m_objectCount = 0;
    /// @brief 当前编辑历史是否有待保存的变更。
    bool m_dirty = false;
    /// @brief 观察到的本页物件，协议层在锁外序列化。
    std::vector<ChartObject> m_objects;
    /// @brief editor 代表会话内存，file 代表未载入谱面文件。
    std::string_view m_source = "editor";
    /// @brief 指定目录项查询时回传对应的工程实例键。
    std::string m_projectKey;
};
}  // namespace MMM::Editor
