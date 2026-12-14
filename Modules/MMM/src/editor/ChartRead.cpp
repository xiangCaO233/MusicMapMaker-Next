#include "mmm/editor/ChartRead.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>

namespace MMM::Editor
{
namespace
{
/// @brief 写入长条的实际结束时间与同次查询派生的拍位。
/// @param row 独立 Hold 或折线 Hold 段的公开对象。
/// @param time 保存的起点与时长之和，单位为秒。
/// @param position 可独立于起点拍位缺省。
/// @details 与头部一样使用源谱面坐标。负时长的原始尾点仍早于其头部。
void appendHoldEnd(nlohmann::json& row, double time,
                   const std::optional<ChartObjectBeatPosition>& position)
{
    // 无法定位尾点时保留秒值，例如尾点仍位于第一条红线之前。
    row["endSeconds"] = time;
    if ( position ) row["endBeatPosition"] = *position;
}

/// @brief 将一个保存的子段转换为可用于 MCP 和 Lua 的几何与属性。
/// @param segment 父折线路径中的一个已授权值快照。
/// @details Hold 段有两个时间位置，Flick 段首尾轨不同但共享秒值和拍位。
/// 保留段首原值以显示旧路径的断口。无法按小节解释的端点只保留秒值。
/// @return 一条按实际存储几何编码的子段，可按原顺序加入父对象。
nlohmann::json chartSegmentJson(const ChartSegment& segment)
{
    nlohmann::json node{ { "timeSeconds", segment.m_time },
                         { "lane", segment.m_lane } };
    if ( segment.m_beatPosition )
        node["beatPosition"] = *segment.m_beatPosition;
    if ( segment.m_type == NoteType::HOLD ) {
        node["type"] = "hold";
        appendHoldEnd(node,
                      segment.m_time + segment.m_duration,
                      segment.m_endBeatPosition);
    } else if ( segment.m_type == NoteType::FLICK ) {
        node["type"] = "flick";
        // 宽整数容纳旧文件可能存在的异常轨差，按原值报告以供诊断。
        node["endLane"] =
            static_cast<std::int64_t>(segment.m_lane) + segment.m_trackDelta;
    } else {
        // 旧文件中的非标准点也参与路径顺序，不能因不接受新写入而丢弃。
        node["type"] = "note";
    }
    // 文件来源没有会话身份。只有快照包含真实标识时才给出可写回的字段。
    if ( !segment.m_id.empty() ) node["segmentId"] = segment.m_id;
    appendChartObjectProperties(node, segment.m_properties);
    return node;
}
}  // namespace

/// @brief 导出对象自身的属性，采样使用 project_resources 提供的资源身份。
/// @param row 已建立的根对象或路径段，不改写几何、拍位或身份字段。
/// @param properties 值来自实时组件或保存文件，不带父对象的回退绑定。
/// @details JSON 用空值表示未绑定，Lua 通过既有 JSON 桥接读取为 nil。
/// 绑定音量属于对象实例，播放引擎套用的轨道增益不进入返回值。
void appendChartObjectProperties(nlohmann::json&              row,
                                 const ChartObjectProperties& properties)
{
    row["annotation"]   = properties.m_annotation;
    const auto& binding = properties.m_sampleBinding;
    row["sampleBinding"] =
        binding ? nlohmann::json{ { "resourceId", binding->m_audioResourceId },
                                  { "volume", binding->m_volume } }
                : nlohmann::json{};
}

/// @brief 补齐长条和折线查询行的路径字段，无需再访问谱面或时间线。
/// @param row 接收端已创建的物件行，Lua 可以先用空 JSON 提取路径字段。
/// @param object 已标注端点的物件值，子段沿用存档顺序。
/// @details 单个折线根仍占一个查询条目，所有子段放在它的 segments 数组。
/// 此处无需检查视野边界，即使部分路径在视野外也应保持完整。
/// 物件的 beatPosition 可从同一个快照直接读取，路径字段只补充额外几何。
/// @note 常规格点没有时长或子段，不会开辟路径数组或改变对象的字段形状。
void appendChartPathFields(nlohmann::json& row, const ChartObject& object)
{
    if ( object.m_type == "hold" ) {
        appendHoldEnd(
            row, object.m_time + object.m_duration, object.m_endBeatPosition);
    } else if ( object.m_type == "polyline" ) {
        // 显式保留空路径数组，使读取旧记录时仍能区分折线和普通物件。
        auto& segments = (row["segments"] = nlohmann::json::array())
                             .get_ref<nlohmann::json::array_t&>();
        segments.reserve(object.m_segments.size());
        // 逐项写出以保留同秒横移和紧接其后的持续段，不能按秒坐标合并节点。
        for ( const auto& segment : object.m_segments )
            segments.push_back(chartSegmentJson(segment));
    }
}
}  // namespace MMM::Editor
