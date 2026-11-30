#include "mcp/ToolRegistry.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief JSON 只在适配器消费，领域快照独立于客户端协议。
using Json = nlohmann::json;

/// @brief 同时支持结构化内容和只消费文本内容的客户端。
/// @param data 领域对象或可展示错误信息。
/// @param failed 参数错误或不可用快照时为真。
/// @return 含标准内容数组的工具结果。
Json toolResult(Json data, bool failed = false)
{
    // 编辑器内的旧谱面可能含异常编码，使用一致的替换规则输出两种表示。
    // 序列化替换不可编码字节。由于结构化和回退需要等价，二者共用同一编码。
    const auto text = data.dump(-1, ' ', false, Json::error_handler_t::replace);
    Json       result = { { "content",
                            Json::array(
                                { { { "type", "text" }, { "text", text } } }) },
                          { "isError", failed } };
    // 错误没有成功结果的字段，以免客户端误把空快照视为合法谱面。
    if ( !failed )
        result["structuredContent"] = Json::parse(text, nullptr, false);
    return result;
}

/// @brief 输出同一次编辑器读取的领域上下文。
/// @details 返回值只含公开身份和展示元数据，不包含谱面源路径。
/// @param snapshot 同一时刻捕获的值；未保存状态与物件页具有一致性。
Json context(const Editor::ChartSnapshot& snapshot)
{
    // 复用上下文序列化，工具切换不会改变这些字段的命名。
    const auto& chart = snapshot.m_context;
    Json        data  = { { "schemaVersion", 1 },
                          { "chartId", chart.m_chartId },
                          { "generation", chart.m_generation },
                          { "title", chart.m_title },
                          { "playerLaneCount", chart.m_playerLaneCount },
                          { "objectCount", snapshot.m_objectCount },
                          { "dirty", snapshot.m_dirty } };
    // 当前尚无覆盖全谱的编辑修订，缺省不能伪装成写入基线。
    if ( chart.m_revision ) data["revision"] = *chart.m_revision;
    // 同一工具可返回内存和文件两种数据，页客户端以此区分是否含未保存编辑。
    data["source"] = snapshot.m_source;
    // 显式选择才回传完整目录键，旧焦点查询仍可以独立使用。
    if ( !snapshot.m_projectKey.empty() )
        data["projectKey"] = snapshot.m_projectKey;
    return data;
}

/// @brief 读取无参上下文工具，调用者身份已在服务层确定。
/// @param args 只接受空对象，当前谱面由编辑器实例选择。
/// @param reader 当前调用的场景内读取器，可表示不可读状态。
/// @return 完成后的工具结果，参数问题不执行读取。
Json chartContext(const Json& args, const ChartReader& reader)
{
    // 禁止用额外参数指定其他谱面、文件路径或不同授权范围。
    if ( !args.empty() )
        return toolResult(
            { { "message", "This tool accepts an empty arguments object." } },
            true);
    // 零页大小让读取端只捕获元数据，避免无谓地复制物件。
    const auto chart = reader ? reader(0, 0, {}) : std::nullopt;
    if ( !chart )
        return toolResult(
            { { "message", "No chart is available in this request's scope." } },
            true);
    return toolResult(context(*chart));
}

/// @brief 解析非负整数，不接受浮点数或将负数转为无符号值。
/// @param name 目标属性名。
/// @param fallback 属性缺省时的固定值。
/// @return 不符合整数约束时为空，供调用方统一报告入参错误。
std::optional<std::size_t> count(const Json& args, const char* name,
                                 std::size_t fallback)
{
    // 缺省与显式 null 不同；后者不会悄悄进入默认值路径。
    const auto entry = args.find(name);
    if ( entry == args.end() ) return fallback;
    if ( !entry->is_number_unsigned() ) return std::nullopt;
    const auto value = entry->get<std::uint64_t>();
    // 跨目标平台校验整数转换，避免 32 位平台截断来自 JSON 的整数。
    if ( !std::in_range<std::size_t>(value) ) return std::nullopt;
    return static_cast<std::size_t>(value);
}

/// @brief 读取有限的当前物件页，请求间互不冻结。
/// @details 时间索引页是单次观察，客户端可在编辑期间读到不同批次。
/// @return 一个页面和同批上下文，不生成持久对象标识或冻结游标。
Json chartQuery(const Json& args, const ChartReader& reader)
{
    // 在任何编辑器访问前解析可选参数。上限在注册 schema 中同步声明。
    const auto offset = count(args, "offset", 0);
    const auto limit  = count(args, "limit", Editor::DEFAULT_CHART_PAGE_SIZE);
    // 枚举当前支持的参数，额外字段不会变成未约束的内部过滤器。
    // 目录键只作为参数透传，MCP 层不把它解码为路径。
    const auto selector = args.find("projectKey");
    const auto known    = args.contains("offset") + args.contains("limit") +
                          (selector != args.end());
    // 缺省键保留当前焦点行为。显式空键容易把失败的查找误读成焦点查询。
    if ( selector != args.end() &&
         (!selector->is_string() ||
          selector->get_ref<const std::string&>().empty()) )
        return toolResult(
            { { "message", "Use a nonempty projectKey from project_charts." } },
            true);
    // 只在本次同步调用中借用参数树，工具不保存客户端请求的键。
    const std::string_view key = selector == args.end()
                                     ? std::string_view{}
                                     : selector->get_ref<const std::string&>();
    // 参数错误共用领域上限生成提示，避免以后出现声明和错误信息不一致。
    if ( !offset || !limit || *limit == 0 ||
         *limit > Editor::MAX_CHART_PAGE_SIZE ||
         args.size() != static_cast<std::size_t>(known) )
        return toolResult(
            { { "message",
                "Use a non-negative offset and a limit from 1 to " +
                    std::to_string(Editor::MAX_CHART_PAGE_SIZE) + "." } },
            true);

    // 请求只捕获一次。随后整个结果在 MCP 工作线程序列化。
    const auto chart = reader ? reader(*offset, *limit, key) : std::nullopt;
    if ( !chart )
        return toolResult(
            { { "message", "No chart is available in this request's scope." } },
            true);
    Json data = context(*chart);
    // 回显观察时使用的起点；超出末尾时原偏移仍保持不变。
    data["offset"] = *offset;
    // 页和元数据来自同一次读取。编码和内存分配的大部分开销留在协议线程。
    // 空页也使用数组形状，客户端可直接把它视为没有物件的结果。
    auto objects = Json::array();
    // 按传入快照次序输出而不重新排序。草稿和子物件由每项标志表达。
    for ( const auto& object : chart->m_objects )
        objects.push_back({ { "type", object.m_type },
                            { "timeSeconds", object.m_time },
                            { "durationSeconds", object.m_duration },
                            { "lane", object.m_lane },
                            { "subNote", object.m_subNote },
                            { "draft", object.m_draft } });
    data["objects"] = std::move(objects);
    return toolResult(std::move(data));
}

/// @brief 描述页参数，与执行时限制共用页上限。
/// @return 可选参数的约束，按端点公布的领域页上限生成。
/// @details 公开选择值来自目录，不接受任意文件名。
Json queryParameters()
{
    return { { "projectKey",
               { { "type", "string" },
                 { "minLength", 1 },
                 { "description",
                   "Optional project_charts key; defaults to the focused "
                   "chart." } } },
             { "offset", { { "type", "integer" }, { "minimum", 0 } } },
             { "limit",
               { { "type", "integer" },
                 { "minimum", 1 },
                 { "default", Editor::DEFAULT_CHART_PAGE_SIZE },
                 { "maximum", Editor::MAX_CHART_PAGE_SIZE } } } };
}
}  // namespace

/// @brief 一项工具的实例接口，负责自身描述、参数与执行。
/// @details 传输只路由名称。未来工具可持有自己的服务依赖与参数策略。
class Tool
{
public:
    /// @brief 设置工具的固定外部名称、描述和当前只读数据源。
    /// @param name 目录和调用共用的稳定标识。
    /// @param description 面向客户端的工具摘要。
    Tool(std::string_view name, std::string_view description)
        : m_name(name), m_description(description)
    {
    }

    /// @brief 允许注册表通过公共接口拥有工具实例。
    virtual ~Tool() = default;

    /// @brief 发现与执行都经由同一实例名称。
    std::string_view name() const { return m_name; }

    /// @brief 贡献该工具的 JSON Schema 属性表。
    /// @return 当前工具公开的字段映射，属性上限与执行时共用领域范围。
    virtual Json parameters() const = 0;

    /// @brief 在注册表已选定的只读作用域内执行。
    /// @details 各实例可使用自己的依赖和参数验证。
    /// 调用仅返回值结果，不保留请求参数或传输连接。
    virtual Json invoke(const Json& arguments) const = 0;

    /// @brief 合成描述和只读注解，客户端经此声明确定参数形状。
    /// @return 支持 tools/list 的独立描述对象。
    Json definition() const
    {
        // 当前全部工具均为只读，并拒绝声明之外的参数。
        return { { "name", m_name },
                 { "description", m_description },
                 { "inputSchema",
                   { { "type", "object" },
                     { "properties", parameters() },
                     { "additionalProperties", false } } },
                 { "annotations", { { "readOnlyHint", true } } } };
    }

private:
    /// @brief 外部稳定工具 ID。
    std::string_view m_name;
    /// @brief 展示给调用方的功能描述。
    std::string_view m_description;
};

namespace
{
/// @brief 只读取活动谱面的身份、轨道和未保存状态。
class ChartContextTool final : public Tool
{
public:
    /// @brief 在本实例的读取范围中注册上下文能力。
    /// @param reader 当前服务持有的读取器。
    explicit ChartContextTool(const ChartReader& reader)
        : Tool("chart_context", "Read the current authorized beatmap context.")
        , m_reader(reader)
    {
    }

    /// @brief 上下文工具没有业务参数。
    /// @details 不声明参数的工具仍返回对象类型。
    Json parameters() const override { return Json::object(); }

    /// @brief 使用零页大小读取上下文，不复制物件。
    Json invoke(const Json& arguments) const override
    {
        return chartContext(arguments, m_reader);
    }

private:
    /// @brief 借用实例只读谱面服务。
    const ChartReader& m_reader;
};

/// @brief 按数量限制读取时间索引上的当前物件。
class ChartQueryTool final : public Tool
{
public:
    /// @brief 在本实例的读取范围中注册物件查询能力。
    /// @param reader 与上下文工具共享同一授权读取范围。
    explicit ChartQueryTool(const ChartReader& reader)
        : Tool("chart_query",
               "Read a page from a project chart by projectKey, or from the "
               "focused chart.")
        , m_reader(reader)
    {
    }

    /// @brief 发布偏移和数量的具体参数定义。
    Json parameters() const override { return queryParameters(); }

    /// @brief 在读取前检查页边界，返回同一快照的物件与上下文。
    Json invoke(const Json& arguments) const override
    {
        // 工具在读前验证请求大小，失败不会锁定编辑器。
        return chartQuery(arguments, m_reader);
    }

private:
    /// @brief 借用实例的目录条件查询服务。
    const ChartReader& m_reader;
};

/// @brief 列出工程登记的谱面与焦点，独立于物件读取工具。
class ProjectChartsTool final : public Tool
{
public:
    /// @brief 绑定当前编辑器的目录投影读取器。
    /// @param reader 与服务实例绑定的目录读取器。
    /// @details 传输层不复制编辑器项目，也不访问该项目根。
    explicit ProjectChartsTool(ProjectChartsReader reader)
        : Tool("project_charts",
               "List all charts in the current project and identify the "
               "focused chart.")
        , m_reader(std::move(reader))
    {
    }

    /// @brief 使用当前授权工程，目录发现无需参数。
    Json parameters() const override { return Json::object(); }

    /// @brief 将目录投影编码成一次返回，不额外解析关闭的谱面。
    /// @param args 工具只接受空对象，当前授权项目由实例提供。
    /// @return 项目目录与同一次读取的焦点指示。
    Json invoke(const Json& args) const override
    {
        if ( !args.empty() )
            return toolResult(
                { { "message",
                    "This tool accepts an empty arguments object." } },
                true);
        // 每次动态读取，切换焦点不需要修改工具列表。
        const auto snapshot = m_reader ? m_reader() : std::nullopt;
        // 空工程和忙碌明确返回工具错误，不用旧目录或空成功结果替代。
        if ( !snapshot )
            return toolResult(
                { { "message", "No project catalog is available." } }, true);

        // 有工程但无谱面时仍返回数组，客户端可直接遍历。
        Json charts = Json::array();
        // 顺序由编辑器提供，协议层不按扩展名或打开状态再次排序。
        for ( const auto& entry : snapshot->m_charts ) {
            // 登记信息独立于打开状态，关闭谱面也可以据此产生定向查询。
            Json item = { { "name", entry.m_name },
                          { "relativePath", entry.m_relativePath },
                          { "format", entry.m_format },
                          { "open", entry.m_chartId.has_value() },
                          { "focused", entry.m_focused } };
            // 目录键、画布标识和已加载信息各自独立，缺省值不伪装成关图后的实际值。
            // 目录键只有在公共读取服务确认条目归属后才存在。
            if ( !entry.m_projectKey.empty() )
                item["projectKey"] = entry.m_projectKey;
            if ( entry.m_chartId ) item["chartId"] = *entry.m_chartId;
            // 标题和轨数来自已经载入的模型，不复用文件名作为假实时标题。
            if ( entry.m_title ) item["title"] = *entry.m_title;
            if ( entry.m_playerLaneCount )
                item["playerLaneCount"] = *entry.m_playerLaneCount;
            if ( entry.m_dirty ) item["dirty"] = *entry.m_dirty;
            // 所有输出的字段都复制到了结果中，之后的焦点切换不修改本次回复。
            charts.push_back(std::move(item));
        }
        // 公共领域版本继续独立于 MCP 协议版本。
        Json result = { { "schemaVersion", 1 },
                        { "projectTitle", snapshot->m_projectTitle },
                        { "charts", std::move(charts) } };
        // 无焦点时省略字段，避免客户端把第一个目录项当成当前谱面。
        if ( snapshot->m_focusedChartId )
            result["focusedChartId"] = *snapshot->m_focusedChartId;
        // 标准文本回退和结构结果使用同一次 DTO 编码。
        return toolResult(std::move(result));
    }

private:
    /// @brief 目录只读能力归本工具所有，生命周期随服务实例结束。
    ProjectChartsReader m_reader;
};
}  // namespace

/// @brief 每个服务构造一套工具实例，注册顺序即发现顺序。
/// @param reader 提供焦点或指定选择的谱面页。
/// @param projectCharts 提供完整目录和焦点，不做物件解析。
ToolRegistry::ToolRegistry(ChartReader         reader,
                           ProjectChartsReader projectCharts)
    : m_reader(std::move(reader))
{
    // 只登记对外实现过的能力，编辑器命令不会自动成为工具。
    // 工具借用目录中的读取器，由成员声明顺序保证析构时来源仍有效。
    m_tools.push_back(std::make_unique<ChartContextTool>(m_reader));
    // 定向查询复用现有工具名，客户端保留原来的发现和调用方式。
    m_tools.push_back(std::make_unique<ChartQueryTool>(m_reader));
    m_tools.push_back(
        // 目录拥有与物件查询不同的只读依赖，二者共用注册而不会耦合传输。
        std::make_unique<ProjectChartsTool>(std::move(projectCharts)));
}

/// @brief 完整工具类型在此可见，先销毁工具再释放读取器。
/// @details 该类不移动，工具对 m_reader 的借用始终指向同一地址。
ToolRegistry::~ToolRegistry() = default;

/// @brief 返回静态工具能力，无需锁定当前谱面。
Json ToolRegistry::list() const
{
    auto tools = Json::array();
    // 实例登记决定发现顺序，确保客户端缓存目录时顺序稳定。
    // 每个工具贡献自身描述，向注册表新增工具无需改动 SSE 编码。
    for ( const auto& tool : m_tools ) tools.push_back(tool->definition());
    return tools;
}

/// @brief 未知名称返回空 JSON，由协议层构造原 ID 对应的错误。
Json ToolRegistry::call(std::string_view name, const Json& arguments) const
{
    const auto tool =
        std::ranges::find_if(m_tools, [name](const auto& candidate) {
            return candidate->name() == name;
        });
    // 只有目录中的工具可以使用读权限，非法名称不触发任何编辑器操作。
    if ( tool == m_tools.end() ) return nullptr;
    // 只借用已登记工具直至这次调用返回。
    return (*tool)->invoke(arguments);
}
}  // namespace MMM::Mcp
