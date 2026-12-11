#pragma once

#include <cstdint>

namespace MMM::UI
{
/// @brief 在资料页绘制累计时长及可打开分级图的熟练度徽标。
/// @param timeText 与累计秒数来自同一报告的已格式化显示文字。
/// @param duration 已确认的非负累计创作秒数。
/// @warning 设置页每帧只绘制当前徽标，分级图打开时才遍历固定八项。
void drawCreationProficiency(const char* timeText, std::int64_t duration);
}  // namespace MMM::UI
