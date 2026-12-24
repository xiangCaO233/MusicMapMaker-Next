#pragma once

#include <nlohmann/json_fwd.hpp>

namespace MMM::Editor
{
struct ProjectMediaResult;
}

namespace MMM::UI
{
/// @brief 为 MCP 和 Lua 生成指定区间的静态谱面长图。
/// @param arguments 时间和布局参数，省略目录键时读取焦点会话。
/// @return 成功时包含尺寸、列数与 PNG 字节，失败时仅含 error。
/// @note 不开放输出路径。图片采用当前皮肤，默认不包含账户水印。
/// 时间单位为秒，缩放单位为百分比，与菜单长图使用同一线性时间轴。
/// @warning 读取皮肤并执行 CPU 栅格化，仅在后台任务线程调用。
[[nodiscard]] Editor::ProjectMediaResult exportChartLongImage(
    const nlohmann::json& arguments);
}  // namespace MMM::UI
