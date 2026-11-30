#include "HttpResponseStream.h"

#include <string>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief 构建共用 HTTP 响应前缀。所有响应都属于一次授权读取。
/// @param status 已由 HTTP 适配器选择的状态行。
/// @param type 为空时省略 Content-Type。
/// @return 没有最终空行的头部前缀，调用者补充分帧信息。
std::string responseHead(std::string_view status, std::string_view type)
{
    // 请求逐次鉴权，禁止中间缓存后重放包含谱面的结果。
    std::string head = "HTTP/1.1 ";
    head += status;
    head += "\r\nCache-Control: no-store\r\nConnection: close\r\n";
    // HTTP 纯状态应答不附带媒体类型，避免客户端把空主体当 JSON。
    if ( !type.empty() ) {
        head += "Content-Type: ";
        head += type;
        head += "\r\n";
    }
    return head;
}
}  // namespace

/// @brief 保存当前连接写端，传输层负责超时和关闭。
/// @param writer 按序写完提供的字节，底层失败时返回 false。
HttpResponseStream::HttpResponseStream(Writer writer)
    : m_writer(std::move(writer))
{
}

/// @brief 带精确 Content-Length 的单次响应，不再接受事件。
/// @param body 已编码的有限响应体。
/// @param headers 由服务提供的额外固定字段，不能包含来自请求的原始内容。
bool HttpResponseStream::reply(std::string_view status, std::string_view type,
                               std::string_view body, std::string_view headers)
{
    // 即使首部发送失败，调用者也不能在这条连接上尝试发送另一份响应。
    if ( std::exchange(m_started, true) ) return false;
    auto head = responseHead(status, type);
    // HTTP 204 不携带长度；当前回包使用 202 或完整的状态响应。
    head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    // 扩展头位于正文前，固定长度仍按本次 body 独立计算。
    head += headers;
    head += "\r\n";
    // 头部失败后不继续写正文，避免客户端收到无法识别的半包。
    return m_writer(head) && (body.empty() || m_writer(body));
}

/// @brief 打开独立 SSE 响应，仅在首部确实写出时允许发送事件。
/// @return SSE 首部成功写入后才返回真。
/// @details 默认只服务一次请求，连接结束标志本次事件序列完成。
bool HttpResponseStream::beginEvents()
{
    if ( std::exchange(m_started, true) ) return false;
    // 流式模式没有事先确定的内容长度，通过关闭连接结束正文。
    m_events = m_writer(responseHead("200 OK", "text/event-stream") + "\r\n");
    return m_events;
}

/// @brief 原子组装一个 SSE 事件，避免事件边界与 JSON 分隔混淆。
/// @param json 单条完整的紧凑 JSON 字符串。
/// @details 只接受单行事件数据，防止首部或多条 SSE 事件被当作数据写入。
bool HttpResponseStream::sendEvent(std::string_view json)
{
    if ( !m_events || json.find_first_of("\r\n") != json.npos ) return false;
    // 以标准事件名和空行分隔，客户端逐条识别事件边界。
    std::string event = "event: message\ndata: ";
    event += json;
    event += "\n\n";
    // 短写失败后不再继续流，客户端可在新连接重新读取。
    m_events = m_writer(event);
    return m_events;
}
}  // namespace MMM::Mcp
