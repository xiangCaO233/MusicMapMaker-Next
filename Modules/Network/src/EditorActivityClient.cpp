#include "network/EditorActivityClient.h"

#include "GalleryAssetCache.h"
#include "GalleryTransport.h"

#include "network/CurlHandle.h"
#include "network/GalleryClient.h"

#include <curl/curl.h>
#include <curl/websockets.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

namespace MMM::Network
{
namespace
{
/// @brief 常规账户操作与周报的请求或应答上限。
/// @details 只对确实会携带头像的方向放宽大小，避免放宽所有认证和统计消息。
constexpr std::size_t MAX_STANDARD_MESSAGE_BYTES = 4096;

/// @brief 与服务端一致的单块 Base64 载荷上限；长度是编码后的字节数。
/// @details Base64 字符不需要 JSON 转义，块大小直接对应负载中这部分的字节数。
constexpr std::size_t AVATAR_CHUNK_BYTES = 8 * 1024;
/// @brief 头像消息的传输上限，分块之外预留资料字段和 JSON 容器开销。
/// @details 生产信令的 WebSocket 与 TLS
/// 实现只可靠接收小消息，不直接传输完整大图。
constexpr std::size_t MAX_PROFILE_MESSAGE_BYTES =
    AVATAR_CHUNK_BYTES + MAX_STANDARD_MESSAGE_BYTES;
/// @brief 120 KiB PNG 的有效 Base64 上限，不随一次操作的响应次数增长。
/// @details 下载时以此上限限制一次性预留，避免客户端按远端声明的任意长度分配。
constexpr std::size_t MAX_AVATAR_BYTES = 160 * 1024;

/// @brief 表示一次网络交换的限时，以单调时钟避免系统校时延长等待。
using Clock = std::chrono::steady_clock;

/// @brief 一次连接只选一种结束条件，避免将握手时限延续到逐片传输。
struct ExchangeLimit {
    /// @brief 常规请求的绝对截止时间，交互传输不读取此值。
    Clock::time_point m_deadline;
    /// @brief 仅由可取消的前台传输提供，生命周期覆盖整条连接。
    /// @details 进度槽随文件任务存活，保证等待期间取消来源不会无故消失。
    std::stop_token m_stop;

    /// @brief 每次重试前检查，套接字一直可读写时也能响应取消。
    [[nodiscard]] bool active() const
    {
        return m_stop.stop_possible() ? !m_stop.stop_requested()
                                      : Clock::now() < m_deadline;
    }
};

/// @brief 等待底层套接字可读写。握手已完成，连接只由文件线程操作。
/// @param poller 与当前连接同寿命的独立等待器，未挂载其他请求。
/// @param socket 当前 easy 句柄拥有的已升级连接，函数只借用描述符。
/// @param direction 发送时监听可写，等待应答时监听可读。
/// @param limit 由调用方为整条连接选定，中途不能换用新令牌或延长时间。
/// @return 收到事件且仍允许继续交换时为真，具体读写错误交由协议层识别。
/// @warning 仅后台调用。用户取消会唤醒当前或下一次等待，不需要定时探测。
bool waitSocket(CURLM* poller, curl_socket_t socket, short direction,
                const ExchangeLimit& limit)
{
    // 先注册再检查，覆盖检查与进入 poll 之间收到取消的竞态。
    // 回调只唤醒，不从 UI 线程关闭或读写后台拥有的连接。
    // 局部回调先于连接析构，退出函数后不会再访问等待器。
    // 普通控制请求使用空令牌，不会注册回调，仍沿用原来的总截止时间。
    std::stop_callback wake(limit.m_stop,
                            [poller] { curl_multi_wakeup(poller); });
    while ( limit.active() ) {
        // poll 的参数只能表示有限毫秒数。交互传输到达单次等待上限后继续等，
        // 不将等待器的表示范围解释为整个文件的传输时限。
        int timeout = std::numeric_limits<int>::max();
        if ( !limit.m_stop.stop_possible() ) {
            // 系统提前唤醒后只等剩余时间，不能为每次等待重新计算完整窗口。
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    limit.m_deadline - Clock::now());
            if ( remaining.count() <= 0 ) return false;
            timeout = static_cast<int>(remaining.count());
        }
        curl_waitfd descriptor{ socket, direction, 0 };
        if ( curl_multi_poll(poller, &descriptor, 1, timeout, nullptr) !=
             CURLM_OK )
            return false;
        // 唤醒并不保证有网络事件。只有真实的读写事件才交给协议层。
        if ( descriptor.revents != 0 ) return limit.active();
    }
    return false;
}

/// @brief 发送完整文本消息，若网络暂不可写则等待剩余字节可写。
/// @param curl 已完成握手的连接句柄。
/// @param limit 每次部分发送后仍检查同一份取消状态，防止重发已消费的字节。
/// @param body 完整 UTF-8 JSON 请求。该函数借用文本直至全部发出。
/// @details 若连接只能接受部分数据，从已消费位置继续，
/// 不能从头发出第二次注册请求或者半份会话凭据。
/// @return 只有整个请求都进入传输层才允许等待业务应答。
bool sendFrame(CURL* curl, CURLM* poller, curl_socket_t socket,
               std::string_view body, const ExchangeLimit& limit)
{
    while ( !body.empty() && limit.active() ) {
        std::size_t sent = 0;
        const auto  result =
            curl_ws_send(curl, body.data(), body.size(), &sent, 0, CURLWS_TEXT);
        // libcurl 可只接受头像请求的一部分。成功时仅消费已确认前缀，
        // 后续调用仍写入同一帧；CURLE_AGAIN 时保持原缓冲区和长度重试。
        if ( result == CURLE_OK && sent > 0 ) {
            body.remove_prefix(sent);
            continue;
        }
        // 对端关闭和网络错误必须终止。仅暂不可写或无进展才等待。
        if ( (result != CURLE_AGAIN && result != CURLE_OK) ||
             !waitSocket(poller, socket, CURL_WAIT_POLLOUT, limit) )
            return false;
    }
    return body.empty();
}

/// @brief 读取分片后的一个文本响应；握手或异常帧不能被解释为业务应答。
/// @param socket 由当前 curl easy 句柄提供的活跃连接。
/// @param limit 协议流里可能持续有控制帧，不可仅依靠套接字空闲来检查取消。
/// @param maxMessageBytes 当前业务允许累计接收的消息字节数，不按分片重置。
/// @return 完整 JSON 文本；不可接受的控制帧和超限消息都返回空值。
/// @details WebSocket 数据可被分为多次读取。只有读完最后一帧才解析 JSON。
/// 控制帧不会写入累计消息，关闭帧结束本次请求。
std::string readFrame(CURL* curl, CURLM* poller, curl_socket_t socket,
                      const ExchangeLimit& limit, std::size_t maxMessageBytes)
{
    std::string            result;
    std::array<char, 1024> bytes{};
    while ( limit.active() ) {
        const curl_ws_frame* frame    = nullptr;
        std::size_t          received = 0;
        const auto           status =
            curl_ws_recv(curl, bytes.data(), bytes.size(), &received, &frame);
        // 先尝试读取 libcurl 内部已缓冲的数据，避免等不到新的 socket 事件。
        // 下一段还未到达时才进行可读等待，不在客户端线程忙轮询。
        if ( status == CURLE_AGAIN ) {
            if ( !waitSocket(poller, socket, CURL_WAIT_POLLIN, limit) )
                return {};
            continue;
        }
        if ( status != CURLE_OK || !frame || (frame->flags & CURLWS_CLOSE) )
            return {};
        // PONG 不属于业务应答，收到后继续等待同一请求的响应。
        if ( frame->flags & CURLWS_PONG ) continue;
        // 同时检查已接收和当前帧剩余，防止分批到达的大帧逐步扩大分配量。
        if ( !(frame->flags & CURLWS_TEXT) ||
             received > maxMessageBytes - result.size() ||
             frame->bytesleft >
                 static_cast<curl_off_t>(maxMessageBytes - result.size() -
                                         received) ) {
            return {};
        }
        // 分段可能落在 UTF-8 字符中间，不在此时解释单段文本。
        // 完整收齐消息后，由 JSON 解析校验编码。
        result.append(bytes.data(), received);
        // bytesleft 为零只表示本帧结束，CONT 表示仍有消息分片。
        if ( frame->bytesleft == 0 && !(frame->flags & CURLWS_CONT) )
            return result;
    }
    return {};
}

/// @brief 由 CURLU 组装主机、端口和固定路径，避免地址混入额外认证或路径。
/// @param host 协作设置中的主机部分，支持域名和 IPv6 字面值。
/// @param port 与信令共用的端口。
/// @param tls WSS 使用正常的证书链和域名校验。
/// @note 只有显式回环地址允许 WS，供本机服务与集成测试使用。
/// @param path 调用端选择的固定账户或展览路由，与用户输入无关。
/// @return 无法构造固定路由时返回空值，不回退到信令路由。
std::string accountUrl(std::string_view host, std::uint16_t port, bool tls,
                       const char* path)
{
    // 回环入口用于本地自托管。生产的账户会话不能通过连接设置降级为明文。
    if ( !tls && host != "127.0.0.1" && host != "::1" && host != "[::1]" &&
         host != "localhost" )
        return {};
    if ( host.empty() || host.size() > 253 || host.contains('\0') || port == 0 )
        return {};
    // CURLU 的 host 部件需要 IPv6 方括号；设置值已带方括号时不重复添加。
    // 将主机名、端口和路由独立校验，不使用主机输入拼接其他 URL 部件。
    std::string hostname(host);
    if ( host.contains(':') && !host.starts_with('[') )
        hostname = "[" + hostname + "]";
    // 使用明确端口而非协议默认值，保持与协作配置一致。
    const auto portText = std::to_string(port);
    const std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(
        curl_url(), curl_url_cleanup);
    if ( !url ||
         curl_url_set(url.get(), CURLUPART_SCHEME, tls ? "wss" : "ws", 0) !=
             CURLUE_OK ||
         curl_url_set(url.get(), CURLUPART_HOST, hostname.c_str(), 0) !=
             CURLUE_OK ||
         curl_url_set(url.get(), CURLUPART_PORT, portText.c_str(), 0) !=
             CURLUE_OK ||
         curl_url_set(url.get(), CURLUPART_PATH, path, 0) != CURLUE_OK )
        return {};
    // CURLU 输出使用 libcurl 自有分配器，缓冲区应由 curl_free 释放。
    char* raw = nullptr;
    if ( curl_url_get(url.get(), CURLUPART_URL, &raw, 0) != CURLUE_OK )
        return {};
    const std::unique_ptr<char, decltype(&curl_free)> value(raw, curl_free);
    return value.get();
}
/// @brief 由调用方发送的本次完整 JSON 请求或错误响应。
using Json = nlohmann::json;

/// @brief 读取字符串字段的借用指针；它只在源 JSON 未修改时有效。
/// @param json 可能为空或类型不符的输入，查询本身不会插入缺失字段。
/// @param field 当前操作需要读取的命名字段。
/// @return 只有对应字段是字符串时返回可借用的指针。
const std::string* textField(const Json& json, const char* field)
{
    const auto value = json.find(field);
    return value == json.end() ? nullptr : value->get_ptr<const std::string*>();
}

/// @brief 一次逻辑操作独占的 WebSocket，分块确认不跨连接重放。
/// @details
/// 握手单独限时。多个请求复用连接，上一块确认后再继续。
class AccountConnection
{
public:
    /// @brief 保存已经过路径约束的目标及本次事务的结束条件。
    /// @details 构造时不建立连接，使无效请求能在访问远端前返回错误。
    /// @param deadline 由上层确定的常规操作时限，不影响可取消传输。
    /// @param stop 交互操作借此结束阻塞中的收发，不能中断已生效的服务端操作。
    AccountConnection(std::string url, Clock::time_point deadline,
                      std::stop_token stop = {})
        : m_url(std::move(url)), m_limit{ deadline, std::move(stop) }
    {
    }

    /// @brief 依次发送一个协议消息并解码一个应答；失败时调用方必须终止事务。
    /// @param request 待编码的小型协议对象。传输层会加上版本号。
    /// @param messageLimit 双向消息总长度上限，包含 JSON 开销。
    /// @warning 由后台线程调用，串行等待，只借用当前操作独占的套接字。
    /// @return 已验证协议版本的对象，或包含本机错误码的对象。
    Json exchange(Json request, std::size_t messageLimit)
    {
        // 已取消的批次不为后续文件重新建连。
        if ( m_limit.m_stop.stop_requested() )
            return { { "error", "cancelled" } };
        // 版本由传输层固定。在尝试连接前检查实际串行化后的大小。
        request["version"] = 1;
        const auto body =
            request.dump(-1, ' ', false, Json::error_handler_t::replace);
        if ( body.size() > messageLimit )
            return { { "error", "request_too_large" } };
        if ( m_socket == CURL_SOCKET_BAD && !open() )
            return { { "error", "connection_failed" } };
        auto* handle = m_curl.get();
        // 只在收到完整确认后发下一片，便于服务端把同一连接作为上传事务边界。
        // 此处不自动转连新 socket；重连不能继续已部分提交的头像。
        auto* poller = m_poller.get();
        if ( !sendFrame(handle, poller, m_socket, body, m_limit) )
            return { { "error", "connection_failed" } };
        // 只接受版本受支持的对象。格式错误或超限时不尝试继续读下一片。
        auto reply = Json::parse(
            readFrame(handle, poller, m_socket, m_limit, messageLimit),
            nullptr,
            false);
        const auto version = reply.find("version");
        if ( version == reply.end() || !version->is_number_integer() ||
             *version != 1 )
            return { { "error", "invalid_response" } };
        return reply;
    }

private:
    /// @brief 第一次发送前升级至账户 WebSocket，沿用平台 TLS 信任。
    /// @return 升级成功、取得活跃套接字且分配轮询句柄时为真。
    bool open()
    {
        // 不重定向、不使用系统代理，账户数据只发给经过验证的固定入口。
        // 连接时限只约束升级阶段，之后由收发策略控制。
        m_curl.reset(createCurlHandle());
        auto* handle = m_curl.get();
        if ( !handle ||
             curl_easy_setopt(handle, CURLOPT_URL, m_url.c_str()) != CURLE_OK ||
             curl_easy_setopt(handle, CURLOPT_CONNECT_ONLY, 2L) != CURLE_OK ||
             curl_easy_setopt(handle, CURLOPT_PROXY, "") != CURLE_OK ||
             curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT_MS, 5000L) !=
                 CURLE_OK ||
             curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, 6000L) != CURLE_OK ||
             curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
             curl_easy_perform(handle) != CURLE_OK )
            return false;
        // Windows 的 TLS 写入在升级后仍会检查句柄上的总时限。
        // 握手完成后统一清除，避免无取消令牌的评论图片等后台传输在第六秒中断。
        // 随后的收发由 ExchangeLimit 控制，沿用各业务的截止时间或取消令牌。
        if ( curl_easy_setopt(handle, CURLOPT_TIMEOUT_MS, 0L) != CURLE_OK )
            return false;
        // 多路句柄只用于可移植的 socket 等待，仍由 easy 句柄维护协议状态。
        m_poller.reset(curl_multi_init());
        return m_poller &&
               curl_easy_getinfo(handle, CURLINFO_ACTIVESOCKET, &m_socket) ==
                   CURLE_OK &&
               m_socket != CURL_SOCKET_BAD;
    }

    /// @brief 整个事务固定的账户 URL，保留至握手完成。
    std::string m_url;
    /// @brief 同一连接的所有分片共享结束条件，避免在重试时延长控制请求。
    ExchangeLimit m_limit;
    /// @brief 建立协议的 curl 句柄，析构时关闭连接并终止未完成上传。
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> m_curl{
        nullptr, curl_easy_cleanup
    };
    /// @brief 用户线程不共享的可读或可写等待器。
    std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> m_poller{
        nullptr, curl_multi_cleanup
    };
    /// @brief 升级成功的套接字，只借用 easy 句柄所有的文件描述符。
    curl_socket_t m_socket = CURL_SOCKET_BAD;
};

/// @brief 保持同一个 socket 串行上传；只有服务端完整确认后才返回资料。
/// @param request 应用构造的原始完整请求，包含会话令牌。
/// @param avatar 已校验总长的 Base64 原图。
/// @param socket 当前逻辑操作的连接，持有本次上传在服务端的暂存状态。
/// @return 最终资料应答或使事务提前终止的错误。
Json sendAvatar(AccountConnection& socket, const Json& request,
                std::string_view avatar)
{
    // 空头像和小头像由服务端单次提交。仅大头像携带分块元数据。
    if ( avatar.size() <= AVATAR_CHUNK_BYTES )
        return socket.exchange(request, MAX_PROFILE_MESSAGE_BYTES);

    const auto* token = textField(request, "token");
    if ( !token ) return { { "error", "invalid_request" } };
    // 大图的偏移元数据由通信层生成，界面仍可按普通上传接口提交整张头像。
    Json reply;
    for ( std::size_t offset = 0; offset < avatar.size(); ) {
        // 不复制整个头像到每次请求。最后一块根据剩余长度截断。
        const auto chunk = avatar.substr(offset, AVATAR_CHUNK_BYTES);
        reply            = socket.exchange({ { "type", "set_avatar" },
                                             { "token", *token },
                                             { "avatarBase64", chunk },
                                             { "offset", offset },
                                             { "total", avatar.size() } },
                                           MAX_PROFILE_MESSAGE_BYTES);
        if ( reply.contains("error") ) return reply;
        offset += chunk.size();
        // 最后一块必须返回资料而不是继续上传的偏移，由组装路径核验。
        if ( offset == avatar.size() ) break;
        const auto next = reply.find("nextOffset");
        // 偏移由客户端推进。服务端只能确认这一位置，不能回退或跳过字节。
        if ( next == reply.end() || !next->is_number_unsigned() ||
             *next != offset )
            return { { "error", "invalid_response" } };
    }
    return reply;
}

/// @brief 校验首块资料后读取同一版本的其余分块，返回 UI 使用的完整头像。
/// @details
/// 服务端的摘要用作版本标识。长度、摘要、块上限和剩余容量必须同时匹配，
/// 否则不交付可能缺失或混合不同版本的头像。
/// @param socket 与资料查询或上传最后确认共用的连接。
/// @param request 应用侧的原始请求，后续分块复用会话或公开标识。
/// @param reply
/// 带首块头像的已收取应答。后续数据追加到原对象，保留账号资料字段。
/// @return 含完整 avatarBase64 的资料对象，或原样传播服务端错误。
Json completeAvatar(AccountConnection& socket, const Json& request, Json reply)
{
    if ( reply.contains("error") ) return reply;
    // 大图上传的最终回复不能仍是只含偏移的确认包。
    auto avatar = reply.find("avatarBase64");
    if ( avatar == reply.end() || !avatar->is_string() )
        return { { "error", "invalid_response" } };
    const auto length = reply.find("avatarLength");
    // 旧协议资料只有单块。只有新协议携带长度时才发起后续读取。
    if ( length == reply.end() ) return reply;
    const auto* digest = textField(reply, "avatarDigest");
    if ( !length->is_number_unsigned() || *length > MAX_AVATAR_BYTES ||
         !digest || !Internal::validGalleryDigest(*digest) )
        return { { "error", "invalid_response" } };

    const auto total     = length->get<std::size_t>();
    auto&      assembled = avatar->get_ref<std::string&>();
    // 公开资料的图像按稳定账户标识读取，不附带本机其他账户的会话。
    const auto* type          = textField(request, "type");
    const bool  publicProfile = type && *type == "public_creator";
    const auto* identity =
        textField(request, publicProfile ? "creatorId" : "token");
    // 初始资料也遵守块边界。预先限制长度后再给字符串预留空间。
    const bool deferred =
        reply.contains("avatarDeferred") && reply["avatarDeferred"] == true;
    if ( !identity || (publicProfile && reply["creatorId"] != *identity) ||
         (deferred ? (!assembled.empty() || total == 0)
                   : assembled.size() != std::min(AVATAR_CHUNK_BYTES, total)) )
        return { { "error", "invalid_response" } };
    // 延迟标志只表示未发送正文，不能传播给依赖完整头像的上层。
    // 服务器已移除头像时长度为零，不应回查任何旧版本或发起续页。
    // 只复用服务端此次确认的头像，不缓存资料、会话信息或统计数字。
    // 旧端点已发送首片时也能省去续传，首片不一致则不能拼接两个版本。
    reply.erase("avatarDeferred");
    if ( total == 0 ) return reply;
    auto cached = Internal::readAvatarCache(*digest);
    if ( cached.size() == total && cached.starts_with(assembled) ) {
        assembled = std::move(cached);
        return reply;
    }
    // 只延长 JSON 内的字符串，不替换整个资料对象，也不使摘要指针失效。
    assembled.reserve(total);
    while ( assembled.size() < total ) {
        // 每次续段沿用原身份，不能根据首帧显示名改查另一账户。
        // 公开入口首片只接受无偏移请求，不再携带年度统计和延迟加载参数。
        // 私人入口则允许 get_avatar 从零起读。两种路径均重新核对版本与长度。
        Json part = { { "type",
                        publicProfile ? "public_creator" : "get_avatar" },
                      { publicProfile ? "creatorId" : "token", *identity } };
        const bool firstPublic = publicProfile && assembled.empty();
        if ( !firstPublic ) {
            part["offset"]       = assembled.size();
            part["avatarDigest"] = *digest;
        }
        const auto response =
            socket.exchange(std::move(part), MAX_PROFILE_MESSAGE_BYTES);
        if ( response.contains("error") ) return response;
        const auto* next       = textField(response, "avatarBase64");
        const auto* nextDigest = textField(response, "avatarDigest");
        const auto  nextLength = response.find("avatarLength");
        // 因摘要变化收到错误时立即终止。空片或多于剩余容量的片也不能推进。
        // 固定分片跨度同时约束往返次数，避免极小分片耗尽整个时限。
        if ( (firstPublic && (!response.contains("creatorId") ||
                              response["creatorId"] != *identity)) ||
             !next || !nextDigest || *digest != *nextDigest ||
             nextLength == response.end() ||
             !nextLength->is_number_unsigned() || *nextLength != total ||
             next->size() !=
                 std::min(AVATAR_CHUNK_BYTES, total - assembled.size()) )
            return { { "error", "invalid_response" } };
        assembled += *next;
    }
    // 首片应答可能带有完整年度活动和用户名，写入缓存时只交付头像编码。
    // 全部收齐才验证并发布，坏摘要不能污染另一个创作者的同名缓存。
    if ( !Internal::verifyAndCacheAvatar(*digest, assembled) )
        return { { "error", "invalid_response" } };
    return reply;
}
/// @brief 取得完整好友快照，同一连接内逐页读取，响应全部校验成功才替换界面。
/// @warning 仅在后台调用，所有页面共用连接的单调时钟截止点。
nlohmann::json readContacts(AccountConnection& connection,
                            nlohmann::json     request)
{
    auto        contacts = nlohmann::json::array();
    std::string after;
    for ( ;; ) {
        // 首帧刷新会话心跳，续帧只借稳定公开标识推进列表。
        auto page = connection.exchange(request, MAX_PROFILE_MESSAGE_BYTES);
        if ( page.contains("error") ) return page;
        const auto rows = page.find("contacts");
        if ( rows == page.end() || !rows->is_array() )
            return { { "error", "invalid_response" } };
        for ( auto& row : *rows ) contacts.push_back(std::move(row));
        if ( !page.contains("next") )
            return { { "contacts", std::move(contacts) } };
        const auto* next = textField(page, "next");
        // 游标必须单调。远端重复页或错误类型都不应造成无限循环。
        if ( !next || next->size() != 32 || *next <= after )
            return { { "error", "invalid_response" } };
        after            = *next;
        request["after"] = after;
    }
}
}  // namespace

/// @details 普通请求仅执行一次交换；头像操作可在同一连接上进行多次交换。
/// 不记录会话令牌，也不自动重试可能重复写入资料或发送邮件的操作。
/// @warning 只由脱离 UI 和逻辑线程的任务执行。
nlohmann::json requestEditorActivity(std::string_view host, std::uint16_t port,
                                     bool tls, nlohmann::json request)
{
    // 非对象或缺少操作类型的输入在本机拒绝，不进入网络连接。
    const auto* type = textField(request, "type");
    if ( !type ) return { { "error", "invalid_request" } };
    const bool upload = *type == "set_avatar";
    const bool profile =
        upload || *type == "profile" || *type == "public_creator";
    const auto* avatar = upload ? textField(request, "avatarBase64") : nullptr;
    // 空字符串是明确的清除请求，只有缺少字段或类型错误才在本机拒绝。
    if ( upload && !avatar ) return { { "error", "invalid_request" } };
    if ( avatar && avatar->size() > MAX_AVATAR_BYTES )
        return { { "error", "request_too_large" } };

    auto endpoint = accountUrl(host, port, tls, "/mmm-account");
    if ( endpoint.empty() ) return { { "error", "invalid_endpoint" } };
    // 普通请求保持原有时限。一次头像往返最多四十个小消息，为远程连接留出余量。
    // 时限对整个事务生效，单块成功不会重置超时。
    const auto deadline =
        Clock::now() + std::chrono::seconds(profile ? 45 : 20);
    AccountConnection connection(std::move(endpoint), deadline);
    if ( *type == "creator_contacts" )
        return readContacts(connection, std::move(request));
    // 设置同步与头像共用 TLS 控制帧大小，普通账号操作维持原有边界。
    if ( *type == "creator_settings_put" || *type == "creator_settings_get" ||
         *type == "creator_room_invites" )
        return connection.exchange(std::move(request),
                                   MAX_PROFILE_MESSAGE_BYTES);
    if ( !profile )
        return connection.exchange(std::move(request),
                                   MAX_STANDARD_MESSAGE_BYTES);
    // 服务端支持时只返回头像摘要。旧服务会忽略额外字段并正常发送首片。
    if ( !upload ) request["deferAvatar"] = true;
    // 上传成功的应答和资料查询使用同样的头像组装协议。
    auto reply = upload
                     ? sendAvatar(connection, request, *avatar)
                     : connection.exchange(request, MAX_PROFILE_MESSAGE_BYTES);
    // 重组过程只使用冻结于当前操作的请求。界面改动不会切换连接或会话。
    return completeAvatar(connection, request, std::move(reply));
}
/// @brief 将版本校验、TLS 验证和分帧收发复用到独立展览路由。
/// @details 传输层只在一次事务的副本中携带令牌，不写入下载文件或诊断日志。
nlohmann::json Internal::withGallerySocket(
    const GallerySession& session, std::chrono::seconds timeout,
    const std::function<nlohmann::json(const GalleryExchange&)>& task,
    std::stop_token                                              stop)
{
    auto url = accountUrl(
        session.m_host, session.m_port, session.m_tls, "/mmm-gallery");
    if ( url.empty() ) return { { "error", "invalid_endpoint" } };
    // 固定入口只建立一次连接，多片文件上传复用同一条 TLS 会话。
    // 公网明文地址在组装阶段即拒绝。任何错误都不会回退到其他路线。
    // 同一令牌同时覆盖首次文件请求、每一片数据和最后的资产确认。
    // 最终帖子发布由调用方另起普通请求，不在这里自动重试或撤销。
    AccountConnection connection(std::move(url), Clock::now() + timeout, stop);
    // 每片沿用原始账号，不依赖界面线程当前是否切换了已登录身份。
    // 展览另用自己的消息上限。旧账户的控制和头像分片上限不动。
    const GalleryExchange exchange = [&](nlohmann::json request) {
        if ( !request.is_object() )
            return Json{ { "error", "invalid_request" } };
        if ( !session.m_token.empty() ) request["token"] = session.m_token;
        return connection.exchange(std::move(request), 256U * 1024U);
    };
    auto reply = task(exchange);
    // 取消可以打断发送、等待或接收。统一覆盖由中断产生的底层错误，
    // 避免将用户主动结束误报为无法连接或无效应答。
    if ( stop.stop_requested() ) return { { "error", "cancelled" } };
    return reply;
}
}  // namespace MMM::Network
