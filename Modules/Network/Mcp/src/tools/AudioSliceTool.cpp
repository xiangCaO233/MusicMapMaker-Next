#include "BeatmapTools.h"

#include "ProjectMediaTool.h"

#include <memory>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief "audio_slice" 持有单一读取能力，发现字段与执行入口随实例一起注册。
class AudioSliceTool final : public ProjectMediaTool
{
public:
    /// @brief 名称与说明供 MCP 客户端发现；运行时使用编辑器注入的读取器。
    /// @param reader 音频服务入口，负责格式解码及复用编辑器声部数据。
    /// @note 工具只声明片段请求形状，不直接读取项目文件。
    explicit AudioSliceTool(Editor::ProjectMediaReader reader)
        // 只转移查询函数。实例不持有编辑器会话、活动模型或连接对象。
        : ProjectMediaTool("audio_slice",
                           "Read a short source-time WAV clip from the "
                           "original or a mix of explicitly selected stems.",
                           std::move(reader))
    {
    }

    /// @brief 固定本工具的参数形状，实际值由 Lua 与 MCP 共用的读取器校验。
    /// @details 端点单位为原曲秒数，与谱面播放速度和放置位置无关。
    /// 所选声部位于同一原曲坐标，可按任意非空子集组合。
    /// 只支持在一个主音轨内组合。跨主音轨的混音属于另一类操作。
    /// @return 发现参数定义；跨字段的时长关系由领域层检查。
    /// @note 时长关系不能由独立数值属性描述，统一由共享领域服务核对。
    nlohmann::json parameters() const override
    {
        // 限制写在发现描述中供自主客户端规划请求；运行时也要校验没有走发现的调用。
        return {
            { "stemPath", stemPathSchema() },
            { "resourceKey",
              // 键与资源目录、谱面设置和声部工具同一来源，描述不以本机路径为契约。
              { { "type", "string" },
                { "minLength", 1 },
                { "description",
                  "Opaque key returned by project_resources or "
                  "chart_settings." } } },

            // 起止点各自限制为非负，且完整片段须落在同一声部目录或原声上。
            { "startSeconds",
              { { "type", "number" },
                { "minimum", 0 },
                { "description", "Inclusive start in source seconds." } } },
            // 右边界为排除端点，适用于前一片段的右边界直接作为下一片段左边界。
            { "endSeconds",
              { { "type", "number" },
                { "exclusiveMinimum", 0 },
                { "description",
                  "Exclusive end, at most 30 seconds after start." } } },
            // 省略字段选择原声；空数组不作为备用约定，避免选择错误时误听全曲。
            { "stemIds",
              { { "type", "array" },
                { "minItems", 1 },
                // 明确要求去重，每个声部在同一次求和中最多出现一次。
                { "uniqueItems", true },
                // 使用调音台的公开声部名，保留大小写和原始顺序供选取和核对。
                { "items", { { "type", "string" }, { "minLength", 1 } } },
                { "description",
                  "Exact IDs from audio_list_stems. Omit for the "
                  "original." } } }
        };
    }

    /// @brief 缺少选择键时不可推断默认曲目；区间工具同时要求两个端点。
    /// @return 资源及区间是必选；stemIds 是否存在决定使用原声或分离结果。
    nlohmann::json requiredParameters() const override
    {
        // 两个时间端点必须一起提供，服务不推测曲长或用户想听的片段。
        return nlohmann::json::array(
            { "resourceKey", "startSeconds", "endSeconds" });
    }
};
}  // namespace

/// @brief 向默认集合提供抽象实例，具体类型留在本工具实现文件中。
/// @param reader 本工具唯一的编辑器读取能力。
/// @return 可登记到通用工具表的实例，其参数与名称同生命周期。
/// @note 实例持有域读取器，不直接持有分轨缓存，避免把模型切换状态耦合进工具表。
std::unique_ptr<const Tool> makeAudioSliceTool(
    Editor::ProjectMediaReader reader)
{
    // 装配器只获得 Tool 接口，注册表无需依赖这个具体类别。
    return std::make_unique<AudioSliceTool>(std::move(reader));
}
}  // namespace MMM::Mcp
