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
    const auto chart =
        reader ? reader(0, 0, {}, Editor::ChartQueryMode::All) : std::nullopt;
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
    // 额外参数仍须全部识别，不能因增加模式允许未知过滤字段。
    // 读取器由服务实例注入，模式仅决定访问同一谱面权限范围内的索引。
    const auto modeField = args.find("mode");
    const auto known     = args.contains("offset") + args.contains("limit") +
                           (selector != args.end()) + (modeField != args.end());
    auto       mode      = std::optional{ Editor::ChartQueryMode::All };
    if ( modeField != args.end() ) {
        // 显式传值必须符合发现时的字符串枚举，null 不会触发默认查询。
        mode = modeField->is_string()
                   ? Editor::parseChartQueryMode(
                         modeField->get_ref<const std::string&>())
                   : std::nullopt;
        if ( !mode )
            return toolResult(
                { { "message", "Chart query mode must be all or visible." } },
                true);
    }
    // 可见视野由人正在看的主画布定义，后台谱面键没有同义相机。
    if ( *mode == Editor::ChartQueryMode::Visible && selector != args.end() )
        return toolResult(
            { { "message",
                "Visible mode uses the focused chart. Omit projectKey." } },
            true);
    // 缺省键保留当前焦点行为。显式空键容易把失败的查找误读成焦点查询。
    if ( selector != args.end() &&
         (!selector->is_string() ||
          selector->get_ref<const std::string&>().empty()) )
        return toolResult(
            { { "message", "Use a nonempty projectKey from project_charts." } },
            true);
    // 每次查询独立读取视野，MCP 服务实例不缓存用户滚动位置。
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
    // 同一读取器执行两种模式，工具层只转交已经核对的查询参数。
    const auto chart =
        reader ? reader(*offset, *limit, key, *mode) : std::nullopt;
    // 暂无有效主画布本身是一种工具错误，而非合法的空物件集合。
    if ( !chart )
        return toolResult(
            { { "message",
                *mode == Editor::ChartQueryMode::Visible
                    ? "The focused chart viewport is unavailable."
                    : "No chart is available in this request's scope." } },
            true);
    Json data = context(*chart);
    // 无可见投影的全谱结果保持兼容，客户端通常无需检查模式字符串。
    if ( chart->m_viewport ) {
        // 范围和计数对应当前可见集合，既有 objectCount 仍表示全谱总量。
        const auto& viewport = *chart->m_viewport;
        data["viewport"]     = { { "startSeconds", viewport.m_range.m_start },
                                 { "endSeconds", viewport.m_range.m_end },
                                 { "objectCount", viewport.m_objectCount } };
    }
    // 回显观察时使用的起点；超出末尾时原偏移仍保持不变。
    // 可见模式同样回显原请求偏移，但位置基准是已过滤的集合。
    data["offset"] = *offset;
    // 页和元数据来自同一次读取。编码和内存分配的大部分开销留在协议线程。
    // 空页也使用数组形状，客户端可直接把它视为没有物件的结果。
    // 根物件与视野相交时允许起点在范围外，编码不二次裁切语义。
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
/// @note 兼容旧工具声明，默认 all；visible 不接受目录键。
Json queryParameters()
{
    // 发现时公布模式枚举。省略 mode 保持原全谱页响应形状。
    return { { "mode",
               { { "type", "string" },
                 { "enum", { "all", "visible" } },
                 { "default", "all" } } },
             { "projectKey",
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

    /// @brief 工具可额外声明参数必填；已有工具默认允许省略。
    virtual Json requiredParameters() const { return Json::array(); }

    /// @brief 在注册表已选定的只读作用域内执行。
    /// @details 各实例可使用自己的依赖和参数验证。
    /// 调用仅返回值结果，不保留请求参数或传输连接。
    virtual Json invoke(const Json& arguments) const = 0;

    /// @brief 合成描述和只读注解，客户端经此声明确定参数形状。
    /// @return 支持 tools/list 的独立描述对象。
    Json definition() const
    {
        // 所有工具拒绝额外属性；必填项由具体工具声明。
        Json schema = { { "type", "object" },
                        { "properties", parameters() },
                        { "additionalProperties", false } };
        // 没有必填字段的旧工具保留原有发现形状。
        auto required = requiredParameters();
        // JSON Schema 只在需要表达非空的必填集合时增加 required。
        if ( !required.empty() ) schema["required"] = std::move(required);
        return { { "name", m_name },
                 { "description", m_description },
                 { "inputSchema", std::move(schema) },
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
               "focused chart; visible mode follows its canvas.")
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
/// @details 输入为固定二元选择，计算和场景读取由应用注入的依赖完成。
/// @brief 从同一授权工程读取指定谱面的节奏或效果，不依赖其他工具实例。
class ChartTimelineTool final : public Tool
{
public:
    /// @brief 绑定时间线数据源；请求本身只传目录键和类别。
    explicit ChartTimelineTool(ChartTimelineReader reader)
        : Tool("chart_timeline",
               "Read all authored BPM points and beat transitions, or all "
               "scroll, jump, HS, stop and other effects for a project chart.")
        , m_reader(std::move(reader))
    {
    }

    /// @note 公开模式不包含本地文件名或内部 ECS 标识。
    /// @brief 客户端可从发现结果选择公开类别，不需猜测数字枚举。
    Json parameters() const override
    {
        return { { "projectKey", { { "type", "string" }, { "minLength", 1 } } },
                 { "kind",
                   { { "type", "string" },
                     { "enum", { "bpm", "effects" } } } } };
    }

    /// @brief 时间线必须指明谱面和类别，避免默认读取焦点造成误判。
    /// @return 客户端校验所需的两个属性名。
    Json requiredParameters() const override
    {
        // 目标键和查询类别缺一不可，已有 chart_query 默认行为不受影响。
        return Json::array({ "projectKey", "kind" });
    }

    /// @brief 参数校验通过后才请求编辑器，避免无效查询进入会话或读盘。
    /// @return 工具错误或完整类别结果，不持有协议请求中的引用。
    Json invoke(const Json& args) const override
    {
        // 目录键以原值传至读取器，工具本身不访问文件。
        const auto key = args.find("projectKey");
        // 参数类型与枚举值分开处理，明确区分缺项和不支持的类别。
        const auto name = args.find("kind");
        // 工具列表的 schema 与直接调用同样拒绝多余字段。
        if ( args.size() != 2 || key == args.end() || !key->is_string() ||
             key->get_ref<const std::string&>().empty() || name == args.end() ||
             !name->is_string() )
            return toolResult({ { "message",
                                  "Provide a project_charts key and kind: bpm "
                                  "or effects." } },
                              true);
        // 解析共用枚举，Lua 与 MCP 接受完全一致的查询类别。
        const auto kind =
            Editor::parseChartTimelineKind(name->get_ref<const std::string&>());
        if ( !kind )
            return toolResult(
                { { "message", "Timeline kind must be bpm or effects." } },
                true);
        // 忙碌或不可读与合法空时间线有不同结果。
        // 工具没有上次快照缓存，同一键每次都会观察当前编辑状态。
        const auto snapshot =
            m_reader ? m_reader(key->get_ref<const std::string&>(), *kind)
                     : std::nullopt;
        if ( !snapshot )
            return toolResult(
                { { "message",
                    "The selected chart timeline is unavailable." } },
                true);
        // 公共 DTO 与 Lua 使用同一字段定义，再由 MCP 包装文本回退。
        return toolResult(Json(*snapshot));
    }

private:
    // 实例读依赖是预先绑定的，调用只改变选取参数。
    /// @brief 保留按目录键读取的依赖，不持有实时会话。
    ChartTimelineReader m_reader;
};
}  // namespace

/// @brief 每个服务构造一套工具实例，注册顺序即发现顺序。
/// @param reader 提供焦点或指定选择的谱面页。
/// @param projectCharts 提供完整目录和焦点，不做物件解析。
/// @param timeline 按同一目录选择提供节奏或效果的读模型。
ToolRegistry::ToolRegistry(ChartReader         reader,
                           ProjectChartsReader projectCharts,
                           ChartTimelineReader timeline)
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
    // 最后追加新能力，现有三个工具的发现顺序保持稳定。
    m_tools.push_back(std::make_unique<ChartTimelineTool>(std::move(timeline)));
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
