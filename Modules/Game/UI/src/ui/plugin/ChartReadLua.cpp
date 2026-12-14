#include "ChartReadLua.h"

#include "logic/ChartReadService.h"
#include "mmm/editor/ChartRead.h"

#include <nlohmann/json.hpp>
#include <sol/sol.hpp>

#include <cmath>
#include <cstddef>
#include <optional>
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
    // 来源区分编辑器快照和关闭谱面的保存内容。
    result["source"] = std::string(snapshot.m_source);
    // 定向查询将原目录键放回结果，以便插件继续翻页。
    if ( !snapshot.m_projectKey.empty() )
        result["projectKey"] = snapshot.m_projectKey;
    // 结果只包含 Lua 自己拥有的值，没有跨帧借用的 C++ 对象。
    // 上下文表始终带版本字段，便于 Lua 插件按兼容形状读取。
    // 每份结果持有独立列表，插件可以在下一次动作前缓存它。
    return result;
}
}  // namespace

/// @brief 将固定接口投影转换为 Lua 值，复用 MCP 的字段与缺省语义。
/// @param value 仅接收主程序生成的只读查询投影，按域模型递归访问有限的表结构。
sol::object projectValueToLua(sol::state& lua, const nlohmann::json& value)
{
    // 公开对象一律映射成自己的表，当前 VM 之内没有宿主对象引用。
    if ( value.is_object() ) {
        auto table = lua.create_table();
        // 字段按公开名字保存在当前 VM；nil 与缺省属性统一视为不存在。
        for ( const auto& [key, item] : value.items() )
            table[key] = projectValueToLua(lua, item);
        return table;
    }
    // 所有输出数组都使用相同的连续 Lua 表语义。
    if ( value.is_array() ) {
        // 保留领域顺序并使用 Lua 连续数组，空列表仍可以用 ipairs 遍历。
        auto table = lua.create_table();
        // 中间值仅在当前 VM 活动期间使用，数组索引与公共拍号无关。
        std::size_t index = 1;
        for ( const auto& item : value )
            table[index++] = projectValueToLua(lua, item);
        return table;
    }
    // 类型来自有限的领域 DTO，而非调用方提供的 JSON。
    if ( value.is_string() )
        return sol::make_object(lua.lua_state(),
                                value.get_ref<const std::string&>());
    // 保留布尔值类型，避免 Lua 中零和 false 的语义混淆。
    if ( value.is_boolean() )
        return sol::make_object(lua.lua_state(), value.get<bool>());
    // Lua 数字表示覆盖公开拍号和时间的小数语义。
    if ( value.is_number() )
        return sol::make_object(lua.lua_state(), value.get<double>());
    // 数学字段缺失时提供 nil，供插件在自有 UI 中选择展示方式。
    return sol::make_object(lua.lua_state(), sol::lua_nil);
}

/// @brief 谱面与时间线入口共用编辑器只读服务。Lua
/// 权限继续沿用工具插件动作边界。
/// @param api 当前插件暴露的宿主函数表。
/// @param lua 用于在同一 VM 创建输出表。
/// @param actionActive 用户动作许可，由插件宿主进入和退出动作时切换。
/// @details 绑定不捕获项目路径、可变会话或 Socket 状态。
void bindChartReadLua(sol::table& api, sol::state& lua,
                      const bool& actionActive)
{
    // 上下文能力与网络接口同名，但授权来源是宿主插件动作。
    // 只读能力均由宿主注册，不将套接字、文件或任意对象表暴露给插件。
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

    // 目录由独立只读服务生成，无需打开每个谱面的编辑会话。
    api.set_function("project_charts", [&lua, &actionActive]() {
        // 工程目录复用现成项目快照，禁止在插件 build 期间轮询。
        if ( !actionActive )
            return lua.create_table_with("error", "仅可在用户动作中读取项目");
        // 项目切换失败时不继续读取旧 Lua 状态中可能留存的目录。
        const auto snapshot = Logic::readProjectCharts();
        if ( !snapshot )
            return lua.create_table_with("error", "当前项目目录不可读取");
        // 目录表由当前 Lua VM 分配，即使项目随后切换也可安全遍历。
        auto        charts = lua.create_table();
        std::size_t index  = 1;
        // 复制每行的展示值，避免把目录或工程实例直接暴露给插件。
        for ( const auto& entry : snapshot->m_charts ) {
            auto item = lua.create_table_with("name",
                                              entry.m_name,
                                              "relativePath",
                                              entry.m_relativePath,
                                              "format",
                                              entry.m_format,
                                              "open",
                                              entry.m_chartId.has_value(),
                                              "focused",
                                              entry.m_focused);
            // Lua 和 JSON 都保留字段缺失的语义，关闭谱面没有实时轨数或脏状态。
            if ( !entry.m_projectKey.empty() )
                item["projectKey"] = entry.m_projectKey;
            // 只有登记项与打开的会话匹配时才会带画布标识。
            if ( entry.m_chartId ) item["chartId"] = *entry.m_chartId;
            if ( entry.m_title ) item["title"] = *entry.m_title;
            if ( entry.m_playerLaneCount )
                item["playerLaneCount"] = *entry.m_playerLaneCount;
            if ( entry.m_dirty ) item["dirty"] = *entry.m_dirty;
            // 从 1 开始连续写入，已有插件可直接用 ipairs 扫描。
            charts[index++] = item;
        }
        auto result = lua.create_table_with("schemaVersion",
                                            1,
                                            "projectTitle",
                                            snapshot->m_projectTitle,
                                            "charts",
                                            charts);
        // 目录没有焦点时不创建字段，对应 MCP 的缺省字段。
        // 无编辑器焦点时仍保留整个目录，插件可显式选择其中的条目。
        if ( snapshot->m_focusedChartId )
            result["focusedChartId"] = *snapshot->m_focusedChartId;
        return result;
    });

    // 查询结果已限定类型，绑定不注册通用的 JSON 或磁盘 API。
    // 时间线与物件页使用独立入口；两者共享项目目录与动作许可。
    // 闭包仍只借用插件 VM 和宿主维护的动作标记。
    api.set_function(
        "chart_timeline",
        [&lua, &actionActive](sol::object projectKey,
                              sol::object name) -> sol::object {
            if ( !actionActive )
                return lua.create_table_with("error",
                                             "仅可在用户动作中读取时间线");
            // 显式校验类型，数字或 nil 不会作为谱面键或默认类别。
            if ( projectKey.get_type() != sol::type::string ||
                 name.get_type() != sol::type::string )
                return lua.create_table_with("error",
                                             "请传入 projectKey 和时间线类别");
            // projectKey 是原样返回的目录标识，不解释插件提供的任意文件。
            const auto key = projectKey.as<std::string>();
            const auto kind =
                Editor::parseChartTimelineKind(name.as<std::string>());
            // 必填模式不从焦点和其他默认值猜测，插件常用的空参数返回表错误。
            if ( key.empty() || !kind )
                return lua.create_table_with(
                    "error", "请传入非空 projectKey 与 bpm 或 effects");
            // 文件读取和会话读取共享领域路径。失败不会返回旧请求缓存。
            // 只读动作结束后不会留存会话或解析文件的内部对象。
            const auto snapshot = Logic::readProjectTimeline(key, *kind);
            if ( !snapshot )
                return lua.create_table_with("error",
                                             "指定谱面的时间线不可读取");
            // 只转换当前请求的值，插件修改返回表不会触发编辑。
            return projectValueToLua(lua, nlohmann::json(*snapshot));
        });

    // 查询入口接受可选目录键，同时保持旧脚本的位置参数顺序。
    api.set_function(
        "chart_query",
        [&lua, &actionActive](
            // 空参数走领域默认值。页容量还会由公共读取服务再次核对。
            sol::optional<double>
                offset,
            sol::optional<double>
                limit,
            sol::optional<std::string>
                        projectKey,
            sol::object modeValue) {
            // 文件读取也受动作许可限制，周期性构建不会触发磁盘解析。
            if ( !actionActive )
                return lua.create_table_with("error",
                                             "仅可在用户动作中读取谱面");
            // 缺省偏移从第一页开始。Lua 数组的索引基准由写表处处理。
            // 显式空键代表无效选择，只有省略键才允许回到焦点谱面。
            if ( projectKey && projectKey->empty() )
                return lua.create_table_with("error",
                                             "请传入目录返回的非空 projectKey");
            // 第四个参数不会改变以前三个位置参数的含义。
            auto mode = std::optional{ Editor::ChartQueryMode::All };
            // 省略参数匹配普通 Lua 调用，显式空字符串依旧属于非法值。
            if ( modeValue.valid() ) {
                // 只有 nil 或缺省使用全谱模式；其余参数按共同字符串枚举验证。
                mode = modeValue.get_type() == sol::type::string
                           ? Editor::parseChartQueryMode(
                                 modeValue.as<std::string>())
                           : std::nullopt;
                if ( !mode )
                    return lua.create_table_with("error",
                                                 "mode 必须是 all 或 visible");
            }
            // 只允许焦点画布提供有效视野，禁止脚本读取任意后台相机。
            if ( *mode == Editor::ChartQueryMode::Visible && projectKey )
                return lua.create_table_with(
                    "error", "可见模式使用焦点谱面，请省略 projectKey");
            // 偏移在可见模式中针对筛选后的集合，同样从零开始。
            const double first = offset.value_or(0);
            // 缺省与显式页宽分别处理，仅显式请求才使用到百万条上限。
            const double count =
                limit.value_or(Editor::DEFAULT_CHART_PAGE_SIZE);
            // Lua 数值是双精度，先检查有限性、整数范围，再转换成有界索引。
            // NaN、浮点小数和无穷都不允许传给公共服务转换。
            if ( !std::isfinite(first) || first < 0 || first > 4294967295.0 ||
                 std::trunc(first) != first || !std::isfinite(count) ||
                 count < 1 || count > Editor::MAX_CHART_PAGE_SIZE ||
                 std::trunc(count) != count )
                return lua.create_table_with("error",
                                             "offset 或 limit 超出有效范围");
            // 请求采用共用领域入口，Lua 本身不读取画布缓冲。
            const auto snapshot =
                // 转换前已验证整数范围，传输无关的读取器只接受索引。
                // 传回公共目录键，由相同的 C++ 读取器决定内存还是文件。
                Logic::readChartQuery(static_cast<std::size_t>(first),
                                      static_cast<std::size_t>(count),
                                      projectKey ? std::string_view(*projectKey)
                                                 : std::string_view{},
                                      *mode);
            // 未登记的键、工程切换与读锁繁忙统一表现为本次读取不可用。
            // 区分当前没有可见画布与视野有结果但没有音符。
            if ( !snapshot )
                return lua.create_table_with(
                    "error",
                    *mode == Editor::ChartQueryMode::Visible
                        ? "当前焦点谱面的主画布视野不可读取"
                        : "当前谱面不可读取");
            // 元数据与物件页共享同一次读取的来源和标识。
            // 保持旧表字段与新视野形状同时可用，避免插件依赖额外字符串。
            auto result = chartTable(lua, *snapshot);
            // 全谱响应不增加字段，旧插件不会因为查询扩展改变分支。
            if ( snapshot->m_viewport ) {
                // 视野匹配总量与全谱索引总量分别返回，以便 Lua 对可见集合分页。
                const auto& viewport = *snapshot->m_viewport;
                // 视野信息复制成调用方持有的表，随后滚动不会修改该次结果。
                result["viewport"] =
                    lua.create_table_with("startSeconds",
                                          viewport.m_range.m_start,
                                          "endSeconds",
                                          viewport.m_range.m_end,
                                          "objectCount",
                                          viewport.m_objectCount);
            }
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
                auto row = lua.create_table_with("type",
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
                // 与 MCP 共用派生字段的编码，无法识别的 subdivision 在 Lua
                // 中也缺省。
                if ( item.m_beatPosition )
                    row["beatPosition"] = projectValueToLua(
                        lua, nlohmann::json(*item.m_beatPosition));
                // 只在确有路径字段时建立中间
                // JSON，普通点按沿用原来的直接表构造。
                // 子段数组的顺序和端点缺省规则与 MCP 输出完全相同。
                if ( item.m_type == "hold" || item.m_type == "polyline" ) {
                    nlohmann::json path;
                    Editor::appendChartPathFields(path, item);
                    for ( const auto& [key, value] : path.items() )
                        row[key] = projectValueToLua(lua, value);
                }
                objects[luaIndex++] = row;
            }
            // 回显实际请求的领域偏移，与客户端下一次翻页计算一致。
            // 反馈偏移而非下一页位置，使 Lua 和 MCP 可以复用翻页公式。
            result["offset"] = first;
            // 所有物件保留观察时的时间索引次序。
            // 列表用于脚本本地遍历，写入列表不会触发任何编辑命令。
            // 返回页和上下文来自同一次请求，即使编辑器随后切换焦点，表也保持原值。
            // 页中的 1 基数数组可直接供 ipairs 使用。
            // 折线根跨越边界时仍可出现，时间字段保留实际起始位置。
            result["objects"] = objects;
            // 返回后插件持有的仅是值，可用于后续动作中的比较或渲染。
            return result;
        });
}
}  // namespace MMM::UI
