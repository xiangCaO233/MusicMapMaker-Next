#include "BeatmapTools.h"

#include "Tool.h"

#include "mmm/editor/ProjectChartCatalog.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace MMM::Mcp
{
/// @brief 工具层公开的 JSON 值。
using Json = nlohmann::json;

namespace
{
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
    /// @return 空属性表，不要求客户端先解析焦点谱面。
    Json parameters() const override { return Json::object(); }

    /// @brief 将目录投影编码成一次返回，不额外解析关闭的谱面。
    /// @param args 工具只接受空对象，当前授权项目由实例提供。
    /// @return 项目目录与同一次读取的焦点指示。
    Json invoke(const Json& args) const override
    {
        // 目录来源由实例决定，客户端参数不能改变授权工程。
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
        // 每个条目只根据该次快照输出，调用途中不会查找另外的活动会话。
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
            // 关闭项仍可以返回可查询键；画布 ID 只对应实际打开状态。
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

/// @brief 构造实例的项目谱面目录工具。
/// @param reader 将由目录工具独占，实例销毁时一同释放。
/// @return 可交给注册表的多态工具，不对外公开目录实现类型。
std::unique_ptr<const Tool> makeProjectChartsTool(ProjectChartsReader reader)
{
    return std::make_unique<ProjectChartsTool>(std::move(reader));
}
}  // namespace MMM::Mcp
