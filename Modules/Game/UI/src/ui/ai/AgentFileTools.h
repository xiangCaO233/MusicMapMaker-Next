#pragma once

#include "ui/ai/EditorAgent.h"

#include <filesystem>
#include <functional>
#include <nlohmann/json_fwd.hpp>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::UI::Agent
{
/// @brief 只有桌面 Linux 和 macOS 提供通用 Shell。工具注册和调度共用此判定。
/// @details Windows 只提供 Python 解释器，文件查询等专用程序直接使用参数数组。
#if !defined(_WIN32) && (defined(__linux__) || defined(__APPLE__))
inline constexpr bool SHELL_AVAILABLE = true;
#else
inline constexpr bool SHELL_AVAILABLE = false;
#endif

/// @brief 一轮发送时复制的授权上下文。默认构造只允许逐次申请。
/// @details 不持有 UI、当前工程或配置对象，工作线程不能自行升级权限。
/// @warning 一轮一份，仅发送时捕获。切换会话后不能复用授权回调。
struct FileOptions {
    AgentAccess m_mode{ AgentAccess::Ask };  ///< 会话中由用户选择的模式。
    std::string m_creator;    ///< 只在本机建谱时填入，不随工具定义发送。
    std::string m_webPrompt;  ///< 用户语言的本轮搜索确认文字。
    std::filesystem::path m_downloads;  ///< 系统下载目录，可为空。
    std::filesystem::path m_music;      ///< 系统音乐目录，可为空。
};

/// @brief 返回系统提供的音乐和下载目录；测试可直接注入临时目录。
/// @warning 只在发送时执行，不在每帧布局阶段探测系统目录。
FileOptions fileOptions(AgentAccess access);

/// @brief 为普通对话添加文件工具，即使当前没有打开谱面也可独立建项。
/// @param tools 本轮的函数定义数组，不附带实际目录和默认创作者。
/// @details 由网络适配器统一转换成供应商格式，在执行侧仍需校验授权。
void appendFileTools(nlohmann::json& tools);

/// @brief 仅存活于单轮后台请求的文件工具集。
/// @details 不允许模型更改策略，批准回调返回后重新检查取消状态。
/// 只可创建新项目，原工程的修改仍走独立的预览及提交链。
class FileTools
{
public:
    /// @brief 交给宿主提示用户并等待其单次决定，工具不参与批准判断。
    using Ask = std::function<bool(std::string)>;
    /// @brief 路径与模式的生命周期由请求线程持有。
    FileTools(FileOptions options, std::stop_token stop, Ask ask);
    /// @brief 识别本类负责的工具，其余操作必须交还给谱面层。
    static bool accepts(std::string_view name);
    /// @brief 在模型回调线程同步完成一次已授权操作。
    nlohmann::json call(std::string_view name, const nlohmann::json& arguments);
    /// @brief 已发布的项目不因后续模型断流或取消而撤回。
    std::string m_createdProject;

private:
    /// @brief 只有用户选择的自动模式才根据低风险范围自动批准。
    bool permit(bool lowRisk, std::string message) const;
    /// @brief 通过受限参数调用 ripgrep，目录枚举和内容读取都需要独立授权。
    /// @warning 仅在后台任务中启动进程，不从界面线程执行文件搜索。
    nlohmann::json search(const std::filesystem::path& path,
                          const nlohmann::json&        args) const;
    /// @brief 分派文件修改、子进程与视频提取，参数和权限在各操作前核对。
    nlohmann::json  systemCall(std::string_view             name,
                               const std::filesystem::path& path,
                               const std::filesystem::path& destination,
                               const nlohmann::json&        args);
    FileOptions     m_options;  ///< 每轮不变的身份与目录。
    std::stop_token m_stop;     ///< 分析、复制和等待确认共享的取消信号。
    Ask             m_ask;  ///< 通过调用线程上的任务桥接 UI，不持有窗口指针。
    unsigned        m_calls{};  ///< 对失败调用也计数，避免无限请求授权。
};
}  // namespace MMM::UI::Agent
