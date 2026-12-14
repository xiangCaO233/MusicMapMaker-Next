#include "BeatmapTools.h"

#include "ChartContextJson.h"
#include "Tool.h"

#include "mmm/editor/ChartRead.h"

#include <cstdint>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace MMM::Mcp
{
/// @brief 工具层公开的 JSON 值。
using Json = nlohmann::json;

namespace
{
/// @brief 导出物件自身的属性，资源用 project_resources 登记的身份表示。
/// @param row 已创建的物件或子段输出行，不改写已有几何和身份字段。
/// @param properties 来自实时组件或磁盘文件的已授权值快照。
/// @details 空值仍明确回传，以区分没有绑定与尚未读取该物件。
/// 父折线的回退采样由播放引擎解析，查询仅返回各目标自己保存的绑定。
void writeProperties(Json& row, const Editor::ChartObjectProperties& properties)
{
    row["annotation"]   = properties.m_annotation;
    const auto& binding = properties.m_sampleBinding;
    row["sampleBinding"] =
        binding ? Json{ { "resourceId", binding->m_audioResourceId },
                        { "volume", binding->m_volume } }
                : Json{};
}

/// @brief 解析非负整数，不接受浮点数或将负数转为无符号值。
/// @param args 已通过协议层对象检查的调用参数。
/// @param name 目标属性名。
/// @param fallback 属性缺省时的固定值。
/// @return 不符合整数约束时为空，供调用方统一报告入参错误。
std::optional<std::size_t> count(const Json& args, const char* name,
                                 std::size_t fallback)
{
    // 缺省与显式 null 不同；后者不会悄悄进入默认值路径。
    const auto entry = args.find(name);
    // 调用端只传入已经从 schema 声明的字段名。
    if ( entry == args.end() ) return fallback;
    if ( !entry->is_number_unsigned() ) return std::nullopt;
    const auto value = entry->get<std::uint64_t>();
    // 跨目标平台校验整数转换，避免 32 位平台截断来自 JSON 的整数。
    if ( !std::in_range<std::size_t>(value) ) return std::nullopt;
    return static_cast<std::size_t>(value);
}

/// @details 全谱页与可见页使用相同物件字段，范围和数量沿用领域返回值。
/// @brief 按数量限制读取时间索引上的当前物件。
class ChartQueryTool final : public Tool
{
public:
    /// @brief 在本实例的读取范围中注册物件查询能力。
    /// @param reader 与上下文工具共享同一授权读取范围。
    /// @pre reader 由服务装配且非空，响应不会保留请求或 UI 线程对象。
    explicit ChartQueryTool(std::shared_ptr<const ChartReader> reader)
        : Tool(
              "chart_query",
              "Read a page from a project chart by projectKey, or from the "
              "focused chart. Includes object annotations and sample bindings; "
              "reports each object's beat position where available. Visible "
              "mode follows its canvas.")
        , m_reader(std::move(reader))
    {
    }

    /// @brief 发布偏移和数量的具体参数定义。
    /// @return 可选字段 schema；默认全谱，可见视野要求聚焦在主画布。
    /// @note 页容量与执行端共用领域上限，目录键始终不透明。
    Json parameters() const override
    {
        // 此处描述参数类型；目录键与可见模式的互斥关系在同一个实例校验。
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

    /// @brief 在读取前检查页边界，返回同一快照的物件与上下文。
    /// @param args 结构化工具参数，必须在编辑器调用前完成验证。
    /// @return 只读物件页；每次请求独立观察，跨页没有冻结游标。
    Json invoke(const Json& args) const override
    {
        // 在任何编辑器访问前解析可选参数。上限在注册 schema 中同步声明。
        // 把输入转换为领域页宽后才读取会话，以免非法参数发起额外工作。
        const auto offset = count(args, "offset", 0);
        const auto limit =
            count(args, "limit", Editor::DEFAULT_CHART_PAGE_SIZE);
        // 枚举当前支持的参数，额外字段不会变成未约束的内部过滤器。
        // 目录键只作为参数透传，MCP 层不把它解码为路径。
        const auto selector = args.find("projectKey");
        // 额外参数仍须全部识别，不能因增加模式允许未知过滤字段。
        // 读取器由服务实例注入，模式仅决定访问同一谱面权限范围内的索引。
        // 物件页允许指定目录键，视口页只使用活动相机。
        const auto modeField = args.find("mode");
        // 逐项计数保留已有未知字段拒绝规则，不重复建立参数集合。
        const auto known = args.contains("offset") + args.contains("limit") +
                           (selector != args.end()) + (modeField != args.end());
        auto       mode  = std::optional{ Editor::ChartQueryMode::All };
        // 模式仅选择读取路径，无权改变服务实际授权的项目。
        if ( modeField != args.end() ) {
            // 显式传值必须符合发现时的字符串枚举，null 不会触发默认查询。
            mode = modeField->is_string()
                       ? Editor::parseChartQueryMode(
                             modeField->get_ref<const std::string&>())
                       : std::nullopt;
            // 解析失败后不套用默认模式，调用方可以修正原值。
            if ( !mode )
                return toolResult(
                    { { "message",
                        "Chart query mode must be all or visible." } },
                    true);
        }
        // 可见视野由人正在看的主画布定义，后台谱面键没有同义相机。
        if ( *mode == Editor::ChartQueryMode::Visible &&
             selector != args.end() )
            return toolResult(
                { { "message",
                    "Visible mode uses the focused chart. Omit projectKey." } },
                true);
        // 缺省键保留当前焦点行为。显式空键容易把失败的查找误读成焦点查询。
        if ( selector != args.end() &&
             (!selector->is_string() ||
              selector->get_ref<const std::string&>().empty()) )
            return toolResult(
                { { "message",
                    "Use a nonempty projectKey from project_charts." } },
                true);
        // 每次查询独立读取视野，MCP 服务实例不缓存用户滚动位置。
        // 只在本次同步调用中借用参数树，工具不保存客户端请求的键。
        // 空视图仅用于参数缺省，显式空键已在上方拒绝。
        const std::string_view key =
            selector == args.end() ? std::string_view{}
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
        // 读取器通过共享对象借用，不为每次请求复制函数或所有权。
        const auto chart =
            *m_reader ? (*m_reader)(*offset, *limit, key, *mode) : std::nullopt;
        // 暂无有效主画布本身是一种工具错误，而非合法的空物件集合。
        // 工具生命周期长于成功快照，不缓存领域失败之前的值。
        if ( !chart )
            return toolResult(
                { { "message",
                    *mode == Editor::ChartQueryMode::Visible
                        ? "The focused chart viewport is unavailable."
                        : "No chart is available in this request's scope." } },
                true);
        // 两种查询都应返回当前页所属谱面与修订，否则无法判断是否可继续翻页。
        Json data = chartContextJson(*chart);
        // 无可见投影的全谱结果保持兼容，客户端通常无需检查模式字符串。
        if ( chart->m_viewport ) {
            // 范围和计数对应当前可见集合，既有 objectCount 仍表示全谱总量。
            // 视野范围由同一次领域读取发布，与可见集合口径一致。
            const auto& viewport = *chart->m_viewport;
            data["viewport"] = { { "startSeconds", viewport.m_range.m_start },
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
        // 可见页可以含跨过边界的长物件，类型与时长直接使用领域快照。
        // 按传入快照次序输出而不重新排序。草稿和子物件由每项标志表达。
        for ( const auto& object : chart->m_objects ) {
            auto row = Json({ { "type", object.m_type },
                              { "timeSeconds", object.m_time },
                              { "durationSeconds", object.m_duration },
                              { "lane", object.m_lane },
                              { "subNote", object.m_subNote },
                              { "draft", object.m_draft } });
            // 拍位从同次红线快照投影，实际秒值仍可用于精确编辑。
            // 缺少拍位时省略字段，各入口继续按原值报告不可编号的物件。
            if ( object.m_beatPosition )
                row["beatPosition"] = *object.m_beatPosition;
            // 只有活会话中的可编辑根物件提供稳定标识。
            if ( !object.m_objectId.empty() )
                row[object.m_draft ? "draftId" : "objectId"] =
                    object.m_objectId;
            writeProperties(row, object.m_properties);
            // 异常旧谱面的轨差仍用宽整数报告，避免诊断读取本身发生溢出。
            // 独立 Flick 和折线的 Flick 投影用同一字段展示绝对尾轨。
            if ( object.m_type == "flick" )
                row["endLane"] = static_cast<std::int64_t>(object.m_lane) +
                                 object.m_trackDelta;
            // 根的嵌套路径与全谱中的子投影视图用途不同。
            // 所有段按持久化顺序输出，不根据时间对同一拍的段重排。
            if ( object.m_type == "polyline" ) {
                auto segments = Json::array();
                for ( const auto& segment : object.m_segments ) {
                    // 起点字段保留真实文件坐标，便于看出旧路径的间断。
                    Json node{ { "timeSeconds", segment.m_time },
                               { "lane", segment.m_lane } };
                    // Hold 的尾点以真实源秒报告；Flick
                    // 只覆盖与根相同的轨道词汇。
                    // 这些字段可回填编辑请求，段首仍由路径的前一段确定。
                    if ( segment.m_type == NoteType::HOLD ) {
                        node["type"] = "hold";
                        node["endSeconds"] =
                            segment.m_time + segment.m_duration;
                    } else if ( segment.m_type == NoteType::FLICK ) {
                        node["type"] = "flick";
                        node["endLane"] =
                            static_cast<std::int64_t>(segment.m_lane) +
                            segment.m_trackDelta;
                    } else {
                        // 旧文件的非标准点也能读到，避免在报告中消失并掩盖断点。
                        node["type"] = "note";
                    }
                    // 文件页和草稿只有几何；正式会话中的 ID 可用于更新父路径。
                    if ( !segment.m_id.empty() )
                        node["segmentId"] = segment.m_id;
                    writeProperties(node, segment.m_properties);
                    segments.push_back(std::move(node));
                }
                // 旧的空折线也返回显式空数组，客户端可识别它缺少可用路径。
                // 此处不尝试生成修复建议或写入编辑历史。
                row["segments"] = std::move(segments);
            }
            objects.push_back(std::move(row));
        }
        // 转移页数组，后续打包只处理公开协议数据。
        data["objects"] = std::move(objects);
        // 统一包络同时服务只读文本客户端与结构化客户端。
        return toolResult(std::move(data));
    }

private:
    /// @brief 和上下文工具共用实例回调；调用不复制共享所有权。
    std::shared_ptr<const ChartReader> m_reader;
};
}  // namespace

/// @brief 构造支持全谱和可见区域的分页工具。
/// @param reader 当前服务实例所持有的非空读取器对象。
/// @return 通过同一抽象接口供发现和调用的独立查询实例。
std::unique_ptr<const Tool> makeChartQueryTool(
    std::shared_ptr<const ChartReader> reader)
{
    return std::make_unique<ChartQueryTool>(std::move(reader));
}
}  // namespace MMM::Mcp
