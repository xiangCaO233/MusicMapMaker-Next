#pragma once

#include "mmm/editor/ChartRead.h"

#include <optional>

namespace MMM::Logic
{
/// @brief 捕获当前编辑器中的合法活动谱面及有界物件页。
/// @param offset 物件索引偏移，按当前时间排序视图取值。
/// @param limit 最多读取的物件数，零表示仅取基本信息。
/// @return 返回完全拥有的数据，编辑器忙碌或没有活动谱面时为空。
/// @warning 只用于显式插件动作或后台只读请求；使用尝试锁，不等待逻辑更新。
std::optional<Editor::ChartSnapshot> readActiveChart(std::size_t offset,
                                                     std::size_t limit);
}  // namespace MMM::Logic
