#pragma once

#include <functional>
#include <string_view>

namespace MMM::Mcp
{
/// @brief 单次 HTTP 响应流的编码器，底层写入由传输提供。
/// @details SSE 首部只提交一次，随后可写入多个完整 JSON 事件。
/// 当前读工具只发送最终事件，关闭请求即结束该流。
class HttpResponseStream
{
public:
    /// @brief 写入返回 false 表示连接已失效，之后不再提交事件。
    using Writer = std::function<bool(std::string_view)>;

    /// @brief 绑定本请求的写端，其生命周期须覆盖响应编码。
    explicit HttpResponseStream(Writer writer);

    /// @brief 发送一个带长度的非流式回包，并结束可写响应状态。
    bool reply(std::string_view status, std::string_view type,
               std::string_view body, std::string_view headers = {});

    /// @brief 提交 SSE 响应首部，正文由连接结束界定。
    bool beginEvents();

    /// @brief 发送一个单行 MCP JSON 事件。
    bool sendEvent(std::string_view json);

private:
    /// @brief 连接上的全量短写适配，不暴露 socket 句柄。
    Writer m_writer;
    /// @brief 首部已经提交后不允许重选 HTTP 状态或内容类型。
    bool m_started = false;
    /// @brief 只有 SSE 首部成功提交后可以写事件。
    bool m_events = false;
};
}  // namespace MMM::Mcp
