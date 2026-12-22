#pragma once
#include "mmm/editor/ChartRead.h"
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace MMM::UI::Agent
{
/// @brief 只在本机保存一次已核准目标上的预览，不允许模型传入提交编号。
struct Plan {
    /// @brief 逻辑层生成的不可变计划标识。
    std::string m_id;
    /// @brief 具体差异，必须在确认前显示。
    std::string m_diff;
    /// @brief 捕获发问时的谱面身份，避免切换焦点后误操作。
    Editor::ChartContext m_target;
};
/// @brief 一轮对话授权的工具集合，不依赖 MCP 服务或任意文件入口。
class Tools
{
public:
    /// @brief 绑定点击发送时取得的值快照，没有焦点时保持无工具模式。
    explicit Tools(std::optional<Editor::ChartSnapshot> snapshot);
    /// @brief 仅在允许读取时向服务公开能力。
    nlohmann::json definitions() const;
    /// @brief 为模型生成有限的实时摘要，完整物件按需翻页。
    std::string context() const;
    /// @brief 只访问绑定会话，读取失败不回退到磁盘或新焦点。
    nlohmann::json call(std::string_view name, const nlohmann::json& args);
    /// @brief 成功后交给界面决定，不在网络回调内写入。
    Plan m_plan;

private:
    /// @brief 代次、修订及展示所需的元数据。
    std::optional<Editor::ChartSnapshot> m_snapshot;
    /// @brief 限制单轮调用数量，防止异常模型无限读取。
    unsigned m_calls{};
};
/// @brief 检查当前会话和发问时的打开代次、编辑修订是否一致。
bool matches(const Editor::ChartContext& expected,
             const Editor::ChartContext& actual);
}  // namespace MMM::UI::Agent
