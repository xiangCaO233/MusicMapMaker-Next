#pragma once

namespace MMM::UI
{
/// @brief 将图表的视觉横坐标换算成原始音轨的 PCM 秒数。
/// @param visualTime 绘图时间，使用谱面坐标系。
/// @param sourceStartSeconds 此音轨在当前谱面上的起播点，单位秒。
/// @param visualOffset 用户单独配置的图形内容偏移，单位秒。
/// @return 源 PCM 时间。保留负值，以便图像在首次出声前显示空白。
/// @details 起播点属于当前谱面，即使原始音轨在相邻谱面间共用也须每次传入。
/// 正值表示推迟出声，查表时扣除它；全局播放头和拖拽位置仍按谱面时间计算。
/// @warning UI 热路径；只做标量换算，不读取会话或等待音频线程。
constexpr double audioAnalysisSourceTimeAtVisualTime(double visualTime,
                                                     double sourceStartSeconds,
                                                     double visualOffset)
{
    // 两个偏移可独立调整，使用 double 保留小数毫秒精度。
    return visualTime - sourceStartSeconds - visualOffset;
}
}  // namespace MMM::UI
