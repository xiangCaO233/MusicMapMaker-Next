#pragma once

#include <sol/forward.hpp>

namespace MMM::UI
{
/// @brief 将只读活动谱面 API 登记到工具插件的实例表。
/// @param actionActive 由插件载体管理的用户动作许可，生命周期覆盖绑定。
/// @param api 当前插件注入的函数表。
/// @param lua 与该插件同生命周期的虚拟机。
void bindChartReadLua(sol::table& api, sol::state& lua,
                      const bool& actionActive);
}  // namespace MMM::UI
