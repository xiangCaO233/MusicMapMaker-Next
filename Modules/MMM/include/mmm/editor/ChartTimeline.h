#pragma once

#include "mmm/editor/ChartBeatLocation.h"
#include "mmm/timing/TimingEffect.h"
#include "mmm/timing/TimingInterpolation.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MMM
{
class TimingMetadata;
}

namespace MMM::Editor
{
struct ChartBeatPosition;
struct ChartSnapshot;

/// @brief 选择输出的时间线类别；每类均保留该类的完整原始事件序列。
enum class ChartTimelineKind {
    /// @brief 节拍红线与相邻红线的衔接信息。
    Bpm,
    /// @brief Scroll、Jump、HS、Stop 及 osu! 红线附带的效果。
    Effects,
};

/// @brief MCP 与 Lua 共用的类别解析，不接受隐式默认值。
std::optional<ChartTimelineKind> parseChartTimelineKind(std::string_view name);

/// @brief 从 ECS 或存档投影的显式时间点，统一使用秒。
/// @details 曲线共享的是不可变数学定义，读取方不持有会话或实体。
struct ChartTimingPoint {
    /// @brief 谱面时间，允许音频原点之前的负时间。
    double m_time{};
    /// @brief BPM、倍率、位移或冻结时间，由效果类别解释。
    double m_value{};
    /// @brief 原始事件类别；不把曲线内部采样展开成事件。
    TimingEffect m_effect{ TimingEffect::BPM };
    /// @brief 仅保留来源声明的小节拍数。
    std::optional<int> m_beatsPerMeasure;
    /// @brief osu! 时间点的原始效果位掩码。
    std::optional<int> m_osuEffects;
    /// @brief 可选的原生曲线定义，包含秒域或拍域自变量。
    std::optional<TimingInterpolation> m_interpolation;
    /// @brief 打开会话的可编辑时间点身份；读文件时为空。
    std::string m_timingId{};
};

/// @brief 复制显示所需的数值属性；来源没有该字段时保持缺省。
ChartTimingPoint makeChartTimingPoint(
    double time, double value, TimingEffect effect,
    const TimingMetadata&                     metadata,
    const std::optional<TimingInterpolation>& interpolation);

/// @brief 节奏段的左闭右开时间范围及与上一段的衔接。
/// @details 从第一条红线的第 1 拍开始，旧段尾部的短拍占一个编号。
struct ChartTempoSegment {
    /// @brief 下一条红线所在时间；最后一段延续到谱面的其余部分。
    std::optional<double> m_endTime;
    /// @brief 段首 BPM 的标称一拍时长，曲线内的瞬时拍长可改变。
    double m_beatLength{};
    /// @brief 此段控制范围的实际累计拍数，可包含小数拍。
    std::optional<double> m_beatSpan;
    /// @brief 段首拍号，和上一段的拍号范围衔接。
    double m_firstBeat{ 1 };
    /// @brief 最后一个被本段占用的拍号；零长度段或开放段不提供。
    std::optional<double> m_lastBeat;
    /// @brief 上一段即将在此时刻结束时的有效 BPM，考虑连续插值。
    std::optional<double> m_previousBpm;
    /// @brief 相对上一段最近整拍的有符号偏移，单位为拍。
    std::optional<double> m_previousBeatOffset;
    /// @brief 段首衔接分类；取值由稳定的查询协议定义。
    std::string_view m_transition{ "initial" };
};

/// @brief 一条时间线查询记录，节奏查询附带溯源和拍号派生数据。
struct ChartTimelineRow {
    /// @brief 从编辑会话或存档读取的真实事件。
    ChartTimingPoint m_point;
    /// @brief 红线的节奏范围；效果查询中为空。
    std::optional<ChartTempoSegment> m_tempo;
    /// @brief 时间线查询中的实际拍位；无法定位或仅投影时间点时为空。
    std::optional<ChartObjectBeatPosition> m_beatPosition{};
};

/// @brief 指定谱面的单次时间线观察结果。
/// @details 返回值脱离编辑器锁，不需要客户端打开谱面标签。
struct ChartTimelineSnapshot {
    /// @brief 当前画布标识；关闭谱面使用项目目录键。
    std::string m_chartId;
    /// @brief 用于在 MCP 或 Lua 中确认目标谱面的显示标题。
    std::string m_title;
    /// @brief 指向 project_charts 返回的项目条目。
    std::string m_projectKey;
    /// @brief editor 为内存数据，file 为保存文件。
    std::string_view m_source{ "editor" };
    /// @brief 本结果页的类别，决定各条目所含的派生字段。
    ChartTimelineKind m_kind{ ChartTimelineKind::Bpm };
    /// @brief 按时间升序排列的已写时间点。
    std::vector<ChartTimelineRow> m_rows;
    /// @brief 没有显式 BPM 点时用于拍号解析的谱面首选 BPM。
    double m_fallbackBpm{ 120.0 };
    /// @brief 实时会话代次，和 chart_query 使用相同值；文件读取不设置。
    std::string m_generation{};
    /// @brief 复制时间点时的谱面修订。可直接作为批量编辑的基线。
    std::uint64_t m_revision{};
};

/// @brief 编码会话代次和带版本的实体编号，避免旧谱面 ID 指向新实体。
/// @note 标识只在当前打开代次内使用，保存格式无需额外身份字段。
std::string chartTimingId(std::string_view generation, std::uint32_t entity);

/// @brief 将实际事件转换为查询与预览共用的字段，附带原生元数据。
/// @param point 真实时间点。
/// @param osuOnly 红线附带特效的派生行。编辑该红线时需使用 BPM 查询。
nlohmann::json chartTimingPointJson(const ChartTimingPoint& point,
                                    bool                    osuOnly = false);

/// @brief 对已复制的领域值计算节奏衔接或选择效果，不依赖会话锁。
/// @details 只为实际红线计算相位；末段无下一条红线，结束字段省略。
std::vector<ChartTimelineRow> projectChartTimeline(
    std::vector<ChartTimingPoint> points, ChartTimelineKind kind);

/// @brief 投影所选类别的事件并查询其实际拍位。
/// @param points 同一版谱面的时间点；效果查询也必须传入全部红线。
/// @param kind 输出的时间线类别。
/// @param fallbackBpm 已规范化的首选 BPM，仅在无红线时生效。
/// @details 仅在请求路径上执行，排序和拍位计算均应在会话锁外进行。
std::vector<ChartTimelineRow> projectChartTimelineWithBeatPositions(
    std::vector<ChartTimingPoint> points, ChartTimelineKind kind,
    double fallbackBpm);

/// @brief 将小节坐标转为红线投影中的全局整拍，沿用时间查询的截断规则。
/// @param rows 由 projectChartTimeline 生成的 BPM 行。
std::optional<double> chartWholeBeat(const std::vector<ChartTimelineRow>& rows,
                                     const ChartBeatPosition& position);

/// @brief 用已投影的 BPM 行将一个绝对秒坐标换算为实际拍位。
/// @param rows 由 projectChartTimeline 生成的 BPM 行，包含有效红线。
/// @param fallbackBpm 无红线时使用的、已经规范化的首选 BPM。
/// @param time 原始谱面秒坐标，允许为负。
/// @return 超出可编号范围时为空；其余位置按谱面时间线解释。
std::optional<ChartObjectBeatPosition> resolveChartBeatPosition(
    const std::vector<ChartTimelineRow>& rows, double fallbackBpm, double time);

/// @brief 将同一谱面版本的时间线投影到本页物件的起点、长条尾点和折线节点。
/// @details 只添加派生位置，保持实际时间和分页次序。调用时不应持有会话锁。
void annotateChartObjectBeatPositions(ChartSnapshot&                snapshot,
                                      std::vector<ChartTimingPoint> points,
                                      double fallbackBpm);

/// @brief 序列化公共接口形状；Lua 和 MCP 直接使用相同字段。
void to_json(nlohmann::json& json, const ChartTimelineSnapshot& snapshot);
}  // namespace MMM::Editor
