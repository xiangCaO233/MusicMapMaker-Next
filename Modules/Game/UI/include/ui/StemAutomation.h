#pragma once

#include <nlohmann/json_fwd.hpp>

namespace MMM::Editor
{
struct ProjectMediaResult;
}

namespace MMM::UI
{
/// @brief 列出应用固定的分离模型、各自精确输出和已保存的本机绑定。
/// @warning 文件操作，供 MCP 或 Lua 后台入口调用。
Editor::ProjectMediaResult readStemModels(const nlohmann::json& arguments);

/// @brief 为当前项目的主音轨启动分离，需要时先部署已选预设。
/// @return 可用于查询进度的任务 ID；任务不占用调用线程。
Editor::ProjectMediaResult startStemAutomation(const nlohmann::json& arguments);

/// @brief 读取指定任务的阶段或已结算结果，允许调用方同其他媒体工具交替使用。
Editor::ProjectMediaResult readStemAutomation(const nlohmann::json& arguments);

/// @brief 退出时停止外部作业，由已有文件执行器回收任务。
/// @warning 生命周期入口，不等待外部进程。
void stopStemAutomation();
}  // namespace MMM::UI
