#include "BeatmapTools.h"

#include "ChartContextJson.h"
#include "Tool.h"

#include "mmm/editor/ChartRead.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <optional>
#include <utility>

namespace MMM::Mcp
{
/// @brief 工具层公开的 JSON 值。
using Json = nlohmann::json;

namespace
{
/// @brief 只读取活动谱面的身份、轨道和未保存状态。
class ChartContextTool final : public Tool
{
public:
    /// @brief 在本实例的读取范围中注册上下文能力。
    /// @param reader 当前服务持有的读取器。
    /// @pre 装配器提供可共享的非空回调所有者。
    /// @details 零页宽在领域层表示只读取上下文，不生成物件数组。
    explicit ChartContextTool(std::shared_ptr<const ChartReader> reader)
        : Tool("chart_context", "Read the current authorized beatmap context.")
        , m_reader(std::move(reader))
    {
    }

    /// @brief 上下文工具没有业务参数。
    /// @details 不声明参数的工具仍返回对象类型。
    /// @return 空属性表，框架同时禁止额外 JSON 属性。
    Json parameters() const override { return Json::object(); }

    /// @brief 使用零页大小读取上下文，不复制物件。
    /// @param arguments 无参工具只接受空对象，额外字段不会进入读取器。
    /// @return 当前实例可读取的结构化上下文或标准工具错误。
    Json invoke(const Json& arguments) const override
    {
        // 禁止用额外参数指定其他谱面、文件路径或不同授权范围。
        // 只有明确的空参数对象才会读当前焦点。
        if ( !arguments.empty() )
            return toolResult(
                { { "message",
                    "This tool accepts an empty arguments object." } },
                true);
        // 零页大小让读取端只捕获元数据，避免无谓地复制物件。
        // 当前无谱面或编辑器繁忙时，读取器可以主动拒绝此次观察。
        const auto chart =
            *m_reader ? (*m_reader)(0, 0, {}, Editor::ChartQueryMode::All)
                      : std::nullopt;
        // 缺失上下文转换成工具错误，避免调用方收到上次快照。
        if ( !chart )
            return toolResult(
                { { "message",
                    "No chart is available in this request's scope." } },
                true);
        // 单次调用消费独立值；转回协议结果时不再访问读取器。
        return toolResult(chartContextJson(*chart));
    }

private:
    /// @brief 和物件工具共用一个实例回调，构造时取得所有权。
    std::shared_ptr<const ChartReader> m_reader;
};
}  // namespace

/// @brief 构造只读活动谱面上下文工具。
/// @param reader 与查询工具共享读取器，保证同一实例的访问范围。
/// @return 注册表可直接持有的工具基类对象。
std::unique_ptr<const Tool> makeChartContextTool(
    std::shared_ptr<const ChartReader> reader)
{
    return std::make_unique<ChartContextTool>(std::move(reader));
}
}  // namespace MMM::Mcp
