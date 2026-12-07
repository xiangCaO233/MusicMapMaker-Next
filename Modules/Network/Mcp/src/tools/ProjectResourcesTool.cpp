#include "BeatmapTools.h"

#include "ProjectMediaTool.h"

#include <memory>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief "project_resources"
/// 持有单一读取能力，发现字段与执行入口随实例一起注册。
class ProjectResourcesTool final : public ProjectMediaTool
{
public:
    /// @brief 名称与说明供 MCP 客户端发现；运行时使用编辑器注入的读取器。
    explicit ProjectResourcesTool(Editor::ProjectMediaReader reader)
        // 只转移查询函数。实例不持有编辑器会话、活动模型或连接对象。
        : ProjectMediaTool("project_resources",
                           "List files and registered audio resources in the "
                           "current project.",
                           std::move(reader))
    {
    }

    /// @brief 固定本工具的参数形状，实际值由 Lua 与 MCP 共用的读取器校验。
    /// @details 工程来自服务实例授权范围，因此没有可覆盖目录的路径或参数。
    /// @return 独立空对象，保持与其他只读发现结果相同的 Schema 类型。
    nlohmann::json parameters() const override
    {
        // 即使项目未打开，发现仍能返回固定契约。
        // 执行阶段由领域层将无活动项目报告为工具错误。
        return nlohmann::json::object();
    }
};
}  // namespace

/// @brief 向默认集合提供抽象实例，具体类型留在本工具实现文件中。
/// @param reader 本工具唯一的编辑器读取能力。
/// @return 可登记到通用工具表的实例，其参数与名称同生命周期。
std::unique_ptr<const Tool> makeProjectResourcesTool(
    Editor::ProjectMediaReader reader)
{
    // 装配器只获得 Tool 接口，注册表无需依赖这个具体类别。
    return std::make_unique<ProjectResourcesTool>(std::move(reader));
}
}  // namespace MMM::Mcp
