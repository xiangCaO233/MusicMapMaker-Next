/// @file AiSubscriptionTest.cpp
/// 测试从生产函数读取参数，模型设置不依赖数组固定索引。
/// 参数测试不启动进程，认证与外部CLI版本不影响断言。
/// 非法响应的负向断言必须与成功响应独立检查。
/// @brief 检查订阅协议与编辑器权限之间的关键边界。
/// @details 测试只使用本文件创建的合成事件，不读取官方登录状态。
/// 不需要本机安装 Codex，也不会启动任何网络请求。
/// 输入、隔离确认与展示字段分别验证，失败应能定位具体契约。
/// 原生音频门禁先检查账户，再检查精确模型的能力声明。
/// 模型能力缺失不会被图片的历史兼容默认规则放宽。
/// 订阅凭据来源的检查不允许通过失败后自动换供应商重试。
/// 不通过 stdout 输出历史内容，使用项目日志报告断言名称。
#include "../src/ai/SubscriptionProtocol.h"
#include "log/colorful-log.h"
#include "network/ai/Provider.h"
#include <algorithm>
#include <iterator>
#include <nlohmann/json.hpp>
#include <string>

namespace
{
/// @brief 不依赖 NDEBUG 的断言入口，失败通过项目日志报告。
/// @param ok 实际协议输出是否满足约束。
/// @param label 只含场景名，不记录用户消息或附件内容。
int check(bool ok, const char* label)
{
    if ( !ok ) XERROR("AiSubscriptionTest: {}", label);
    return ok ? 0 : 1;
}
}  // namespace

/// @brief 只使用合成协议验证隔离、输入完整性和可见推理边界。
/// @details 不启动官方 CLI，不读凭据，不发送付费推理请求。
/// 所有场景使用内存 JSON，失败不会改写用户的模型配置。
/// @return 任一关键协议边界失败时返回非零。
/// 测试用的工具只声明查询，没有提交或文件写入能力。
/// 初始化输出中的私有占位文本必须完全缺失。
/// 隔离检查同时覆盖旧版、错误类型和明确拒绝。
/// 图片数据不依赖 PNG 解码，只验证传输时没有落盘路径。
/// 视频检查应拒绝整次输入，避免部分上下文继续发送。
/// 摘要和正文回调分别累计，用于检测通道串线。
/// 原始推理事件只用于负向断言，不会进入任何输出字符串。
/// 用量来自合成数值，不依赖模型或账户限额。
/// 终态覆盖传输停止条件，避免模型结束后继续等待。
int main()
{
    using namespace MMM::AI;
    using Json   = nlohmann::json;
    int     fail = 0;
    Request request;
    request.m_provider    = "codex";
    request.m_instruction = "private-focused-chart-and-user-constraints";
    request.m_tools =
        Json::array({ { { "name", "chart_query" },
                        { "description", "query" },
                        { "inputSchema", { { "type", "object" } } } } });
    request.m_messages = Json::array(
        { { { "role", "user" }, { "text", "private-chart-data" } } });
    // 允许的领域工具由宿主传入，测试不依赖全局注册表。
    // 会话参数若混入历史，即使后续拒绝也已经泄漏内容。
    // 因此同时检查显式隔离位和序列化结果中缺少证据。
    // 初始化会话不携带任何谱面证据，旧版 CLI 可在此处被拒绝。
    const auto thread = subscriptionThread(request);
    fail +=
        check(thread.at("isolatedDynamicTools") == true, "request isolation");
    fail += check(thread.at("ephemeral") == true, "ephemeral session");
    fail +=
        check(thread.at("environments").empty(), "no execution environments");
    fail += check(thread.dump().find("private-chart-data") == std::string::npos,
                  "no evidence before handshake");
    fail += check(thread.at("dynamicTools").size() == 1, "only supplied tools");
    // 指令可能含焦点谱面和用户约束，不能在工具隔离确认前发给服务。
    // 不能仅检查聊天历史，因为上下文也可从 developerInstructions 泄漏。
    fail +=
        check(thread.dump().find(request.m_instruction) == std::string::npos,
              "no private instructions before handshake");
    // CLI 对未知字段可能直接忽略，不能用响应成功替代确认。
    // 字符串值说明协议形状不符，应保守停止。
    // 假值代表服务明确拒绝隔离，不尝试降级重发。
    // 成功响应本身不能代替隔离确认，字符串 true 也必须拒绝。
    fail += check(!subscriptionIsolated({ { "thread", { { "id", "x" } } } }),
                  "old CLI rejected");
    fail += check(!subscriptionIsolated({ { "isolatedDynamicTools", "true" } }),
                  "wrong type rejected");
    fail += check(!subscriptionIsolated({ { "isolatedDynamicTools", false } }),
                  "explicit false rejected");
    fail += check(subscriptionIsolated({ { "isolatedDynamicTools", true } }),
                  "isolation acknowledged");
    // Claude 以空原生工具运行，领域意图由宿主二次验证。
    // 所有隔离标志必须传给原始 CLI，不能使用 bare 冒充订阅。
    // 用户历史不应出现在进程命令参数里，即使历史包含引号。
    // 模型字段是独立数组元素，由 SDL 处理系统层参数编码。
    // 模型发现不能用硬编码别名冒充账户实际能力。
    const auto args     = subscriptionClaudeArguments(request);
    const auto argValue = [&](std::string_view key) {
        const auto it = std::ranges::find(args, key);
        return it != args.end() && std::next(it) != args.end()
                   ? *std::next(it)
                   : std::string("missing");
    };
    fail += check(argValue("--tools").empty(), "Claude native tools disabled");
    fail += check(argValue("--mcp-config") == "{\"mcpServers\":{}}",
                  "Claude MCP disabled");
    fail += check(argValue("--setting-sources").empty(),
                  "Claude settings isolated");
    fail += check(std::ranges::find(args, "--safe-mode") != args.end(),
                  "Claude safe mode required");
    fail += check(std::ranges::find(args, "--bare") == args.end(),
                  "Claude subscription retains auth");
    fail += check(std::ranges::find(args, "private-chart-data") == args.end(),
                  "no chat in argv");
    // 订阅入口只认可官方报告的有效订阅认证方式。
    // 拒绝 API Key，防止用户以为在用订阅却产生 API 账单。
    fail +=
        check(subscriptionChatGpt({ { "account", { { "type", "chatgpt" } } } }),
              "ChatGPT account");
    fail +=
        check(!subscriptionChatGpt({ { "account", { { "type", "apiKey" } } } }),
              "API account rejected");
    // API 身份必须明确拒绝，即使账户记录其余字段正常。
    // 缺失身份同样拒绝，不能利用缓存模型列表绕过认证检查。
    fail += check(!subscriptionChatGpt({ { "account", nullptr } }),
                  "missing account rejected");
    // Claude 当前认证方法与是否已登录需要同时成立。
    // 这区分有效订阅和同时配置了 API Key 的官方客户端。
    // 不以 OAuth 相关字段的存在推测最终计费来源。
    fail += check(subscriptionClaudeAuthenticated(
                      { { "loggedIn", true }, { "authMethod", "claude.ai" } }),
                  "Claude subscription account");
    fail += check(!subscriptionClaudeAuthenticated(
                      { { "loggedIn", true }, { "authMethod", "api_key" } }),
                  "Claude API account rejected");
    fail +=
        check(!subscriptionClaudeAuthenticated(
                  { { "loggedIn", true }, { "authMethod", "api_key_helper" } }),
              "Claude helper rejected");
    fail += check(!subscriptionClaudeAuthenticated(
                      { { "loggedIn", false }, { "authMethod", "claude.ai" } }),
                  "Claude signed out");
    // 生产启动参数固定登录策略与提供商，防止全局配置改变计费路径。
    // 每个配置值作为单一 argv 元素传递，不能经 shell 插值。
    // 测试不调用这些命令，因此不会修改本机账号状态。
    const auto codexArgs = subscriptionCodexArguments();
    fail +=
        check(std::ranges::find(codexArgs, "forced_login_method=\"chatgpt\"") !=
                  codexArgs.end(),
              "Codex forced ChatGPT auth");
    fail += check(std::ranges::find(codexArgs, "model_provider=\"openai\"") !=
                      codexArgs.end(),
                  "Codex fixed provider");
    std::string error;
    // 上下文只在 turn 输入中出现一次，内容必须完整保留。
    const auto input = subscriptionInput(request, error);
    fail += check(
        error.empty() && input.size() == 2 &&
            input[0]["text"] == "Editor context: " + request.m_instruction,
        "chat history accepted");
    // 输入失败后需要清空上一轮错误，防止图片用例继承视频失败。
    // 图片输入应保持宿主上下文、聊天正文、媒体三者的顺序。
    // base64 必须按原值传输，不能误当作本机文件名。
    // 不支持的媒体必须使整个输入失败，不能把用户附件静默丢掉。
    request.m_messages[0]["attachments"] =
        Json::array({ { { "mime", "video/mp4" }, { "data", "AAAA" } } });
    fail += check(subscriptionInput(request, error).empty() && !error.empty(),
                  "video explicit error");
    request.m_messages[0]["attachments"][0]["mime"] = "image/png";
    const auto image = subscriptionInput(request, error);
    fail += check(error.empty() && image.size() == 3 &&
                      image[2]["url"] == "data:image/png;base64,AAAA",
                  "in-memory image");
    // 能力只认当前选中模型的显式模态声明，未知或另一型号均拒绝。
    // 音频 URI 必须保留原字节编码，不转成文件名或纯文字提示。
    // 两个模型拥有不同模态，不允许把第一个模型的能力借给第二个。
    // 名称缺失或字段缺失都要走拒绝分支，不能默认音频兼容。
    // 能力检查和输入编码分别断言，防止只改 payload 绕过门禁。
    // 合成媒体内容只检查序列化，不假称音频解码或推理已通过。
    const Json models = {
        { "data",
          Json::array(
              { { { "model", "hearing" },
                  { "inputModalities", Json::array({ "text", "audio" }) } },
                { { "model", "text-only" },
                  { "inputModalities",
                    Json::array({ "text", "image" }) } } }) }
    };
    fail +=
        check(subscriptionAudioModel(models, "hearing"), "audio capable model");
    fail += check(!subscriptionAudioModel(models, "text-only"),
                  "text model refuses audio");
    fail += check(!subscriptionAudioModel(models, "unknown"),
                  "unknown model refuses audio");
    fail +=
        check(!subscriptionAudioModel(
                  { { "data", Json::array({ { { "model", "hearing" } } }) } },
                  "hearing"),
              "missing modalities refuses audio");
    request.m_messages[0]["attachments"][0]["mime"] = "audio/wav";
    fail += check(subscriptionHasAudio(request), "detect audio attachment");
    fail += check(subscriptionInput(request, error).empty() && !error.empty(),
                  "audio gated by model declaration");
    // 只有明确传入已验证的音频能力时，才生成原生 audio 项。
    // 编码后仍保持上下文、聊天正文和媒体的完整顺序。
    // 数据 URI 的 MIME 与 base64 均按原值保留，不出现本机文件路径。
    // 未授权调用在前一断言已经返回错误，不能继续沿用旧成功结果。
    // 图片路径仍由之前的独立用例覆盖，两类媒体不会串线。
    // 本测试不向任何官方模型发送输入或触发计费。
    const auto audio = subscriptionInput(request, error, true);
    fail += check(error.empty() && audio.size() == 3 &&
                      audio[2]["type"] == "audio" &&
                      audio[2]["url"] == "data:audio/wav;base64,AAAA",
                  "native audio payload");
    std::string text, reasoning;
    int         inputTokens = 0, outputTokens = 0;
    Callbacks   callbacks;
    callbacks.m_text      = [&](std::string_view s) { text += s; };
    callbacks.m_reasoning = [&](std::string_view s) { reasoning += s; };
    callbacks.m_usage     = [&](int i, int o) {
        inputTokens  = i;
        outputTokens = o;
    };
    // 同一服务端通知只进入对应输出回调。
    // 原始推理与可见摘要采用不同方法名，保持明确边界。
    // 通知顺序可交错，任何通道都不能覆盖另一通道。
    // 摘要和正文分通道；服务端原始思维链事件不进入界面。
    subscriptionEvent({ { "method", "item/agentMessage/delta" },
                        { "params", { { "delta", "hello" } } } },
                      callbacks);
    subscriptionEvent({ { "method", "item/reasoning/summaryTextDelta" },
                        { "params", { { "delta", "summary" } } } },
                      callbacks);
    subscriptionEvent({ { "method", "item/reasoning/textDelta" },
                        { "params", { { "delta", "private reasoning" } } } },
                      callbacks);
    fail += check(text == "hello" && reasoning == "summary",
                  "reasoning summary only");
    // 较早的客户端可能只报告 total，此时仍应显示实际的用量。
    // 故意不注册容量回调，验证仅采集用量的调用者也能安全消费通知。
    subscriptionEvent({ { "method", "thread/tokenUsage/updated" },
                        { "params",
                          { { "tokenUsage",
                              { { "total",
                                  { { "inputTokens", 120 },
                                    { "outputTokens", 8 } } } } } } } },
                      callbacks);
    fail += check(inputTokens == 120 && outputTokens == 8, "token usage");
    // 使用两组不同计量值，确保复用工具历史后不会把累计消耗误作占用。
    // 容量取当前会话声明，不能从固定模型名猜测。
    int capacity       = 0;
    callbacks.m_window = [&](int n) { capacity = n; };
    Json usage = { { "total", { { "inputTokens", 1000 } } },
                   { "last", { { "inputTokens", 80 }, { "outputTokens", 4 } } },
                   { "modelContextWindow", 4096 } };
    subscriptionEvent({ { "method", "thread/tokenUsage/updated" },
                        { "params", { { "tokenUsage", usage } } } },
                      callbacks);
    fail += check(inputTokens == 80 && outputTokens == 4 && capacity == 4096,
                  "current context window");
    fail += check(!subscriptionEvent({ { "method", "item/agentMessage/delta" },
                                       { "params", nullptr } },
                                     callbacks),
                  "malformed notification");
    // 缺失 params 或 null 值表示坏通知，不能访问对象字段。
    // 非终态坏通知不应让任务提前结束。
    // 完成事件不要求带正文，它只改变协议生命周期。
    // 正常完成、取消与失败都用同一个终态事件结束读取。
    fail += check(
        subscriptionEvent(
            { { "method", "turn/completed" },
              { "params", { { "turn", { { "status", "completed" } } } } } },
            callbacks),
        "completion");
    return fail ? 1 : 0;
}
