#pragma once

#include "Tool.h"
#include "mmm/editor/ProjectMediaRead.h"

#include <memory>

namespace MMM::Mcp
{
/// @brief 创建后台谱面，不切换当前编辑标签。
std::unique_ptr<const Tool> makeChartCreateTool(
    Editor::ProjectMediaReader create);

/// @brief 公共层级参数，值为当前节点逐级发现的不透明键数组。
nlohmann::json stemPathSchema();

/// @brief 读取同一层的可用模型缓存或切换活动缓存。
std::unique_ptr<const Tool> makeStemCacheTool(Editor::ProjectMediaReader reader,
                                              bool select);

/// @brief 项目媒体工具的共享响应适配，只持有该工具的独立读取入口。
/// @details 领域层负责项目授权、参数检查、媒体读取；派生工具定义发现契约。
class ProjectMediaTool : public Tool
{
public:
    /// @brief 保存固定工具名称、描述及该实例拥有的只读入口。
    /// @param name 工具发现和调用使用的稳定标识。
    /// @param description 面向客户端的描述。
    /// @param reader 当前实例的应用层入口。
    /// @param readOnly 传入工具的发现注解，由实际副作用决定。
    ProjectMediaTool(std::string_view name, std::string_view description,
                     Editor::ProjectMediaReader reader, bool readOnly = true);

    /// @brief 执行共享读取器，将二进制 WAV 加入独立的 MCP 音频块。
    /// @return 标准工具结果；错误结果不会携带部分 WAV。
    nlohmann::json invoke(const nlohmann::json& arguments) const final;

private:
    /// @brief 装配时设置；服务未提供编辑器读入口时保持为空。
    Editor::ProjectMediaReader m_reader;
};
}  // namespace MMM::Mcp
