#include "ApiInternal.h"

#include "network/CurlHandle.h"

#include <algorithm>
#include <curl/curl.h>
#include <memory>
#include <stop_token>
#include <utility>
#include <vector>

namespace MMM::AI
{
namespace
{
using Json = nlohmann::json;
/// @brief 普通响应及 SSE 回调状态只存在于请求线程。
/// @details 原始错误正文不进入 UI，防止第三方回显凭据。
struct Transfer {
    /// @brief 流式解码器为空时，将响应作为普通 JSON 收集。
    Internal::ApiEvents* m_stream{};
    /// @brief 非流式模型目录或转写响应，受大小预算限制。
    std::string m_body;
    /// @brief 完整传输字节预算，限制异常模型输出。
    std::size_t m_received{};
    /// @brief 用户取消由 curl 的进度回调观测。
    std::stop_token m_stop;
    /// @brief HTTP 非成功状态不解码成聊天内容。
    long m_status{};
};
/// @brief 传输上限覆盖输入窗口和模型目录，超限作为失败回收。
constexpr std::size_t RESPONSE_LIMIT = 32 * 1024 * 1024;
/// @brief 同步通知错误，文本来自本地固定说明而非远端正文。
void error(const Callbacks& callbacks, std::string_view value)
{
    if ( callbacks.m_error ) callbacks.m_error(value);
}
/// @brief curl 回调返回零使当前请求失败，取消不依赖等待服务器下一事件。
/// @param data curl 交付的响应正文，仅在本次调用有效。
/// @param size 单元素字节数。
/// @param count 当前块中的元素数量。
/// @param context 请求独占的 Transfer 状态。
/// @return 已消费字节数，零表示停止本次传输。
/// @details HTTP 失败响应作为普通正文保留供判定格式。
/// 失败正文不进入模型聊天回调，避免显示 HTML 网关页面。
/// 成功 SSE 响应交给增量解码器，不另存整个原始流。
/// 普通模型目录和转写结果只在请求结束时解析一次。
/// 总字节预算在每次追加前检查，异常流不能无限扩张。
/// 取消检查先于解码，不再交付用户已经停止的增量。
/// 回调不持有 UI 线程锁，也不直接更新编辑器画布。
size_t write(char* data, size_t size, size_t count, void* context)
{
    auto&      state  = *static_cast<Transfer*>(context);
    const auto length = size * count;
    if ( state.m_stop.stop_requested() ||
         length > RESPONSE_LIMIT - state.m_received )
        return 0;
    state.m_received += length;
    if ( state.m_stream && state.m_status >= 200 && state.m_status < 300 ) {
        if ( !state.m_stream->feed({ data, length }) ) return 0;
    } else
        state.m_body.append(data, length);
    return length;
}
/// @brief 在响应头阶段记录状态；错误页不会被解释成 SSE。
/// @param data 响应头的单行借用字节。
/// @return 完整消费头部长度。
/// @details HTTPS 代理可能先给出 CONNECT 状态，再给真实响应状态。
/// 每条 HTTP 状态行都覆盖上一次记录。
/// 这样 SSE 正文使用的是最终服务端状态。
/// 不读取 Set-Cookie，不把请求变成浏览器会话。
/// 认证通过用户保存的 API Key 头完成。
/// 状态码只用于分类错误，界面不展示其他原始头部。
/// 不允许以 Location 头决定新的 API 主机。
/// TLS 主机校验由 curl 默认连接流程执行。
size_t header(char* data, size_t size, size_t count, void* context)
{
    auto&            state = *static_cast<Transfer*>(context);
    std::string_view line(data, size * count);
    if ( line.starts_with("HTTP/") ) {
        const auto at = line.find(' ');
        if ( at != std::string_view::npos && at + 3 < line.size() )
            state.m_status = (line[at + 1] - '0') * 100 +
                             (line[at + 2] - '0') * 10 + (line[at + 3] - '0');
    }
    return size * count;
}
/// @brief 系统阻塞网络等待期间也能由 curl 定期观察取消。
int progress(void* context, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    return static_cast<Transfer*>(context)->m_stop.stop_requested() ? 1 : 0;
}
/// @brief 构造固定 API 根，密钥始终放在头部而非 URL 或日志。
std::string base(std::string_view provider)
{
    if ( provider == "anthropic" ) return "https://api.anthropic.com/v1/";
    if ( provider == "google" )
        return "https://generativelanguage.googleapis.com/v1beta/";
    return "https://api.openai.com/v1/";
}
/// @brief 资源清理器使所有网络失败路径关闭句柄及头表。
struct CurlDelete {
    void operator()(CURL* handle) const { curl_easy_cleanup(handle); }
};
/// @brief 头表随请求释放，不进入长期配置或全局缓存。
struct HeaderDelete {
    void operator()(curl_slist* list) const { curl_slist_free_all(list); }
};
/// @brief 仅允许模型名的普通路径字符，禁止把选择项解释为任意 API 地址。
/// @param value 用户从模型列表选择或设置中保存的标识。
/// @return 可以直接放进固定 API 路径的普通模型名。
/// @details Gemini 模型标识属于路径的一部分。
/// 斜杠、问号和 URL 片段都不属于可接受模型名。
/// 冒号用于供应商版本标识，不能携带路径分隔。
/// 长度限制使错误输入不会造成过大的请求地址。
/// OpenAI 和 Claude 模型同样复用此边界。
/// 此检查只验证路径安全，不声明模型实际存在。
/// 实际权限和可用能力仍由模型服务确认。
bool validModel(std::string_view value)
{
    if ( value.empty() || value.size() > 256 ) return false;
    for ( const auto c : value )
        if ( !(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
             !(c >= '0' && c <= '9') && c != '-' && c != '_' && c != '.' &&
             c != ':' )
            return false;
    return true;
}
/// @brief 后台同步 HTTPS 传输，TLS 策略沿用项目的系统信任入口。
/// @details 请求不追随重定向，认证头无法被重定向到其他主机。
/// @param request 已冻结的提供源和认证值。
/// @param callbacks UI 或任务接收方的同步回调。
/// @param stop 用户取消的观察器。
/// @param path 固定根之下由调用者构造的 API 路径。
/// @param payload 可选 JSON 正文，没有时执行 GET。
/// @param state 当前请求的接收状态和 SSE 解码入口。
/// @param multipart 可选 MIME 正文，用于官方转写接口。
/// @param existing MIME 绑定的现有 easy handle，所有权仍在调用者。
/// @return 传输及 HTTP 状态均成功，且流式尾部校验完成。
/// @details JSON 字符串在 curl 同步调用期间保持存活。
/// 所有认证信息位于请求头，避免进入代理 URL 日志。
/// 禁止自动重定向，API Key 不会被转交到别的域。
/// 连接和总请求分别设置超时，停止条件仍由取消回调观察。
/// 进度回调由 curl 在传输等待期间驱动。
/// 独立 easy handle 没有跨会话共享 cookie 或认证缓存。
/// TLS 根证书沿用项目的跨平台系统信任入口。
/// 显式开启证书链和主机名校验，不按 API 类型降低检查。
/// 网络错误使用本地分类提示，不回显远端任意错误正文。
/// HTTP 429 等状态通过数字帮助用户区分额度与认证问题。
/// 响应数据大小与 SSE 事件大小分别受限。
/// 只有成功状态的 SSE 数据才能到达模型结果聚合器。
/// 退出时 easy handle 与头表按栈上 RAII 对象顺序释放。
/// 复用 handle 时只借用，不在此处重复关闭。
bool transfer(const Request& request, const Callbacks& callbacks,
              std::stop_token stop, const std::string& path,
              const Json* payload, Transfer& state,
              curl_mime* multipart = nullptr, CURL* existing = nullptr,
              const char* method = nullptr, long timeout = 600L)
{
    std::unique_ptr<CURL, CurlDelete> owned(
        existing ? nullptr : Network::createCurlHandle());
    auto* curl = existing ? existing : owned.get();
    if ( !curl ) {
        error(callbacks, "无法初始化 HTTPS 请求。");
        return false;
    }
    const auto  auth    = request.m_provider == "anthropic"
                              ? "x-api-key: " + request.m_key
                          : request.m_provider == "google"
                              ? "x-goog-api-key: " + request.m_key
                              : "Authorization: Bearer " + request.m_key;
    curl_slist* headers = curl_slist_append(nullptr, auth.c_str());
    if ( request.m_provider == "anthropic" )
        headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    if ( !multipart )
        headers = curl_slist_append(headers, "Content-Type: application/json");
    std::unique_ptr<curl_slist, HeaderDelete> ownedHeaders(headers);
    const auto url = base(request.m_provider) + path;
    const auto body =
        payload ? payload->dump(-1, ' ', false, Json::error_handler_t::replace)
                : std::string{};
    state.m_stop = stop;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    // 仅固定 HTTPS API 可以携带认证头。
    // 不启用 file 等本机协议，也不追随重定向。
    // 用户配置不能把模型名变成任意读取地址。
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &state);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &state);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &state);
    if ( payload ) {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(curl,
                         CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(body.size()));
    }
    if ( multipart ) curl_easy_setopt(curl, CURLOPT_MIMEPOST, multipart);
    // 清理托管媒体使用固定 DELETE，仍走同一域名与系统 TLS 校验。
    if ( method ) curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    const auto result = curl_easy_perform(curl);
    // 取消属于用户终止，不再额外报告网络失败。
    // curl 的 ABORTED_BY_CALLBACK 也会走此分支。
    // 主线程可安全等待后台资源按作用域释放。
    if ( stop.stop_requested() ) return false;
    // 不能把服务器返回的任意正文拼入错误消息。
    // 密钥若被服务端回显，也不会进入日志或聊天。
    // 界面只收到本地固定分类及非敏感 HTTP 状态。
    if ( result != CURLE_OK ) {
        error(callbacks, "HTTPS 请求失败、超时或响应格式无效。");
        return false;
    }
    if ( state.m_status < 200 || state.m_status >= 300 ) {
        error(callbacks,
              "模型服务 HTTP " + std::to_string(state.m_status) +
                  "，请检查密钥、模型权限与请求能力。");
        return false;
    }
    if ( state.m_stream && !state.m_stream->finish() ) {
        error(callbacks, "模型流式响应不完整。");
        return false;
    }
    return true;
}
/// @brief 从内存附件解码录音或视频；附件内容不会写入公共临时文件。
/// @param input 宿主生成的标准 base64 WAV 字节。
/// @return 内存音频字节，非法字符时返回空串。
/// @details 每六位移入工作寄存器，积满八位时输出一个字节。
/// 补位字符只终止解码，不作为音频数据返回。
/// 输入来自附件快照，没有文件路径或网络地址。
/// 视频和录音的 multipart 字段都要求实际二进制，不能直接上传编码后的文字。
/// 无符号移位按模数截断，保留低位待输出内容。
/// 音频容量在宿主读取时限制，请求不再创建磁盘副本。
std::string decode(std::string_view input)
{
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve(input.size() / 4 * 3);
    unsigned bits  = 0;
    int      count = 0;
    for ( const auto c : input ) {
        if ( c == '=' ) break;
        const auto n = alphabet.find(c);
        if ( n == std::string_view::npos ) return {};
        bits = (bits << 6) | static_cast<unsigned>(n);
        count += 6;
        if ( count >= 8 ) {
            count -= 8;
            output += static_cast<char>((bits >> count) & 255);
        }
    }
    return output;
}
/// @brief 本轮上传视频的作用域所有者，正常完成、失败或取消均删除远端副本。
/// @details 用户发送的原始文件只在请求工作线程读取内存快照。
/// 托管视频是独立 Files API 资源，与 store=false 的响应生命周期不同。
/// 因此必须显式删除文件，不能认为响应完成就自动释放原始上传。
/// 上传同时声明最短一小时的过期策略，作为断电或清理失败的兜底。
/// 后续对话继续提问时重新上传原始附件，不复用已经删除的 file_id。
/// 凭据引用仅在当前同步 runApi 调用期间有效。
/// 清理用独立停止标志，用户停止生成仍会执行删除。
/// 单个删除设置十秒超时，无法清理时明确反馈并保留过期保障。
/// 清理不创建额外后台线程，也不在 UI 绘制线程等待。
class UploadedVideos
{
public:
    /// @brief 借用本轮认证快照和回调，析构先于其所有者退出。
    UploadedVideos(const Request& request, const Callbacks& callbacks)
        : m_request(request), m_callbacks(callbacks)
    {
    }
    /// @brief 不丢失任何已成功上传的标识，取消后仍逐项清理。
    ~UploadedVideos()
    {
        // 清理顺序与上传顺序一致，每项都使用自己的远端标识。
        // 不根据用户文件名或路径猜测需要删除的资源。
        // 若某次删除失败，仍继续处理本轮其余文件。
        // 删除请求从不复用已经取消的生成传输句柄。
        // 独立 easy handle 同样不会共享服务端 cookie 状态。
        for ( const auto& id : m_ids ) {
            Transfer state;
            // 不回显失败响应或内部 HTTP 文本，使用明确的清理提示。
            const Callbacks quiet;
            if ( !transfer(m_request,
                           quiet,
                           {},
                           "files/" + id,
                           nullptr,
                           state,
                           nullptr,
                           nullptr,
                           "DELETE",
                           10L) )
                error(m_callbacks,
                      "OpenAI "
                      "临时视频删除失败；远端文件已设置上传后一小时自动过期。");
        }
    }

    /// @brief 遍历已经通过格式校验的附件，替换为本轮托管标识。
    /// @param prepared 工作线程独占的副本，不能把远端标识写回聊天历史。
    /// @param stop 中止上传和后续生成，已上传项仍由析构回收。
    /// @return 所有视频已上传并关联，或整个请求应停止。
    /// @details 不替换音频，它使用 Responses 原生内联数据。
    /// 已通过前置校验保证模型、角色与容器匹配，避免上传后才失败。
    /// MIME 数据只在同步传输期间有效，文件名不携带用户的本机路径。
    bool prepare(Request& prepared, std::stop_token stop)
    {
        if ( prepared.m_provider != "openai" ) return true;
        for ( auto& message : prepared.m_messages ) {
            if ( !message.contains("attachments") ||
                 !message["attachments"].is_array() )
                continue;
            for ( auto& attachment : message["attachments"] ) {
                const auto mime = attachment.value("mime", std::string{});
                if ( !mime.starts_with("video/") ) continue;
                if ( stop.stop_requested() ) return false;
                auto bytes = decode(attachment.value("data", std::string{}));
                if ( bytes.empty() ) {
                    error(m_callbacks, "视频内容无效，无法执行原生视频分析。");
                    return false;
                }
                std::unique_ptr<CURL, CurlDelete> curl(
                    Network::createCurlHandle());
                if ( !curl ) {
                    error(m_callbacks, "无法创建视频上传请求。");
                    return false;
                }
                const auto release = [](curl_mime* value) {
                    curl_mime_free(value);
                };
                std::unique_ptr<curl_mime, decltype(release)> form(
                    curl_mime_init(curl.get()), release);
                if ( !form ) {
                    error(m_callbacks, "无法创建视频上传表单。");
                    return false;
                }
                // 每个新增表单字段都先检查分配，内存不足不进入 libcurl
                // 空指针路径。 固定 filename
                // 只标识容器，不暴露原始视频名和目录。 不将 base64
                // 当成视频文件上传，先恢复原始二进制。
                auto* file = curl_mime_addpart(form.get());
                if ( !file ) {
                    error(m_callbacks, "视频上传表单内存不足。");
                    return false;
                }
                curl_mime_name(file, "file");
                curl_mime_filename(file, "video.mp4");
                curl_mime_type(file, "video/mp4");
                curl_mime_data(file, bytes.data(), bytes.size());
                const auto field = [&](const char* name, const char* value) {
                    auto* part = curl_mime_addpart(form.get());
                    if ( !part ) return false;
                    return curl_mime_name(part, name) == CURLE_OK &&
                           curl_mime_data(part, value, CURL_ZERO_TERMINATED) ==
                               CURLE_OK;
                };
                // user_data 明确表示用户主动发送以供模型分析。
                // expires_after 的最低允许值是 3600 秒。
                // 该期限不能代替任务退出时的立即删除。
                if ( !field("purpose", "user_data") ||
                     !field("expires_after[anchor]", "created_at") ||
                     !field("expires_after[seconds]", "3600") ) {
                    error(m_callbacks, "无法设置视频上传的过期策略。");
                    return false;
                }
                Transfer   state;
                const bool uploaded = transfer(m_request,
                                               m_callbacks,
                                               stop,
                                               "files",
                                               nullptr,
                                               state,
                                               form.get(),
                                               curl.get());
                // 用户可能在服务器完成上传、客户端准备返回时取消。
                // 此时即使传输返回 false，正文仍可能带可清理的文件 ID。
                // 先尝试登记该 ID，再结束任务，避免漏过可主动删除的对象。
                // 真正中途断网且拿不到 ID 时，一小时过期策略负责兜底。
                if ( !uploaded ) {
                    const auto partial =
                        Json::parse(state.m_body, nullptr, false);
                    if ( partial.is_object() && partial.contains("id") &&
                         partial["id"].is_string() ) {
                        const auto id = partial["id"].get<std::string>();
                        if ( id.starts_with("file-") && validModel(id) )
                            m_ids.push_back(id);
                    }
                    return false;
                }
                const auto result = Json::parse(state.m_body, nullptr, false);
                // 服务端返回的标识用于 URL 路径，拒绝路径分隔符与查询字符。
                // 原始 JSON 解析失败时不发起生成请求。
                // 上传成功后先登记回收，再修改内容引用。
                if ( !result.is_object() || !result.contains("id") ||
                     !result["id"].is_string() ) {
                    error(m_callbacks, "视频上传响应缺少文件标识。");
                    return false;
                }
                const auto id = result["id"].get<std::string>();
                if ( !id.starts_with("file-") || !validModel(id) ) {
                    error(m_callbacks, "视频上传返回了无效文件标识。");
                    return false;
                }
                m_ids.push_back(id);
                attachment["file_id"] = id;
                // 清除副本的 base64 可降低多轮生成持有的视频内存。
                // 原始聊天历史仍由会话持有，需要后续分析时重新上传。
                attachment["data"] = "";
            }
        }
        return true;
    }

private:
    /// @brief 当前用户主动选择的 API 源，清理不能换用其他账户。
    const Request& m_request;
    /// @brief 清理失败的可见反馈，仅在工作线程同步调用。
    const Callbacks& m_callbacks;
    /// @brief 本轮创建的远端文件，不持有或删除用户原有的文件。
    std::vector<std::string> m_ids;
};

/// @brief 语音转写使用官方音频接口，成功文本回填输入框。
/// @param request 录音结束后冻结的消息和音频附件。
/// @details 转写与聊天是不同操作，成功文字回填输入框。
/// OpenAI 端点接收 multipart WAV，不能直接接收 JSON base64。
/// 转写使用专用模型，避免把任意聊天模型发到音频接口。
/// Gemini 原生内容接口能够接收内联音频，因此共用聊天传输。
/// 该分支清空编辑器工具和搜索权限，只返回音频转写文字。
/// Claude 分支明确报告不支持，调用者可选择其他源。
/// 附件缺失或解码失败时不启动网络请求。
/// curl_mime_data 在 MIME 内保存请求数据。
/// 录音字节也保留到同步请求完成，不依赖异步文件句柄。
/// 整个录音不写临时目录，不创建可被误提交的媒体文件。
/// 失败时不将服务端错误文案混入用户的输入草稿。
/// 取消沿用统一传输回调，随后由宿主决定是否保留草稿。
/// 此函数不申请麦克风权限，录音生命周期属于客户端 UI。
void transcribe(const Request& request, const Callbacks& callbacks,
                std::stop_token stop)
{
    if ( request.m_provider == "anthropic" ) {
        error(callbacks, "此提供源没有语音转写接口，请选择 OpenAI 或 Google。");
        return;
    }
    if ( request.m_messages.empty() ||
         !request.m_messages.back().contains("attachments") ||
         request.m_messages.back()["attachments"].empty() ) {
        error(callbacks, "没有录音可供转写。");
        return;
    }
    if ( request.m_provider == "google" ) {
        // Google 转写只发送当前录音与固定转写指令。
        // 工具目录和网络搜索必须关闭，避免语音内容触发编辑。
        // 转写文字由宿主放回输入草稿，再由用户决定发送。
        auto copy        = request;
        copy.m_operation = Operation::Chat;
        copy.m_tools     = Json::array();
        copy.m_search    = false;
        copy.m_instruction =
            "Transcribe the attached audio verbatim. Return only the "
            "transcription.";
        runApi(copy, callbacks, stop);
        return;
    }
    // OpenAI 使用独立转写模型，不把聊天模型 ID 传到语音端点。
    const auto& audio = request.m_messages.back()["attachments"][0];
    auto        bytes = decode(audio.value("data", std::string{}));
    if ( bytes.empty() ) {
        error(callbacks, "录音内容无效。");
        return;
    }
    std::unique_ptr<CURL, CurlDelete> curl(Network::createCurlHandle());
    if ( !curl ) {
        error(callbacks, "无法初始化语音转写。");
        return;
    }
    // MIME 对象与其数据均活到 curl 请求结束，避免异步借用悬空内存。
    const auto mimeDelete = [](curl_mime* mime) { curl_mime_free(mime); };
    std::unique_ptr<curl_mime, decltype(mimeDelete)> mime(
        curl_mime_init(curl.get()), mimeDelete);
    if ( !mime ) {
        error(callbacks, "无法创建录音上传请求。");
        return;
    }
    auto* file = curl_mime_addpart(mime.get());
    // 两个表单字段必须同时有效。部分分配失败时不能上传不完整的录音请求。
    // 由同一 MIME 对象回收已经成功分配的字段。
    auto* model = curl_mime_addpart(mime.get());
    if ( !file || !model || curl_mime_name(file, "file") != CURLE_OK ||
         curl_mime_filename(file, "recording.wav") != CURLE_OK ||
         curl_mime_type(file, "audio/wav") != CURLE_OK ||
         curl_mime_data(file, bytes.data(), bytes.size()) != CURLE_OK ||
         curl_mime_name(model, "model") != CURLE_OK ||
         curl_mime_data(model,
                        "gpt-4o-mini-transcribe",
                        CURL_ZERO_TERMINATED) != CURLE_OK ) {
        error(callbacks, "无法建立录音上传表单。");
        return;
    }
    Transfer state;
    if ( !transfer(request,
                   callbacks,
                   stop,
                   "audio/transcriptions",
                   nullptr,
                   state,
                   mime.get(),
                   curl.get()) )
        return;
    const auto result = Json::parse(state.m_body, nullptr, false);
    if ( result.is_object() && result.contains("text") &&
         result["text"].is_string() ) {
        if ( callbacks.m_text )
            callbacks.m_text(result["text"].get_ref<const std::string&>());
    } else
        error(callbacks, "语音转写响应没有文本。");
}
/// @brief 模型目录逐页获取，不以本地静态清单冒充帐号可用模型。
/// @param request 明确指定提供源的模型发现操作。
/// @details 每个目录条目同时携带模型 ID 和服务端已知的窗口上限。
/// OpenAI 模型目录不返回上下文大小，未知值使用零。
/// Claude 和 Gemini 有对应字段时直接使用原值。
/// Gemini 去掉资源名前的 models/ 前缀，保持选择项可用于请求。
/// 只登记支持 generateContent 的 Gemini 模型。
/// 嵌入向量、图像生成等专用模型不会混进该过滤结果。
/// Anthropic 通过 after_id 续页，Gemini 通过 pageToken 续页。
/// 游标经过路径字符验证或 URL 转义，不能注入额外参数。
/// 分页必须在同一个提供源下完成，不能切换认证账户。
/// 循环有明确次数上限，损坏服务端游标不会产生无限请求。
/// 取消状态在每页开始前检查，后续页面不会继续拉取。
/// 模型回调同步发送条目，由宿主处理当前选择和去重。
/// 缺少目录字段时直接报告错误，不能当作空列表成功。
/// 没有根据静态营销清单伪造当前账户可以调用的模型。
void models(const Request& request, const Callbacks& callbacks,
            std::stop_token stop)
{
    std::string next = "models";
    // 分页次数有界，损坏的游标不能造成后台无限请求。
    for ( int page = 0; page < 32 && !stop.stop_requested(); ++page ) {
        Transfer state;
        if ( !transfer(request, callbacks, stop, next, nullptr, state) ) return;
        const auto json = Json::parse(state.m_body, nullptr, false);
        if ( !json.is_object() ) {
            error(callbacks, "模型目录响应无效。");
            return;
        }
        const auto name = request.m_provider == "google" ? "models" : "data";
        if ( !json.contains(name) || !json[name].is_array() ) {
            error(callbacks, "模型目录字段缺失。");
            return;
        }
        for ( const auto& item : json[name] ) {
            // 单个型号可能缺正文或能力字段，不让异常条目破坏其余目录。
            const auto field =
                item.find(request.m_provider == "google" ? "name" : "id");
            if ( field == item.end() || !field->is_string() ) continue;
            auto id = field->get<std::string>();
            if ( id.starts_with("models/") ) id.erase(0, 7);
            if ( request.m_provider == "google" &&
                 item.contains("supportedGenerationMethods") ) {
                const auto& methods = item["supportedGenerationMethods"];
                if ( std::find(methods.begin(),
                               methods.end(),
                               "generateContent") == methods.end() )
                    continue;
            }
            // 未由官方返回的窗口大小保持未知，不能凭型号名称估算。
            // 窗口单位为 token。服务缺失、返回空值或不合理数值时，
            // 由界面只报告实测 token 数，避免从本机字符数推断比例。
            const auto window = item.find(request.m_provider == "anthropic"
                                              ? "max_input_tokens"
                                              : "inputTokenLimit");
            const int  limit  = window != item.end() &&
                                        window->is_number_unsigned() &&
                                        *window <= 100000000
                                    ? window->get<int>()
                                    : 0;
            if ( !id.empty() && callbacks.m_model )
                callbacks.m_model(id, limit);
        }
        // 分页游标在最后一页可以为空值，不用强制字符串转换。
        const auto  cursor = json.find("nextPageToken");
        std::string token  = cursor != json.end() && cursor->is_string()
                                 ? cursor->get<std::string>()
                                 : "";
        if ( request.m_provider == "google" && !token.empty() ) {
            // 通过 curl 转义游标，游标不能注入额外 URL 参数。
            std::unique_ptr<CURL, CurlDelete> curl(Network::createCurlHandle());
            if ( !curl ) return;
            auto* encoded = curl_easy_escape(
                curl.get(), token.c_str(), static_cast<int>(token.size()));
            if ( !encoded ) return;
            next = "models?pageToken=" + std::string(encoded);
            curl_free(encoded);
            continue;
        }
        if ( request.m_provider == "anthropic" && json.contains("has_more") &&
             json["has_more"] == true ) {
            const auto id =
                json.contains("last_id") && json["last_id"].is_string()
                    ? json["last_id"].get<std::string>()
                    : "";
            if ( !validModel(id) ) {
                error(callbacks, "模型目录游标无效。");
                return;
            }
            next = "models?after_id=" + id;
            continue;
        }
        return;
    }
    if ( !stop.stop_requested() ) error(callbacks, "模型目录超过分页上限。");
}
}  // namespace

/// @brief 独立工作线程同步执行 API 请求和工具续轮，主线程只消费增量。
/// @details 工具仅在完整响应确认后执行；最多八轮，取消后不启动后续请求。
/// @param request 调用方拥有的只读请求快照。
/// @param callbacks 本次后台任务的所有结果接收器。
/// @param stop 用户发起停止后由宿主请求取消。
/// @details API Key 接入只接受三个内置的官方提供源。
/// 操作枚举决定发现、转写或聊天，不根据提示文本猜测。
/// 密钥不能为空，换行会破坏 HTTP 认证头，因此提前拒绝。
/// 不读取用户其他应用的密钥文件或环境变量。
/// 每轮重新创建聚合器和 SSE 解码器，避免跨响应拼接。
/// 仅在服务端完整确认输出后才执行工具。
/// 工具执行后保留原始协议内容与签名，再发起下一轮。
/// 最大轮次用于防止模型一直查询而不结束当前回复。
/// 达到上限以可见说明结束，已经得到的正文仍由宿主保留。
/// 每轮前和业务执行前都检查停止状态。
/// 网络取消和正常完成均通过函数返回结束任务。
/// 调用者须在工作线程执行，不应从逐帧绘制同步调用。
/// 失败不自动切换提供源，防止把同一上下文发送到别的账户。
void runApi(const Request& request, const Callbacks& callbacks,
            std::stop_token stop)
{
    if ( request.m_provider != "openai" && request.m_provider != "google" &&
         request.m_provider != "anthropic" ) {
        error(callbacks, "未知的 API 提供源。");
        return;
    }
    if ( request.m_key.empty() ||
         request.m_key.find_first_of("\r\n") != std::string::npos ) {
        error(callbacks, "请在模型设置中填写有效 API Key。");
        return;
    }
    if ( request.m_operation == Operation::Models ) {
        models(request, callbacks, stop);
        return;
    }
    if ( request.m_operation == Operation::Transcribe ) {
        transcribe(request, callbacks, stop);
        return;
    }
    if ( !validModel(request.m_model) ) {
        error(callbacks, "请先选择有效模型。");
        return;
    }
    std::string reason;
    auto        payload = Internal::apiPayload(request, reason);
    if ( payload.is_null() ) {
        error(callbacks, reason);
        return;
    }
    // 本轮所有视频都使用同一把 API 密钥，不能换到另一来源继续生成。
    // 传输失败时也不自动重发视频，避免重复托管相同内容。
    // 首轮 apiPayload 先检查全部能力，再上传视频，避免校验失败留下资源。
    // 上传所有者覆盖整个工具循环，所有返回路径都会触发清理。
    // 内联音频无需创建 Files API 对象，不进入上传清单。
    // prepared 是工作线程私有副本，不改动输入历史的附件。
    // 视频标识只在本轮存活，不持久化为后续上下文。
    // 所有视频上传成功后，才构造实际生成正文。
    // 首次校验产生的空 file_id 绝不会传输。
    // 工具续轮复用该正文，不重复上传本轮视频。
    // 即使模型只返回普通回答，退出仍会删除远端文件。
    // 错误和取消与正常完成使用相同的资源释放顺序。
    // 视频的本机原始路径不进入供应商的文件元数据。
    // 远端文件过期只是断电和连接失败时的兜底。
    // 网络请求已经执行结束，删除不会与视频读取并行。
    UploadedVideos uploads(request, callbacks);
    // 只有需要文件引用的请求才值得再组装一次。发送照片或音频时，
    // 保留一次生成的正文，避免复制整批 Base64 数据和历史。
    if ( request.m_provider == "openai" && payload.contains("tools") &&
         std::ranges::any_of(payload["tools"], [](const auto& tool) {
             return tool.contains("type") && tool["type"] == "video_read";
         }) ) {
        payload       = nullptr;
        auto prepared = request;
        if ( !uploads.prepare(prepared, stop) ) return;
        payload = Internal::apiPayload(prepared, reason);
        if ( payload.is_null() ) {
            error(callbacks, reason);
            return;
        }
    }
    const auto path =
        request.m_provider == "openai" ? "responses"
        : request.m_provider == "anthropic"
            ? "messages"
            : "models/" + request.m_model + ":streamGenerateContent?alt=sse";
    // 完整工具轮次有界，不能由模型持续递归生成请求。
    // 每次 HTTP 响应都使用新的解析状态。
    // 上一轮的原生消息已保存在 payload，签名不丢失。
    for ( int round = 0; round < 8 && !stop.stop_requested(); ++round ) {
        Internal::ApiTurn   turn(request.m_provider, callbacks);
        Internal::ApiEvents events;
        events.m_event = [&turn](const auto& event) { turn.accept(event); };
        Transfer state;
        state.m_stream = &events;
        if ( !transfer(request, callbacks, stop, path, &payload, state) )
            return;
        // 传输结束不保证模型事件结构有效。即便之前已经展示一部分文本，
        // 也要上报协议失败，让任务控制器丢弃早先轮次产生的编辑预览。
        if ( turn.m_failed ) {
            error(callbacks, "响应内容不完整，已取消本轮修改。");
            return;
        }
        // 流提前关闭时，已经显示的文本可以保留。
        // 不完整工具不会交给编辑器。
        // 重新发起任务需要用户显式操作。
        if ( !turn.m_complete ) {
            error(callbacks, "模型连接结束前没有确认完整响应。");
            return;
        }
        if ( stop.stop_requested() ) return;
        if ( !Internal::appendApiTools(
                 request, callbacks, turn.m_output, payload) )
            return;
    }
    if ( !stop.stop_requested() )
        error(callbacks, "已达到本轮工具调用上限，请确认结果后继续。");
}
}  // namespace MMM::AI
