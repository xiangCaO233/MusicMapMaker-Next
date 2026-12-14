#pragma once

#include <nlohmann/json_fwd.hpp>

#include <optional>
#include <vector>

namespace MMM::Editor
{
struct ChartBeatPosition;
struct ChartTimelineRow;
struct ChartTimingPoint;
}  // namespace MMM::Editor

namespace MMM::Logic
{
struct CmdInsertChartNote;
struct SessionContext;

/// @brief 在会话临界区内复制真实红线；调用者在锁外可构造节奏投影。
/// @warning 仅供显式编辑或查询；不可加入逐帧路径。
std::vector<Editor::ChartTimingPoint> captureChartTempoPoints(
    const SessionContext& context);

/// @brief 以已投影红线和拍内分数换算谱面秒坐标。
/// @note 批次预览和单 Note 写入复用相同的拍号、相位和曲线语义。
std::optional<double> resolveChartBeatTime(
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm,
    const Editor::ChartBeatPosition& position);

/// @brief 用项目目录键选谱，支持拍位和秒坐标的双向换算。
/// @warning 低频服务调用；Lua 通过文件线程派发。
nlohmann::json resolveChartBeat(const nlohmann::json& args);

/// @brief 校验指定打开实例并提交可撤销的 Note 创建命令。
/// @warning 显式动作调用，使用尝试锁，不等待逻辑更新。
nlohmann::json submitChartNote(const nlohmann::json& args);

/// @brief 查询本次提交的执行结果；成功后带有实际写入的秒时间。
nlohmann::json readChartNoteStatus(const nlohmann::json& args);

/// @brief 在会话命令消费点复核目标与轨道，完成单次创建和回执。
/// @warning 只在逻辑线程处理显式命令，不在普通帧遍历谱面。
void applyChartNote(SessionContext& context, const CmdInsertChartNote& cmd);
}  // namespace MMM::Logic
