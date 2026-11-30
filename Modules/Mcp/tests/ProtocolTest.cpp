#include "mcp/Protocol.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace
{
/// @brief 请求和回包使用真实的序列化对象，测试不会直接调用领域处理器。
using Json = nlohmann::json;

/// @brief 构造标准版本的请求。每次带完整元数据，验证无需连接状态。
/// @param params 不含版本元数据的业务参数，便于为每个测试构造独立请求。
/// @return 带测试 ID 的请求对象，可在断言前修改单个字段。
/// @param method 被测 MCP 方法，从发现、调用和探活三个入口访问协议。
Json request(std::string_view method, Json params = Json::object())
{
    // 元数据位于 params 内，故发送探活也保留参数对象。
    params["_meta"] = {
        { "io.modelcontextprotocol/protocolVersion", "2026-07-28" },
        { "io.modelcontextprotocol/clientCapabilities", Json::object() }
    };
    return { { "jsonrpc", "2.0" },
             { "id", "round-trip" },
             { "method", method },
             { "params", std::move(params) } };
}
}  // namespace

/// @brief 通过实际 JSON 入口验证只读工具发现、结果及错误语义。
/// @details 谱面来源使用计数回调。通过次数判断参数无效时不会访问会话。
int main()
{
    // 计数同时判定非法请求是否绕过校验进入谱面接口。
    int                                reads     = 0;
    bool                               available = true;
    const MMM::Mcp::ChartContextReader readChart =
        [&]() -> std::optional<MMM::Mcp::ChartContext> {
        // 读取器模拟请求时的授权变化，使用真实谱面外部 ID，无需打开用户文件。
        ++reads;
        if ( !available ) return std::nullopt;
        return MMM::Mcp::ChartContext{ "chart-1", "open-3", 42, "测试谱面", 4 };
    };
    // 使用编码后的消息进入公开入口，确保 Unicode 和结构类型经由 JSON 解析。
    // 每次调用都建立新的解析树，同一读取器也不会产生协议会话。
    const auto dispatch = [&](const Json& message) {
        return MMM::Mcp::dispatch(message.dump(), readChart);
    };

    // 工具列表可直接调用，发现能力随后仍返回相同的版本及服务身份。
    const auto tools = dispatch(request("tools/list"));
    // 正常调用的名字取自本次发现结果，以验证目录与分派没有发生漂移。
    // 只有标准结果的 tools 数组用于组装后续调用。
    const auto& definitions = tools["result"]["tools"];
    // 确认目录只有当前实际可执行的一项，后续测试不依赖伪造的列表条目。
    if ( !definitions.is_array() || definitions.size() != 1 ) return 1;
    const auto& tool = definitions[0];
    if ( tools["id"] != "round-trip" || tool["name"] != "chart_context" ||
         tool["inputSchema"]["additionalProperties"] != false ||
         tools["result"].contains("nextCursor") )
        return 1;

    // 客户端可晚些发现能力，服务不应要求先完成连接握手。
    const auto discover = dispatch(request("server/discover"));
    // 发现结果里的协议版本可直接用于后续请求的元数据。
    // 服务端登记了 tools 能力，客户端可据此发出 tools/list。
    if ( discover["result"]["supportedVersions"] !=
             Json::array({ "2026-07-28" }) ||
         !discover["result"]["capabilities"]["tools"].is_object() )
        return 2;

    // 成功时将同一版谱面的字段作为结构化结果，并给旧渲染器可读的文本内容。
    const auto call   = request("tools/call", { { "name", tool["name"] } });
    const auto result = dispatch(call);
    // 协议层的完成结果包着工具结果，客户端可在统一入口处理。
    // 四个读取字段与修订组合应来自同一次快照，而非多个回调结果。
    // 成功结果中的信息来自同一份快照，版本号与会话修订各自独立。
    const auto& context = result["result"]["structuredContent"];
    if ( result["result"]["resultType"] != "complete" ||
         context["chartId"] != "chart-1" || context["generation"] != "open-3" ||
         context["title"] != "测试谱面" || context["playerLaneCount"] != 4 ||
         context["revision"] != 42 || context["schemaVersion"] != 1 ||
         reads != 1 )
        return 3;
    // 文本和结构化内容应该能互相还原，且共用同一份领域 schema。
    // 比较解析后的 JSON，字段顺序不属于领域结果契约。
    const auto serialized =
        result["result"]["content"][0]["text"].get<std::string>();
    if ( Json::parse(serialized, nullptr, false) != context ) return 4;

    // 工具参数错误与 JSON-RPC 错误各自归位，二者都不能触发谱面读取。
    // 发送路径字段模拟客户端试图自行选择快照，即使路径存在也应被拒绝。
    const auto invalidArgs =
        dispatch(request("tools/call",
                         { { "name", "chart_context" },
                           { "arguments", { { "path", "/ignored" } } } }));
    // 用路线中未来的写入类工具名验证未登记能力暂不可执行。
    const auto unknownTool =
        dispatch(request("tools/call", { { "name", "chart_export" } }));
    if ( invalidArgs["result"]["isError"] != true ||
         unknownTool["error"]["code"] != -32602 || reads != 1 )
        return 5;

    // 每次调用独立取快照，读权限被撤回后响应不携带上次的谱面身份。
    // 在同一服务实例上撤回授权，用同样的请求覆盖重新计算可见性。
    available         = false;
    const auto absent = dispatch(call);
    // 客户端可读到失败原因，但服务器不给出任何之前已经返回过的谱面字段。
    if ( absent["result"]["isError"] != true ||
         absent["result"].contains("structuredContent") || reads != 2 )
        return 6;

    // 版本冲突提供协商信息，缺少元数据属于参数错误而非版本不匹配。
    // 只调换协议版本，其余字段均保持合法，避免得到无关的参数错误。
    // 客户端依据 supported 列表决定是否能找到共同版本。
    const auto metaKey      = "io.modelcontextprotocol/protocolVersion";
    auto       wrongVersion = call;
    wrongVersion["params"]["_meta"][metaKey] = "2030-01-01";
    // 版本错误在解析工具名之前产生，能力发现和工具调用遵循同一规则。
    const auto versionError = dispatch(wrongVersion);
    auto       missingMeta  = call;
    // 仅移除 _meta，保留业务参数以覆盖逐请求校验。
    missingMeta["params"].erase("_meta");
    if ( versionError["error"]["code"] != -32022 ||
         versionError["error"]["data"]["supported"] !=
             Json::array({ "2026-07-28" }) ||
         dispatch(missingMeta)["error"]["code"] != -32602 )
        return 7;

    // 单向消息不产生响应。破损输入和批量包络依照协议单独报告。
    auto notification = call;
    // 使用有意义的工具名测试单向消息，避免仅因未知方法没有副作用。
    // 通知保留参数和工具名，唯一区别是它没有可供回传的请求 ID。
    notification.erase("id");
    // 批量消息是无效请求，截断的 JSON 需要单独报告解析失败。
    if ( !dispatch(notification).is_null() ||
         dispatch(Json::array({ call }))["error"]["code"] != -32600 ||
         MMM::Mcp::dispatch("{", readChart)["error"]["code"] != -32700 ||
         reads != 2 )
        return 8;
    // 数字 ID 探活应回显相同类型；探活无需授权读取器。
    auto ping       = request("ping");
    ping["id"]      = 17;
    const auto pong = dispatch(ping);
    // 浮点 ID 虽然可解析为 JSON 数字，但不符合 MCP 请求标识类型。
    ping["id"]           = 1.5;
    const auto invalidId = dispatch(ping);
    if ( pong["id"] != 17 || pong["result"]["resultType"] != "complete" ||
         !invalidId["id"].is_null() || invalidId["error"]["code"] != -32600 ||
         reads != 2 )
        return 9;

    // CTest 以独立进程运行此入口，避免读取器或计数影响其他套件用例。
    // 返回码直接交给 CTest，测试运行不需要启动应用或配置网络权限。
    return 0;
}
