#pragma once

#include "mmm/editor/ChartNoteTools.h"

#include <memory>
#include <vector>

namespace MMM::Mcp
{
class Tool;

/// @brief 根据宿主提供的域服务登记拍号查询、Note 提交及回执工具。
/// @details 没有写入和回执的完整服务时只登记查询，写入不会成为孤立入口。
/// @param tools 现有目录，不重新登记独立只读工具。
/// @param services 可能为空的宿主能力，无外部数值或实体地址。
/// @note 同时有提交和回执才能登记成一组，查询可独立启用。
void appendChartNoteTools(std::vector<std::unique_ptr<const Tool>>& tools,
                          Editor::ChartNoteTools                    services);
}  // namespace MMM::Mcp
