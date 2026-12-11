#include "mcp/Protocol.h"

#include "mcp/ToolRegistry.h"

#include <nlohmann/json.hpp>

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

/// @brief 比较包络中的 JSON 字符串与请求头中的原始文本。
/// @param value 来自已解析包络的字段。
/// @param expected 请求头借用的文本。
/// @return 字段为字符串且内容完全一致时为真。
bool matchesHeader(const Json& value, std::string_view expected)
{
    // 直接借用已解析的字符串，避免 JSON 的隐式比较重载和额外分配。
    const auto* text = value.get_ptr<const Json::string_t*>();
    return text && std::string_view{ *text } == expected;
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

/// @brief 校验工具调用包络，目录负责业务参数与执行。
/// @param tools 当前实例的目录，协议不持有领域状态。
/// @return 找不到工具或包络非法时返回协议错误，已执行则包装工具结果。
Json callTool(const Json& id, const Json& params, const ToolRegistry& tools)
{
    const auto& name = field(params, "name");
    const auto  args = params.find("arguments");
    if ( !name.is_string() || (args != params.end() && !args->is_object()) )
        return error(id, -32602, "Invalid tool call parameters");
    // 省略 arguments 等价于空对象；显式非对象仍应返回参数错误。
    static const auto empty  = Json::object();
    auto              result = tools.call(name.get_ref<const std::string&>(),
                                          args == params.end() ? empty : *args);
    if ( result.is_null() ) return error(id, -32602, "Unknown tool");
    // 将目录结果作为已完成调用返回，工具级错误由 isError 单独标识。
    return complete(id, std::move(result));
}
}  // namespace

/// @brief 逐请求解析 JSON-RPC 和 MCP 元数据，并按方法分派。
/// @warning 为后台调用提供入口，不跨请求保存授权或会话状态。
/// @details 返回空值代表无需回包，业务错误均有完成结果或协议错误包络。
Json dispatch(std::string_view message, const ToolRegistry& tools,
              const RequestHeaders* headers)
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
    // 2026-07-28 的传输路由头镜像请求包络，校验发生在调用工具之前。
    // 比较的是本次 HTTP 请求的完整值，不接受靠前一次连接协商补齐。
    if ( headers && (!matchesHeader(version, headers->m_version) ||
                     !matchesHeader(method, headers->m_method) ||
                     (method == "tools/call" &&
                      !matchesHeader(field(params, "name"), headers->m_name))) )
        return error(id, -32020, "MCP routing header mismatch");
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
    // 现代发现结果使用标准缓存字段。私有且 TTL 为零，避免跨实例共用。
    // 返回已实现的能力；分页、订阅及媒体等功能启用后再登记。
    if ( method == "server/discover" )
        return complete(
            id,
            { { "ttlMs", 0 },
              { "cacheScope", "private" },
              { "supportedVersions", Json::array({ PROTOCOL_VERSION }) },
              { "capabilities", { { "tools", Json::object() } } } });
    if ( method == "tools/list" ) {
        // 目录一次返回全部条目，因此本实现没有可复用的下一页游标。
        if ( params.contains("cursor") )
            return error(id, -32602, "Invalid tool list cursor");
        // 工具描述由实例目录生成，协议适配器只补充标准结果字段。
        // 即使 HTTP 客户端忽略缓存头，结果也声明发现仅在本次请求有效。
        return complete(id,
                        { { "tools", tools.list() },
                          { "ttlMs", 0 },
                          { "cacheScope", "private" } });
    }
    // 仅列出的工具能到达领域接口，未知方法不会被当作工具名解释。
    if ( method == "tools/call" ) return callTool(id, params, tools);
    // 未知协议方法与未知工具使用不同错误，方便客户端定位调用层级。
    return error(id, -32601, "Method not found");
}
}  // namespace MMM::Mcp
