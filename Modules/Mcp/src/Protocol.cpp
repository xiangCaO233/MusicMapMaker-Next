#include "mcp/Protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief 仅实现持有 JSON 完整类型，编辑器快照无需包含序列化定义。
using Json = nlohmann::json;

/// @brief 此核心实现的请求版本，与工具的领域 schema 分开演进。
/// @details 当前流转基于逐请求版本，每个请求可以独立通过另一个连接送达。
constexpr auto PROTOCOL_VERSION = "2026-07-28";
/// @brief 请求级协议版本元数据，供后续传输层校验头部一致性。
constexpr auto VERSION_KEY = "io.modelcontextprotocol/protocolVersion";
/// @brief 客户端在当前请求声明的协议能力。
/// @details 逐请求传递，认证信息另由传输层提供。
constexpr auto CAPABILITIES_KEY = "io.modelcontextprotocol/clientCapabilities";
/// @brief 响应中的服务实现标识，与客户端自报能力无关。
/// @details 供客户端展示和诊断，与领域修订编号无关。
constexpr auto SERVER_KEY = "io.modelcontextprotocol/serverInfo";

/// @brief 非抛出式读取可选字段，缺失与类型错误由调用处结合语义处理。
/// @param object 预期为对象，非对象时等同于找不到字段。
/// @return 借用原字段，缺失时借用不变的空值。
const Json& field(const Json& object, std::string_view name)
{
    // 使用空值作为缺省哨兵，避免为每个空参数构造一份 JSON。
    static const Json missing;
    const auto        found = object.find(name);
    return found == object.end() ? missing : *found;
}

/// @brief 生成带原请求 ID 的 JSON-RPC 错误，可携带标准诊断数据。
/// @param id 来自请求的有效原型，无法关联时传入 null。
/// @param data 仅在有可供客户端处理的补充数据时传入。
/// @return 完整错误包络，避免调用端再次包装错误结果。
Json error(const Json& id, int code, std::string_view message, Json data = {})
{
    Json details = { { "code", code }, { "message", message } };
    // 可选字段缺失保留协议默认，版本错误可携带支持列表供客户端重试。
    if ( !data.is_null() ) details["data"] = std::move(data);
    return { { "jsonrpc", "2.0" },
             { "id", id },
             { "error", std::move(details) } };
}

/// @brief 用协议统一包装成功结果，工具失败也可作为已完成的工具结果返回。
/// @details 结果元数据属于协议包络，不混入谱面 schema。
/// 即使业务失败，只要完成了一次合法工具调用，也有标准结果类型。
/// @param result 方法专属结果对象，函数补充共用字段。
Json complete(const Json& id, Json result)
{
    // 发现、探活和工具调用共享响应元数据，不依赖客户端先请求发现。
    result["resultType"]        = "complete";
    result["_meta"][SERVER_KEY] = { { "name", "MusicMapMaker-Next" },
                                    { "version", "0.1.0" } };
    return { { "jsonrpc", "2.0" },
             { "id", id },
             { "result", std::move(result) } };
}

/// @brief 返回标准文本内容块，供仅消费文本的 MCP 客户端使用。
/// @return 一个含单个文本项的 MCP 内容数组。
/// @param text 应为可交付 UTF-8，调用者在编码标题时负责处理替换字符。
Json textContent(std::string_view text)
{
    return Json::array({ { { "type", "text" }, { "text", text } } });
}

/// @brief 获取一份当前授权谱面快照并输出领域契约。
/// @details 回调在每次成功路由后仅调用一次，多个字段来自同一值快照。
/// @return 领域数据同时以结构化对象和序列化文本交付。
/// 会话切换后新请求只读其当前授权对象，不复用上一份结果。
Json chartContext(const ChartContextReader& readChart)
{
    const auto chart = readChart ? readChart() : std::nullopt;
    // 无谱面或无授权均不可提供身份信息；RPC 已正确到达，故用工具结果报错。
    if ( !chart )
        return { { "isError", true },
                 { "content",
                   textContent(
                       "No chart is available in this request's scope.") } };

    // 身份值由调用方发布，无需从用户任意提交的路径反查工程。
    Json context = { { "schemaVersion", 1 },
                     { "chartId", chart->m_chartId },
                     { "generation", chart->m_generation },
                     { "title", chart->m_title },
                     { "playerLaneCount", chart->m_playerLaneCount } };
    // 领域尚未发布的修订保持缺省。客户端不能把猜测的修订用于后续写入。
    if ( chart->m_revision ) context["revision"] = *chart->m_revision;
    // 文本回退来自同一个结构对象。替换非法 UTF-8，避免旧标题使响应无法交付。
    const auto text =
        context.dump(-1, ' ', false, Json::error_handler_t::replace);
    // 将同一次规范化也用于结构化字段，避免返回两种不同的标题。
    context = Json::parse(text, nullptr, false);
    return { { "content", textContent(text) },
             { "structuredContent", std::move(context) } };
}

/// @brief 同时描述和执行无参数的只读工具，确保发现列表与调用入口一致。
/// @details 当前目录仅含零参数入口。带参数操作应随工具登记相应输入契约。
/// @details 注册表只包含已实现能力，新增的领域命令不会隐式成为 MCP 工具。
struct ReadOnlyTool {
    /// @brief 公开方法名，作为 MCP 客户端登记的工具名。
    std::string_view m_name;
    /// @brief 客户端可展示的功能说明。
    std::string_view m_description;
    /// @brief 使用当前请求范围执行，回调不保留读取器。
    Json (*m_invoke)(const ChartContextReader&);
};

/// @brief 当前可调用工具。带参数的工具接入时在注册项上扩展各自参数契约。
/// @details 工具名是外部 API，修改显示文案不需要更换工具名。
constexpr std::array READ_ONLY_TOOLS{
    ReadOnlyTool{ "chart_context",
                  "Read the current authorized beatmap context.",
                  chartContext },
};

/// @brief 返回可发现的工具定义，顺序由静态表决定。
/// @return 所有注册项的描述；该静态目录不发行游标。
/// @details 工具发现只读取静态定义，不调用快照提供者。
Json listTools()
{
    // 空目录也应序列化成数组，保持客户端解析类型稳定。
    Json tools = Json::array();
    for ( const auto& tool : READ_ONLY_TOOLS ) {
        // schema 与调用端同样要求无参数，编辑器实例由授权范围确定。
        tools.push_back(
            { { "name", tool.m_name },
              { "description", tool.m_description },
              { "inputSchema",
                { { "type", "object" }, { "additionalProperties", false } } },
              { "annotations", { { "readOnlyHint", true } } } });
    }
    return { { "tools", std::move(tools) } };
}

/// @brief 先验证调用包络和工具输入，再进入只读领域服务。
/// @param params 已通过请求级协商的调用参数对象。
/// @param readChart 当前请求范围，只有合法工具才可触发读取。
/// @param id 应被原样传入错误或成功响应的请求标识。
Json callTool(const Json& id, const Json& params,
              const ChartContextReader& readChart)
{
    const auto& name      = field(params, "name");
    const auto  arguments = params.find("arguments");
    if ( !name.is_string() ||
         (arguments != params.end() && !arguments->is_object()) )
        return error(id, -32602, "Invalid tool call parameters");

    // 目录和分派都消费同一份注册项，未登记的名字没有执行端。
    const auto tool = std::ranges::find(READ_ONLY_TOOLS,
                                        name.get_ref<const std::string&>(),
                                        &ReadOnlyTool::m_name);
    if ( tool == READ_ONLY_TOOLS.end() )
        return error(id, -32602, "Unknown tool");

    // 非法工具输入属于可修正的工具结果，且绝不触发谱面读取。
    if ( arguments != params.end() && !arguments->empty() )
        return complete(
            id,
            { { "isError", true },
              { "content",
                textContent(
                    "This tool accepts an empty arguments object.") } });
    return complete(id, tool->m_invoke(readChart));
}
}  // namespace

/// @brief 逐请求解析 JSON-RPC 和 MCP 元数据，并按方法分派。
/// @warning 为后台调用提供入口，不跨请求保存授权或会话状态。
/// @details 返回空值代表无需回包，业务错误均有完成结果或协议错误包络。
Json dispatch(std::string_view message, const ChartContextReader& readChart)
{
    // 外壳解析失败时没有可关联的 ID。协议只接受单条 JSON-RPC 消息。
    // 网络接入负责字节预算，此处按单条完整请求解析，语法错误回到协议层。
    const auto request = Json::parse(message, nullptr, false);
    if ( request.is_discarded() ) return error(nullptr, -32700, "Parse error");

    const auto& id      = field(request, "id");
    const bool  validId = id.is_string() || id.is_number_integer();
    const auto& method  = field(request, "method");
    if ( !request.is_object() || field(request, "jsonrpc") != "2.0" )
        return error(validId ? id : Json{}, -32600, "Invalid request");

    // 服务无待完成的反向请求，已识别的响应和合法通知不会收到回复。
    if ( !method.is_string() ) {
        if ( !request.contains("method") && validId &&
             (request.contains("result") || request.contains("error")) )
            return nullptr;
        return error(validId ? id : Json{}, -32600, "Invalid request");
    }
    // 通知即使使用已知工具方法也不能经过读取或产生结果。
    if ( !request.contains("id") ) return nullptr;
    if ( !validId ) return error(nullptr, -32600, "Invalid request ID");

    // 旧客户端的握手请求会收到可诊断的版本提示。现代请求彼此独立。
    if ( method == "initialize" )
        return error(id, -32601, "Use server/discover with MCP 2026-07-28");

    const auto& params  = field(request, "params");
    const auto& meta    = field(params, "_meta");
    const auto& version = field(meta, VERSION_KEY);
    if ( !params.is_object() || !meta.is_object() || !version.is_string() )
        return error(id, -32602, "Missing protocol metadata");
    // 先返回不支持的版本，再按该版本要求检查剩余字段。
    if ( version != PROTOCOL_VERSION )
        return error(id,
                     -32022,
                     "Unsupported protocol version",
                     { { "supported", Json::array({ PROTOCOL_VERSION }) },
                       { "requested", version } });
    // 本阶段无需额外客户端能力，但仍要求显式声明当前请求的能力对象。
    if ( !field(meta, CAPABILITIES_KEY).is_object() )
        return error(id, -32602, "Missing client capabilities");

    // 探活和发现不会访问谱面。编辑器未打开项目时仍能报告服务能力。
    if ( method == "ping" ) return complete(id, Json::object());
    // 返回已实现的能力；分页、订阅及媒体等功能启用后再登记。
    if ( method == "server/discover" )
        return complete(
            id,
            { { "supportedVersions", Json::array({ PROTOCOL_VERSION }) },
              { "capabilities", { { "tools", Json::object() } } } });
    if ( method == "tools/list" ) {
        // 目录一次返回全部条目，因此本实现没有可复用的下一页游标。
        if ( params.contains("cursor") )
            return error(id, -32602, "Invalid tool list cursor");
        return complete(id, listTools());
    }
    // 仅列出的工具能到达领域接口，未知方法不会被当作工具名解释。
    if ( method == "tools/call" ) return callTool(id, params, readChart);
    // 未知协议方法与未知工具使用不同错误，方便客户端定位调用层级。
    return error(id, -32601, "Method not found");
}
}  // namespace MMM::Mcp
