#include "BeatmapTools.h"

#include "ProjectMediaTool.h"

#include <memory>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief 长谱面 PNG 工具只持有宿主注入的只读导出入口。
/// @details 工具层只定义发现参数并转交 JSON 值，不接触活动编辑器对象。
/// 项目键是应用层目录中的不透明标识，不能解释为文件名或路径。
/// PNG 字节由共享媒体适配器编码成 MCP image 内容块。
/// 结构化尺寸和区间信息则保留在普通 JSON 结果中供客户端检查。
/// 仅在宿主注入长图读取器时注册，避免旧宿主声明不可用的能力。
/// Base64 只应用于协议边界，PNG 在应用层和 Lua 中始终保留原始字节。
class ChartLongImageTool final : public ProjectMediaTool
{
public:
    /// @brief 绑定稳定的工具名和编辑器导出读取器。
    /// @param reader 由宿主提供的长图领域服务。
    /// @details 空读取器会由共享基类转换成标准工具错误。
    /// 此类不拥有项目状态，因此注册表生命周期不会固定当前焦点谱面。
    /// 传输层和 Lua 入口都注入相同的领域回调，避免两套参数语义。
    explicit ChartLongImageTool(Editor::ProjectMediaReader reader)
        : ProjectMediaTool(
              "chart_export_long_image",
              "Export a chart time range as a PNG image with timeline options.",
              std::move(reader))
    {
    }

    /// @brief 声明长图导出的标量参数，不接受客户端文件路径。
    /// @details requiredParameters 单独声明必须同时出现的区间端点。
    /// 可选字段的默认值也由领域层应用，确保 MCP 与 Lua 语义一致。
    /// Schema 的范围说明帮助客户端规划请求，但不能替代运行时验证。
    /// @return JSON Schema；参数数值和跨字段关系由宿主领域服务校验。
    nlohmann::json parameters() const override
    {
        // 这里只描述工具可见参数；图像生成和所有内容检查归领域服务处理。
        return {
            // 仅接收项目目录返回的键，不让远端选择磁盘路径或目录。
            { "projectKey",
              { { "type", "string" },
                { "minLength", 1 },
                { "description",
                  "Optional chart key from project_charts; omit to use the "
                  "focused chart." } } },
            // 区间两端都使用谱面时间秒；跨端点跨度上限由领域服务复核。
            { "startSeconds",
              { { "type", "number" },
                { "description",
                  "Finite inclusive chart start time in seconds; the selected "
                  "range may span at most 600 seconds." } } },
            { "endSeconds",
              { { "type", "number" },
                { "description",
                  "Finite inclusive chart end time in seconds; the selected "
                  "range may span at most 600 seconds." } } },
            // 100% 对应每秒 480 像素，与 UI 导出入口使用相同缩放单位。
            // 低缩放值适合先生成概览，用户可据此收窄下一次导出区间。
            { "timelineZoomPercent",
              { { "type", "number" },
                { "minimum", 1 },
                { "maximum", 1000 },
                { "default", 100 },
                { "description",
                  "Zoom from 1 to 1000 percent; 100 percent is 480 pixels per "
                  "second. "
                  "Use 25 percent for an overview." } } },
            // 分栏时长限定每列覆盖区间，防止客户端传极端尺寸参数。
            { "columnSeconds",
              { { "type", "integer" },
                { "minimum", 1 },
                { "maximum", 600 },
                { "default", 15 },
                { "description",
                  "Seconds represented by each image column." } } },
            // 默认显示拍线以保留节拍上下文；调用者可以明确关闭。
            { "drawBeatLines",
              { { "type", "boolean" },
                { "default", true },
                { "description", "Whether to draw beat guide lines." } } }
        };
    }

    /// @brief 两个时间端点共同界定导出范围。
    /// @return 必填字段；其余参数在宿主侧应用默认值。
    nlohmann::json requiredParameters() const override
    {
        // 端点缺失时不推测导出范围，也不依赖项目目录的时间长度。
        return nlohmann::json::array({ "startSeconds", "endSeconds" });
    }
};
}  // namespace

/// @brief 将长图能力加入通用 MCP 工具表。
/// @param reader 长图导出读取器。
/// @return 可由注册表统一发现和调用的工具实例。
/// @details 具体工具类型保持文件内私有，外部只依赖统一 Tool 接口。
std::unique_ptr<const Tool> makeChartLongImageTool(
    Editor::ProjectMediaReader reader)
{
    return std::make_unique<ChartLongImageTool>(std::move(reader));
}
}  // namespace MMM::Mcp
