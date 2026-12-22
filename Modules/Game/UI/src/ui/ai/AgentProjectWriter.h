#pragma once

#include <filesystem>
#include <nlohmann/json_fwd.hpp>
#include <stop_token>

namespace MMM::UI::Agent
{
/// @brief 在独占的新目录创建原生项目和首张谱面，复制已授权的主音轨。
/// @param audio 调用方已经验证访问权限的现有本机音频。
/// @param destination 已授权的绝对目标目录，必须尚不存在且父目录已存在。
/// @param args title、bpm、operations 必填，其余支持
/// artist、creator、version、lanes、offsetMs。
/// @param stop 取消令牌，取消时删除本次创建的目录并保留输入音频。
/// @return 成功返回 projectPath、chartPath、title、notes，失败仅返回 error。
/// @details 仅使用局部领域对象，不读取当前项目、不打开标签、不发送工作区事件。
/// 操作支持 note、hold、flick、polyline 的 create，时间单位为秒。
/// @warning 供后台任务调用；包含文件复制、完整谱面构造和磁盘持久化。
nlohmann::json createAgentProject(const std::filesystem::path& audio,
                                  const std::filesystem::path& destination,
                                  const nlohmann::json&        args,
                                  std::stop_token              stop);
}  // namespace MMM::UI::Agent
