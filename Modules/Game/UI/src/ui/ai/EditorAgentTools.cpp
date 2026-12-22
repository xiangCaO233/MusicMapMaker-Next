#include "EditorAgentTools.h"

#include "logic/ChartEditService.h"
#include "logic/ChartReadService.h"
#include "mmm/editor/ChartBeatLocation.h"
#include "mmm/editor/ChartTimeline.h"

#include <algorithm>
#include <utility>

/// @file EditorAgentTools.cpp
/// @brief 把本机谱面查询和编辑预览适配到智能体的模型工具请求。
/// @details 此入口只使用用户分享的当前焦点谱面。每轮请求保留一个打开代次
/// 及修订快照，不借用 UI 选区、音频设备或编辑器的可变对象。
/// 查询可按页读取最新发布的数据，但必须与该轮开始时的谱面身份一致。
/// 预览由原生编辑服务生成，之后只能由宿主再次校验并提交。
/// 模型报出的工具参数等同外部输入，应以每次捕获的代次为准。即使中途
/// 多次重新聚焦同名文件，也不能根据显示名字恢复已失效的会话授权。
/// 查询返回用偏移和条数表达，不将未访问的数据或音频附件自动连带发送。
namespace MMM::UI::Agent
{
/// @brief 提供方共同使用的 JSON 工具参数和结果。
using Json = nlohmann::json;
namespace
{
/// @brief 供应商的工具定义采用共同支持的简单对象结构，参数仍由宿主校验。
/// @param name 工具的稳定协议名称，也是实际调用的白名单键。
/// @param description 模型发现工具时得到的参数说明。
/// @param fields 该工具接受的参数字段，传入后移动到描述结果中。
/// @return 统一的工具描述。提供方的协议差异由各自适配器处理。
Json tool(std::string_view name, std::string_view description, Json fields)
{
    return { { "name", name },
             { "description", description },
             { "inputSchema",
               { { "type", "object" },
                 { "properties", std::move(fields) } } } };
}

/// @brief 限制每页读取数，允许零偏移，拒绝负数和小数。
/// @param args 已确认是对象的模型请求。
/// @param key 正在读取的页参数。
/// @param fallback 请求省略该字段时采用的默认值。
/// @param maximum 本次查询允许的最大值。
/// @return 参数缺失时返回默认值，类型或范围无效时返回空。
std::optional<std::size_t> count(const Json& args, const char* key,
                                 std::size_t fallback, std::size_t maximum)
{
    auto it = args.find(key);
    if ( it == args.end() ) return fallback;
    // 转无符号数前先检查负数，避免把负偏移解释为极大的合法值。
    if ( !it->is_number_integer() || *it < 0 ||
         it->get<std::uint64_t>() > maximum )
        return {};
    return it->get<std::size_t>();
}

/// @brief 只回传绘制和节拍信息，不随谱面发送批注、文件路径或声音文件。
/// @param item 从逻辑层复制出来的单个对象，不借用 ECS 内存。
/// @return 保留后续预览所需对象身份的 JSON 描述。
/// 描述保留起点、末尾及子段的原始事件值。可选字段按快照实际内容出现，
/// 模型无需从界面设置推测尾点或网格位置。
Json describe(const Editor::ChartObject& item)
{
    Json out = { { "type", item.m_type },   { "objectId", item.m_objectId },
                 { "lane", item.m_lane },   { "timeSeconds", item.m_time },
                 { "draft", item.m_draft }, { "subNote", item.m_subNote } };
    // 保留实际节拍位置，避免从当前磁吸网格猜测三连音。
    if ( item.m_beatPosition ) out["beatPosition"] = *item.m_beatPosition;
    if ( item.m_endBeatPosition )
        out["endBeatPosition"] = *item.m_endBeatPosition;
    // 瞬时对象不含长度。对于长条或滑动事件，输出绝对端点更便于模型写回。
    if ( item.m_duration > 0 )
        out["endSeconds"] = item.m_time + item.m_duration;
    if ( item.m_trackDelta ) out["endLane"] = item.m_lane + item.m_trackDelta;
    // 子段保留原 ID，更新路径时可继续引用已有节点。
    // 子段的排列顺序来自原始路径，不能按接口显示顺序重新排序。
    // 段尾秒值和轨道差独立，横向滑动及长条段可用同一形状表达。
    for ( const auto& segment : item.m_segments ) {
        Json part = { { "type", Logic::chartObjectTypeName(segment.m_type) },
                      { "segmentId", segment.m_id },
                      { "lane", segment.m_lane },
                      { "timeSeconds", segment.m_time },
                      { "endLane", segment.m_lane + segment.m_trackDelta },
                      { "endSeconds", segment.m_time + segment.m_duration } };
        if ( segment.m_beatPosition )
            part["beatPosition"] = *segment.m_beatPosition;
        if ( segment.m_endBeatPosition )
            part["endBeatPosition"] = *segment.m_endBeatPosition;
        out["segments"].push_back(std::move(part));
    }
    return out;
}
}  // namespace

/// @brief 同名谱面和重新打开的旧文件均不可复用先前的授权。
/// @param a 通常为发送前冻结的目标身份。
/// @param b 读取时实际取得的上下文。
/// @return 身份、代次及修订一致时为 true，空身份不参与匹配。
/// 修订变化表示基础数据已被编辑，无论源于用户、同步还是撤销。
bool matches(const Editor::ChartContext& a, const Editor::ChartContext& b)
{
    return !a.m_chartId.empty() && !a.m_generation.empty() &&
           a.m_chartId == b.m_chartId && a.m_generation == b.m_generation &&
           a.m_revision == b.m_revision;
}

/// @brief 不保留编辑器句柄。网络请求可以跨越换谱、撤销或项目关闭。
/// @param snapshot 分享开关允许时由 UI 线程冻结的只读目标；空值禁用工具。
/// 快照后续随工作线程的请求值一起移动，工具回调不会等待聊天窗口销毁。
Tools::Tools(std::optional<Editor::ChartSnapshot> snapshot)
    : m_snapshot(std::move(snapshot))
{
}

/// @brief 根据当前分享范围构造模型这一轮可发现的工具。
/// @return 从只读能力到可审查预览的工具目录，未共享时返回空数组。
/// 工具不接收目标身份，由宿主绑定打开代次，防止模型切换到未授权的其他文件。
/// 合作会话或只读谱面的权限由逻辑层复查，目录中的可发现性不代表允许写入。
/// 模型不能通过目录找到提交动作，只有本机确认界面能处理预览计划。
Json Tools::definitions() const
{
    // 总是使用数组形式，包括未共享谱面时的空结果。适配器可据此省去工具字段。
    auto all = Json::array();
    if ( !m_snapshot ) return all;
    // 小页读取优先，超长谱面不在发送时整张序列化。
    Json page = { { "offset", { { "type", "integer" } } },
                  { "limit", { { "type", "integer" } } } };
    // 两种工具分页契约相同，但只有谱面物件有可见区域过滤。
    auto query       = page;
    query["visible"] = { { "type", "boolean" } };
    all.push_back(tool("chart_query",
                       "Read focused chart objects. visible=true uses current "
                       "viewport. offset defaults to 0, limit to 32 (max 128).",
                       query));
    page["kind"] = { { "type", "string" }, { "enum", { "bpm", "effects" } } };
    all.push_back(
        tool("chart_timeline",
             "Read tempo (bpm) or effects. Same pagination as chart_query.",
             page));
    // 将异构操作封装为 JSON 字符串，避免各家工具方言无法表达联合类型。
    // 解析后仍走原生编辑服务的严格批量校验；只有用户能发起提交。
    // 没有可用于乐观并发控制的修订号时，目录只开放查询接口。
    if ( m_snapshot->m_context.m_revision )
        all.push_back(tool(
            "edit_preview",
            R"(Propose ONE undoable batch, up to 128 operations. operations is a JSON array encoded as a string. Example: [{"op":"note.create","lane":0,"timeSeconds":1.5},{"op":"hold.create","lane":1,"position":{"measure":2,"beat":1,"subdivision":"1/3"},"endSeconds":6}]. Use note/hold/flick/polyline.create, .update or .delete. Updates/deletes need objectId. Flick needs endLane. Polyline needs ordered segments of type hold with endSeconds or flick with endLane. Lane starts at 0. Never claim applied until user confirms.)",
            { { "operations", { { "type", "string" } } } }));
    return all;
}

/// @brief 以带字段名的 JSON 文本描述模型可见的谱面范围。
/// @return 焦点谱面的题名、轨数、物件总数及脏状态，或者未分享时的说明。
/// 描述不含文件路径，曲名依然是用户数据，需要按不可信内容处理。
std::string Tools::context() const
{
    if ( !m_snapshot )
        return "No chart shared. Do not claim to have read or changed a chart.";
    // 简介由有界的数据快照产生，而不是从标题推断文件类型或当前编辑能力。
    const auto& ctx  = m_snapshot->m_context;
    Json        info = { { "title", ctx.m_title },
                         { "lanes", ctx.m_playerLaneCount },
                         { "objects", m_snapshot->m_objectCount },
                         { "dirty", m_snapshot->m_dirty } };
    return "Focused chart data: " +
           info.dump(-1, ' ', false, Json::error_handler_t::replace);
}

/// @brief 同步调用发生在网络工作线程，按固定的已共享目标处理请求。
/// @param name 模型选择的工具名称，只有当前实现登记的工具会执行。
/// @param args 模型给出的参数对象，具体字段类型由各分支独立校验。
/// @return 提供方可序列化的有界结果或者稳定错误消息。
/// @warning 调用逻辑层快照读写入口，必须留在工作线程。每轮限制工具次数，
/// 防止单条回复无界查询或持续占用工作线程。
/// @details 修改通过预览计划表达。只有宿主界面核对权限、焦点、代次和修订后
/// 才会提交。模型既不接收内部计划编号，也不从返回值获知可重复提交的凭据。
Json Tools::call(std::string_view name, const Json& args)
{
    const Json changed = { { "error",
                             "Chart changed or busy. Ask user to retry." } };
    // 快速失败不访问编辑器状态。请求计数与工作任务同生存期。
    if ( !m_snapshot || !args.is_object() || ++m_calls > 24 )
        return { { "error", "Tool unavailable." } };
    const auto& target = m_snapshot->m_context;
    // 访问前核验焦点。实际读回的结果还要再次确认，消除两次捕获之间切谱的窗口。
    const auto active = Logic::readActiveChart(0, 0);
    if ( !active || !matches(target, active->m_context) ) return changed;
    if ( name == "edit_preview" && target.m_revision ) {
        // 每轮保留一个待确认计划，后续请求不能替换用户即将看到的差异。
        if ( !m_plan.m_id.empty() )
            return { { "error", "A preview already awaits confirmation." } };
        auto it = args.find("operations");
        if ( it == args.end() || args.size() != 1 )
            return { { "error", "Expected operations only." } };
        // 字符串来自兼容工具描述。关闭 JSON
        // 异常路径，使无效文本按工具错误返回。
        // 工具适配器常把复杂数组按字符串发送，已提供对象时仍按同一批次约束校验。
        auto ops =
            it->is_string()
                ? Json::parse(it->get_ref<const std::string&>(), nullptr, false)
                : *it;
        if ( !ops.is_array() || ops.empty() || ops.size() > 128 )
            return { { "error", "Expected 1-128 operations." } };
        // 禁止借用此入口重写谱面设置、资源或任意对象属性。
        for ( const auto& op : ops ) {
            auto key = op.find("op");
            if ( key == op.end() || !key->is_string() )
                return { { "error", "Missing op." } };
            const auto& type = key->get_ref<const std::string&>();
            const auto  dot  = type.find('.');
            if ( dot == std::string::npos ||
                 (type.substr(0, dot) != "note" &&
                  type.substr(0, dot) != "hold" &&
                  type.substr(0, dot) != "polyline" &&
                  type.substr(0, dot) != "flick") ||
                 (type.substr(dot) != ".create" &&
                  type.substr(dot) != ".update" &&
                  type.substr(dot) != ".delete") )
                return { { "error",
                           "Only note geometry operations are available." } };
        }
        // 实际轨道范围、对象 ID 和拍号精度交给现有领域接口检查。
        // preview 不修改谱面，也不另设一套物件命令和历史栈。
        auto result =
            Logic::previewChartEdit({ { "chartId", target.m_chartId },
                                      { "generation", target.m_generation },
                                      { "baseRevision", *target.m_revision },
                                      { "operations", std::move(ops) } });
        // 领域错误由统一编辑服务给出，例如对象已失效或操作不兼容。
        // 未成功构造计划时，宿主不会显示一个不能应用的确认按钮。
        if ( result.contains("error") ) return result;
        if ( !result.contains("planId") ) return changed;
        // 计划编号不传给模型，也不写入聊天存档。网络失败时由宿主丢弃。
        m_plan = { result["planId"].get<std::string>(),
                   result["changes"].dump(
                       2, ' ', false, Json::error_handler_t::replace),
                   target };
        return { { "state", "awaiting_user_confirmation" },
                 { "changes", result["changes"].size() } };
    }
    // 本入口在序列化前限制物件请求页，偏移较大时仍可按原始顺序读取长谱。
    const auto offset = count(args, "offset", 0, 10000000),
               limit  = count(args, "limit", 32, 128);
    if ( !offset || !limit || !*limit ) return { { "error", "Invalid page." } };
    // 读取工具只允许用户分享的焦点谱面，不需要模型管理本机路径或目录。
    Json data;
    if ( name == "chart_query" ) {
        const bool visible =
            args.contains("visible") && args["visible"] == true;
        auto snapshot =
            Logic::readChartQuery(*offset,
                                  *limit,
                                  {},
                                  visible ? Editor::ChartQueryMode::Visible
                                          : Editor::ChartQueryMode::All);
        // 两个读取操作之间可能已切谱，此处再次验证实际返回的会话身份。
        if ( !snapshot || !matches(target, snapshot->m_context) )
            return changed;
        data = { { "count", snapshot->m_objectCount },
                 { "objects", Json::array() } };
        // 可见区域的 count 是该视野内的总数。避免客户端把整首曲目的计数
        // 当成本次局部查询中的可读取页数。
        if ( snapshot->m_viewport ) {
            const auto& view     = *snapshot->m_viewport;
            data["rangeSeconds"] = { view.m_range.m_start, view.m_range.m_end };
            data["count"]        = view.m_objectCount;
        }
        for ( const auto& item : snapshot->m_objects )
            data["objects"].push_back(describe(item));
    } else if ( name == "chart_timeline" ) {
        // 没指定类别时优先给出速度和拍长信息。效果类别由模型显式请求。
        auto kind = args.contains("kind") ? args["kind"] : Json("bpm");
        if ( kind != "bpm" && kind != "effects" )
            return { { "error", "Unknown timeline kind." } };
        // 红线与效果点走统一时间线服务，保留领域层已经算出的实际节拍。
        // 目标使用冻结的 chartId，不能改成外部请求的谱面 ID。
        auto timeline = Logic::readOpenTimeline(
            target.m_chartId,
            kind == "effects" ? Editor::ChartTimelineKind::Effects
                              : Editor::ChartTimelineKind::Bpm);
        if ( !timeline || timeline->m_generation != target.m_generation ||
             timeline->m_chartId != target.m_chartId ||
             timeline->m_revision != target.m_revision )
            return changed;
        // 时间线服务返回完整序列，截取当前页后才编码网络结果。
        // 先把偏移夹到当前总数，再删掉页首之前的项，空页保持数组形状。
        // 原总数用来判断何时完成分页，不受本轮截断影响。
        auto&      rows  = timeline->m_rows;
        const auto total = rows.size(), start = std::min(*offset, total);
        rows.resize(std::min(total, start + *limit));
        rows.erase(rows.begin(), rows.begin() + start);
        data          = *timeline;
        data["total"] = total;
    } else
        return { { "error", "Unknown tool." } };
    // 即使页条目数量在范围内，少数折线或插值段也可能有较大的序列化结果。
    // 按字节上限失败并提示缩页，不截断正在编码的 Json 结构。
    if ( data.dump(-1, ' ', false, Json::error_handler_t::replace).size() >
         65536 )
        return { { "error", "Page too large. Reduce limit." } };
    return data;
}
}  // namespace MMM::UI::Agent
