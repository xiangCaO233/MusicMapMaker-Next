#pragma once

#include "EditorAgentTools.h"
#include "network/ai/Provider.h"
#include "ui/ai/EditorAgent.h"

#include <future>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace MMM::UI::Agent
{
/// @brief 除正文外，其余结果均在网络结束后一次交付。
struct Completion {
    /// @brief 出错或中断时不允许提交编辑。
    std::string m_error;
    /// @brief 只有完整发现成功才替换旧列表。
    std::vector<AgentModel> m_models;
    /// @brief 转写草稿不属于聊天记录。
    std::string m_transcript;
    /// @brief 用户决定是否提交本次工具预览。
    Plan m_plan;
};
/// @brief 工作线程把文本和计数合并，渲染线程每帧最多交换一次。
struct Delta {
    /// @brief 本次展示的新文本。
    std::string m_text;
    /// @brief 提供商选择公开的推理摘要。
    std::string m_summary;
    /// @brief 最近调用的领域工具。
    std::string m_tool;
    /// @brief 输入量未知时保留原值。
    int m_input{ -1 };
    /// @brief 输出增量由提供商报告。
    int m_output{ -1 };
    /// @brief 在本轮动态获知的窗口大小，零表示该批增量没有声明。
    int m_window{};
};
/// @brief 同一实例串行执行请求，窗口关闭不会取消任务。
class Task
{
public:
    /// @pre 上一任务已被 poll 或 stop 回收；有附件时消息数组非空。
    /// @details 界面 busy 门禁负责串行化，不允许直接用新任务覆盖 future。
    /// @brief 将有界的消息、附件路径和授权快照移交到后台。
    void start(AI::Request request, std::vector<std::string> paths,
               std::string wav, Tools tools);
    /// @brief 合并已经到达的增量，不等待网络完成。
    /// @warning 只有在途任务才检查，互斥区只保护短字符串追加和交换。
    std::optional<Completion> poll(AgentState& ui);
    /// @brief 请求提供商中止当前连接。
    void cancel();
    /// @brief 在销毁编辑器之前退出，回收工作线程。
    /// @warning 仅应用退出时允许等待。
    void stop();
    /// @brief UI 以操作类型解释完成数据，不能误把转写当作回复。
    AI::Operation m_operation{ AI::Operation::Chat };

private:
    /// @brief 只有短增量在锁内交换，工具查询与 HTTP 均在锁外执行。
    std::mutex m_mutex;
    /// @brief 尚未显示的输出，不随渲染帧数增长。
    Delta m_pending;
    /// @brief 每轮独立的主动取消状态。
    std::stop_source m_stop;
    /// @brief 最后销毁前完成，保证任务使用的成员仍有效。
    std::future<Completion> m_future;
};
/// @brief 只重放最近的文本历史，隐藏推理、文件路径和禁用记忆不会传输。
void makePrompt(AI::Request& request, const AgentState& ui, const Tools& tools);
}  // namespace MMM::UI::Agent
