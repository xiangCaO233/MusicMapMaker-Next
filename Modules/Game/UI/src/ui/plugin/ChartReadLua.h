#pragma once

#include <nlohmann/json_fwd.hpp>
#include <sol/forward.hpp>

namespace MMM::UI
{
/// @brief 将宿主生成的结构化只读值转换成当前虚拟机独占的 Lua 对象。
sol::object projectValueToLua(sol::state& lua, const nlohmann::json& value);

/// @brief 绑定同 MCP 共用的项目媒体 API，低频文件任务不阻塞插件窗口。
void bindProjectMediaLua(sol::table& api, sol::state& lua,
                         const bool& actionActive);

/// @brief 将只读活动谱面 API 登记到工具插件的实例表。
/// @param actionActive 由插件载体管理的用户动作许可，生命周期覆盖绑定。
/// @param api 当前插件注入的函数表。
/// @param lua 与该插件同生命周期的虚拟机。
void bindChartReadLua(sol::table& api, sol::state& lua,
                      const bool& actionActive);
}  // namespace MMM::UI
