/// @file Subscription.cpp
/// @brief Codex 官方 App Server 的订阅适配和来源分派。
/// 模型目录与聊天共用同一握手，实现只暴露请求所需的方法。
/// 本文件不实现 WebSocket 或 MCP 服务，不开放任何监听端口。
/// 管道消息与领域 JSON 之间的格式转换由独立协议辅助器处理。
/// 通用进程类处理系统 I/O，当前类只决定协议状态转换。
/// 不同订阅源各有实现，某一来源的协议失败不影响其它来源。
/// 请求 ID 只在专用连接中匹配，不跨会话缓存响应。
/// 服务器通知可以穿插，但工具请求只有在推理阶段才会被处理。
/// 未识别的服务器请求返回协议错误，避免依赖隐式批准。
/// 主线程提供的回调包含当前编辑器授权，不直接暴露 SessionContext。
/// 只读展览与本机编辑的差异继续由宿主领域接口判断。
/// 模型发现采用账户返回结果，未知上下文上限保持零。
/// 搜索和转写在能力不足时直接报告，不回退其它计费来源。
/// 错误文本不包含原始服务器返回的认证信息或本机路径。
/// 取消作用于当前临时实例，不查找或终止系统其它进程。
/// 每次请求重新协商隔离能力，避免升级或切换 CLI 后沿用旧状态。
/// 计费模型选择和用量展示以服务端提供的数据为准。
/// 生成结束时保留已经输出的内容，由 UI 决定如何标记完成。
/// @file Subscription.cpp
/// @brief 将订阅客户端的协议生命周期限制在单次后台请求内。
/// @details 模型发现、会话创建和推理分别使用不同协议阶段。
/// 发现阶段不会发送消息，也不打开项目执行环境。
/// 创建阶段仅提交静态约束及领域工具的参数定义。
/// 推理阶段必须以前一阶段的隔离确认作为前置条件。
/// 服务器未知请求统一拒绝，不能形成宿主命令执行入口。
/// 工具结果使用 JSON 文本回送，业务校验仍在编辑器服务里。
/// 进程 I/O 在单一线程串行访问，句柄不跨线程共享。
/// UI 通过 stop_token 请求取消，后台负责终止与等待。
/// 连接截止时间仅保护后台协议，不能推迟本地编辑反馈。
/// 请求结束后不复用服务端会话，不持久化聊天内容。
/// 所有凭据与订阅额度继续由官方客户端管理。
#include "SubscriptionProcess.h"
#include "SubscriptionProtocol.h"
#include "network/ai/Provider.h"
#include <chrono>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace MMM::AI
{
using Json = nlohmann::json;
/// @brief 未修改 Claude Code 的订阅适配，定义位于独立协议实现。
void runClaudeSubscription(const Request&, const Callbacks&, std::stop_token);
namespace
{
/// @brief 读取协议字符串，错误类型按空值处理。
/// @param object 从协议行解析出的 JSON 对象。
/// @param name 当前需要的可选字符串键。
/// @return 缺失或类型不符时为空，调用者决定是否失败。
/// 不对字符串之外的 JSON 值做隐式格式化。
std::string textField(const Json& object, const char* name)
{
    const auto it = object.find(name);
    return it != object.end() && it->is_string() ? it->get<std::string>() : "";
}

/// @brief 同步等待某个 RPC 响应，拒绝处理初始化阶段的执行请求。
/// @details 此函数仅等待模型发现与会话创建，不能执行编辑器工具。
/// @param id 本连接内的请求身份，不接受不相关响应作为结果。
/// @param method 初始化或发现方法，不能由聊天文本指定。
/// @param params 已编码的请求参数。
/// @param stop 后台请求取消令牌。
/// @param callbacks 仅用于报告可呈现错误。
/// @return 对应请求的 result，失败或超时为 null。
/// 通知可以穿插在响应前，匹配响应时保留 ID 类型。
/// 握手阶段不会调用编辑器工具，不存在提前写谱的路径。
/// 每个阶段重新计算截止时间，模型发现分页不会共享过期时间。
/// 服务器请求统一返回未知方法，避免等待隐式授权。
Json rpc(SubscriptionProcess& process, int id, std::string_view method,
         const Json& params, std::stop_token stop, const Callbacks& callbacks)
{
    if ( !process.send(
             { { "id", id }, { "method", method }, { "params", params } }) )
        return nullptr;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    // 所有流通知都在此工作线程消费，不从回调保留局部 JSON 引用。
    // 终态返回后，进程析构确保管道不会继续向过期 UI 推送。
    while ( !stop.stop_requested() ) {
        const auto value = process.receive(stop, deadline);
        if ( !value.is_object() ) return nullptr;
        const auto responseId = value.find("id");
        if ( responseId != value.end() && *responseId == id &&
             !value.contains("method") ) {
            if ( value.contains("error") ) {
                // 只展示通用错误，避免 CLI 返回内容带出本机路径或凭据。
                if ( callbacks.m_error )
                    callbacks.m_error(
                        "Codex 拒绝请求，请检查 CLI 版本、登录和所选模型");
                return nullptr;
            }
            const auto result = value.find("result");
            return result == value.end() ? Json(nullptr) : *result;
        }
        // 初始化期间不应产生执行请求，遇到时拒绝而不自动批准。
        if ( responseId != value.end() && value.contains("method") )
            // 每条协议消息必须完整写入后才能等待对应响应。
            if ( !process.send(
                     { { "id", *responseId },
                       { "error",
                         { { "code", -32601 },
                           { "message", "Unsupported request" } } } }) )
                return nullptr;
    }
    return nullptr;
}
}  // namespace

/// @brief 经官方 App Server 管道使用已经登录的本机 Codex。
/// @details 每次任务拥有独立临时会话；认证文件始终由官方 CLI 管理。
/// 此函数在工作线程执行，所有 UI 状态由宿主回调转交。
/// @param request 独占的请求快照，消息在隔离确认前不会发出。
/// @param callbacks 宿主提供的增量输出与领域工具入口。
/// @param stop 用户取消或窗口关闭时触发的停止令牌。
/// @warning 后台工作线程函数，不可从每帧渲染函数直接调用。
/// 初始化和模型发现不进行文本推理，不产生编辑器变更。
/// 模型列表逐页读取，达到分页上限后停止。
/// 不支持的订阅能力明确失败，避免表现为模型忽略用户选择。
/// 原生工具执行严格由宿主回调控制，模型没有磁盘写入通道。
/// 用户确认写入属于宿主 UI，不通过 CLI 的权限请求批准。
/// 流结束后 RAII 回收进程与管道，不将线程身份持久化。
void runSubscription(const Request& request, const Callbacks& callbacks,
                     std::stop_token stop)
{
    const auto fail = [&](std::string_view message) {
        if ( callbacks.m_error ) callbacks.m_error(message);
    };
    // 已取消的排队请求不创建子进程，减少退出时无意义启动。
    // 此检查在启动前完成；启动后由 receive 的同线程循环复核。
    if ( stop.stop_requested() ) return;
    // 订阅类型与 API 类型分开，不能将 token 或 Key 透传到其它来源。
    // 当前适配器只承诺 Codex 的隔离协议，未知类型明确返回。
    // 增加来源必须先实现等价的工具和配置隔离。
    if ( request.m_provider == "claude" ) {
        runClaudeSubscription(request, callbacks, stop);
        return;
    }
    if ( request.m_provider != "codex" ) {
        fail("此订阅来源尚无隔离的编辑器接入；请使用对应 API Key 来源");
        return;
    }
    if ( request.m_operation == Operation::Transcribe ) {
        fail("Codex 订阅不提供录音转文字，请选择语音 API 来源");
        return;
    }
    if ( request.m_operation == Operation::Login ) {
        fail("请在官方 Codex CLI 完成登录，再在 MMM 获取模型列表");
        return;
    }
    // 隔离动态工具模式不提供内置搜索；明确报告能力而不静默忽略。
    if ( request.m_operation == Operation::Chat && request.m_search ) {
        fail("隔离的 Codex 订阅暂不提供联网搜索，请选择支持搜索的 API 来源");
        return;
    }
    SubscriptionProcess process(stop);
    // 未找到可执行文件与启动失败采用相同提示，用户可修复官方安装。
    // 不能自动换用其它订阅源，以免用错账户或产生额外费用。
    if ( !process.start(subscriptionCodexArguments()) ) {
        fail("无法启动 Codex CLI，请先安装并登录官方客户端");
        return;
    }
    const auto init = rpc(
        process,
        1,
        "initialize",
        { { "clientInfo", { { "name", "mmm_editor" }, { "version", "1" } } },
          { "capabilities", { { "experimentalApi", true } } } },
        stop,
        callbacks);
    if ( !init.is_object() ) {
        if ( !stop.stop_requested() ) fail("Codex 初始化失败或超时");
        return;
    }
    if ( !process.send(
             { { "method", "initialized" }, { "params", Json::object() } }) )
        return;
    // 模型发现不创建会话，也不发送项目或用户聊天内容。
    // 订阅来源绝不接受 API Key 模式，账户信息只检查类型，不记录身份资料。
    // 固定登录策略与后续线程的 openai 来源一起防止意外切到 API 计费。
    const auto account = rpc(process,
                             40,
                             "account/read",
                             { { "refreshToken", false } },
                             stop,
                             callbacks);
    if ( !subscriptionChatGpt(account) ) {
        fail(
            "Codex 订阅必须先使用 ChatGPT 登录，当前 API Key "
            "或未登录状态不能使用此来源");
        return;
    }
    // 仅当结构化附件含音频时做额外发现，不增加纯文本对话的网络轮次。
    // 模态声明只属于当前账户当前模型，不从另一来源继承缓存。
    // 未找到模型也按不支持处理，避免静默切换模型发送私人录音。
    const bool wantsAudio   = subscriptionHasAudio(request);
    bool       audioEnabled = false;
    if ( request.m_operation == Operation::Models || wantsAudio ) {
        // 模型列表分页来自账户实际能力，不硬编码订阅型号或额度。
        // 游标完全来自当前 CLI 响应，不访问其它应用保存的会话。
        // 重复游标在下方结束，防止服务异常造成无限发现循环。
        Json cursor = nullptr;
        for ( int page = 0; page < 32 && !stop.stop_requested(); ++page ) {
            const auto result = rpc(process,
                                    2 + page,
                                    "model/list",
                                    { { "limit", 100 }, { "cursor", cursor } },
                                    stop,
                                    callbacks);
            if ( !result.is_object() ) return;
            const auto data = result.find("data");
            if ( data != result.end() && data->is_array() )
                for ( const auto& model : *data ) {
                    if ( !model.is_object() ) continue;
                    const auto name = textField(model, "model");
                    if ( request.m_operation == Operation::Models &&
                         !name.empty() && callbacks.m_model )
                        callbacks.m_model(name, 0);
                }
            // 音频仅依据本轮账户实际目录声明启用，不沿用其它模型的能力。
            audioEnabled =
                audioEnabled || subscriptionAudioModel(result, request.m_model);
            const auto next = result.find("nextCursor");
            if ( next == result.end() || next->is_null() || *next == cursor )
                break;
            cursor = *next;
        }
        return;
    }
    if ( request.m_operation == Operation::Models ) return;
    // 发现失败与模态未知都发生在用户输入发送前。
    // 视频仍没有协议支持，后续输入编码器会独立拒绝。
    if ( wantsAudio && !audioEnabled ) {
        fail("所选 Codex 模型未声明音频能力，请选择支持原生音频的模型");
        return;
    }
    std::string inputError;
    const auto  input = subscriptionInput(request, inputError, audioEnabled);
    if ( !inputError.empty() ) {
        fail(inputError);
        return;
    }
    // 创建请求只含工具 schema 和宿主约束，不含谱面证据。
    const auto thread = rpc(process,
                            50,
                            "thread/start",
                            subscriptionThread(request),
                            stop,
                            callbacks);
    // 旧 CLI 即使接受未知字段，也不得收到用户内容。
    if ( !subscriptionIsolated(thread) ) {
        fail(
            "Codex 未确认工具隔离，请升级支持 isolatedDynamicTools 的官方 CLI");
        return;
    }
    // 输入音频的能力属于已选精确模型，服务端换成其他模型必须重新授权。
    // 不在后台自动选择更昂贵或不具备同等模态能力的候选。
    if ( wantsAudio && textField(thread, "model") != request.m_model ) {
        fail("Codex 返回了不同模型，已停止发送音频，请重新选择支持音频的模型");
        return;
    }
    // thread/start 的结果必须同时具有隔离确认和有效线程身份。
    // 缺少线程标识时不能把请求发到其他已经打开的会话。
    const auto t = thread.find("thread");
    if ( t == thread.end() || !t->is_object() ) {
        fail("Codex 会话响应无效");
        return;
    }
    const auto threadId = textField(*t, "id");
    if ( threadId.empty() ) {
        fail("Codex 未返回会话标识");
        return;
    }
    // 隔离确认与线程身份均通过后，才构造首次用户输入。
    Json turn = { { "threadId", threadId },
                  { "input", input },
                  { "summary", "auto" } };
    if ( !request.m_effort.empty() && request.m_effort != "default" )
        turn["effort"] = request.m_effort;
    if ( !process.send(
             { { "id", 51 }, { "method", "turn/start" }, { "params", turn } }) )
        return;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(20);
    // 所有流通知都在此工作线程消费，不从回调保留局部 JSON 引用。
    // 终态返回后，进程析构确保管道不会继续向过期 UI 推送。
    while ( !stop.stop_requested() ) {
        const auto value = process.receive(stop, deadline);
        if ( !value.is_object() ) {
            if ( !stop.stop_requested() ) fail("Codex 连接中断或响应超时");
            return;
        }
        // 通知没有请求 ID，服务器发起的调用则必须显式答复。
        const auto method = textField(value, "method");
        const auto id     = value.find("id");
        if ( id != value.end() && method == "item/tool/call" ) {
            const auto params = value.find("params");
            if ( params == value.end() || !params->is_object() ) {
                fail("Codex 工具请求无效");
                return;
            }
            const auto name      = textField(*params, "tool");
            const auto arguments = params->find("arguments");
            // 宿主再次按白名单、谱面代次与预览权限检查，CLI 没有直接写入权。
            const auto result  = callbacks.m_tool &&
                                         arguments != params->end() &&
                                         arguments->is_object()
                                     ? callbacks.m_tool(name, *arguments)
                                     : Json{ { "error", "Tool unavailable" } };
            const auto content = Json::array({ Json{
                { "type", "inputText" },
                { "text",
                  result.dump(
                      -1, ' ', false, Json::error_handler_t::replace) } } });
            const Json response{ { "success", !result.contains("error") },
                                 { "contentItems", content } };
            if ( !process.send(Json{ { "id", *id }, { "result", response } }) )
                return;
        } else if ( id != value.end() && !method.empty() ) {
            // 任意非领域工具请求均拒绝，禁止批准命令、文件和外部 MCP。
            if ( !process.send(
                     { { "id", *id },
                       { "error",
                         { { "code", -32601 },
                           { "message",
                             "Only editor tools are available" } } } }) )
                return;
        } else if ( value.contains("error") ) {
            fail("Codex 返回协议错误，请检查模型和 CLI 版本");
            return;
        }
        if ( subscriptionEvent(value, callbacks) ) return;
    }
}
}  // namespace MMM::AI
