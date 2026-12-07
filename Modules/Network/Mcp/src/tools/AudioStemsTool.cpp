#include "BeatmapTools.h"

#include "ProjectMediaTool.h"

#include <memory>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief "audio_list_stems"
/// 持有单一读取能力，发现字段与执行入口随实例一起注册。
class AudioStemsTool final : public ProjectMediaTool
{
public:
    /// @brief 名称与说明供 MCP 客户端发现；运行时使用编辑器注入的读取器。
    /// @param reader 将资源键关联到音频管理器共享声部的读取入口。
    /// @note 每次读取使用音频控制器的当前模型，模型切换无需重新创建工具。
    explicit AudioStemsTool(Editor::ProjectMediaReader reader)
        // 只转移查询函数。实例不持有编辑器会话、活动模型或连接对象。
        : ProjectMediaTool("audio_list_stems",
                           "List the exact stems of the current separation "
                           "result for a main-audio resource.",
                           std::move(reader))
    {
    }

    /// @brief 固定本工具的参数形状，实际值由 Lua 与 MCP 共用的读取器校验。
    /// @details 只接受登记的主音轨键，模型和目录均由同源调音台决定。
    /// @return 资源键 Schema。没有分离结果时仍可调用并获得空目录。
    nlohmann::json parameters() const override
    {
        // 不接受由调用方指定的模型路径，以免脱离音频控制器的当前分离状态。
        // 可从同一音轨根目录起步，后续用返回的支路键继续查询指定层级。
        return { { "stemPath", stemPathSchema() },
                 { "resourceKey",
                   { { "type", "string" },
                     { "minLength", 1 },
                     { "description",
                       "Opaque key returned by project_resources or "
                       "chart_settings." } } } };
    }

    /// @brief 缺少选择键时不可推断默认曲目；区间工具同时要求两个端点。
    /// @return 只能借助已登记资源键找到音轨，不推测当前谱面的默认歌曲。
    nlohmann::json requiredParameters() const override
    {
        // 同一谱面可同时使用多个 Main 放置，因此调用必须显式区分资源。
        return nlohmann::json::array({ "resourceKey" });
    }
};
}  // namespace

/// @brief 向默认集合提供抽象实例，具体类型留在本工具实现文件中。
/// @param reader 本工具唯一的编辑器读取能力。
/// @return 可登记到通用工具表的实例，其参数与名称同生命周期。
std::unique_ptr<const Tool> makeAudioStemsTool(
    Editor::ProjectMediaReader reader)
{
    // 装配器只获得 Tool 接口，注册表无需依赖这个具体类别。
    return std::make_unique<AudioStemsTool>(std::move(reader));
}
}  // namespace MMM::Mcp
