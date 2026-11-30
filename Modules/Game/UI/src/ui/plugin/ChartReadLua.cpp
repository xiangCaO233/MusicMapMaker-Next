#include "ChartReadLua.h"

#include "logic/ChartReadService.h"
#include "mmm/editor/ChartRead.h"

#include <sol/sol.hpp>

#include <cmath>
#include <cstddef>
#include <string>

namespace MMM::UI
{
namespace
{
/// @brief 把领域值映射成插件私有 Lua 表，释放后的编辑器快照不影响该表。
/// @param lua 当前工具实例独占的 VM。
/// @param snapshot 已脱离编辑器锁的当前读取值。
/// @return 插件私有的表，回写表不会改变编辑器。
/// @details Lua 表可以跨用户动作保存；快照数据按当次调用为准。
sol::table chartTable(sol::state& lua, const Editor::ChartSnapshot& snapshot)
{
    const auto& chart  = snapshot.m_context;
    auto        result = lua.create_table_with("schemaVersion",
                                               1,
                                               "chartId",
                                               chart.m_chartId,
                                               "generation",
                                               chart.m_generation,
                                               "title",
                                               chart.m_title,
                                               "playerLaneCount",
                                               chart.m_playerLaneCount,
                                               "dirty",
                                               snapshot.m_dirty,
                                               "objectCount",
                                               snapshot.m_objectCount);
    // 没有跨请求的全谱修订时保持字段缺省，而非返回猜测值。
    if ( chart.m_revision ) result["revision"] = *chart.m_revision;
    // 结果只包含 Lua 自己拥有的值，没有跨帧借用的 C++ 对象。
    // 上下文表始终带版本字段，便于 Lua 插件按兼容形状读取。
    return result;
}
}  // namespace

/// @brief 两个入口共用编辑器只读服务。Lua 权限继续沿用工具插件动作边界。
/// @param api 当前插件暴露的宿主函数表。
/// @param lua 用于在同一 VM 创建输出表。
/// @param actionActive 用户动作许可，由插件宿主进入和退出动作时切换。
/// @details 绑定不捕获项目路径、可变会话或 Socket 状态。
void bindChartReadLua(sol::table& api, sol::state& lua,
                      const bool& actionActive)
{
    // 上下文能力与网络接口同名，但授权来源是宿主插件动作。
    // 两项只读能力均由宿主注册，不将套接字、文件或任意对象表暴露给插件。
    // 闭包借用插件自身的 VM 和动作状态，组件重载时会同旧 VM 一起释放。
    // 用 Lua 函数绑定到插件 api 表，Lua 不必访问全局 C++ 接口。
    api.set_function("chart_context", [&lua, &actionActive]() {
        // build 和其他非动作回调不能轮询源数据。
        // 错误也使用普通表，插件可直接显示原因，无需抛出异常。
        if ( !actionActive )
            return lua.create_table_with("error", "仅可在用户动作中读取谱面");
        // 只读元数据时不给编辑器分配物件页。
        // 通过同一个 C++ 服务读取，避免重新用 Lua 实现活跃会话查找。
        // 读取后仅保留值副本，不捕获编辑器的活动会话句柄。
        const auto snapshot = Logic::readActiveChart(0, 0);
        // 忙碌、关闭和载图阶段允许调用者稍后通过另一次动作重试。
        if ( !snapshot )
            return lua.create_table_with("error", "当前谱面不可读取");
        return chartTable(lua, *snapshot);
    });

    api.set_function(
        "chart_query",
        [&lua, &actionActive](
            // 空参数走领域默认值。页容量还会由公共读取服务再次核对。
            sol::optional<double>
                offset,
            sol::optional<double>
                limit) {
            if ( !actionActive )
                return lua.create_table_with("error",
                                             "仅可在用户动作中读取谱面");
            // 缺省偏移从第一页开始。Lua 数组的索引基准由写表处处理。
            const double first = offset.value_or(0);
            // 缺省页容量使用领域限制，外部调用不能要求一次全量复制。
            const double count = limit.value_or(Editor::MAX_CHART_PAGE_SIZE);
            // Lua 数值是双精度，先检查有限性、整数范围，再转换成有界索引。
            // NaN、浮点小数和无穷都不允许传给公共服务转换。
            if ( !std::isfinite(first) || first < 0 || first > 4294967295.0 ||
                 std::trunc(first) != first || !std::isfinite(count) ||
                 count < 1 || count > Editor::MAX_CHART_PAGE_SIZE ||
                 std::trunc(count) != count )
                return lua.create_table_with("error",
                                             "offset 或 limit 超出有效范围");
            const auto snapshot =
                // 转换前已验证整数范围，传输无关的读取器只接受索引。
                Logic::readActiveChart(static_cast<std::size_t>(first),
                                       static_cast<std::size_t>(count));
            if ( !snapshot )
                return lua.create_table_with("error", "当前谱面不可读取");
            auto result = chartTable(lua, *snapshot);
            // 预留已知页长度，空页仍建立 list 表。
            auto objects = lua.create_table(
                static_cast<int>(snapshot->m_objects.size()), 0);
            // Lua ipairs 的第一个键是一，该限制与谱面轨道无关。
            std::size_t luaIndex = 1;
            // Lua 数组按 1 起点编号；谱面轨道和查询 offset 仍按领域的 0 起点。
            // 逐项复制为普通表，不公开可调用符号或引用内部注册表。
            for ( const auto& item : snapshot->m_objects ) {
                // 草稿及子节点的标记保留，插件可在本地按正式物件过滤。
                // 字符串类型名写入 Lua 字符串，不把底层枚举数值作为接口。
                objects[luaIndex++] =
                    lua.create_table_with("type",
                                          std::string(item.m_type),
                                          "timeSeconds",
                                          item.m_time,
                                          "durationSeconds",
                                          item.m_duration,
                                          "lane",
                                          item.m_lane,
                                          "subNote",
                                          item.m_subNote,
                                          "draft",
                                          item.m_draft);
            }
            // 回显实际请求的领域偏移，与客户端下一次翻页计算一致。
            result["offset"] = first;
            // 所有物件保留观察时的时间索引次序。
            // 列表用于脚本本地遍历，写入列表不会触发任何编辑命令。
            // 返回页和上下文来自同一次请求，即使编辑器随后切换焦点，表也保持原值。
            // 页中的 1 基数数组可直接供 ipairs 使用。
            result["objects"] = objects;
            return result;
        });
}
}  // namespace MMM::UI
