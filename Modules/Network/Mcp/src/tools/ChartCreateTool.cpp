#include "ProjectMediaTool.h"

#include <nlohmann/json.hpp>

#include <memory>
#include <utility>

/// @file ChartCreateTool.cpp
/// @brief 替具体编辑器声明新建谱面的自动化工具能力。
/// @details 该类型只发布稳定参数和读写提示。项目生命周期、音频解码、
/// 模板查找及排序均不属于网络层。
namespace MMM::Mcp
{
namespace
{
/// @brief 网络工具定义所需的参数映射类型。
using Json = nlohmann::json;

/// @brief 只负责发现契约和调用注解，实际事务由宿主后台服务执行。
/// @note 各宿主可选择是否提供域回调，旧只读实例无需支持此工具。
class ChartCreateTool final : public ProjectMediaTool
{
public:
    /// @brief 创建会持久化一个新谱面，故发现中显式声明写工具。
    /// @param create 后台准备与最终保存入口，在注册时转移所有权。
    /// @note 发现标为写操作，即使本地当前没有打开任何工程。
    explicit ChartCreateTool(Editor::ProjectMediaReader create)
        : ProjectMediaTool(
              "chart_create",
              "Create a closed chart in the current project without changing "
              "the editor workspace. Choose a Main resource, enter or inherit "
              "metadata, and import same-audio timing or detect BPM "
              "automatically.",
              std::move(create), false)
    {
    }

    /// @brief 发布稳定资源、谱面键和文本参数，不接收宿主文件名或绝对路径。
    /// @return 属性描述；未列出的字段不能直接改变源文件路径或画布状态。
    /// @details 资源和谱面键来自项目工具目录，负责把旧代次隔离在此次编辑之外。
    Json parameters() const override
    {
        // 来源字段分别选择元数据和时标，允许同一源或两个独立源。
        // 声音由 Main 键明确指定，不随元数据继承而变化。
        const Json key{ { "type", "string" }, { "minLength", 1 } };
        // 时标可来自同音轨源或显式 BPM，两者都缺省才进行自动估算。
        // 各模式共享创建事务，域服务检查互斥及来源有效性。
        Json params{
            { "resourceKey", key },
            { "metadataFrom", key },
            { "timelineFrom",
              { { "type", "string" },
                { "minLength", 1 },
                { "description",
                  "project_charts key for a source using the chosen Main "
                  "audio. Mutually exclusive with bpm." } } },
            { "trackCount",
              { { "type", "integer" }, { "minimum", 1 }, { "maximum", 32 } } },
            { "bpm",
              { { "type", "number" },
                { "minimum", 0.1 },
                { "maximum", 10000 },
                { "description",
                  "Optional manual BPM at zero. Omit both bpm and timelineFrom "
                  "to auto-detect BPM and phase." } } }
        };
        // 显式文本可覆盖模板；剩余字段保留来源中的基本信息。
        // 任何模板键都不能改变新谱面的 Main 绑定。
        // 输入文本可以覆写源字段。实际名称可继承或由标题填充。
        for ( const char* field : { "name",
                                    "title",
                                    "titleUnicode",
                                    "artist",
                                    "artistUnicode",
                                    "album",
                                    "author",
                                    "version" } )
            params[field] = { { "type", "string" } };
        return params;
    }

    /// @brief 音轨必须明示；其他数据允许从已有谱面继承。
    /// @return 仅 Main 是固定必填，名称可由 metadataFrom 继承。
    /// @note 实际名称完整性在定位源谱面后校验。
    /// @details 域服务核对实际名称，可直接提供名称、标题或元数据来源。
    Json requiredParameters() const override
    {
        return Json::array({ "resourceKey" });
    }
};
}  // namespace

/// @brief 仅当宿主提供创建能力时由注册表装配。
/// @param create 可调用的后台域服务，不得设置为空处理器。
/// @return 注册表可持有的独立工具，不向传输层公开实现类型。
std::unique_ptr<const Tool> makeChartCreateTool(
    Editor::ProjectMediaReader create)
{
    // 注册时不读取活动工程，创建动作只在工具被调用时执行。
    // 抽象指针只连接传输和域回调，不持有打开的会话。
    return std::make_unique<ChartCreateTool>(std::move(create));
}
}  // namespace MMM::Mcp
