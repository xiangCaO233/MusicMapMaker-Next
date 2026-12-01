#include "mcp/LoopbackServer.h"
#include "LoopbackSocket.h"

#include "HttpResponseStream.h"
#include "mcp/ToolRegistry.h"
#include "tools/BeatmapTools.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <limits>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief 工作线程使用单调时间衡量 I/O 预算。
/// 系统时间变动不会延长慢客户端的占用区间。
using Clock = std::chrono::steady_clock;
/// @brief 分开限制首部和正文，防止慢请求阻塞关闭或积压内存。
/// @details 首部超限立即停止读取；不会继续搜索正文中的类似分隔符。
constexpr std::size_t MAX_HEADERS = 8192;
/// @brief JSON 请求体上限为 1 MiB，首部和响应分别计量。
constexpr std::size_t MAX_BODY = 1024 * 1024;
/// @brief 读入完整请求和发送结果各自使用固定总预算。
constexpr auto REQUEST_TIMEOUT = std::chrono::seconds(2);

/// @brief 当前只接受直接请求，一条 TCP 连接只服务一个 HTTP 消息。
/// @details 每个请求的首部字符串拥有独立存储。
/// 发出响应后会丢弃整份请求，后续连接不能复用认证或路由状态。
struct HttpRequest {
    /// @brief HTTP 方法和目标，例如 POST 与 /mcp。
    std::string m_method;
    /// @brief 只匹配本端点路径，不解释 URL 查询或文件系统路径。
    std::string m_path;
    /// @brief 小写字段名。重复字段在解析时拒绝，避免歧义。
    std::map<std::string, std::string, std::less<>> m_headers;
    /// @brief 已按精确内容长度读取的 JSON 字节。
    std::string m_body;

    /// @brief 读取可选 HTTP 字段，缺省为空。
    /// @param name 已规范化的 ASCII 小写名称。
    /// @return 仅在当前 HttpRequest 生命周期内有效的字段视图。
    std::string_view header(std::string_view name) const
    {
        // 使用透明比较器查找视图，不为固定路由头分配临时字符串。
        const auto found = m_headers.find(name);
        return found == m_headers.end() ? std::string_view{} : found->second;
    }
};

/// @brief 等待短时间 socket 就绪。仅供工作线程调用，退出可在重试间隔检查。
/// @param socket 监听或已连接句柄。
/// @param writing 真时等待可写，否则等待读就绪。
/// @return 只在该唯一句柄就绪时返回真。
/// @details 短超时使接受、读写可周期性检查同一个停止令牌。
bool ready(NativeSocket socket, bool writing)
{
#if !defined(_WIN32)
    // select 对超出描述符位图的 POSIX 句柄没有定义。
    if ( socket >= FD_SETSIZE ) return false;
#endif
    // 读写分别等待，同一连接只有一个后台线程负责消费就绪事件。
    // 每次初始化集合，因为系统调用会覆写其内容。
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(socket, &fds);
    // 留出检查取消的机会，不让 select 在空闲连接上无界阻塞。
    timeval timeout{ 0, 100000 };
#if defined(_WIN32)
    constexpr int descriptorCount = 0;  // Winsock 忽略第一个参数。
#else
    const int descriptorCount = socket + 1;
#endif
    return select(descriptorCount,
                  writing ? nullptr : &fds,
                  writing ? &fds : nullptr,
                  nullptr,
                  &timeout) == 1;
}

/// @brief 端点只使用长度明确的 POST，绝不同时解释两种正文分帧。
/// @return 明确且预算内的字节数，无法确定边界时返回空。
/// @details 仅原生本机请求采用 Content-Length，端口不会作为 HTTP 中继。
std::optional<std::size_t> bodySize(const HttpRequest& request)
{
    // 拒绝分块和其他编码，避免当前读取器与中间代理对消息边界解释不一致。
    if ( request.m_headers.contains("transfer-encoding") ) return std::nullopt;
    // 非 POST 路径可没有正文，随后按端点能力返回相应方法错误。
    const auto length = request.header("content-length");
    if ( length.empty() )
        return request.m_method == "POST" ? std::nullopt
                                          : std::optional<std::size_t>{ 0 };
    std::size_t count = 0;
    const auto  end   = length.data() + length.size();
    // 完整消费十进制字段，不接受带符号、尾缀或超出整数表示的长度。
    const auto parsed = std::from_chars(length.data(), end, count);
    if ( parsed.ec != std::errc{} || parsed.ptr != end || count > MAX_BODY )
        return std::nullopt;
    return count;
}

/// @brief 解析简化的 HTTP/1.1 首部。字段折叠和非法字段名直接拒绝。
/// @param head 已完成分帧且长度受限的首部区域。
/// @return 存储规范化首部的请求，尚未填入正文。
/// @details 连接不复用，因而不解释升级、代理请求目标或折行兼容。
std::optional<HttpRequest> parseHead(std::string_view head)
{
    // 请求行不混入字段扫描。单独的请求行仍能进入后续必填字段检查。
    const auto lineEnd   = head.find("\r\n");
    const auto first     = head.substr(0, lineEnd);
    const auto methodEnd = first.find(' ');
    const auto pathEnd   = first.rfind(' ');
    // 端点只提供 HTTP/1.1，明确拒绝缺少方法、目标或版本的起始行。
    if ( methodEnd == first.npos || methodEnd == pathEnd ||
         first.substr(pathEnd + 1) != "HTTP/1.1" )
        return std::nullopt;
    HttpRequest request;
    request.m_method = first.substr(0, methodEnd);
    // 保留原始目标给固定端点匹配，不 percent-decode 到其他路径。
    request.m_path = first.substr(methodEnd + 1, pathEnd - methodEnd - 1);
    if ( lineEnd == head.npos ) return request;
    head.remove_prefix(lineEnd + 2);
    // 向前消费一行后丢弃前缀，确保每个字节只属于一个字段。
    while ( !head.empty() ) {
        const auto next = head.find("\r\n");
        const auto line = head.substr(0, next);
        // 字段名第一次出现冒号处结束；字段值可含 URL 或其他冒号。
        const auto split = line.find(':');
        if ( split == 0 || split == line.npos ) return std::nullopt;
        std::string name(line.substr(0, split));
        // 只对 ASCII 大写做折叠，系统 locale 不影响 Host 或 Authorization
        // 查找。
        for ( auto& c : name ) {
            if ( c >= 'A' && c <= 'Z' ) c = static_cast<char>(c - 'A' + 'a');
            if ( !(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') &&
                 c != '-' )
                return std::nullopt;
        }
        auto value = line.substr(split + 1);
        // 去掉字段两侧的 HTTP 空白，内部空白仍由各字段语法解释。
        const auto start = value.find_first_not_of(" \t");
        value = start == value.npos
                    ? std::string_view{}
                    : value.substr(start,
                                   value.find_last_not_of(" \t") - start + 1);
        // 回车、换行与控制字节不可出现在字段内容中。
        // 相同首部重复出现时拒绝整条消息，认证和正文长度不采用任意优先级。
        if ( std::ranges::any_of(value,
                                 [](unsigned char c) {
                                     return (c < 0x20 && c != '\t') ||
                                            c == 0x7f;
                                 }) ||
             !request.m_headers.emplace(std::move(name), value).second )
            return std::nullopt;
        // 最后一个字段后不再假设还有换行，因为首部分隔符已被上层移除。
        if ( next == head.npos ) break;
        head.remove_prefix(next + 2);
    }
    return request;
}

/// @brief 在总时限内读取精确的请求，逐字节到达也不能延长连接寿命。
/// @param stop 服务实例停止后不再积累输入。
/// @return 唯一完整的 HTTP 请求；关闭、超限和缺字节均为空。
/// @details 只有遇到首部结束才计算正文长度，不扫描正文来猜测边界。
std::optional<HttpRequest> receiveRequest(NativeSocket    socket,
                                          std::stop_token stop)
{
    std::string bytes;
    // 局部缓冲是固定长度，客户端不能决定栈分配量。
    std::array<char, 4096> buffer;
    const auto             deadline = Clock::now() + REQUEST_TIMEOUT;
    // 连接只保留一条已解析请求，正文片段到达后继续填充同一份请求。
    std::optional<HttpRequest> request;
    std::size_t                offset = 0;
    std::size_t                length = 0;
    // 总预算在第一段数据前开始，慢客户端不能靠持续发送少量字节刷新截止时间。
    while ( !stop.stop_requested() && Clock::now() < deadline ) {
        if ( !ready(socket, false) ) continue;
        const auto received =
            recv(socket, buffer.data(), static_cast<int>(buffer.size()), 0);
        // 对端关闭或系统错误后立即放弃未完成的请求，无需等待剩余预算。
        if ( received <= 0 ) break;
        bytes.append(buffer.data(), static_cast<std::size_t>(received));
        // 首部解析成功后保留结果，收到后续正文片段时不重复分配首部字段。
        // 格式不完整时无法信任版本或路由头，仅返回 HTTP 层失败。
        if ( !request ) {
            const auto end = bytes.find("\r\n\r\n");
            // 尚未看到分隔符且未超首部预算时才继续。
            // 一旦找到首部终止，不会在尾随字节中搜索替代终止位置。
            if ( end == bytes.npos && bytes.size() <= MAX_HEADERS ) continue;
            if ( end == bytes.npos || end > MAX_HEADERS ) return std::nullopt;
            request = parseHead(std::string_view(bytes).substr(0, end));
            if ( !request ) return std::nullopt;
            // 在任何 JSON 解析之前拒绝无法确定长度的请求。
            // 给定长度只解释当前直接连接中的字节数。
            const auto size = bodySize(*request);
            if ( !size ) return std::nullopt;
            offset = end + 4;
            length = *size;
        }
        // 只有精确收齐客户端声明的正文才交给 MCP。
        // 不会把 HTTP 首部或同连接追加的字节交给 JSON 解析器。
        if ( bytes.size() - offset == length ) {
            // 首部已由请求对象持有，可直接复用接收缓冲，避免再复制一份大正文。
            bytes.erase(0, offset);
            request->m_body = std::move(bytes);
            return request;
        }
        // 本实例关闭连接而非接管流水线，拒绝尾随的第二个消息。
        if ( bytes.size() - offset > length ) return std::nullopt;
    }
    return std::nullopt;
}

/// @brief 全量短写。按小段发送，持续写入也受请求的发送期限限制。
/// @param bytes 编码器提供的一段连续响应数据。
/// @param stop 与监听实例共享，退出时不再等待慢客户端。
/// @return 写完当前数据片段才返回真。
/// @details SSE 首部和首个事件可能分两次写入，失败后编码器不会重新提交首部。
bool writeAll(NativeSocket socket, std::string_view bytes, std::stop_token stop)
{
    const auto deadline = Clock::now() + REQUEST_TIMEOUT;
// 阻止对端取消请求造成 SIGPIPE。Darwin 的等价选项在接受连接时绑定。
#ifdef MSG_NOSIGNAL
    constexpr int sendFlags = MSG_NOSIGNAL;
#else
    constexpr int sendFlags = 0;
#endif
    // 短写完成后保留未写前缀，每次从正确的下一字节继续。
    while ( !bytes.empty() && !stop.stop_requested() &&
            Clock::now() < deadline ) {
        if ( !ready(socket, true) ) continue;
        // 单次写入长度不超过系统整数参数范围，也避免长期卡在一次阻塞调用。
        const auto count = std::min<std::size_t>(bytes.size(), 4096);
        const auto sent =
            send(socket, bytes.data(), static_cast<int>(count), sendFlags);
        // 关闭、错误或超时使该响应失效。不要在另一个连接上续发部分事件。
        if ( sent <= 0 ) return false;
        bytes.remove_prefix(static_cast<std::size_t>(sent));
    }
    return bytes.empty();
}

/// @brief 校验完整 Authorization，校验耗时不随匹配前缀变化。
/// @param present 客户端提交的完整 Authorization 值。
/// @param expected 固定实例凭据与 Bearer 前缀的拼接。
/// @details 长度是公开格式，比较中不记录不匹配的字符或位置。
bool authorized(std::string_view present, std::string_view expected)
{
    if ( present.size() != expected.size() ) return false;
    // 对固定长度完整累积差异，匹配前缀不会缩短循环。
    unsigned diff = 0;
    for ( std::size_t i = 0; i < expected.size(); ++i )
        diff |= static_cast<unsigned char>(present[i]) ^
                static_cast<unsigned char>(expected[i]);
    return diff == 0;
}

/// @brief 识别明确的 HTTP 媒体类型，不通过子串误判另一个类型。
/// @param field 客户端 Content-Type 或 Accept 字段。
/// @param desired 当前实现能够解码或编码的具体媒体类型。
/// @details 原生 SDK 以逗号分隔媒体类型，参数不改变当前协议的 JSON 编码。
bool supportsMedia(std::string_view field, std::string_view desired)
{
    // 每个逗号分项独立匹配，空白或扩展类型不会被误认为支持目标类型。
    while ( !field.empty() ) {
        const auto comma = field.find(',');
        auto       entry = field.substr(0, comma);
        const auto first = entry.find_first_not_of(" \t");
        if ( first != entry.npos ) {
            // 去掉首项空白，分号后的媒体参数不属于类型名。
            entry.remove_prefix(first);
            entry = entry.substr(0, entry.find_first_of("; \t"));
            if ( entry == desired ) return true;
        }
        if ( comma == field.npos ) break;
        field.remove_prefix(comma + 1);
    }
    return false;
}
}  // namespace

/// @brief 监听服务实例的实现。每个请求使用独立的 HTTP 响应流。
/// @details 监听生命周期独立于协议发现和工具登记。
/// 只有启动与停止路径修改凭据，工作线程在其间只读这些配置。
struct LoopbackServer::Impl {
    /// @brief 当前实例的只读工具目录。
    ToolRegistry m_tools;
    /// @brief TCP 监听句柄。结束线程后才关闭。
    LoopbackSocket m_listener;
    /// @brief 仅服务线程接受连接，启动后不会修改实例认证配置。
    /// @warning 此线程不直接写入编辑器，只可调用后台只读值提供者。
    std::jthread m_worker;
    /// @brief 含 Bearer 前缀的完整预期值，不写日志。
    std::string m_authorization;
    /// @brief 按真实绑定端口校验 Host，避免端点被当作任意主机访问。
    std::string m_host;
#if defined(_WIN32)
    /// @brief 是否需要平衡一次 Winsock 初始化。
    bool m_winsock = false;
#endif

    /// @brief 为实例移入稳定的工具数据源。
    /// @param reader 可由一个编辑器或隔离测试提供，不能由远端请求替换。
    /// @param projectCharts 松耦合的只读项目目录数据源。
    /// @param timeline 与目录处于同一授权范围的时间线读取器。
    Impl(ChartReader reader, ProjectChartsReader projectCharts,
         ChartTimelineReader timeline, Editor::ProjectMediaReaders media,
         // 任务入口单独注入，监听与请求传输不读取模型数据。
         // 桌面提供能力后才在发现结果中公开声部作业。
         Editor::ProjectStemActions stems)
        : m_tools(makeBeatmapToolRegistry(
              std::move(reader), std::move(projectCharts), std::move(timeline),
              std::move(media), std::move(stems)))
    {
    }

    /// @brief 将 HTTP 校验、协议执行和独立响应流串联起来。
    /// @param socket 本次请求独占的 TCP 连接。
    /// @param stop 退出时保持本连接有界并取消尚未发送的响应。
    /// @details 先确认 HTTP 边界和实例授权，再让协议层查找工具。
    /// 失败回复只报告协议本身，不需触发谱面读取或暴露数据。
    void handle(NativeSocket socket, std::stop_token stop)
    {
        // 编码器只持有当前连接写端，其长度和流式状态不能跨连接传播。
        HttpResponseStream out([&](std::string_view data) {
            return writeAll(socket, data, stop);
        });
        // 先由接收器获得完整而有界的请求，再访问任何首部。
        const auto request = receiveRequest(socket, stop);
        if ( !request ) {
            out.reply("400 Bad Request", {}, {});
            return;
        }
        // 本机适配器面向原生客户端。带 Origin 的浏览器请求不在此授权范围。
        if ( request->m_headers.contains("origin") ||
             request->header("host") != m_host ) {
            out.reply("403 Forbidden", {}, {});
            return;
        }
        // 所有读取都按请求校验，包括发现与探活。
        // 不依据客户端申报的自我身份决定授权。
        if ( !authorized(request->header("authorization"), m_authorization) ) {
            out.reply(
                "401 Unauthorized", {}, {}, "WWW-Authenticate: Bearer\r\n");
            return;
        }
        // TCP 监听仅提供约定的 MCP 路由，没有静态文件或通配目标。
        if ( request->m_path != "/mcp" ) {
            out.reply("404 Not Found", {}, {});
            return;
        }
        if ( request->m_method != "POST" ) {
            // 现代 MCP 按请求打开流，当前实例没有独立 GET 会话流。
            out.reply("405 Method Not Allowed", {}, {}, "Allow: POST\r\n");
            return;
        }
        // 内容类型校验先于解码，避免把其他请求类型的数据传给领域处理器。
        if ( !supportsMedia(request->header("content-type"),
                            "application/json") ) {
            out.reply("415 Unsupported Media Type", {}, {});
            return;
        }
        // 响应格式按本次请求协商。现有 SDK 同时接受 JSON 和 SSE
        // 时使用流式回包。
        const auto accept = request->header("accept");
        const bool events = supportsMedia(accept, "text/event-stream");
        if ( !events && !supportsMedia(accept, "application/json") ) {
            // 客户端未接受任一支持的响应媒体类型时不执行工具。
            out.reply("406 Not Acceptable", {}, {});
            return;
        }
        // 首部值在本请求对象内保活，协议层核对其是否与 JSON 元数据一致。
        const RequestHeaders headers{ request->header("mcp-method"),
                                      request->header("mcp-name"),
                                      request->header("mcp-protocol-version") };
        const auto response = dispatch(request->m_body, m_tools, &headers);
        // 单向消息只确认 HTTP 接收，共用连接结束边界，无 JSON 或 SSE 事件。
        if ( response.is_null() ) {
            out.reply("202 Accepted", {}, {});
            return;
        }
        // 在编辑器释放快照锁后编码，避免慢响应挤占逻辑 update。
        const auto json = response.dump();
        // 协议校验错误在提交首部前就有确定的 HTTP 状态。
        // 错误在未打开 SSE 时返回独立 HTTP 状态，客户端无需等待事件流。
        if ( response.contains("error") ) {
            // 协议生成的错误始终含整数码。未知方法的 HTTP
            // 状态与其他协议错误区分。
            const auto code = response["error"]["code"].get<int>();
            out.reply(code == -32601 ? "404 Not Found" : "400 Bad Request",
                      "application/json",
                      json);
        } else if ( events && out.beginEvents() ) {
            // 只读工具交付最终事件，没有跨连接订阅、回放或后续服务通知。
            out.sendEvent(json);
        } else if ( !events ) {
            out.reply("200 OK", "application/json", json);
        }
    }

    /// @brief 单工作线程按顺序服务短请求，资源上限与客户端数量无关。
    /// @param stop 来自实例的工作线程停止源。
    /// @details 固定线程数与监听队列限制资源占用，不为每个请求启动线程。
    void run(std::stop_token stop)
    {
        // 取消在每轮接受前检查。关闭请求不依赖再来一条连接唤醒线程。
        while ( !stop.stop_requested() ) {
            if ( !ready(m_listener.get(), false) ) continue;
            // 接受的句柄只供本轮请求，处理失败时也由作用域关闭。
            LoopbackSocket client(accept(m_listener.get(), nullptr, nullptr));
            // 无效或无法隔离继承的句柄不进入解析器，下轮可继续接受新连接。
            if ( client.get() == INVALID_NATIVE_SOCKET ||
                 !client.excludeFromChildren() )
                continue;
#if defined(SO_NOSIGPIPE)
            // Darwin 没有 MSG_NOSIGNAL，关闭的对端不能结束编辑器进程。
            const int enabled = 1;
            // 系统级超时只用于后台 TCP 操作，与编辑器逻辑时间无关。
            setsockopt(client.get(),
                       SOL_SOCKET,
                       SO_NOSIGPIPE,
                       &enabled,
                       sizeof(enabled));
#endif
#if defined(_WIN32)
            // Winsock 套接字超时以毫秒配置，不接收 POSIX timeval。
            const DWORD timeout = 100;
#else
            // POSIX 的套接字超时使用秒和微秒，与上面的同一延时相对应。
            const timeval timeout{ 0, 100000 };
#endif
            // select 之后的短写仍设置系统超时，避免挂住关闭流程。
            setsockopt(client.get(),
                       SOL_SOCKET,
                       SO_SNDTIMEO,
                       reinterpret_cast<const char*>(&timeout),
                       sizeof(timeout));
            setsockopt(client.get(),
                       SOL_SOCKET,
                       SO_RCVTIMEO,
                       reinterpret_cast<const char*>(&timeout),
                       sizeof(timeout));
            // 服务层执行一次后自然关闭，后续请求必须重新建立连接并提供凭据。
            handle(client.get(), stop);
        }
    }
};

/// @brief 实现持有工具实例，析构时先停止网络线程。
LoopbackServer::LoopbackServer(ChartReader                 reader,
                               ProjectChartsReader         projectCharts,
                               ChartTimelineReader         timeline,
                               Editor::ProjectMediaReaders media,
                               Editor::ProjectStemActions  stems)
    : m_impl(std::make_unique<Impl>(std::move(reader), std::move(projectCharts),
                                    std::move(timeline), std::move(media),
                                    std::move(stems)))
{
}

/// @brief 回收服务实例，不留下后台读取器。
/// @details 顺序与显式停止一致，防止编辑器先销毁快照数据源。
LoopbackServer::~LoopbackServer()
{
    stop();
}

/// @brief 只接受明确配置的强随机凭据格式和 IPv4 回环绑定。
/// @param port 零表示内核选取可用回环端口。
/// @param token 启动器生成的随机值，仅作用于当前实例。
/// @return 实际端口，失败时停止并释放可能已取得的运行期资源。
std::uint16_t LoopbackServer::start(std::uint16_t port, std::string_view token)
{
    // 正在运行的实例不允许边处理请求边替换令牌。
    // 只接受固定长度和字符范围，凭据无法携带额外 HTTP 首部。
    if ( m_impl->m_worker.joinable() || token.size() != 64 ||
         !std::ranges::all_of(token, [](char c) {
             return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                    (c >= 'A' && c <= 'F');
         }) )
        return 0;
#if defined(_WIN32)
    // 运行期初始化失败时禁止创建监听句柄。
    // 成功初始化一次后无论后续成功与否均由 stop 平衡。
    WSADATA data{};
    if ( WSAStartup(MAKEWORD(2, 2), &data) != 0 ) return 0;
    m_impl->m_winsock = true;
#endif
    // 监听句柄先由实例接管，后续 bind 或 listen 失败走同一释放路径。
    auto& listener = m_impl->m_listener;
    listener.reset(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    // 硬编码 IPv4 回环地址，端口配置不能改变网络暴露范围。
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port        = htons(port);
    // getsockname 会覆写地址长度；长度变量保持本次调用独占。
    SocketLength length = sizeof(address);
    // 端口冲突直接失败，避免把用户给定的端口映射到另一个编辑器。
    // 只放宽系统对已关闭连接残留状态的限制，正在监听的端口仍不得复用。
    if ( listener.get() == INVALID_NATIVE_SOCKET ||
         !listener.excludeFromChildren() || !listener.allowListenerRestart() ||
         bind(listener.get(),
              reinterpret_cast<const sockaddr*>(&address),
              sizeof(address)) != 0 ||
         listen(listener.get(), 8) != 0 ||
         getsockname(listener.get(),
                     reinterpret_cast<sockaddr*>(&address),
                     &length) != 0 ) {
        stop();
        return 0;
    }
    // 读取内核实际端口后才构造 Host
    // 白名单，因此临时端口与固定端口使用同一路径。
    const auto bound = ntohs(address.sin_port);
    // Host 比较使用公开回环 URL，与凭据比较的用途不同。
    m_impl->m_host          = "127.0.0.1:" + std::to_string(bound);
    m_impl->m_authorization = "Bearer ";
    // 比较值在发布线程前组装完成，运行时不会变化。
    m_impl->m_authorization += token;
    const auto impl = m_impl.get();
    impl->m_worker =
        // 不把线程句柄交给工具；实例负责全部启动和停止。
        std::jthread([impl](std::stop_token stop) { impl->run(stop); });
    return bound;
}

/// @brief 等待工作线程退出后再释放监听句柄与实例凭据。
void LoopbackServer::stop()
{
    auto& impl = *m_impl;
    // 停止可以重复调用。先发停止信号，再等待有界监听或读写检查该信号。
    if ( impl.m_worker.joinable() ) {
        impl.m_worker.request_stop();
        impl.m_worker.join();
    }
    // 后台退出后才能销毁句柄，确保系统不会将尚在访问的数值句柄分配给其他资源。
    impl.m_listener.reset();
    // 此实例不再认证后续请求，下一次启动须重新提供凭据。
    impl.m_authorization.clear();
#if defined(_WIN32)
    if ( std::exchange(impl.m_winsock, false) ) WSACleanup();
#endif
}
}  // namespace MMM::Mcp
