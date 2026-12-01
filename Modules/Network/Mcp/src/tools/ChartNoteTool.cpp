#include "ChartNoteTool.h"

#include "Tool.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <string_view>
#include <utility>

/// @file ChartNoteTool.cpp
/// @brief 定义拍位读取、Notes 提交和回执查询的 MCP 适配器。
/// @details 每个对象绑定一个域服务。工具列表可以发布其参数与副作用，
/// 执行器不读取 HTTP 连接、编辑器线程、ECS 或脚本虚拟机。
namespace MMM::Mcp
{
namespace
{
/// @brief 仅用于描述 schema 和结构化回包的 JSON 值。
using Json = nlohmann::json;

/// 工具注册只保留函数地址，由宿主确保回调的运行环境随服务存活。
/// 客户端可用读工具获得秒坐标后再决定是否走写入工具。
/// 这两个请求彼此独立，调用查询不会隐式提交操作。
/// @brief 三种入口共享参数定义和回包策略，依赖各自独立的领域操作。
enum class NoteToolKind { Resolve, Add, Status };

/// @brief 适配器只负责 MCP 的工具发现、schema 和结构化回包。
/// @details 发现与执行使用同一实例，不能用查询入口转交写回调。
/// 工具形状和只读标记只取决于构造时的种类，客户端参数不会改变工具职责。
class ChartNoteTool final : public Tool
{
public:
    /// @brief 名称、说明和只读提示随工具实例固定。
    /// @param name MCP 协议中的稳定方法名。
    /// @param description 描述输入、应用和查询流程的简短可发现文本。
    /// @param kind 决定参数对象和只读注解。
    /// @param callback 对应该能力的稳定域入口，调用期不持有状态对象。
    ChartNoteTool(std::string_view name, std::string_view description,
                  NoteToolKind kind, Editor::ChartNoteTool callback)
        : Tool(name, description, kind != NoteToolKind::Add)
        , m_kind(kind)
        , m_callback(callback)
    {
    }

    /// @brief 描述拍号的整数坐标、分数字符串与秒坐标选项。
    /// @return 参数名到 schema 的映射，由基类封装成完整对象。
    /// @note 互斥模式由共享服务校验，Lua 也不能绕过。
    Json parameters() const override
    {
        const Json key{ { "type", "string" }, { "minLength", 1 } };
        // 回执轮询只需要提交返回的字符串标识。
        if ( m_kind == NoteToolKind::Status ) return { { "operationId", key } };
        // 整数坐标范围与域层解析一致；定义时不会访问当前谱面。
        // 分拍保留字符串，避免 schema 激励客户端先计算近似浮点值。
        const Json index{ { "type", "integer" },
                          { "minimum", 1 },
                          { "maximum", 1'000'000 } };
        Json params{ { "measure", index },
                     { "beat", index },
                     { "subdivision",
                       { { "type", "string" },
                         { "pattern", "^[0-9]+/[0-9]+$" },
                         { "description",
                           "Offset within the beat, e.g. 1/16 of a beat; omit "
                           "for beat start." } } } };
        // 查询使用目录键，创建仅允许明确指定已打开的模型代次。
        if ( m_kind == NoteToolKind::Resolve ) {
            // 目录键支持未打开项，和写入必须绑定打开代次不同。
            params["projectKey"] = key;
        } else {
            // 代次使用字符串，旧的宿主句柄或时间戳不能替代这一字段。
            // 精确秒和拍号可择一，二者同时提交由域入口拒绝。
            params["chartId"]     = key;
            params["generation"]  = key;
            params["lane"]        = { { "type", "integer" }, { "minimum", 0 } };
            params["timeSeconds"] = {
                { "type", "number" },
                { "minimum", 0 },
                { "description",
                  "Exact chart seconds; mutually exclusive with measure, beat "
                  "and subdivision." }
            };
        }
        return params;
    }

    /// @brief 两种坐标择一，领域入口统一校验参数组合。
    /// @return 发现协议公开的固定必填字段，分拍在两种入口中都可省略。
    /// @note 创建坐标仍需择一；配合字段描述生成请求。
    Json requiredParameters() const override
    {
        // 回执与提交使用不同的标识域，状态查询不读取谱面选择。
        switch ( m_kind ) {
        case NoteToolKind::Resolve:
            return Json::array({ "projectKey", "measure", "beat" });
        case NoteToolKind::Add:
            return Json::array({ "chartId", "generation", "lane" });
        case NoteToolKind::Status: return Json::array({ "operationId" });
        }
        return Json::array();
    }

    /// @brief 直接调用与 Lua 共用的入口，传输线程不保存数据对象。
    /// @param args 当前工具的已解析参数对象，其所有权不转移给回调。
    /// @return MCP 结构化数据和兼容文本均由基础接口包装。
    /// @note 局部失败回执仍是有效查询，使用 state 字段表明编辑失败。
    Json invoke(const Json& args) const override
    {
        auto data = m_callback(args);
        // 操作回执的失败态是有效查询，只有本次工具请求错误才设 isError。
        const bool failed = data.contains("error");
        return toolResult(std::move(data), failed);
    }

private:
    NoteToolKind          m_kind;      ///< 发现时生成相应参数集合。
    Editor::ChartNoteTool m_callback;  ///< 宿主的稳定入口，登记后不可为空。
};
}  // namespace

/// @brief 将可用服务追加到原有目录，保留既有工具的发现顺序。
/// @param tools 已登记只读和媒体能力的工具集合。
/// @param services 独立可选的定位、提交和状态读取方法。
/// @details 附加在旧目录尾部，现有工具的可发现顺序和定义不受影响。
void appendChartNoteTools(std::vector<std::unique_ptr<const Tool>>& tools,
                          Editor::ChartNoteTools                    services)
{
    // 查询可以单独开放，宿主不必提供编辑方法就能解释谱面坐标。
    // 缺省服务完全不修改此前的工具清单。
    if ( services.m_resolveBeat ) {
        tools.push_back(std::make_unique<ChartNoteTool>(
            "chart_resolve_beat",
            "Resolve a project chart's measure, beat and optional fractional "
            "subdivision to exact chart seconds.",
            NoteToolKind::Resolve,
            services.m_resolveBeat));
    }
    // 仅在能跟踪操作是否真正生效时，才暴露提交工具。
    // 只有提交与观察成对存在，调用方才能从 accepted 获取真实执行结果。
    // 操作被会话拒绝时，回执可保留原因，不需要靠对象数量反推。
    if ( services.m_addNote && services.m_noteStatus ) {
        tools.push_back(std::make_unique<ChartNoteTool>(
            "chart_add_note",
            "Queue one undoable tap Note on an open chart. Provide exact "
            "timeSeconds or measure and beat with optional subdivision. Poll "
            "chart_note_status for the actual result.",
            NoteToolKind::Add,
            services.m_addNote));
        tools.push_back(std::make_unique<ChartNoteTool>(
            "chart_note_status",
            "Check whether a queued Note was applied, and return its exact "
            "seconds and lane.",
            NoteToolKind::Status,
            services.m_noteStatus));
    }
}
}  // namespace MMM::Mcp
