#pragma once

#include <nlohmann/json_fwd.hpp>

namespace MMM::Editor
{
struct ChartSnapshot;
}

namespace MMM::Mcp
{
/// @brief 上下文工具和物件查询共用的只读字段投影。
/// @details 编码同次读取的身份、谱面元数据和脏状态，不包含磁盘路径。
/// @param snapshot 仅在编码时借用，返回的值不引用编辑器状态。
/// @return 既有公共字段；修订和目录键仅在数据存在时返回。
/// @note 工具协议的内容和错误包络由 Tool 基类负责。
[[nodiscard]] nlohmann::json chartContextJson(
    const Editor::ChartSnapshot& snapshot);
}  // namespace MMM::Mcp
