#include "BeatmapTools.h"

#include "ProjectMediaTool.h"

#include <memory>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief MCP 工具的参数描述与返回对象共用此 JSON 类型。
using Json = nlohmann::json;

/// @brief 固定字符串键的发现形状。外部只传已发现的标识，文件定位由宿主完成。
/// @param description 客户端用于找到对应选择键的说明。
/// @return 不带默认值的非空字符串属性。
Json identifier(std::string_view description)
{
    // 键的内容对适配层不透明；锚定主轨、模型或作业由域读取器完成。
    // 用户在同一模型内选择完整目标子集。重复项会改变混音含义，明确拒绝。
    // 安装开关只决定无绑定时的行为；运行路径与可执行程序不从请求读取。
    return { { "type", "string" },
             { "minLength", 1 },
             { "description", description } };
}

/// @brief 分离模型及其支持的标准声部 ID，无需读取选定的音源。
class StemModelsTool final : public ProjectMediaTool
{
public:
    /// @brief 绑定桌面目录读取能力；运行时不依赖 MCP 连接。
    /// @param reader 宿主在桌面构建中提供的内置目录读取器。
    /// @note 未打开项目时仍可发现模型，查询本身不会预留作业。
    explicit StemModelsTool(Editor::ProjectMediaReader reader)
        : ProjectMediaTool("audio_list_separation_models",
                           "List supported separation models, precise stem IDs "
                           "and local binding status.",
                           std::move(reader))
    {
    }

    /// @brief 返回空参数定义。模型、目标说明和本机绑定由桌面目录确定。
    /// @details 目录可供调用端交叉匹配任意多个目标声部，不依赖编辑器选择。
    /// @return 空属性对象，与普通项目目录工具使用相同的发现形状。
    /// @note 即使找不到本地 Python，目录仍可供工具选择模型。
    Json parameters() const override { return Json::object(); }
};

/// @brief 提交选定预设的异步部署和分离任务；主窗口显示取消与进度。
class StemStartTool final : public ProjectMediaTool
{
public:
    /// @brief 该工具可部署本机环境和写入声部缓存，发现时必须声明非只读。
    /// @param reader 执行参数校验并异步提交的应用侧入口。
    /// @details 只读标注独立由工具定义，协议不根据名称推测副作用。
    explicit StemStartTool(Editor::ProjectMediaReader reader)
        : ProjectMediaTool("audio_start_separation",
                           "Deploy a catalog model if needed and start "
                           "separating a project main track. Returns a job ID.",
                           std::move(reader), false)
    {
    }

    /// @brief 参数只允许选择项目主音轨、固定模型和该模型公布的声部。
    /// @return 路径、下载源与运行程序均不属于此工具契约。
    Json parameters() const override
    {
        return {
            { "stemPath", stemPathSchema() },
            { "resourceKey",
              identifier("A main resourceKey from project_resources or "
                         "chart_settings.") },
            { "modelId",
              identifier("A modelId from audio_list_separation_models.") },
            { "stemIds",
              { { "type", "array" },
                { "minItems", 1 },
                { "uniqueItems", true },
                { "items", identifier("A supported stem ID.") } } },
            { "deployIfMissing",
              { { "type", "boolean" },
                { "default", true },
                { "description",
                  "Deploy into MMM storage when no binding exists." } } }
        };
    }

    /// @brief 至少指定明确的目标音轨、模型以及声部，避免用当前焦点猜测。
    /// @details 漏掉声部选择时不推断“全轨”，使调用者能核对自己的目标。
    /// @return 资源、模型和声部三个独立字段名，部署选项有默认行为。
    Json requiredParameters() const override
    {
        // 部署是否开启可选，客户端不必向本机提供工具链配置。
        return Json::array({ "resourceKey", "modelId", "stemIds" });
    }
};

/// @brief 查询已有作业的阶段和终态，允许查询期间同时调用其他工具。
class StemStatusTool final : public ProjectMediaTool
{
public:
    /// @brief 绑定共享任务账簿读取器，不持有执行流程或取消状态。
    /// @param reader 查询已接纳作业的应用层入口，返回阶段或终态。
    /// @note 工具只读状态快照，即使作业在另一个连接发起也按 ID 查询。
    explicit StemStatusTool(Editor::ProjectMediaReader reader)
        : ProjectMediaTool("audio_separation_status",
                           "Read the deployment or separation phase and the "
                           "result of a submitted job.",
                           std::move(reader))
    {
    }

    /// @brief ID 来自同一编辑器实例的提交结果。
    Json parameters() const override
    {
        // ID 必须是字符串，与 Lua 的精度限制无关，不接受本机调度器对象。
        return { { "jobId",
                   identifier(
                       "The jobId returned by audio_start_separation.") } };
    }

    /// @brief 不隐式读取最新作业，允许调用方区分上次与本次任务。
    /// @return 只有任务 ID 必填，原先的模型与主轨已由提交请求确定。
    Json requiredParameters() const override
    {
        return Json::array({ "jobId" });
    }
};
}  // namespace

/// @brief 返回目录工具的抽象实例，注册表不依赖模型实现。
/// @param reader 仅负责模型发现和当前绑定状态。
/// @return 注册表可独立发布的只读工具。
std::unique_ptr<const Tool> makeStemModelsTool(
    Editor::ProjectMediaReader reader)
{
    return std::make_unique<StemModelsTool>(std::move(reader));
}

/// @brief 返回授权后的提交工具实例。
/// @param reader 负责配置和缓存有副作用的桌面提交能力。
/// @return 任务提交工具，执行不必等待实际分离结束。
std::unique_ptr<const Tool> makeStemStartTool(Editor::ProjectMediaReader reader)
{
    return std::make_unique<StemStartTool>(std::move(reader));
}

/// @brief 返回与提交分开的状态查询工具，长作业无需让客户端挂起请求。
/// @param reader 读取实例中的任务状态。
/// @return 可和其他工具交替调用的查询工具。
std::unique_ptr<const Tool> makeStemStatusTool(
    Editor::ProjectMediaReader reader)
{
    // 返回状态对象不保留连接与文件任务，持续轮询仍使用公共工具分派。
    return std::make_unique<StemStatusTool>(std::move(reader));
}
}  // namespace MMM::Mcp
