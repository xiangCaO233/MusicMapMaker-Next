#include "BeatmapTools.h"

#include "Tool.h"

#include "mmm/editor/ChartTimeline.h"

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
/// @details 输入为固定二元选择，计算和场景读取由应用注入的依赖完成。
/// @brief 从同一授权工程读取指定谱面的节奏或效果，不依赖其他工具实例。
class ChartTimelineTool final : public Tool
{
public:
    /// @brief 绑定时间线数据源；请求本身只传目录键和类别。
    /// @param reader 由实例提供的授权时间线读取来源。
    explicit ChartTimelineTool(ChartTimelineReader reader)
        : Tool("chart_timeline",
               "Read all authored BPM points and beat transitions, or all "
               "scroll, jump, HS, stop and other effects for a project chart.")
        , m_reader(std::move(reader))
    {
    }

    /// @note 公开模式不包含本地文件名或内部 ECS 标识。
    /// @brief 客户端可从发现结果选择公开类别，不需猜测数字枚举。
    /// @return 公开目录键和固定的时间线类别，每项都有明确类型。
    Json parameters() const override
    {
        return { { "projectKey", { { "type", "string" }, { "minLength", 1 } } },
                 { "kind",
                   { { "type", "string" },
                     { "enum", { "bpm", "effects" } } } } };
    }

    /// @brief 时间线必须指明谱面和类别，避免默认读取焦点造成误判。
    /// @return 客户端校验所需的两个属性名。
    /// @note 无默认目标，客户端必须从项目目录明确选择。
    Json requiredParameters() const override
    {
        // 目标键和查询类别缺一不可，已有 chart_query 默认行为不受影响。
        return Json::array({ "projectKey", "kind" });
    }

    /// @brief 参数校验通过后才请求编辑器，避免无效查询进入会话或读盘。
    /// @return 工具错误或完整类别结果，不持有协议请求中的引用。
    /// @param args 调用参数，解析后才会接触领域读取器。
    Json invoke(const Json& args) const override
    {
        // 目录键以原值传至读取器，工具本身不访问文件。
        // 查找在当前请求 JSON 中完成，参数字符串在执行结束后无需保留。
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
        // 类型合法仍可能是未知类别，必须在调用读取器前拒绝。
        if ( !kind )
            return toolResult(
                { { "message", "Timeline kind must be bpm or effects." } },
                true);
        // 忙碌或不可读与合法空时间线有不同结果。
        // 工具没有上次快照缓存，同一键每次都会观察当前编辑状态。
        // 回调只需当前键和领域类别，无需保留原始协议消息。
        const auto snapshot =
            m_reader ? m_reader(key->get_ref<const std::string&>(), *kind)
                     : std::nullopt;
        // 读取成功但没有时间点的谱面仍使用标准成功回包。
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

/// @brief 构造实例的节奏和效果查询工具。
/// @param reader 将由新工具接管，避免调用依赖其它实例。
/// @return 可注册的时间线工具，调用方不引用具体类型。
std::unique_ptr<const Tool> makeChartTimelineTool(ChartTimelineReader reader)
{
    return std::make_unique<ChartTimelineTool>(std::move(reader));
}
}  // namespace MMM::Mcp
