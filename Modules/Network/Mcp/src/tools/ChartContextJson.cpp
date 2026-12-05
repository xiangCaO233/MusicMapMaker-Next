#include "ChartContextJson.h"

#include "mmm/editor/ChartRead.h"

#include <nlohmann/json.hpp>

namespace MMM::Mcp
{
/// @brief 工具层公开的 JSON 值。
using Json = nlohmann::json;

/// @brief 输出同一次编辑器读取的领域上下文。
/// @details 返回值只含公开身份和展示元数据，不包含谱面源路径。
/// @param snapshot 同一时刻捕获的值；未保存状态与物件页具有一致性。
Json chartContextJson(const Editor::ChartSnapshot& snapshot)
{
    // 复用上下文序列化，工具切换不会改变这些字段的命名。
    const auto& chart = snapshot.m_context;
    Json        data  = { { "schemaVersion", 1 },
                          { "chartId", chart.m_chartId },
                          { "generation", chart.m_generation },
                          { "title", chart.m_title },
                          { "playerLaneCount", chart.m_playerLaneCount },
                          { "objectCount", snapshot.m_objectCount },
                          { "dirty", snapshot.m_dirty } };
    // 已打开谱面携带会话编辑修订，文件读取没有可提交的基线。
    if ( chart.m_revision ) data["revision"] = *chart.m_revision;
    // 同一工具可返回内存和文件两种数据，页客户端以此区分是否含未保存编辑。
    // 来源用于区分会话数据和保存文件，编码无需访问文件系统。
    data["source"] = snapshot.m_source;
    // 显式选择才回传完整目录键，旧焦点查询仍可以独立使用。
    if ( !snapshot.m_projectKey.empty() )
        data["projectKey"] = snapshot.m_projectKey;
    // 同一片段可被两个工具独立组合为各自的返回值。
    return data;
}
}  // namespace MMM::Mcp
