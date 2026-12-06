#include "BeatmapTools.h"

#include "ProjectMediaTool.h"

#include <memory>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief "chart_settings" 持有单一读取能力，发现字段与执行入口随实例一起注册。
class ChartSettingsTool final : public ProjectMediaTool
{
public:
    /// @brief 名称与说明供 MCP 客户端发现；运行时使用编辑器注入的读取器。
    /// @param reader 针对当前工程查找谱面并投影设置的共享领域入口。
    /// @note Tool 不缓存会话，因此同一实例可读到之后的未保存改动。
    explicit ChartSettingsTool(Editor::ProjectMediaReader reader)
        // 只转移查询函数。实例不持有编辑器会话、活动模型或连接对象。
        : ProjectMediaTool(
              "chart_settings",
              "Read chart metadata and annotations, the configured song, "
              "and automatic BGM samples with edit identities for open "
              "charts, plus grouped main-audio placements.",
              std::move(reader))
    {
    }

    /// @brief 固定本工具的参数形状，实际值由 Lua 与 MCP 共用的读取器校验。
    /// @details 键从 project_charts
    /// 获取。在同一工程登记表中选中打开或关闭的谱面。
    /// @return 字符串属性；参数本身不作为文件路径。
    nlohmann::json parameters() const override
    {
        // 同目录键也用于物件、时间线，元数据查询不会另建一套谱面标识。
        return { { "projectKey",
                   { { "type", "string" },
                     { "minLength", 1 },
                     { "description",
                       "Opaque key returned by project_charts." } } } };
    }

    /// @brief 缺少选择键时不可推断默认曲目；区间工具同时要求两个端点。
    /// @return 字段名列表；关闭谱面和打开谱面采用同样的选择方法。
    nlohmann::json requiredParameters() const override
    {
        // 强制选择后，客户端不可能因焦点变动改读另一份谱面设置。
        // 服务不会从相对或绝对路径猜测同名条目。
        return nlohmann::json::array({ "projectKey" });
    }
};
}  // namespace

/// @brief 向默认集合提供抽象实例，具体类型留在本工具实现文件中。
/// @param reader 本工具唯一的编辑器读取能力。
/// @return 可登记到通用工具表的实例，其参数与名称同生命周期。
std::unique_ptr<const Tool> makeChartSettingsTool(
    Editor::ProjectMediaReader reader)
{
    // 装配器只获得 Tool 接口，注册表无需依赖这个具体类别。
    return std::make_unique<ChartSettingsTool>(std::move(reader));
}
}  // namespace MMM::Mcp
