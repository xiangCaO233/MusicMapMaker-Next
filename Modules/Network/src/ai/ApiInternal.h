#pragma once

#include "network/ai/Provider.h"

#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

namespace MMM::AI::Internal
{
/// @brief 每个 HTTP 响应拥有一个有界 SSE 解码器，网络分片与事件边界分开。
/// @details 多行 data 在事件结束时合并；回调只收到完整 JSON。
class ApiEvents
{
public:
    /// @brief 接收完整事件的同步回调，仅由请求工作线程调用。
    std::function<void(const nlohmann::json&)> m_event;
    /// @brief 消费任意大小的传输分片；拒绝超长或无效的 JSON 事件。
    bool feed(std::string_view bytes);
    /// @brief 冲刷末尾没有空行的最后事件。
    bool finish();

private:
    /// @brief 按 SSE 规范处理一行，忽略事件名与心跳。
    bool line(std::string_view value);
    /// @brief 当前尚未找到换行的字节，不能跨请求复用。
    std::string m_pending;
    /// @brief 当前事件的 data 行，事件派发后立即清空。
    std::string m_data;
};
/// @brief 将通用消息与发现 schema 转为供应商请求；失败时返回空值和说明。
nlohmann::json apiPayload(const Request& request, std::string& error);
/// @brief 聚合一次供应商响应并保留工具签名，供下一轮工具结果回传。
/// @details 文本增量即时发送，完整内容仅供同一工作线程续写。
class ApiTurn
{
public:
    /// @brief 固定供应商和回调，在一次请求结束后可读取结果。
    ApiTurn(std::string provider, const Callbacks& callbacks);
    /// @brief 消费已经解码的供应商事件，更新内容及完成状态。
    void accept(const nlohmann::json& event);
    /// @brief 完整输出，包含思考签名或加密推理内容。
    nlohmann::json m_output = nlohmann::json::array();
    /// @brief 只有正常完成的响应可以进入工具执行阶段。
    bool m_complete{ false };
    /// @brief 异常响应保持失败，不再提交部分工具参数。
    bool m_failed{ false };

private:
    /// @brief 当前供应商的固定身份。
    std::string m_provider;
    /// @brief 工作线程借用调用者回调，生命周期由 runApi 保证。
    const Callbacks& m_callbacks;
    /// @brief Claude 初始事件给出输入计数，后续仅给输出计数时仍需保留。
    int m_inputTokens{};
    /// @brief 同一响应的输出计数递增，界面展示最近完整计量。
    int m_outputTokens{};
};
/// @brief 执行一次完整输出里的工具，追加原始供应商消息及结果。
/// @return true 表示追加了工具结果，需要继续请求。
bool appendApiTools(const Request& request, const Callbacks& callbacks,
                    const nlohmann::json& output, nlohmann::json& payload);
}  // namespace MMM::AI::Internal
