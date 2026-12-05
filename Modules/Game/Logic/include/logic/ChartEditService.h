#pragma once

#include <nlohmann/json_fwd.hpp>

namespace MMM::Logic
{
struct CmdApplyChartEdit;
struct SessionContext;

/// @brief 在显式修订上验证整批 Note/Hold 变更，返回不可变的预览。
/// @warning 低频工具调用；并发编辑时尝试锁失败即可重试。
nlohmann::json previewChartEdit(const nlohmann::json& args);

/// @brief 将预览提交到原会话，同一计划重复提交只返回原操作编号。
/// @warning 低频工具调用；尝试进入会话，不等待逻辑更新。
nlohmann::json commitChartEdit(const nlohmann::json& args);

/// @brief 查询计划编号对应的执行回执，不进入会话锁。
nlohmann::json readChartEditResult(const nlohmann::json& args);

/// @brief 消费队列时复核整批差异，并提交唯一撤销动作。
/// @warning 逻辑线程仅在收到显式编辑命令时调用；不遍历全谱、不等待回执表。
void applyChartEdit(SessionContext& context, const CmdApplyChartEdit& cmd,
                    bool collaborating);
}  // namespace MMM::Logic
