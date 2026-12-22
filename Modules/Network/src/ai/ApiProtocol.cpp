#include "ApiInternal.h"

#include <algorithm>
#include <utility>

namespace MMM::AI::Internal
{
using Json = nlohmann::json;
namespace
{
/// @brief 单事件上限覆盖大工具参数，同时阻止异常端点无限积累未结束事件。
constexpr std::size_t EVENT_LIMIT = 4 * 1024 * 1024;
/// @brief 字段不存在时返回空串，避免不可信响应触发 JSON 类型异常。
/// @param value 模型返回的事件或数据块。
/// @param key 固定协议字段名，不接受用户构造的 JSON 路径。
/// @return 只有字符串字段会复制为结果，其他类型视为缺失。
/// @details 外部响应可能缺少增量字段，也可能包含结构化工具输出。
/// 把两者都交给 JSON 的隐式字符串转换会引入异常路径。
/// 此帮助器不尝试把对象或数字格式化为用户可见正文。
/// 空字符串保留协议允许的空增量含义。
/// 调用者须通过事件类型决定是否需要报告格式错误。
std::string string(const Json& value, const char* key)
{
    const auto it = value.find(key);
    return it != value.end() && it->is_string() ? it->get<std::string>() : "";
}
/// @brief 整数字段只接受可表示的非负 token 数。
/// @param value 供应商的 usage 或 usageMetadata 对象。
/// @param key 当前协议约定的 token 字段。
/// @return 非负且可表示的整数，未知值返回零。
/// @details token 数用于显示上下文占用，不用于支付或配额判断。
/// 不把缓存命中量从输入值中减去，避免低估实际上下文。
/// 整数范围限制与界面回调的 int 契约一致。
/// 缺失数值保持未知口径，不从文本长度伪造精确 token。
/// 多个流式事件可能更新同一次响应的计数。
/// 供应商未提供的数据不应由适配器推断。
int tokens(const Json& value, const char* key)
{
    const auto it = value.find(key);
    if ( it == value.end() || !it->is_number_integer() ) return 0;
    const auto n = it->get<std::int64_t>();
    return n >= 0 && n <= 2147483647 ? static_cast<int>(n) : 0;
}
/// @brief 错误仅由类别说明，服务端任意正文不能回显请求凭据。
void fail(const Callbacks& callbacks, std::string_view message)
{
    if ( callbacks.m_error ) callbacks.m_error(message);
}
/// @brief 回传输入、输出计数；缓存 token 仍包含在供应商输入口径中。
void usage(const Callbacks& callbacks, const Json& value, const char* in,
           const char* out)
{
    if ( callbacks.m_usage )
        callbacks.m_usage(tokens(value, in), tokens(value, out));
}
}  // namespace

/// @brief 空行提交多行 data，心跳与事件名不会污染 JSON。
/// @param value 不包含 LF 的完整行，可能以 CR 结尾。
/// @return JSON 数据可解码或该行属于 SSE 元信息时返回 true。
/// @details SSE 的 event 字段用于分类，但本适配器读取 JSON 自带 type。
/// 冒号开头的注释是保活包，不能渲染成聊天文字。
/// 连续 data 行以换行拼接，直到空行提交。
/// 提交前移动出累积缓冲，回调之后不会再次派发相同事件。
/// [DONE] 是传输哨兵，完整性仍由协议完成事件确认。
/// 心跳和空事件都不会调用模型结果回调。
/// 每行输入由 feed 保证已经完整，UTF-8 字节不会提前解析。
/// 解析失败中止传输，避免执行只读取到一半的工具参数。
/// JSON 解码使用非抛异常模式，错误通过返回值传播。
/// 请求线程负责把 false 转为固定的 UI 错误说明。
bool ApiEvents::line(std::string_view value)
{
    if ( !value.empty() && value.back() == '\r' ) value.remove_suffix(1);
    if ( value.empty() ) {
        if ( m_data.empty() ) return true;
        auto data = std::exchange(m_data, {});
        if ( data == "[DONE]" ) return true;
        const auto json = Json::parse(data, nullptr, false);
        if ( json.is_discarded() ) return false;
        if ( m_event ) m_event(json);
    } else if ( value.starts_with("data:") ) {
        value.remove_prefix(5);
        if ( value.starts_with(' ') ) value.remove_prefix(1);
        if ( m_data.size() + value.size() + 1 > EVENT_LIMIT ) return false;
        if ( !m_data.empty() ) m_data += '\n';
        m_data += value;
    }
    return true;
}

/// @brief 每次只保留尚未结束的行，防止正常长响应积累所有原始文本。
/// @param bytes curl 提供的任意长度字节片段。
/// @return 超过单行预算或某个完整事件格式错误时返回 false。
/// @details TCP、TLS、HTTP 和 SSE 的分块边界各不相同。
/// 单个 JSON 字符串或 UTF-8 字符可以跨多个网络回调。
/// 只在收到 LF 后解析一行，因此不需要猜测编码边界。
/// 找不到换行时保留全部尾部，下一次继续拼接。
/// 已处理前缀不会留在缓冲内，长聊天不会重复扫描全文。
/// 事件整体另有容量限制，多行 data 不能绕过该限制。
/// 回调是同步调用，bytes 的借用不跨出函数。
/// 不操作文件、UI 状态或编辑器对象。
bool ApiEvents::feed(std::string_view bytes)
{
    while ( !bytes.empty() ) {
        const auto end  = bytes.find('\n');
        const auto part = bytes.substr(0, end);
        if ( m_pending.size() + part.size() > EVENT_LIMIT ) return false;
        m_pending += part;
        if ( end == std::string_view::npos ) return true;
        if ( !line(m_pending) ) return false;
        m_pending.clear();
        bytes.remove_prefix(end + 1);
    }
    return true;
}
/// @brief 某些代理省略最终空行，结束时仍校验完整 JSON。
bool ApiEvents::finish()
{
    if ( !m_pending.empty() && !line(m_pending) ) return false;
    m_pending.clear();
    return line({});
}

/// @brief 所有媒体都由宿主提供 MIME 和 base64，不在适配器中读取用户路径。
/// @param request 用户发起操作时冻结的模型、消息和工具目录。
/// @param error 媒体能力不匹配时返回适合界面显示的说明。
/// @return 供应商原生 JSON 请求或空值。
/// @details 输入附件已经由宿主读取并编码为 base64。
/// 适配器无需访问附件的原始路径，也不解释远端 URL。
/// 对话角色从通用 user/assistant 映射为供应商允许值。
/// OpenAI 使用 input_text、output_text 和 input_image。
/// Claude 使用 text/image 数据块以及 source 的 MIME 类型。
/// Gemini 将所有内容放在 parts，原生接收音频及视频。
/// 助手历史不能伪装成新的用户图片上传。
/// 工具 schema 来自应用装配，不从模型文本反向注册工具。
/// 每家供应商的 schema 字段分别构造，避免直接透传混用。
/// 搜索是本轮请求的开关，不会修改其他对话的工具目录。
/// 模型不支持某项能力时，由对应 API 的错误明确反馈。
/// 此函数不以静态模型名清单冒充服务端能力发现。
/// 默认思考策略不携带人为预算，让服务端使用自身默认。
/// 显式等级按供应商协议转换，保留低、中、高用户意图。
/// 返回值由工作线程独占，可追加工具结果继续对话。
/// 原始 request 不会被后续工具轮次修改。
Json apiPayload(const Request& request, std::string& error)
{
    const bool openai   = request.m_provider == "openai";
    const bool google   = request.m_provider == "google";
    Json       messages = Json::array();
    for ( const auto& message : request.m_messages ) {
        const auto role  = string(message, "role");
        Json       parts = Json::array();
        const auto text  = string(message, "text");
        if ( openai ) {
            parts.push_back(
                { { "type",
                    role == "assistant" ? "output_text" : "input_text" },
                  { "text", text } });
        } else if ( !text.empty() )
            parts.push_back({ { "text", text } });
        if ( message.contains("attachments") &&
             message["attachments"].is_array() ) {
            for ( const auto& attachment : message["attachments"] ) {
                auto mime = string(attachment, "mime");
                // 扩展名与常见 MIME 别名映射为供应商认可的容器类型。
                // 原始字节保持不变，这不是音频转码。
                if ( mime == "audio/mp3" ) mime = "audio/mpeg";
                if ( openai && mime == "audio/m4a" ) mime = "audio/mp4";
                if ( google && mime == "audio/mp4" ) mime = "audio/m4a";
                if ( mime == "video/quicktime" ) mime = "video/mov";
                if ( mime == "video/x-msvideo" ) mime = "video/avi";
                const auto data = string(attachment, "data");
                // Responses 的原生音视频能力目前仅在 6.3 Astra 系列开放。
                // 日期快照保留同一能力，其他聊天模型不能静默转为文字转写。
                // 音频理解和语音转文字有不同任务语义，必须保留原始声音。
                const bool nativeOpenai =
                    request.m_model == "gpt-6.3-astra" ||
                    request.m_model.starts_with("gpt-6.3-astra-");
                if ( openai && (mime.starts_with("audio/") ||
                                mime.starts_with("video/")) ) {
                    if ( !nativeOpenai || role == "assistant" ) {
                        error =
                            "OpenAI 原生音视频输入请选择 "
                            "gpt-6.3-astra；当前模型不支持此能力。";
                        return nullptr;
                    }
                    if ( mime.starts_with("audio/") ) {
                        // 这些格式来自 Responses 音频理解官方文档。
                        // 原始 PCM
                        // 还需要采样率元数据，当前附件契约不提供该字段。
                        // 对未支持容器明确失败，不能把 FLAC/AAC 冒充 WAV 上传。
                        if ( mime != "audio/wav" && mime != "audio/mpeg" &&
                             mime != "audio/mp4" && mime != "audio/webm" &&
                             mime != "audio/ogg" ) {
                            error =
                                "OpenAI 原生音频支持 WAV、MP3、M4A、WebM 和 "
                                "OGG，请先转换此音频格式。";
                            return nullptr;
                        }
                        // 原始音频直接参与模型理解，保留节奏、音色和环境声音。
                        // 不经过语音识别或以文字转写替代。
                        // 请求仍使用相同的 Responses 工具目录。
                        parts.push_back(
                            { { "type", "input_audio" },
                              { "audio_url",
                                "data:" + mime + ";base64," + data } });
                    } else {
                        // 原生视频由 Files API 托管后让 server video_read
                        // 读取。 空 file_id
                        // 只允许出现在上传前校验阶段，不得传输。
                        // 请求线程会在实际生成前替换成上传返回的标识。
                        if ( mime != "video/mp4" ) {
                            error =
                                "OpenAI 原生视频当前支持 MP4，请转换格式或选择 "
                                "Google 模型。";
                            return nullptr;
                        }
                        parts.push_back(
                            { { "type", "input_video_reference" },
                              { "execution", "server" },
                              { "file_id", string(attachment, "file_id") } });
                    }
                } else if ( google )
                    parts.push_back(
                        { { "inlineData",
                            { { "mimeType", mime }, { "data", data } } } });
                else if ( mime.starts_with("image/") && role != "assistant" ) {
                    if ( openai )
                        parts.push_back(
                            { { "type", "input_image" },
                              { "image_url",
                                "data:" + mime + ";base64," + data } });
                    else
                        parts.push_back({ { "type", "image" },
                                          { "source",
                                            { { "type", "base64" },
                                              { "media_type", mime },
                                              { "data", data } } } });
                } else {
                    error =
                        "此提供源不支持原生音频或视频，请选择 Google 或 "
                        "gpt-6.3-astra。";
                    return nullptr;
                }
            }
        }
        // 各协议使用不同的角色名；消息文本与媒体在同一内容数组中保持顺序。
        if ( google )
            messages.push_back(
                { { "role", role == "assistant" ? "model" : "user" },
                  { "parts", parts } });
        else {
            if ( !openai )
                for ( auto& p : parts )
                    if ( p.contains("text") ) p["type"] = "text";
            // Responses 的简化历史消息使用文本，避免把 output_text
            // 当输入媒体块。
            if ( openai && role == "assistant" )
                messages.push_back({ { "role", role }, { "content", text } });
            else
                messages.push_back({ { "role", role }, { "content", parts } });
        }
    }
    Json tools = Json::array();
    for ( const auto& tool : request.m_tools ) {
        Json item = { { "name", tool["name"] },
                      { "description", tool["description"] } };
        if ( openai ) {
            item["type"]       = "function";
            item["parameters"] = tool["inputSchema"];
            item["strict"]     = false;
        } else
            item[google ? "parametersJsonSchema" : "input_schema"] =
                tool["inputSchema"];
        tools.push_back(std::move(item));
    }
    /// @details store=false 配合加密推理输出支持无服务端会话存储的续轮。
    /// 工具结果显式带 call_id，避免以消息位置猜测关联关系。
    /// 原始消息与模型输出一起形成下一轮的完整输入。
    /// 请求不会创建远端 MCP 服务或编辑器回环连接。
    /// 本机工具只能经当前宿主回调触发。
    /// 推理摘要是服务端明确公开的内容，不能用隐藏推理替代。
    /// 函数工具使用非严格 schema，以兼容编辑器现有可选参数。
    /// 搜索工具交给服务端执行，引用随模型正文返回。
    if ( openai ) {
        Json result = { { "model", request.m_model },
                        { "instructions", request.m_instruction },
                        { "input", messages },
                        { "stream", true },
                        { "store", false },
                        { "include",
                          Json::array({ "reasoning.encrypted_content" }) } };
        if ( request.m_effort != "default" && !request.m_effort.empty() )
            result["reasoning"] = { { "effort", request.m_effort },
                                    { "summary", "auto" } };
        // 搜索使用供应商原生工具，网络查询由服务端执行。
        // 编辑器不根据模型正文里的 URL 自动发出请求。
        // 引用和搜索过程遵循同一响应的事件结构。
        if ( request.m_search ) tools.push_back({ { "type", "web_search" } });
        // 同一请求同时保留编辑器函数、搜索与托管视频工具。
        // 视频搜索由服务端完成，本机工具循环无需实现视频解码器。
        // 多个视频只需要登记一次 server video_read。
        bool video = false;
        for ( const auto& message : messages )
            if ( message.contains("content") && message["content"].is_array() )
                for ( const auto& part : message["content"] )
                    video = video ||
                            string(part, "type") == "input_video_reference";
        if ( video )
            tools.push_back(
                { { "type", "video_read" }, { "execution", "server" } });
        if ( !tools.empty() ) result["tools"] = std::move(tools);
        return result;
    }
    /// @details Gemini 原生 contents 支持文本、图像、音频和视频的混合。
    /// systemInstruction 与用户附件分开，避免附件改变系统职责。
    /// Google Search 与 functionDeclarations 各自独立登记。
    /// 后续模型若拒绝工具组合，应把 API 错误交还用户。
    /// 不在客户端暗中去掉用户已经开启的搜索选项。
    /// 思考级别与预算是两个互斥配置，按模型系列选择其一。
    /// includeThoughts 只请求供应商公开的摘要。
    /// 原生 thoughtSignature 保存在响应聚合器中，不进行生成或推断。
    if ( google ) {
        Json result = {
            { "contents", messages },
            { "systemInstruction",
              { { "parts",
                  Json::array({ { { "text", request.m_instruction } } }) } } }
        };
        // Gemini 将函数目录包装成 functionDeclarations。
        // Google Search 是另一个工具项，没有本机调用参数。
        // 两者不能直接沿用 OpenAI 的 type=function 结构。
        Json allTools = Json::array();
        if ( !tools.empty() )
            allTools.push_back({ { "functionDeclarations", tools } });
        if ( request.m_search )
            allTools.push_back({ { "googleSearch", Json::object() } });
        if ( !allTools.empty() ) result["tools"] = allTools;
        if ( request.m_effort != "default" && !request.m_effort.empty() ) {
            // Gemini 2.5 用预算，3 及后续系列用级别，不能把预算与级别一起传入。
            Json thinking = { { "includeThoughts", true } };
            // 旧系列使用整数 token 预算，避免传入不支持的 thinkingLevel。
            // 预算低于输出总上限，为可见正文保留空间。
            // 后续系列优先使用供应商明确提供的等级。
            if ( request.m_model.find("2.5") != std::string::npos )
                thinking["thinkingBudget"] = request.m_effort == "low" ? 1024
                                             : request.m_effort == "high"
                                                 ? 16384
                                                 : 8192;
            else
                thinking["thinkingLevel"] = request.m_effort;
            result["generationConfig"] = { { "thinkingConfig", thinking } };
        }
        return result;
    }
    Json result = { { "model", request.m_model },
                    { "system", request.m_instruction },
                    { "messages", messages },
                    { "stream", true },
                    { "max_tokens", 16384 } };
    if ( request.m_search )
        tools.push_back({ { "type", "web_search_20250305" },
                          { "name", "web_search" },
                          { "max_uses", 5 } });
    if ( !tools.empty() ) result["tools"] = tools;
    if ( request.m_effort != "default" && !request.m_effort.empty() ) {
        // 老型号只接受显式预算，新型号自适应推理通过 effort 选择投入。
        if ( request.m_model.find("3-") != std::string::npos ||
             request.m_model.find("4-0") != std::string::npos ||
             request.m_model.find("4-5") != std::string::npos ||
             request.m_model.find("4-2025") != std::string::npos ||
             request.m_model.find("4-1") != std::string::npos ) {
            result["thinking"] = { { "type", "enabled" },
                                   { "budget_tokens",
                                     request.m_effort == "low"    ? 1024
                                     : request.m_effort == "high" ? 8192
                                                                  : 4096 } };
        } else {
            result["thinking"]      = { { "type", "adaptive" },
                                        { "display", "summarized" } };
            result["output_config"] = { { "effort", request.m_effort } };
        }
    }
    return result;
}

/// @brief 每轮聚合器只借用回调，生命周期不超过同步 HTTP 调用。
/// @param provider 与请求端点一致的供应商身份。
/// @param callbacks 同一同步调用拥有的事件接收器。
/// @details 此对象只用于一轮请求，下一轮重新构造。
/// 每轮内容数组从空状态开始，防止响应之间重复执行工具。
/// 回调可为空，离线协议测试因此无需创建编辑器窗口。
/// 借用引用避免为每个增量复制所有回调及其捕获对象。
/// 构造不执行网络或业务操作。
/// 调用者先检查完整性再读取聚合后的输出。
ApiTurn::ApiTurn(std::string provider, const Callbacks& callbacks)
    : m_provider(std::move(provider)), m_callbacks(callbacks)
{
}

/// @brief 三家协议都只执行最终完整工具，流式参数不会提前触发业务动作。
/// @param event SSE 解码器交付的完整 JSON 对象。
/// @details output 数组保留供应商返回的原始内容结构。
/// 公开文字与推理摘要即时通知 UI，签名只用于后续续轮。
/// OpenAI 只有 response.completed 能确认完整工具参数。
/// response.failed 或 response.incomplete 不允许推进业务工具。
/// Gemini 在候选 finishReason 为 STOP 时确认正常结束。
/// 安全过滤和输出截断都保留失败状态。
/// Claude 依内容块 index 累积文字、签名和工具 JSON。
/// input_json_delta 不是可执行参数，必须等待响应结束解析。
/// thinking 签名不展示给用户，也不能修改后重用。
/// Google thoughtSignature 可能附在函数或文本 part 上。
/// 保留整个 part 可避免把签名移到错误的对象。
/// 每个供应商的 usage 字段保持自身定义的口径。
/// 回调的字符串视图只能在同步调用内读取。
/// 连续流式事件只追加已有数据，不启动新的线程。
/// 消息类型未知时忽略，以兼容增加元信息的服务端版本。
/// 结构错误则标记失败，后续业务调用方须检查该标记。
/// 结束时所有部分工具参数必须构成完整 JSON 对象。
/// 不使用模型输出中的错误文字作为本地错误提示。
/// 所有工具的真正权限检查由宿主统一实现。
void ApiTurn::accept(const Json& event)
{
    // 终止错误后不再交付同一网络块中的后续内容。
    // 否则服务器尾随的 completed 可能把部分应答标为可用。
    if ( m_failed ) return;
    if ( !event.is_object() ) {
        m_failed = true;
        return;
    }
    const auto type = string(event, "type");
    if ( type == "error" || type == "response.failed" ||
         type == "response.incomplete" || event.contains("error") ) {
        m_failed = true;
        fail(m_callbacks,
             "模型服务返回错误或未完成响应，请检查模型能力、额度及参数。");
        return;
    }
    if ( m_provider == "openai" ) {
        if ( type == "response.output_text.delta" && m_callbacks.m_text )
            m_callbacks.m_text(string(event, "delta"));
        if ( type == "response.reasoning_summary_text.delta" &&
             m_callbacks.m_reasoning )
            m_callbacks.m_reasoning(string(event, "delta"));
        // 只信任完成响应里的完整 output，参数增量不执行。
        // 这个数组包含推理加密块，下一轮需原样携带。
        // 服务端失败或未完成事件在前面已排除。
        if ( type == "response.completed" && event.contains("response") ) {
            const auto& response = event["response"];
            // 结束事件承载完整工具入参。空响应不能冒充成功结束。
            if ( !response.contains("output") ||
                 !response["output"].is_array() ) {
                m_failed = true;
                return;
            }
            m_output   = response["output"];
            m_complete = true;
            if ( response.contains("usage") )
                usage(m_callbacks,
                      response["usage"],
                      "input_tokens",
                      "output_tokens");
        }
        return;
    }
    if ( m_provider == "google" ) {
        if ( event.contains("usageMetadata") )
            usage(m_callbacks,
                  event["usageMetadata"],
                  "promptTokenCount",
                  "candidatesTokenCount");
        // 计量事件可能独立出现，没有候选内容不等于协议错误。
        // 内容安全拦截也可能只带 promptFeedback。
        // 最终未收到完整结束标志时由请求层报告失败。
        if ( !event.contains("candidates") || !event["candidates"].is_array() ||
             event["candidates"].empty() )
            return;
        const auto& candidate = event["candidates"][0];
        if ( candidate.contains("content") &&
             candidate["content"].contains("parts") ) {
            // parts 必须是数组。直接遍历对象会把单个对象的字段误当成多段响应。
            // 坏分片可能正好位于有效的工具调用之后，整轮必须失效。
            if ( !candidate["content"]["parts"].is_array() ) {
                m_failed = true;
                return;
            }
            for ( const auto& part : candidate["content"]["parts"] ) {
                // 保留 thoughtSignature 所在的完整
                // part，工具续轮不能重建或丢弃签名。 thought
                // 缺省时为普通正文；字段存在却类型错误时不能当作普通正文。
                // 函数调用同理，必须确认载荷是对象后才允许后续读取其参数。
                if ( !part.is_object() ||
                     (part.contains("thought") &&
                      !part["thought"].is_boolean()) ||
                     (part.contains("functionCall") &&
                      !part["functionCall"].is_object()) ) {
                    m_failed = true;
                    return;
                }
                m_output.push_back(part);
                const auto  text     = string(part, "text");
                const auto& callback = part.value("thought", false)
                                           ? m_callbacks.m_reasoning
                                           : m_callbacks.m_text;
                if ( !text.empty() && callback ) callback(text);
            }
        }
        const auto reason = string(candidate, "finishReason");
        if ( !reason.empty() ) {
            m_complete = reason == "STOP";
            if ( !m_complete ) {
                m_failed = true;
                fail(m_callbacks,
                     "模型输出因限制或过滤结束，未执行未完成工具。");
            }
        }
        return;
    }
    if ( type == "message_start" && event.contains("message") &&
         event["message"].contains("usage") ) {
        m_inputTokens  = tokens(event["message"]["usage"], "input_tokens");
        m_outputTokens = tokens(event["message"]["usage"], "output_tokens");
        if ( m_callbacks.m_usage )
            m_callbacks.m_usage(m_inputTokens, m_outputTokens);
    }
    if ( type == "content_block_start" && event.contains("content_block") ) {
        // 后续增量会修改对应块的文本或签名，不能对标量执行下标写入。
        // 开始块结构不完整时也不能跳过，否则后续索引将整体错位。
        if ( !event["content_block"].is_object() ) {
            m_failed = true;
            return;
        }
        m_output.push_back(event["content_block"]);
        return;
    }
    if ( type == "content_block_delta" && event.contains("delta") ) {
        // 内容块索引由服务端指定，应指向已经打开的块。
        // 无效索引不能导致扩容或隐式创建未知内容。
        // 失败状态会阻止上层执行整轮工具。
        // 缺少索引时不得拼接到第零个块，防止工具参数串入正文。
        if ( !event.contains("index") || !event["index"].is_number_integer() ||
             event["index"] < 0 ) {
            m_failed = true;
            return;
        }
        const auto index = event["index"].get<std::size_t>();
        // 仅接受已收到开始事件的块。拒绝越界访问，避免按外来索引分配空间。
        if ( index >= m_output.size() ) {
            m_failed = true;
            return;
        }
        auto&       block = m_output[index];
        const auto& delta = event["delta"];
        const auto  kind  = string(delta, "type");
        if ( kind == "text_delta" ) {
            const auto text = string(delta, "text");
            // 流式文本必须在原字符串后追加，逐片复制前缀会导致平方级耗时。
            if ( !block["text"].is_string() ) block["text"] = "";
            block["text"].get_ref<std::string&>().append(text);
            if ( m_callbacks.m_text ) m_callbacks.m_text(text);
        } else if ( kind == "thinking_delta" ) {
            const auto text = string(delta, "thinking");
            // 公开摘要与正文分开累计，下一轮签名验证仍需要原始块。
            // 不把签名拼入摘要文本，也不把它们并入历史消息。
            if ( !block["thinking"].is_string() ) block["thinking"] = "";
            block["thinking"].get_ref<std::string&>().append(text);
            if ( m_callbacks.m_reasoning ) m_callbacks.m_reasoning(text);
        } else if ( kind == "signature_delta" )
            block["signature"] =
                string(block, "signature") + string(delta, "signature");
        else if ( kind == "input_json_delta" ) {
            // 大批量操作经常被拆成数百段，参数在结束事件前保持未解析状态。
            if ( !block["_partial"].is_string() ) block["_partial"] = "";
            block["_partial"].get_ref<std::string&>().append(
                string(delta, "partial_json"));
        }
    }
    if ( type == "message_delta" ) {
        if ( event.contains("usage") ) {
            // Claude 后续 usage 通常只包含累计输出数。
            // 缺省 input_tokens 不能把初始计量覆盖为零。
            // 同一次生成的输入与输出在这里组合后发布。
            if ( event["usage"].contains("input_tokens") )
                m_inputTokens = tokens(event["usage"], "input_tokens");
            m_outputTokens = tokens(event["usage"], "output_tokens");
            if ( m_callbacks.m_usage )
                m_callbacks.m_usage(m_inputTokens, m_outputTokens);
        }
        const auto reason = event.contains("delta")
                                ? string(event["delta"], "stop_reason")
                                : "";
        if ( reason != "tool_use" && reason != "end_turn" &&
             reason != "pause_turn" && !reason.empty() )
            m_failed = true;
    }
    // 消息完整结束后才验证工具参数。
    // 损坏的参数应使整轮失败，不能提交部分成功结果。
    // 此时网络增量已全部接收，不再有后续参数补全。
    if ( type == "message_stop" ) {
        m_complete = !m_failed;
        for ( auto& block : m_output ) {
            if ( !block.contains("_partial") ) continue;
            const auto input =
                Json::parse(string(block, "_partial"), nullptr, false);
            // 工具 JSON 只有到此时才被视为完整参数。
            // 解析失败保留失败状态，不能用空对象继续执行。
            // 临时累积字段在后续请求中必须移除。
            if ( input.is_discarded() ) {
                m_failed   = true;
                m_complete = false;
            } else
                block["input"] = input;
            block.erase("_partial");
        }
    }
}

/// @brief 工具执行与网络续轮保持同一线程，服务权限由宿主回调统一执行。
/// @param request 本轮允许的工具目录。
/// @param callbacks 由宿主提供的进程内执行器。
/// @param output 已经完整聚合并确认成功的模型输出。
/// @param payload 下一轮复用的供应商请求。
/// @return 有工具结果需要继续请求时返回 true。
/// @details 参数不是从正文代码块提取，必须来自协议工具事件。
/// 目录内未注册的名称不会触发执行器。
/// 无效 JSON 也仅生成对应工具的错误结果。
/// 错误结果仍与原始 call ID 关联，让模型可以纠正请求。
/// Responses 续轮保留 reasoning.encrypted_content。
/// Claude 续轮保留所有 thinking 块与对应 signature。
/// Gemini 续轮保留 functionCall 所在 part 的 thoughtSignature。
/// 工具结果按各协议分别放入 function_call_output、
/// tool_result 或 functionResponse，不能混用角色。
/// Google functionResponse 的 response 必须是 JSON 对象。
/// 并行调用的结果顺序与原始工具调用顺序一致。
/// 当前实现串行执行工具，避免编辑器状态检查互相竞态。
/// 每轮发现列表是固定快照，模型不能自行扩大调用范围。
/// 返回 false 代表本轮没有本机工具需要处理。
/// 服务端搜索结果保留在供应商原生内容中。
/// 适配器不将搜索调用误派给编辑器工具。
bool appendApiTools(const Request& request, const Callbacks& callbacks,
                    const Json& output, Json& payload)
{
    Json results = Json::array();
    for ( const auto& item : output ) {
        Json        arguments;
        std::string name, id;
        const auto  type = string(item, "type");
        if ( request.m_provider == "openai" && type == "function_call" ) {
            name      = string(item, "name");
            id        = string(item, "call_id");
            arguments = Json::parse(string(item, "arguments"), nullptr, false);
        } else if ( request.m_provider == "anthropic" && type == "tool_use" ) {
            name      = string(item, "name");
            id        = string(item, "id");
            arguments = item.value("input", Json::object());
        } else if ( request.m_provider == "google" &&
                    item.contains("functionCall") ) {
            name      = string(item["functionCall"], "name");
            arguments = item["functionCall"].value("args", Json::object());
        } else
            continue;
        // 限制工具到本轮发现目录，供应商不能借名称绕过可用工具集。
        // 目录是宿主在本次请求开始前冻结的能力集合。
        // 模型不能通过构造未登记工具名扩大权限。
        // 匹配名称后仍由宿主对谱面身份和操作语义检查。
        const bool allowed =
            std::ranges::any_of(request.m_tools, [&](const auto& t) {
                return string(t, "name") == name;
            });
        Json result = { { "error", "工具未开放或参数无效" } };
        if ( allowed && !arguments.is_discarded() && arguments.is_object() &&
             callbacks.m_tool )
            result = callbacks.m_tool(name, arguments);
        if ( request.m_provider == "openai" )
            results.push_back(
                { { "type", "function_call_output" },
                  { "call_id", id },
                  { "output",
                    result.dump(
                        -1, ' ', false, Json::error_handler_t::replace) } });
        else if ( request.m_provider == "google" )
            results.push_back(
                { { "functionResponse",
                    { { "name", name },
                      { "response", { { "result", result } } } } } });
        else
            results.push_back(
                { { "type", "tool_result" },
                  { "tool_use_id", id },
                  { "content",
                    result.dump(
                        -1, ' ', false, Json::error_handler_t::replace) } });
    }
    // 没有本机工具结果就结束自动循环，正常正文不会空转请求。
    // 供应商的服务端搜索不计入本机工具轮数。
    // 已返回的正文由调用方会话保存。
    if ( results.empty() ) return false;
    if ( request.m_provider == "openai" ) {
        for ( const auto& item : output ) payload["input"].push_back(item);
        for ( auto& item : results )
            payload["input"].push_back(std::move(item));
    } else if ( request.m_provider == "google" ) {
        payload["contents"].push_back(
            { { "role", "model" }, { "parts", output } });
        payload["contents"].push_back(
            { { "role", "user" }, { "parts", results } });
    } else {
        // Claude 续轮必须同时保留思考签名和工具调用。
        // 只发送参数与结果会让供应商无法校验原先的推理块。
        // 工具结果独立作为 user 消息，关联通过 ID 表达。
        payload["messages"].push_back(
            { { "role", "assistant" }, { "content", output } });
        payload["messages"].push_back(
            { { "role", "user" }, { "content", results } });
    }
    return true;
}
}  // namespace MMM::AI::Internal
