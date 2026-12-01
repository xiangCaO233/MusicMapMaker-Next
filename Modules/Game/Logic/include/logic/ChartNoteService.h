#pragma once

#include <nlohmann/json_fwd.hpp>

namespace MMM::Logic
{
struct CmdInsertChartNote;
struct SessionContext;

/// @brief 以项目目录键解析拍号，可读未打开谱面文件。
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
