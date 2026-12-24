#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

namespace MMM::AI
{
/// @brief 用户明确触发的单次任务。绑定订阅只采用官方客户端的登录态。
enum class Operation { Chat, Models, Transcribe, Login };

/// @brief 工作线程独占的请求快照，切换会话不得改变在途目标。
struct Request {
    /// @brief 操作类型决定是否允许发送消息或麦克风数据。
    Operation m_operation{ Operation::Chat };
    /// @brief 固定源类型，仅可映射到内置端点或官方客户端。
    std::string m_provider;
    /// @brief 仅密钥源使用，不拼接在提示词、日志或进程命令行中。
    std::string m_key;
    /// @brief 该源公开的模型标识，不同源的同名模型要分开处理。
    std::string m_model;
    /// @brief default 使用模型自己的默认策略。
    std::string m_effort{ "default" };
    /// @brief 编辑器对本次对话提供的任务约束。
    std::string m_instruction;
    /// @brief 用户明确允许本轮调用提供商的网络搜索。
    bool m_search{};
    /// @brief 按时间顺序排列，附件只随当轮请求传输。
    nlohmann::json m_messages = nlohmann::json::array();
    /// @brief 当前授权下可调用的进程内工具，不包含提交权限。
    nlohmann::json m_tools = nlohmann::json::array();
};

/// @brief 同步回调仅在请求工作线程上有效，不得保留传入的借用视图。
struct Callbacks {
    /// @brief 交由会话边界检查工具名、参数及谱面身份。
    std::function<nlohmann::json(std::string_view, const nlohmann::json&)>
        m_tool;
    /// @brief 增量正文或语音转写文本。
    std::function<void(std::string_view)> m_text;
    /// @brief 仅接收供应商明确公开的推理摘要。
    std::function<void(std::string_view)> m_reasoning;
    /// @brief 适合呈现的错误，不暴露原始鉴权数据。
    std::function<void(std::string_view)> m_error;
    /// @brief 列表条目，未提供上下文上限时第二个参数为零。
    std::function<void(std::string_view, int)> m_model;
    /// @brief 最近一次生成的输入和输出 token 数。
    std::function<void(int, int)> m_usage;
    /// @brief 仅上报本轮服务确认的实际窗口，未返回时保留模型目录的容量。
    std::function<void(int)> m_window;
};

/// @brief 通过内置 HTTPS 适配器执行，返回时全部回调结束。
void runApi(const Request&, const Callbacks&, std::stop_token);
/// @brief 通过官方订阅客户端执行，取消时回收本轮子进程。
void runSubscription(const Request&, const Callbacks&, std::stop_token);
}  // namespace MMM::AI
