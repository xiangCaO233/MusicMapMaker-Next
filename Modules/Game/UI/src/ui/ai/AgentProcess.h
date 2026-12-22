#pragma once

#include <filesystem>
#include <nlohmann/json_fwd.hpp>
#include <stop_token>
#include <string>
#include <vector>

namespace MMM::UI::Agent
{
/// @brief 在后台执行用户已批准的参数列表，执行器本身不授予访问权限。
/// @param argv 含可执行文件名的参数数组，不隐式引入命令解释器。
/// @param cwd 绝对工作目录，不改变宿主进程的全局当前目录。
/// @param stop 主任务取消信号；取消后终止本次进程组或作业。
/// @param timeoutSeconds 本轮最长执行时间，范围为一到三千六百秒。
/// @return exitCode、stdout、stderr、truncated；失败附带 error。
/// @details 每个输出流最多保留 16 KiB，仍继续排空其余数据以免子进程阻塞。
/// 无效 UTF-8 以替代字符返回，二进制输出不会破坏后续模型请求编码。
/// 仅传递常用路径、区域和代理环境，密钥及智能体令牌不会自动继承。
/// @warning 只允许后台工具线程调用；等待、清理与管道读取可能阻塞。
/// Windows 创建隐藏的子进程，退出时连同其 Job Object 内的后代一并回收。
/// POSIX 使用独立进程组，退出及超时均清理组内仍在运行的子进程。
nlohmann::json runAgentProcess(const std::vector<std::string>& argv,
                               const std::filesystem::path&    cwd,
                               std::stop_token stop, int timeoutSeconds);
}  // namespace MMM::UI::Agent
