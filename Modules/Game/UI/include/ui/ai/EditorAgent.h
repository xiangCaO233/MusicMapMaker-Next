#pragma once

#include <memory>
#include <string>
#include <vector>

namespace MMM::UI
{
/// @brief 从某个源发现的模型；上下文长度为零时不展示虚构的百分比。
struct AgentModel {
    /// @brief 服务端模型标识。
    std::string m_id;
    /// @brief 提供商声明的输入窗口，以 token 为单位。
    int m_context{};
};

/// @brief 设置和聊天选择器共享的展示信息，不含鉴权材料。
struct AgentSource {
    /// @brief 仅有托管搜索接口的来源可将全局偏好转为一次请求的搜索工具。
    /// @warning 设置页每帧只比较来源标识，无远程能力探测。
    bool supportsSearch() const
    {
        return m_provider == "google" || m_provider == "openai" ||
               m_provider == "anthropic";
    }
    /// @brief 本机连接身份，允许同一家供应商添加多个密钥。
    std::string m_id;
    /// @brief 区分 API 与官方订阅适配器。
    std::string m_provider;
    /// @brief 用户为本机连接选择的名称。
    std::string m_label;
    /// @brief 最近一次完整发现的模型。
    std::vector<AgentModel> m_models;
};

/// @brief 展示中的一轮消息，附件的原始字节不会进入历史。
struct AgentMessage {
    /// @brief user 或 assistant，不能从本地存档注入系统消息。
    std::string m_role;
    /// @brief 增量拼接的正文。
    std::string m_text;
    /// @brief 提供商公开的摘要，不参与后续对话回放。
    std::string m_reasoning;
    /// @brief 只保留本轮发送的文件名。
    std::vector<std::string> m_attachments;
};

/// @brief 对话索引或用户维护的记忆条目。
struct AgentEntry {
    /// @brief 重命名不改变身份。
    std::string m_id;
    /// @brief 对话名称，记忆留空。
    std::string m_title;
    /// @brief 记忆内容；对话正文由会话按 ID 管理。
    std::string m_text;
    /// @brief 禁用的记忆不进入新请求。
    bool m_enabled{};
};

/// @brief 用户在输入栏选择的本轮外部文件和联网搜索策略。
enum class AgentAccess {
    Ask,   ///< 对文件和联网搜索分别询问。
    Auto,  ///< 自动处理常用音乐目录的音频与新项目，其他文件单独确认。
    Full   ///< 允许以系统用户权限直接读写文件、联网和执行脚本。
};

/// @brief 只含值的显示状态，供后台保存任务取得独立快照。
struct AgentState {
    /// @brief 权限仅在当前对话内生效，不从存档自动恢复高权限。
    AgentAccess m_access{ AgentAccess::Ask };
    /// @brief 本轮等待决定的具体操作及规范路径，由后台任务发布。
    std::string m_approval;
    /// @brief 已经落盘的新项目根，点击审核前不改变编辑器焦点。
    std::string m_createdProject;
    /// @brief 当前配置的连接。
    std::vector<AgentSource> m_sources;
    /// @brief 当前连接标识。
    std::string m_sourceId;
    /// @brief 实际发送的模型名称，可手填。
    std::string m_model;
    /// @brief 推理强度，默认由模型决定。
    std::string m_effort{ "default" };
    /// @brief 搜索偏好与当前来源的支持情况独立保存。
    bool m_search{ true };
    /// @brief 本轮是否发送焦点谱面并允许预览。
    bool m_shareChart{ true };
    /// @brief 任务进行中，避免重复提交。
    bool m_busy{};
    /// @brief 麦克风采集中。
    bool m_recording{};
    /// @brief 当前工具或操作状态。
    std::string m_status;
    /// @brief 最近一次可展示的失败原因。
    std::string m_error;
    /// @brief 转写稿由输入框取走后清空。
    std::string m_transcript;
    /// @brief 尚未获得回复的失败请求交还草稿，不能被历史重放。
    std::string m_retryText;
    /// @brief 仅在内存保留，供用户修正媒体类型或删除无法读取的路径。
    std::vector<std::string> m_retryFiles;
    /// @brief 最近一次生成的实际输入量。
    int m_inputTokens{};
    /// @brief 最近一次生成的实际输出量。
    int m_outputTokens{};
    /// @brief 选中模型声明的窗口，未知时为零。
    int m_contextLimit{};
    /// @brief 当前会话的流式消息。
    std::vector<AgentMessage> m_messages;
    /// @brief 用户确认前可核对的具体变更。
    std::string m_preview;
    /// @brief 可切换的会话目录。
    std::vector<AgentEntry> m_chats;
    /// @brief 跨会话记忆，由用户显式维护。
    std::vector<AgentEntry> m_memories;
    /// @brief 当前会话身份。
    std::string m_chatId;
};

/// @brief 桌面智能体的 UI 线程状态。视图可隐藏，运行任务独立于窗口生命周期。
/// @details 除转写草稿外，视图经方法更新状态；提供商只能操作后台快照。
class EditorAgent : public AgentState
{
public:
    /// @brief 首次访问时创建空状态，按需恢复本机配置。
    EditorAgent();
    /// @brief 最后一道退出保护，保证后台回调全部结束。
    ~EditorAgent();
    /// @brief 合并后台消息，不依赖窗口可见性。
    /// @warning 每帧调用；禁止等待网络和扫描谱面。
    void update();
    /// @brief 停止录音与请求，释放后台持有的工具入口。
    /// @warning 仅关闭程序时等待工作线程。
    void shutdown();
    /// @brief 新增连接；仅用户勾选后保存 API 密钥。
    void addSource(std::string provider, std::string label, std::string key,
                   bool persist);
    /// @brief 解除本机绑定，不退出官方客户端。
    void removeSource(std::string id);
    /// @brief 后台替换指定连接的模型列表。
    void refreshModels(std::string id);
    /// @brief 选中源、模型及下次请求选项，不自动发送历史。
    void select(std::string id, std::string model, std::string effort);
    /// @brief 未添加来源时也可以预先关闭搜索。
    void setSearch(bool enabled);
    /// @brief 捕获当前对话，成功排队后才允许清空输入框。
    bool send(std::string text, std::vector<std::string> paths);
    /// @brief 请求中止当前生成或丢弃录音。
    void cancel();
    /// @brief 仅回答当前可见的单次批准请求，不会扩大其他工具的权限。
    void respond(bool allow);
    /// @brief 开始录音或停止并转写，转写结果不自动发送。
    void record();
    /// @brief 仅在本机明确同意后提交上次预览。
    void decide(bool accept);
    /// @brief 开始独立会话，保留源选择。
    void newChat();
    /// @brief 切换时丢弃未确认的编辑计划。
    void openChat(std::string id);
    /// @brief 更新会话标题。
    void renameChat(std::string id, std::string title);
    /// @brief 删除本地对话与其历史。
    void deleteChat(std::string id);
    /// @brief 新建或修改用户可控的长期记忆。
    void saveMemory(std::string id, std::string text, bool enabled);
    /// @brief 移除后续请求中的记忆。
    void deleteMemory(std::string id);
    /// @brief 禁用时同时撤销待提交计划。
    void setShareChart(bool enabled);

private:
    /// @brief 隔离网络、文件存储、音频和编辑实现。
    struct Impl;
    /// @brief 生命周期随编辑器，不随窗口。
    std::unique_ptr<Impl> m_impl;
};
/// @brief 编辑器与模型设置共享的单一 UI 线程实例。
EditorAgent& editorAgent();
/// @brief 仅已开启过智能体的实例需要推进任务。
/// @warning 每帧调用，禁止在此初始化存档或访问磁盘。
void updateEditorAgent();
/// @brief 主界面析构前回收任务，未打开过智能体时不初始化服务。
/// @warning 仅应用退出执行，可能等待在途任务取消和存档完成。
void shutdownEditorAgent();
}  // namespace MMM::UI
