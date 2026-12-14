#pragma once

#include "mmm/note/NoteType.h"
#include "mmm/sample/AudioSample.h"

#include <nlohmann/json_fwd.hpp>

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
    /// @brief 会话编辑修订，用于预览写入的基线；文件读取时缺省。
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

/// @brief 区分全谱时间索引与当前主视口查询。
enum class ChartQueryMode {
    /// @brief 按全谱时间排序索引分页。
    All,
    /// @brief 按当前焦点的主画布查询已发布的可见内容。
    Visible,
};

/// @brief MCP 和 Lua 采用相同的模式名称；未识别值由各入口报告。
inline std::optional<ChartQueryMode> parseChartQueryMode(std::string_view mode)
{
    if ( mode == "all" ) return ChartQueryMode::All;
    if ( mode == "visible" ) return ChartQueryMode::Visible;
    return std::nullopt;
}

/// @brief 玩家物件或折线子段可单独修改的公共属性。
/// @details 音量属于该绑定实例，项目资源自身的混音配置不随物件保存。
struct ChartObjectProperties {
    /// @brief 存于物件的单条批注，空字符串代表无批注。
    std::string m_annotation;
    /// @brief 项目音效及实例音量，未绑定时为空。
    std::optional<AudioSampleBinding> m_sampleBinding;
    /// @brief 比较可公开编辑的属性，不检查几何或其它格式字段。
    bool operator==(const ChartObjectProperties&) const = default;
};

/// @brief 按谱面时间线解释的物件端点，与画布吸附选项无关。
struct ChartObjectBeatPosition {
    std::uint64_t m_measure{};      ///< 从 1 开始的小节号。
    std::uint32_t m_beat{};         ///< 从 1 开始的小节内拍号。
    double        m_beatOffset{};   ///< 未量化的拍内偏移，以一拍为单位。
    std::uint8_t  m_numerator{};    ///< 命中常见分拍时的最简分子。
    std::uint8_t  m_denominator{};  ///< 零表示没有匹配的常见分拍。
};

/// @brief MCP 与 Lua 共用的拍位字段，未识别分数时仍保留原始偏移。
void to_json(nlohmann::json& json, const ChartObjectBeatPosition& position);

/// @brief 循序排列的折线子段，使用源秒和零起点的玩家轨。
/// @details 保留各段的实际起点供旧谱面诊断。编辑器为每段附加稳定标识，
/// 路径替换可凭此标识继续使用段原有的非几何属性。
struct ChartSegment {
    /// @brief Hold 或 Flick；旧谱面可能含不能作为新路径写入的段。
    NoteType m_type{};
    /// @brief 实际段首，单位为秒。
    double m_time{};
    /// @brief Hold 的时长，单位为秒。
    double m_duration{};
    /// @brief 段首玩家轨。
    int m_lane{};
    /// @brief Flick 的有符号轨差。
    int m_trackDelta{};
    /// @brief 已打开会话的段标识，文件读取时为空。
    std::string m_id{};
    /// @brief 子段自己的属性，与父对象的属性分别保存。
    ChartObjectProperties m_properties{};
    /// @brief 根据保存的实际段首计算，可独立于前一段的终点。
    std::optional<ChartObjectBeatPosition> m_beatPosition{};
    /// @brief Hold 子段尾点的派生拍位，Flick 的横向端点共用段首拍位。
    std::optional<ChartObjectBeatPosition> m_endBeatPosition{};
    /// @brief 对路径校验仅比较几何和身份，属性各自有独立的编辑基线。
    bool operator==(const ChartSegment& other) const
    {
        return m_type == other.m_type && m_time == other.m_time &&
               m_duration == other.m_duration && m_lane == other.m_lane &&
               m_trackDelta == other.m_trackDelta && m_id == other.m_id;
    }
};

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
    /// @brief 根物件在所属轨道域内的逻辑身份；不可编辑的来源留空。
    std::string m_objectId;
    /// @brief Flick 的有符号轨差；普通点按及长条不使用。
    int m_trackDelta{};
    /// @brief 折线子段按父模型顺序返回，只有根物件携带路径。
    std::vector<ChartSegment> m_segments{};
    /// @brief 此物件自身的批注与采样绑定。
    ChartObjectProperties m_properties{};
    /// @brief 物件起点的派生拍位。无法映射到有效小节时为空。
    std::optional<ChartObjectBeatPosition> m_beatPosition{};
    /// @brief 独立 Hold 的尾点拍位，以尾点所在的红线段独立计算。
    std::optional<ChartObjectBeatPosition> m_endBeatPosition{};
};

/// @brief 写入对象自身的批注和采样绑定，段属性与根对象口径一致。
void appendChartObjectProperties(nlohmann::json&              row,
                                 const ChartObjectProperties& properties);

/// @brief 补充长条尾点或折线路径的几何与拍位，供 MCP 和 Lua 共用。
void appendChartPathFields(nlohmann::json& row, const ChartObject& object);

/// @brief 画布可见时间的闭区间，秒单位且起点不大于终点。
struct ChartTimeRange {
    /// @brief 可见时间下界，允许音频原点前的负时间。
    double m_start{};
    /// @brief 可见时间上界，可能晚于最后一个物件。
    double m_end{};
};

/// @brief 可见区域分页的元数据，与返回物件使用同一次读取。
struct ChartViewport {
    /// @brief 主画布谱面区域的时间边界。
    ChartTimeRange m_range;
    /// @brief 此视野匹配的总物件数，独立于全谱 objectCount。
    std::size_t m_objectCount{};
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
    /// @brief 仅可见区域查询返回这份元数据。
    std::optional<ChartViewport> m_viewport;
};
}  // namespace MMM::Editor
