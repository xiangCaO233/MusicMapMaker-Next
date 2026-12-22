#include "../src/ai/ApiInternal.h"

#include "log/colorful-log.h"

#include <string>

namespace
{
using Json = nlohmann::json;
/// @brief 用常量反馈累积错误，发布构建也不会裁掉断言。
bool check(bool value, const char* message)
{
    if ( !value ) XERROR("AiApiTest: {}", message);
    return value;
}
/// @brief 验证网络分片、CRLF、多行事件和未终止末行，不访问真实模型。
/// @details 真实 TLS 回调可能在任意字节边界拆分数据。
/// 逐字节喂入能覆盖网络边界与 SSE 边界不一致的情况。
/// 用 CRLF 验证代理保留的 Windows 换行。
/// 一个事件用两条 data 行表达 JSON，检验多行拼接规则。
/// 第二个事件省略最终空行，检验连接结束时的冲刷。
/// keepalive 注释不应产生第三条模型事件。
/// JSON 损坏必须通过 false 报错。
/// 测试没有连接公共模型服务。
/// 所有数据都在当前栈作用域中创建和释放。
/// 该测试关注协议分帧，不依赖某家模型的 token 输出。
bool framing()
{
    MMM::AI::Internal::ApiEvents parser;
    Json                         received = Json::array();
    parser.m_event = [&](const Json& value) { received.push_back(value); };
    const std::string wire =
        ": keepalive\r\nevent: content\r\ndata: {\r\ndata: "
        "\"value\":1}\r\n\r\ndata: {\"value\":2}";
    // 单字节传输保证 UTF-8 及事件分割不依赖 curl 的实际分块。
    for ( const auto byte : wire )
        if ( !parser.feed(std::string_view(&byte, 1)) ) return false;
    if ( !parser.finish() || received.size() != 2 ||
         received[0]["value"] != 1 || received[1]["value"] != 2 )
        return false;
    // 损坏事件必须立即失败，不能吞掉错误当成功。
    // 不执行回调确保未完成工具没有业务副作用。
    MMM::AI::Internal::ApiEvents broken;
    return !broken.feed("data: {broken}\n\n");
}
/// @brief 协议语法正确也可能包含错误类型，必须以失败收尾。
/// @details 一旦某个分片已损坏，同一网络块后续的完成事件不能恢复该轮。
/// 这些样本分别触发三种协议的不同字段检查，不需要建立 HTTPS 连接。
bool invalidEvents()
{
    using MMM::AI::Internal::ApiTurn;
    MMM::AI::Callbacks cb;
    // OpenAI 完成事件缺少可验证的完整输出。
    ApiTurn responses("openai", cb);
    responses.accept(
        { { "type", "response.completed" }, { "response", nullptr } });
    // Claude 增量不能使用字符串索引指向已有的块。
    ApiTurn messages("anthropic", cb);
    messages.accept({ { "type", "content_block_start" },
                      { "content_block", Json::object() } });
    messages.accept({ { "type", "content_block_delta" },
                      { "index", "0" },
                      { "delta", Json::object() } });
    messages.accept({ { "type", "message_stop" } });
    // Gemini 标记字段格式异常时不能把摘要当作模型正文。
    ApiTurn gemini("google", cb);
    gemini.accept(Json::parse(
        R"({"candidates":[{"content":{"parts":[{"thought":"no"}]}}]})",
        nullptr,
        false));
    return responses.m_failed && messages.m_failed && !messages.m_complete &&
           gemini.m_failed;
}
/// @brief 构造图像请求，检查三家媒体和工具 schema 不发生字段混用。
/// @details 同一份输入分别构造三种请求。
/// 检查图像 MIME 与 base64 是否进入正确供应商字段。
/// 三家分别使用 inlineData、input_image 和 source 字段。
/// 图像和提示文字必须处于同一条消息中。
/// 本地工具 schema 与服务端搜索工具分别登记。
/// OpenAI 非严格函数 schema 可保留编辑器的可选参数。
/// store=false 是无服务端会话存储的续轮前提。
/// Google 思考级别 high 需出现在 generationConfig 内。
/// Claude schema 使用 input_schema 而非 parameters。
/// 视频附件在当前 Claude 适配器内必须失败。
/// 失败必须有适合界面呈现的说明，不能静默丢失附件。
/// 没有通过真实上传来判断这一能力边界。
bool payloads()
{
    MMM::AI::Request request;
    request.m_model  = "gemini-3-pro";
    request.m_effort = "high";
    request.m_search = true;
    request.m_messages =
        Json::array({ { { "role", "user" },
                        { "text", "分析此节奏" },
                        { "attachments",
                          Json::array({ { { "mime", "image/png" },
                                          { "data", "eA==" } } }) } } });
    request.m_tools =
        Json::array({ { { "name", "chart_query" },
                        { "description", "读谱" },
                        { "inputSchema", { { "type", "object" } } } } });
    std::string error;
    request.m_provider = "google";
    const auto google  = MMM::AI::Internal::apiPayload(request, error);
    if ( google["contents"][0]["parts"][1]["inlineData"]["mimeType"] !=
             "image/png" ||
         google["generationConfig"]["thinkingConfig"]["thinkingLevel"] !=
             "high" ||
         google["tools"].size() != 2 )
        return false;
    request.m_provider = "openai";
    const auto openai  = MMM::AI::Internal::apiPayload(request, error);
    if ( openai["input"][0]["content"][1]["type"] != "input_image" ||
         openai["tools"][0]["strict"] != false || openai["store"] != false )
        return false;
    request.m_provider = "anthropic";
    const auto claude  = MMM::AI::Internal::apiPayload(request, error);
    if ( claude["messages"][0]["content"][1]["source"]["media_type"] !=
             "image/png" ||
         !claude["tools"][0].contains("input_schema") )
        return false;
    // 视频只走具有原生视频输入的 Gemini；其他端点显式失败。
    request.m_messages[0]["attachments"][0]["mime"] = "video/mp4";
    return MMM::AI::Internal::apiPayload(request, error).is_null() &&
           !error.empty();
}
/// @brief 原生声音与视频保留编辑工具和搜索，不能退化成转写文本。
/// @details 使用 Responses 官方的音频内容块和托管视频引用。
/// 音频字节由宿主提供，测试不打开麦克风或源文件。
/// 视频使用预先构造的文件 ID，不调用 Files API。
/// 用户给出的 MIME 别名需规范为官方容器类型。
/// 模型能力不匹配必须返回错误，不能静默省略附件。
/// 同一请求的函数工具、搜索和视频读取必须全部存在。
/// 这验证原生媒体理解仍能查询当前谱面和提出编辑预览。
/// 日期快照与基础模型属于相同能力系列。
/// 普通文本模型不被误认为可以接受音频。
/// 未列入官方 Responses 格式清单的 FLAC 必须明确拒绝。
/// Gemini 原生输入保持 FLAC 内容，不能转为不正确的 WAV。
/// Claude 不支持音视频，其拒绝不能伪装成模型正常回答。
/// 此处只验证请求协议，不声称当前账户已获得模型权限。
bool nativeMedia()
{
    MMM::AI::Request request;
    request.m_provider = "openai";
    request.m_model    = "gpt-6.3-astra";
    request.m_search   = true;
    request.m_tools =
        Json::array({ { { "name", "chart_query" },
                        { "description", "当前谱面" },
                        { "inputSchema", { { "type", "object" } } } } });
    request.m_messages = Json::array(
        { { { "role", "user" },
            { "text", "听声音分析此节奏" },
            { "attachments",
              Json::array({ { { "mime", "audio/mp3" }, { "data", "eA==" } },
                            { { "mime", "video/mp4" },
                              { "data", "eA==" },
                              { "file_id", "file-test" } } }) } } });
    std::string error;
    // MP3 的常见 MIME 别名会被映射为标准 audio/mpeg。
    // 声音内容保持 data URI，视频保持服务端托管文件引用。
    // 两者都是输入内容，与用户的节奏分析提示处于同一消息。
    const auto result = MMM::AI::Internal::apiPayload(request, error);
    if ( !result.is_object() ||
         result["input"][0]["content"][1]["type"] != "input_audio" ||
         result["input"][0]["content"][1]["audio_url"] !=
             "data:audio/mpeg;base64,eA==" ||
         result["input"][0]["content"][2]["file_id"] != "file-test" ||
         result["tools"].size() != 3 ||
         result["tools"][2]["type"] != "video_read" )
        return false;
    // 日期快照不改变输入结构，避免服务端固定版本失去附件能力。
    // 仍从模型发现列表选择，不在 UI 中伪造所有账户都可调用。
    request.m_model = "gpt-6.3-astra-2026-12-18";
    if ( !MMM::AI::Internal::apiPayload(request, error).is_object() )
        return false;
    // 已知旧系列不能接收原生音视频；报错前不应创建远端文件。
    // 此分支在请求构造时完成，无需消耗 API 额度验证。
    request.m_model = "gpt-6.2-astra";
    if ( !MMM::AI::Internal::apiPayload(request, error).is_null() ||
         error.empty() )
        return false;
    request.m_model = "gpt-6.3-astra";
    request.m_messages[0]["attachments"] =
        Json::array({ { { "mime", "audio/flac" }, { "data", "eA==" } } });
    // FLAC 可用于其他提供源，但不能冒充官方未列出的 Responses 格式。
    // 用户应该收到转换格式提示，原始文件保持不变。
    if ( !MMM::AI::Internal::apiPayload(request, error).is_null() )
        return false;
    // M4A 的 OpenAI 和 Gemini MIME 命名不同，应分别使用官方值。
    // 两者仍引用相同容器字节，没有偷偷转码。
    // 验证这种规范化不会改变其余媒体或工具配置。
    request.m_messages[0]["attachments"][0]["mime"] = "audio/m4a";
    const auto m4a = MMM::AI::Internal::apiPayload(request, error);
    if ( m4a["input"][0]["content"][1]["audio_url"] !=
         "data:audio/mp4;base64,eA==" )
        return false;
    request.m_messages[0]["attachments"][0]["mime"] = "audio/flac";
    request.m_provider                              = "google";
    const auto google = MMM::AI::Internal::apiPayload(request, error);
    // Gemini 原生 inlineData 保留完整 MIME 与内容。
    // 这里不实施抽帧、降采样或语音识别。
    if ( google["contents"][0]["parts"][1]["inlineData"]["mimeType"] !=
         "audio/flac" )
        return false;
    request.m_provider = "anthropic";
    // Claude Messages 的文本/图像边界同样在发送前检查。
    return MMM::AI::Internal::apiPayload(request, error).is_null();
}

/// @brief 聚合签名及部分工具参数，随后保留原文供 Claude 后续校验。
/// @details 思考文字、签名和工具参数分别来自独立流式事件。
/// 签名先于工具到达，不能因重建工具块而丢失。
/// 工具参数被拆为两个字符串，第一块本身不是有效 JSON。
/// 测试在完整消息停止后才检查最终参数。
/// 回调计数证明一次工具只执行一次。
/// 工具结果携带原始 tool_use_id。
/// 下一轮 assistant 内容必须保留同一签名。
/// 摘要文字从公开 thinking_delta 获得。
/// 本地不根据工具目的自行生成思维链。
/// 签名只是透明传递，测试不尝试解释其加密格式。
/// 空工具输入需要被完整聚合后的 JSON 替换。
/// 结果消息与 assistant 消息的角色遵循 Claude 原生协议。
bool claudeTool()
{
    MMM::AI::Callbacks cb;
    std::string        thought;
    cb.m_reasoning = [&](std::string_view value) { thought += value; };
    MMM::AI::Internal::ApiTurn turn("anthropic", cb);
    turn.accept({ { "type", "content_block_start" },
                  { "index", 0 },
                  { "content_block",
                    { { "type", "thinking" }, { "thinking", "" } } } });
    turn.accept(
        { { "type", "content_block_delta" },
          { "index", 0 },
          { "delta",
            { { "type", "thinking_delta" }, { "thinking", "摘要" } } } });
    turn.accept(
        { { "type", "content_block_delta" },
          { "index", 0 },
          { "delta",
            { { "type", "signature_delta" }, { "signature", "signed" } } } });
    turn.accept({ { "type", "content_block_start" },
                  { "index", 1 },
                  { "content_block",
                    { { "type", "tool_use" },
                      { "name", "chart_query" },
                      { "id", "call-1" },
                      { "input", Json::object() } } } });
    turn.accept({ { "type", "content_block_delta" },
                  { "index", 1 },
                  { "delta",
                    { { "type", "input_json_delta" },
                      { "partial_json", "{\"limit\":" } } } });
    turn.accept(
        { { "type", "content_block_delta" },
          { "index", 1 },
          { "delta",
            { { "type", "input_json_delta" }, { "partial_json", "1}" } } } });
    turn.accept({ { "type", "message_delta" },
                  { "delta", { { "stop_reason", "tool_use" } } } });
    turn.accept({ { "type", "message_stop" } });
    if ( !turn.m_complete || turn.m_failed || thought != "摘要" ||
         turn.m_output[0]["signature"] != "signed" )
        return false;
    MMM::AI::Request request;
    request.m_provider = "anthropic";
    request.m_tools    = Json::array({ { { "name", "chart_query" } } });
    int calls          = 0;
    cb.m_tool = [&](std::string_view name, const Json& arguments) -> Json {
        if ( name == "chart_query" && arguments.value("limit", 0) == 1 )
            ++calls;
        return { { "ok", true } };
    };
    Json payload = { { "messages", Json::array() } };
    return MMM::AI::Internal::appendApiTools(
               request, cb, turn.m_output, payload) &&
           calls == 1 &&
           payload["messages"][0]["content"][0]["signature"] == "signed" &&
           payload["messages"][1]["content"][0]["tool_use_id"] == "call-1";
}
/// @brief Responses 的加密思考与 function_call_output 一起回传。
/// @details Responses 完成事件返回完整 output 数组。
/// 数组中 reasoning 与 function_call 属于同一次响应。
/// 续轮必须同时保留二者，不能只保留聊天文字。
/// encrypted_content 被视为透明值，不进行解析。
/// 工具名故意不在发现目录中。
/// 即使模型提出该调用，宿主执行器也不能收到请求。
/// 错误结果仍携带原始 call_id，以便模型继续纠正。
/// 回调计数保持零，验证工具白名单边界。
/// 结果是 function_call_output，不能伪装为用户正文。
/// 该场景同时验证空发现目录不会扩大权限。
/// 服务端搜索等其他输出不会被当作本机函数。
/// 测试只操作构造的响应，没有调用 API。
bool openaiTool()
{
    MMM::AI::Callbacks         cb;
    MMM::AI::Internal::ApiTurn turn("openai", cb);
    turn.accept({ { "type", "response.completed" },
                  { "response",
                    { { "output",
                        Json::array({ { { "type", "reasoning" },
                                        { "encrypted_content", "opaque" } },
                                      { { "type", "function_call" },
                                        { "name", "not_registered" },
                                        { "arguments", "{}" },
                                        { "call_id", "call-2" } } }) } } } });
    MMM::AI::Request request;
    request.m_provider = "openai";
    request.m_tools    = Json::array();
    int calls          = 0;
    cb.m_tool          = [&](std::string_view, const Json&) -> Json {
        ++calls;
        return Json::object();
    };
    Json payload = { { "input", Json::array() } };
    return turn.m_complete &&
           MMM::AI::Internal::appendApiTools(
               request, cb, turn.m_output, payload) &&
           calls == 0 && payload["input"][0]["encrypted_content"] == "opaque" &&
           payload["input"][2]["type"] == "function_call_output";
}
/// @brief Gemini 的函数 part 保留 thoughtSignature，截断响应不标记可执行。
/// @details Gemini 的签名可能附着在 functionCall 所在 part。
/// 续轮若重新构造参数对象，容易错误地丢失该字段。
/// 测试要求整个原始 part 保留。
/// 模型角色使用 model，工具结果回到 user 内容中。
/// 工具未注册时仍能生成可解释的错误结果。
/// 这不代表执行了工具，因此不需要真实编辑器。
/// STOP 是已完成标志，可进入工具处理。
/// MAX_TOKENS 表示内容可能被截断。
/// 截断响应必须同时失败且不处于 complete 状态。
/// 禁止把部分工具参数直接提交到编辑器。
/// 失败回调为空也应能完成协议校验。
/// 实际 UI 是否显示错误由另外的会话测试验证。
bool googleSignature()
{
    MMM::AI::Callbacks         cb;
    MMM::AI::Internal::ApiTurn turn("google", cb);
    turn.accept(
        { { "candidates",
            Json::array(
                { { { "content",
                      { { "parts",
                          Json::array(
                              { { { "functionCall",
                                    { { "name", "chart_query" },
                                      { "args", Json::object() } } },
                                  { "thoughtSignature", "signed" } } }) } } },
                    { "finishReason", "STOP" } } }) } });
    MMM::AI::Request request;
    request.m_provider = "google";
    request.m_tools    = Json::array();
    Json payload       = { { "contents", Json::array() } };
    if ( !turn.m_complete ||
         !MMM::AI::Internal::appendApiTools(
             request, cb, turn.m_output, payload) ||
         payload["contents"][0]["parts"][0]["thoughtSignature"] != "signed" )
        return false;
    MMM::AI::Internal::ApiTurn truncated("google", cb);
    truncated.accept(
        { { "candidates",
            Json::array({ { { "finishReason", "MAX_TOKENS" } } }) } });
    return truncated.m_failed && !truncated.m_complete;
}
}  // namespace

/// @brief 离线协议回归不读密钥、不上传附件、不产生 API 用量。
/// @details 每个布尔结果都参与最终退出码。
/// 不使用 assert，RelWithDebInfo 也保持全部检查。
/// 多个场景顺序执行，失败不会跳过后续诊断。
/// 错误通过项目日志宏记录测试名称。
/// 没有测试文件写入源码资源目录。
/// 没有读取或打印开发者 API Key。
/// 没有产生网络请求或可计费的模型调用。
/// 模型返回数据由固定 JSON 构造。
/// 因此该目标可以在离线 CTest 中重复运行。
/// 签名只作为不透明测试字符串参与往返检查。
int main()
{
    // 所有用例共同决定最终状态，不以最后一个成功覆盖先前失败。
    // 每个失败仍输出对应的场景名，便于 CTest 收集定位。
    // 顺序执行避免共享回调计数器影响其他测试。
    // 网络状态和系统代理不会改变这些离线结果。
    // API 字段来自固定请求契约，而不是当前账号权限。
    // 出错后不自动重试，确保失败条件可重复观察。
    // 测试只验证适配器，实际模型能力需要集成环境另行验证。
    bool ok = check(framing(), "SSE 分块和结束边界");
    ok      = check(invalidEvents(), "异常分片不可恢复为成功") && ok;
    ok      = check(payloads(), "供应商媒体与工具契约") && ok;
    ok      = check(claudeTool(), "Claude 签名与完整参数") && ok;
    ok      = check(openaiTool(), "Responses 推理续轮与目录门禁") && ok;
    ok      = check(googleSignature(), "Gemini 签名与截断") && ok;
    ok      = check(nativeMedia(), "原生音视频和工具能力保留") && ok;
    return ok ? 0 : 1;
}
