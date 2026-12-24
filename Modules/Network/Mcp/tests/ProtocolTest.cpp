#include "mcp/Protocol.h"
#include "mcp/ToolRegistry.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ChartRead.h"
#include "mmm/editor/ChartTimeline.h"
#include "tools/BeatmapTools.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
/// @brief 请求和回包使用真实的序列化对象，测试不会直接调用领域处理器。
using Json = nlohmann::json;

/// @brief 构造标准版本的请求。每次带完整元数据，验证无需连接状态。
/// @param params 不含版本元数据的业务参数，便于为每个测试构造独立请求。
/// @return 带测试 ID 的请求对象，可在断言前修改单个字段。
/// @param method 被测 MCP 方法，从发现、调用和探活三个入口访问协议。
Json request(std::string_view method, Json params = Json::object())
{
    // 元数据位于 params 内，故发送探活也保留参数对象。
    params["_meta"] = {
        { "io.modelcontextprotocol/protocolVersion", "2026-07-28" },
        { "io.modelcontextprotocol/clientCapabilities", Json::object() }
    };
    return { { "jsonrpc", "2.0" },
             { "id", "round-trip" },
             { "method", method },
             { "params", std::move(params) } };
}

/// @brief 通过真实工具响应验证非当前网格的分拍和未量化时间。
/// @details 同一用例包含同刻红线、小节截断和曲线，防止只按段首 BPM 算拍位。
/// @return 时间与拍位同时满足协议时为真。
/// @note 读取回调只有值语义，不启动编辑器或模拟画布分拍字段。
/// 所有分数通过生产投影生成，夹具不预填响应字段。
bool verifyObjectBeatPositions()
{
    using namespace MMM::Editor;
    using MMM::TimingEffect;
    MMM::TimingInterpolation curve;
    curve.m_duration = 2;
    curve.m_endValue = 180;
    // 两条 0.75 秒红线刻意使用不同拍号与 BPM，只有后一行应该用于定位。
    // 先放它们再放零秒点，也保证反向查询不直接信任输入次序。
    const std::vector<ChartTimingPoint> points{
        { 0.75, 240, TimingEffect::BPM, 7, {}, {} },
        { 0.75, 120, TimingEffect::BPM, 3, {}, curve },
        { 0.0, 120, TimingEffect::BPM, 4, {}, {} }
    };
    const auto registry = MMM::Mcp::makeBeatmapToolRegistry(
        [&](std::size_t, std::size_t, std::string_view, ChartQueryMode) {
            ChartSnapshot chart;
            // 请求只借用固定输入。物件和派生坐标属于该次快照。
            // 秒值直接模拟已经写好的谱面，显示网格切为四分也不会改变这些数值。
            for ( const auto time :
                  { -0.1, 1.0 / 6, 1.0 / 3, 0.17321, 0.75, 1.25 } )
                chart.m_objects.push_back({ .m_type = "note", .m_time = time });
            // 起点可以无法编号，已跨入有效时间线的尾点仍应返回独立拍位。
            chart.m_objects.push_back(
                { .m_type = "hold", .m_time = -0.125, .m_duration = 1.375 });
            // 部分导入格式允许一个较早的原始尾点。原时长的符号须传递给查询层。
            chart.m_objects.push_back(
                { .m_type = "hold", .m_time = 1.25, .m_duration = -0.5 });
            // 旧路径中的断口故意保留，便于识别按前一段尾点推导段首的错误。
            // 三段覆盖有时长的节点、同秒换轨，以及落在常见网格之外的最终尾点。
            // 用已存储的段数据构造夹具，避免从编辑命令自动修好道间不连续。
            // 折线仍作为单个查询条目传输，后面的断言单独读取它的三段。
            chart.m_objects.push_back(
                { .m_type     = "polyline",
                  .m_time     = 1.0 / 6,
                  .m_segments = { { .m_type     = MMM::NoteType::HOLD,
                                    .m_time     = 0.125,
                                    .m_duration = 0.625,
                                    .m_lane     = 1,
                                    .m_id       = "hold-segment" },
                                  { .m_type       = MMM::NoteType::FLICK,
                                    .m_time       = 0.75,
                                    .m_lane       = 1,
                                    .m_trackDelta = 1 },
                                  { .m_type     = MMM::NoteType::HOLD,
                                    .m_time     = 1.25,
                                    .m_duration = 0.015,
                                    .m_lane     = 2 } } });
            annotateChartObjectBeatPositions(chart, points, 150.0);
            // 夹具中的回退速度不同于红线，若忽略红线则会改变前两条有效分数。
            return std::optional{ std::move(chart) };
        },
        {},
        {});
    // 通过真实工具分派访问，共用的 JSON 字段必须实际出现在 structuredContent
    // 中。 不借用外部服务器和图形环境，便于在网络套件中运行。
    const auto  call     = request("tools/call", { { "name", "chart_query" } });
    const auto  response = MMM::Mcp::dispatch(call.dump(), registry);
    const auto& objects  = response["result"]["structuredContent"]["objects"];
    if ( !objects.is_array() || objects.size() != 9 ) return false;
    // 条数是断言的一部分，无法确定拍号的负时间物件也应出现在页内。
    const auto& first   = objects[1]["beatPosition"];
    const auto& second  = objects[2]["beatPosition"];
    const auto& offGrid = objects[3]["beatPosition"];
    const auto& reset   = objects[4]["beatPosition"];
    const auto& curved  = objects[5]["beatPosition"];
    // 常见分数只补充识别结果，不能把微时序或原始秒值替换成最近格线。
    // JSON 中无已识别分数字段时，Lua 使用同一投影也会得到缺省键。
    // 偏移的比较容差比识别分数的容差更严，防止先吸附再回传近似值。
    // timeSeconds 来自同一页的物件原值，可用于需要精确秒数的回写接口。
    if ( objects[0].contains("beatPosition") || first["measure"] != 1 ||
         first["beat"] != 1 || first["subdivision"] != "1/3" ||
         second["subdivision"] != "2/3" || offGrid.contains("subdivision") ||
         !offGrid["beatOffset"].is_number() ||
         std::abs(offGrid["beatOffset"].get<double>() - 0.34642) > 1e-12 ||
         objects[3]["timeSeconds"] != 0.17321 )
        return false;
    // 旧小节在第 2 拍中间结束。最后一条同刻红线以三拍号开启新小节。
    // 边界上直接验证拍首，没有因旧段积分得到的半拍而跨进新拍的中间。
    // 在半秒处，线性曲线积分得到 1 + 1/16 拍，常量 120 BPM 只会得到 1 拍。
    if ( reset != Json{ { "measure", 2 },
                        { "beat", 1 },
                        { "beatOffset", 0 },
                        { "subdivision", "0/1" } } ||
         curved["measure"] != 2 || curved["beat"] != 2 ||
         curved["subdivision"] != "1/16" )
        return false;
    // 长条尾部跨过拍号变化和曲线。位置应与同一秒的普通 Note 完全相等。
    // 检查回包同时带端点秒值，使客户端可以在目标拍位缺省时继续比较时间。
    const auto& hold = objects[6];
    if ( hold.contains("beatPosition") || hold["endSeconds"] != 1.25 ||
         hold["endBeatPosition"] != curved )
        return false;
    // 负时长的端点不是区间最大值。断言其时间倒退并且命中新红线的拍首。
    // 同一红线时刻从正向与逆向到达时，应得到相同的绝对坐标。
    const auto& reversedHold = objects[7];
    if ( reversedHold["beatPosition"] != curved ||
         reversedHold["endSeconds"] != 0.75 ||
         reversedHold["endBeatPosition"] != reset )
        return false;
    const auto& polyline = objects[8];
    const auto& segments = polyline["segments"];
    if ( polyline["beatPosition"] != first || segments.size() != 3 )
        return false;
    // 第一段用独立起点而非根时间，尾点恰好落在新红线上。
    // 段 ID 和序列顺序原样保留，返回拍位不影响这条段的编辑寻址。
    if ( segments[0]["beatPosition"]["subdivision"] != "1/4" ||
         segments[0]["endBeatPosition"] != reset ||
         segments[0]["segmentId"] != "hold-segment" )
        return false;
    // 同秒的 Flick 复用同一拍位，同时能从轨差计算另一个端点的轨。
    // 因为是瞬时段，其几何终点靠 endLane 表示，不能变成第二个有时长的点。
    if ( segments[1]["beatPosition"] != reset || segments[1]["endLane"] != 2 ||
         segments[1].contains("endBeatPosition") )
        return false;
    // 路径后段的首尾都在曲线上，尾点保留连续偏移而不输出近似分数。
    // 直接使用解析积分后的预期拍内偏移，防止测试继承被测实现的取整误差。
    // 0.515 秒内曲线平均 BPM 为 127.725，累计拍数为 1.09630625。
    // 断言终点仍在小节内第 2 拍，使长条首尾各自重新选拍的规则得到覆盖。
    // 与分数字段的检查分开约束偏移，能够检测只返回常见分拍的实现。
    const auto& lastEnd = segments[2]["endBeatPosition"];
    if ( segments[2]["beatPosition"] != curved || lastEnd["measure"] != 2 ||
         lastEnd["beat"] != 2 || lastEnd.contains("subdivision") ||
         !lastEnd["beatOffset"].is_number() ||
         std::abs(lastEnd["beatOffset"].get<double>() - 0.09630625) > 1e-12 )
        return false;
    // 反向定位得到的全局拍号必须也能被正向路径寻址；截断小节剩下的拍不可访问。
    const auto rows = projectChartTimeline(points, ChartTimelineKind::Bpm);
    // 用同一份红线重新构造正向索引，故意保留已被覆盖的事件供两条路径校验。
    if ( chartWholeBeat(rows, { 2, 2 }) != 4 ||
         chartWholeBeat(rows, { 1, 3 }) || chartWholeBeat(rows, { 2, 4 }) )
        return false;
    // 单独反查无需谱面物件，同一时刻应得到与物件端点查询完全一致的字段。
    // 检查常见分拍、自由偏移、同刻红线覆盖和 BPM 曲线，避免单点入口走独立公式。
    // 通过 JSON 对照也验证省略字段的规则，不能把缺少分数改为 null。
    for ( const auto index : { 1, 2, 3, 4, 5 } ) {
        const auto& object = objects[index];
        // 从物件的原始时间查询，避免从近似网格或有理分数重建输入。
        const auto position = resolveChartBeatPosition(
            rows, 150, object["timeSeconds"].get<double>());
        if ( !position || Json(*position) != object["beatPosition"] )
            return false;
    }
    // 这里的首条红线在零秒。该负时刻仍有效，但在本谱面无法编号。
    if ( resolveChartBeatPosition(rows, 150, -0.1) ) return false;
    // 有负秒红线时，零秒前的区间也可以编号。裁掉负时间会误拒绝这个位置。
    // 120 BPM 下经过 0.25 秒是第一拍的 1/2，和红线绝对时间的正负无关。
    const auto leadInRows =
        projectChartTimeline({ { -0.75, 120, TimingEffect::BPM, 4, {}, {} } },
                             ChartTimelineKind::Bpm);
    const auto leadIn = resolveChartBeatPosition(leadInRows, 150, -0.5);
    if ( !leadIn || leadIn->m_measure != 1 || leadIn->m_beat != 1 ||
         leadIn->m_beatOffset != 0.5 )
        return false;

    // 无红线时使用首选 BPM。180 BPM 每拍为 1/3 秒，第二小节从 4/3 秒开始。
    // 单独验证缺省路径，避免场景中始终有红线而掩盖首选 BPM 没有生效。
    // 在此基础上增加 2/3 拍即 14/9 秒，用已知结果验证无红线的起点和速度。
    ChartSnapshot noTempo;
    noTempo.m_objects.push_back({ .m_type = "hold", .m_time = 14.0 / 9.0 });
    annotateChartObjectBeatPositions(noTempo, {}, 180);
    const auto& fallback = noTempo.m_objects.front().m_beatPosition;
    // 对照首选速度的回退，避免反查接口只在显式红线存在时有效。
    const auto direct = resolveChartBeatPosition({}, 180, 14.0 / 9.0);
    // 直接查看值快照，避免只覆盖有红线时写入 JSON 的路径。
    return fallback && direct && fallback->m_measure == 2 &&
           fallback->m_beat == 1 && fallback->m_numerator == 2 &&
           fallback->m_denominator == 3 && Json(*fallback) == Json(*direct);
}

/// @brief 检查 MCP 客户端可发现两种坐标，并向共用入口原样传值。
/// @note 夹具回显请求字段，换算由前面的时间线测试独立验证。
/// @details 工具注册只注入拍位查询。协议定义不应要求一个已打开的可编辑谱面，
/// 也不应要求宿主提供写入或编辑历史能力。
/// @return 仅在发现字段与两种请求都能分派时为真。
bool verifyResolveBeatTool()
{
    // 其余工具复用默认夹具以维持已发布的工具发现顺序。
    const auto registry = MMM::Mcp::makeBeatmapToolRegistry(
        {}, {}, {}, {}, {}, { .m_resolveBeat = [](const Json& arguments) {
            return arguments;
        } });
    const auto definitions = registry.list();
    // 工具即使无写入能力也应能单独注册。反查必须允许有符号源秒。
    // 数值 schema 不设零下界，客户端才可传入音频原点前的谱面时间。
    const auto& tool    = definitions.back();
    const auto& schema  = tool["inputSchema"];
    const auto& seconds = schema["properties"]["timeSeconds"];
    // 只有目录键在两种方向都必填。把拍号列为必填会阻塞反查请求。
    if ( tool["name"] != "chart_resolve_beat" ||
         tool["annotations"]["readOnlyHint"] != true ||
         schema["required"] != Json::array({ "projectKey" }) ||
         seconds["type"] != "number" || seconds.contains("minimum") )
        return false;
    // 正反查都必须保留工程键及实际坐标，工具适配层不执行量化或整秒转换。
    // 正查采用字符串分数，反查采用负小数，用两种 JSON 类型防止统一转换。
    for ( const auto& arguments :
          { Json{ { "projectKey", "3:test.osu" }, { "timeSeconds", -0.17321 } },
            Json{ { "projectKey", "3:test.osu" },
                  { "measure", 1 },
                  { "beat", 2 },
                  { "subdivision", "1/3" } } } ) {
        const auto call =
            request("tools/call",
                    { { "name", tool["name"] }, { "arguments", arguments } });
        const auto reply = MMM::Mcp::dispatch(call.dump(), registry);
        // 比较结构化内容，客户端无需从兼容文本中恢复字段类型。
        if ( reply["result"]["structuredContent"] != arguments ) return false;
    }
    return true;
}

/// @brief 跨工具和生产投影两层测试时间线，不需要启动窗口。
/// @return 指定项目条目的真实 BPM 计算结果或效果列表。
std::optional<MMM::Editor::ChartTimelineSnapshot> timelineFixture(
    std::string_view key, MMM::Editor::ChartTimelineKind kind)
{
    // 模拟工程键校验，目录本身仍经工具测试返回。
    if ( key != "3:charts/two.osu" ) return std::nullopt;
    using namespace MMM::Editor;
    // 夹具无需读盘且没有渲染器合成的曲线采样点。
    using MMM::TimingEffect;
    // 曲线采用默认线性形状；前一半的积分可由梯形面积独立算出。
    MMM::TimingInterpolation curve;
    curve.m_duration = 2;
    // 曲线终值不同于切换瞬时值，确保查询比较的是实际切换时刻。
    curve.m_endValue = 180;
    // 第 1 段整拍无变化；同 BPM 在 0.5 拍上重置；先在曲线中途以相同瞬时 BPM
    // 切换， 然后分别测试整拍和拍内的 BPM 变化。二秒曲线可以识别错误进度换算。
    // 故意使用乱序事件，因为工具承诺结果按时间排列。
    // 绿线的 kiai 由下一条红线关闭，用于比对同一时刻在两类结果中的拍位。
    auto rows = projectChartTimelineWithBeatPositions(
        { { 3.15, 180, TimingEffect::BPM, 7, 0, {} },
          { 3.25, 240, TimingEffect::BPM, 7, 0, {} },
          { 2.75, 150, TimingEffect::BPM, 7, 0, {} },
          { 1.0, 120, TimingEffect::BPM, 4, 0, {} },
          { 0.0, 120, TimingEffect::BPM, 4, 0, {} },
          { 1.25, 120, TimingEffect::BPM, 4, 0, {} },
          { 1.75, 120, TimingEffect::BPM, 3, 0, curve },
          { 0.5, 2, TimingEffect::SCROLL, {}, 1, {} },
          { 1.10, 50, TimingEffect::JUMP, {}, {}, {} },
          { 1.10, 0.5, TimingEffect::HS, {}, {}, {} },
          { 1.30, 0.25, TimingEffect::STOP, {}, {}, {} },
          { -0.1, 2, TimingEffect::SCROLL, {}, {}, {} },
          { 0.17321, 0.5, TimingEffect::HS, {}, {}, {} },
          { 2.25, 0.5, TimingEffect::HS, {}, {}, {} } },
        kind,
        120.0);
    // 使用项目键作为关闭谱面的 chartId，复用已公开的谱面选择规则。
    return ChartTimelineSnapshot{
        std::string(key), "Timeline fixture", std::string(key), "file", kind,
        std::move(rows)
    };
}

/// @brief 检查两类结果和隔离的项目键，返回细分失败码。
int checkTimeline(const Json&                   definitions,
                  const MMM::Mcp::ToolRegistry& registry)
{
    // 旧工具保持此前顺序，因此直接检查新追加成员的发现信息。
    const auto& tool = definitions[3];
    // 客户端从工具发现中获知两个必填字段，而非试错判断默认焦点。
    // 必填字段为稳定外部名称，字段顺序与文档示例一致。
    if ( tool["name"] != "chart_timeline" ||
         tool["inputSchema"]["required"] !=
             Json::array({ "projectKey", "kind" }) )
        return 19;
    // 测试请求沿用已验证的协议元数据，失败应来源于业务参数。
    auto call = request(
        "tools/call",
        { { "name", tool["name"] },
          { "arguments",
            { { "projectKey", "3:charts/two.osu" }, { "kind", "bpm" } } } });
    // 使用真实 JSON-RPC 分派核对字段，夹具只替代磁盘和会话数据。
    const auto result = MMM::Mcp::dispatch(call.dump(), registry);
    // 工具结构化内容与传输格式独立，断言不会依赖 SSE 分帧。
    const auto& data = result["result"]["structuredContent"];
    // 检查类别聚合后的数组，确保效果点不会串入红线结果。
    const auto& points = data["points"];
    // 派生范围不取整相位残差；开放末段保留起始拍号。
    // 从段首到下一红线的两个整拍给出精确范围；半拍重置则推进拍号。
    // 检查红线上新旧两套相位信息，避免用一份偏移覆盖另一份。
    if ( data["source"] != "file" || points.size() != 7 ||
         points[0]["lastBeat"] != 2 || points[0]["beatSpan"] != 2.0 ||
         points[1]["transition"] != "continuous" ||
         points[2]["transition"] != "phase_reset" ||
         points[2]["previousBeatOffset"] != -0.5 ||
         points[2]["firstBeat"] != 4 ||
         // 拍内重置的新红线位于自身的拍首，旧段偏差仍独立返回。
         points[2]["beatPosition"] != Json{ { "measure", 1 },
                                            { "beat", 4 },
                                            { "beatOffset", 0.0 },
                                            { "subdivision", "0/1" } } ||
         // 从四拍变为三拍时重新开始小节，不能用全局拍号直接表示小节内拍号。
         points[3]["beatPosition"]["measure"] != 2 ||
         points[3]["beatPosition"]["beat"] != 1 ||
         points[4]["transition"] != "phase_reset" ||
         // 曲线在该时刻只完成了一半，导出密度不会改变该值。
         points[4]["previousBpm"] != 150.0 ||
         points[4]["beatsPerMeasure"] != 7 ||
         points[5]["transition"] != "tempo_change" ||
         points[6]["transition"] != "tempo_and_phase_change" ||
         // 开放终段没有下一红线，即使存在后续音符也不会伪造右端。
         points[6].contains("endTimeSeconds") )
        return 20;

    // 效果查询保留同刻不同事件，并独立表示红线对 kiai 的清除。
    auto& args = call["params"]["arguments"];
    // 相同项目键应能独立读取另一类时间线。
    args["kind"] = "effects";
    // 两项同刻效果均从真实领域投影进入结果。
    const auto effectResult = MMM::Mcp::dispatch(call.dump(), registry);
    // 同一偏移上的 Jump 和 HS 独立保留，按类型而非时间戳去重会丢失信息。
    const auto& effects = effectResult["result"]["structuredContent"]["points"];
    // 视效值从保存格式传入，停止时间仍以秒表示而不是继承 BPM 数值。
    // 先确认种类与索引，后续位置断言才能明确对应哪条事件。
    if ( effects.size() != 8 || effects[2]["type"] != "scroll" ||
         effects[3]["type"] != "osu_effect" || effects[3]["osuEffects"] != 0 ||
         effects[4]["type"] != "jump" || effects[5]["type"] != "hs" ||
         effects[6]["type"] != "stop" || effects[6]["value"] != 0.25 )
        return 21;
    // 首条红线之前仍保留源时间；拍内偏差不改秒值，也不冒充已知分拍。
    // 这个偏移在常用分母的识别容差外，结果仍须保留连续拍数。
    const auto& offGrid = effects[1]["beatPosition"];
    if ( effects[0]["timeSeconds"] != -0.1 ||
         effects[0].contains("beatPosition") ||
         effects[1]["timeSeconds"] != 0.17321 ||
         std::abs(offGrid.value("beatOffset", -1.0) - 0.34642) > 1e-12 ||
         offGrid.contains("subdivision") )
        return 21;
    // 同秒派生特效与 BPM 查询共享新拍位，后续效果也使用被过滤的普通红线。
    // 1.25 秒的红线没有附带效果，但它将 1.30 秒的 Stop 定在新拍内。
    // Jump 和 HS 相同的拍位说明变速参数没有改变用来计算拍位的原始秒数。
    if ( effects[2]["beatPosition"]["beat"] != 2 ||
         effects[2]["beatPosition"]["subdivision"] != "0/1" ||
         effects[3]["beatPosition"] != points[1]["beatPosition"] ||
         effects[4]["beatPosition"]["subdivision"] != "1/5" ||
         effects[5]["beatPosition"] != effects[4]["beatPosition"] ||
         effects[6]["beatPosition"]["beat"] != 4 ||
         effects[6]["beatPosition"]["subdivision"] != "1/10" )
        return 21;
    // 曲线前半秒累计 1.0625 拍；换算须使用谱面速度和当前拍号。
    // 用有理数形式核对积分，固定段首 BPM 会在此误报为整拍。
    const auto& curved = effects[7]["beatPosition"];
    if ( curved["measure"] != 2 || curved["beat"] != 2 ||
         curved["subdivision"] != "1/16" )
        return 21;
    // 没有显式红线时，以同谱面首选 BPM 和默认四拍从零秒开始编号。
    // 用 180 BPM 区分实际回退值与默认速度；14/9 秒得到 4 又 2/3 拍。
    const auto fallback = MMM::Editor::projectChartTimelineWithBeatPositions(
        { { 14.0 / 9.0, 1, MMM::TimingEffect::SCROLL, {}, {}, {} } },
        MMM::Editor::ChartTimelineKind::Effects,
        180.0);
    // 夹具仅提供一个效果点，空行或缺少位置都属于回退失败。
    if ( fallback.size() != 1 || !fallback.front().m_beatPosition ) return 21;
    // 复用序列化验证回退采用与红线相同的字段和分数契约。
    const Json fallbackBeat = *fallback.front().m_beatPosition;
    if ( fallbackBeat["measure"] != 2 || fallbackBeat["beat"] != 1 ||
         fallbackBeat["subdivision"] != "2/3" )
        return 21;
    // 类别和目录键均为必填；错误查询不能通过默认值读取焦点。
    // 缺字段与错误类型同样走工具错误，不进入领域投影。
    args.erase("kind");
    if ( MMM::Mcp::dispatch(call.dump(), registry)["result"]["isError"] !=
         true )
        return 22;
    // 参数存在而值无效必须失败，防止误归到另一个类别。
    args["kind"] = "invalid";
    if ( MMM::Mcp::dispatch(call.dump(), registry)["result"]["isError"] !=
         true )
        return 23;
    // 先恢复合法类别，以隔离项目键不存在的错误。
    args["kind"] = "bpm";
    // 目录键查找失败与合法空时间线在工具结果中有不同含义。
    args["projectKey"] = "invalid";
    if ( MMM::Mcp::dispatch(call.dump(), registry)["result"]["isError"] !=
         true )
        return 24;
    return 0;
}
}  // namespace

namespace
{
/// @brief 验证桌面任务能力单独装配、提交有副作用标注、状态查询独立返回。
/// @return 非零值定位模型工具发现、提交回包和轮询契约中的失配。
int verifyStemAutomationTools()
{
    // 由测试宿主明确注入任务能力，加载真实套接字、模型或依赖无需参与此测试。
    // 报告的部署阶段独立于供客户端发现的四个谱面入口和四个音频读取入口。
    const auto registry = MMM::Mcp::makeBeatmapToolRegistry(
        {},
        {},
        {},
        {},
        { [](const Json&) -> MMM::Editor::ProjectMediaResult {
             return { { { "models", Json::array() } }, {} };
         },
          [](const Json& args) -> MMM::Editor::ProjectMediaResult {
              // 夹具仅检查工具保留请求选择，生产路径通过编辑器单独校验模型与声部。
              if ( args.value("modelId", "") != "scnet" ||
                   args["stemIds"] != Json::array({ "bass" }) )
                  return { { { "error", "Unexpected model selection." } }, {} };
              // 固定任务 ID 表示服务可以立即回包；结束请求不等价于任务已完成。
              return { { { "jobId", "7" }, { "state", "accepted" } }, {} };
          },
          // 轮询应取得原 ID，测试不允许无参时隐式查询最后一次任务。
          [](const Json& args) -> MMM::Editor::ProjectMediaResult {
              return { { { "jobId", args["jobId"] },
                         { "state", "running" },
                         { "phase", "downloadingWeights" } },
                       {} };
          } });
    // 检查工具自身的发现属性。提交有部署和缓存副作用，读取进度仍是查询。
    // 之前发布的工具顺序必须保持，以免影响已有客户端缓存目录。
    const auto list = registry.list();
    // 原只读工具保有发现顺序。仅追加的提交操作具有写入副作用。
    if ( list.size() != 11 ||
         list[8]["name"] != "audio_list_separation_models" ||
         list[9]["name"] != "audio_start_separation" ||
         list[9]["annotations"]["readOnlyHint"] != false ||
         list[10]["name"] != "audio_separation_status" ||
         list[10]["annotations"]["readOnlyHint"] != true )
        return 28;
    const auto call = [&](std::string_view name, const Json& args) {
        // 通过正常协议分派，完成的 HTTP 工具调用仍可返回后台任务正在执行。
        const auto input =
            request("tools/call", { { "name", name }, { "arguments", args } });
        return MMM::Mcp::dispatch(input.dump(), registry)["result"];
    };
    // 将模型目录键和精确声部 ID 送过 JSON，再由夹具核对收到的参数。
    // 测试选择单轨，防止注册层把非空数组重写成全模型默认输出。
    const auto start = call("audio_start_separation",
                            { { "resourceKey", "3:audio" },
                              { "modelId", "scnet" },
                              { "stemIds", Json::array({ "bass" }) } });
    // 工具层接受只意味着作业入队成功，不等待远端权重下载。
    // 结果可由同一个客户端轮询，也可以释放 HTTP 后换新连接。
    if ( start["isError"] != false ||
         start["structuredContent"]["jobId"] != "7" ||
         start["structuredContent"]["state"] != "accepted" )
        return 29;
    // 独立工具调用中查询，确认状态不会被视为前一次传输的流式尾包。
    // 夹具模拟当前仍在部署，让回包与原任务 ID 一起返回。
    const auto status = call("audio_separation_status", { { "jobId", "7" } });
    // 阶段协议使用稳定字符串，避免向外暴露 UI 的本地化显示文案。
    if ( status["structuredContent"]["jobId"] != "7" ||
         status["structuredContent"]["phase"] != "downloadingWeights" )
        return 30;
    // 全组发现和两次独立调用均成功，现有只读夹具随后继续执行。
    return 0;
}
/// @brief 验证批量入口必须成组发现，且预览、提交和结果分别分派。
/// @details 逻辑和历史由独立工程验收；此处防止客户端发现和路由的协议回归。
/// 只注入三个无状态回调，使用真实协议层走一次列表发现及每个工具的调用。
/// 夹具和实际编辑器复用装配函数，保证测试不会手工创建一个仅供测试的注册表。
/// @return 各种失败使用独立码，便于区分发现、参数契约和分派。
/// @note 旧的八项夹具继续验证只有读谱服务时可独立工作。
/// 批量工具不改变旧的谱面查询、音频能力或 MCP 版本协商。
int verifyChartEditTools()
{
    // 局部别名只用于这组可选回调；空回调不应产生一个可调用的占位工具。
    using Kind = MMM::Editor::ChartNoteTools;
    // 没有结果入口的宿主不能接纳客户端无法追踪的写请求。
    // 回显预览参数以对照原始请求，断言路由层没有改变坐标或丢失修订字段。
    const auto preview = [](const Json& args) -> Json {
        return { { "state", "prepared" }, { "received", args } };
    };
    // 表示本次调用只接受计划；它不在提交回包里声称编辑已经应用。
    const auto commit = [](const Json& args) -> Json {
        return { { "state", "accepted" }, { "operationId", args["planId"] } };
    };
    // 用可轮询的冲突作为终态，避免测试只覆盖顺利成功的一种回执。
    const auto result = [](const Json& args) -> Json {
        return { { "state", "conflict" },
                 { "operationId", args["operationId"] } };
    };
    const auto registry =
        MMM::Mcp::makeBeatmapToolRegistry({},
                                          {},
                                          {},
                                          {},
                                          {},
                                          Kind{ .m_previewEdit = preview,
                                                .m_commitEdit  = commit,
                                                .m_editResult  = result });
    // 状态回调缺失时，旧读谱能力仍应完整可用。
    const auto incomplete = MMM::Mcp::makeBeatmapToolRegistry(
        {},
        {},
        {},
        {},
        {},
        Kind{ .m_previewEdit = preview, .m_commitEdit = commit });
    // 直接检查注册表的协议定义；后半部分通过 JSON-RPC 入口独立检查派发。
    const auto definitions = registry.list();
    if ( incomplete.list().size() != 8 || definitions.size() != 11 ) return 53;
    // 每种可编辑对象都有可区分的操作形状，并且只有排队调用具备写入副作用。
    const auto& schema = definitions[8]["inputSchema"];
    // 全部变体使用同一个 op 字段区分，客户端无需试探不同的工具名。
    const auto& operations = schema["properties"]["operations"];
    const auto& variants   = operations["items"]["oneOf"];
    // 单批最多 128 项，客户端发现的容量约束必须和域层限制一致。
    // 空批次应该在形成预览前被拒绝，不进入历史。
    if ( operations["minItems"] != 1 || operations["maxItems"] != 128 )
        return 54;
    // 现有对象只能凭稳定 ID 改动，因此创建不暴露可自选的对象地址。
    // Hold 的两个端点可各自使用不同坐标，但必须在同一个变体中表达。
    // 测试以判别名核对具体类型，避免把随机操作数等同于能力覆盖。

    // 允许客户端在发现阶段看出 Hold 需要独立尾点，提交不是任意 JSON 动作通路。
    // 比较工具注解是为了防止客户端把实际写入错误列为只读可随意调用。
    if ( definitions[8]["name"] != "edit_preview" ||
         definitions[9]["name"] != "edit_commit" ||
         definitions[10]["name"] != "edit_result" ||
         schema["required"] !=
             Json::array(
                 { "chartId", "generation", "baseRevision", "operations" }) ||
         variants.size() != 53 ||
         variants[3]["properties"]["op"]["const"] != "hold.create" ||
         definitions[9]["annotations"]["readOnlyHint"] != false ||
         definitions[8]["annotations"]["readOnlyHint"] != true ||
         definitions[10]["annotations"]["readOnlyHint"] != true )
        return 54;
    // 模板应用由原生定义及锚点驱动，范围若存在则必须给出唯一上界。
    // 保留模板文件版本及点数限制，让客户端可在提交 JSON 前识别格式。
    // 一次模板调用可展开多条回执，发现层只计入一个请求变体。
    const auto& application = variants[51]["properties"];
    if ( application["op"]["const"] != "timing.apply_template" ||
         application["template"]["properties"]["version"]["const"] != 1 ||
         application["template"]["properties"]["points"]["maxItems"] != 128 ||
         application["range"]["allOf"][1]["oneOf"][1]["required"] !=
             Json::array({ "endPosition" }) )
        return 54;
    // 保速变体同时需要一个起点和一个终点，各自接受秒值或拍位。
    // 目标值使用标准 BPM 字段，由一次区间请求推导实际红绿线成员。
    // 不检查某个具体谱面是否已有参考 BPM，这属于服务层的状态校验。
    // 使用独立的端点约束证明发现结果不会把一个坐标同时解释为起点和终点。
    const auto& compensation = variants[52];
    if ( compensation["properties"]["op"]["const"] !=
             "bpm.set_with_scroll_compensation" ||
         compensation["required"] != Json::array({ "op", "bpm" }) ||
         compensation["allOf"][0]["oneOf"][0]["required"] !=
             Json::array({ "startSeconds" }) ||
         compensation["allOf"][1]["oneOf"][1]["required"] !=
             Json::array({ "endPosition" }) )
        return 54;
    // Flick 的尾轨独立于根轨；新建需要端点，删除沿用仅凭根 ID 的输入形状。
    // 折线的段 schema 用类型区分端点。只有更新允许送回旧段身份以保留属性。
    // 直接检查具体判别项，避免仓促加宽整个 JSON Schema 使无关类型接收路径字段。
    const auto& flick       = variants[6];
    const auto& createdPath = variants[9]["properties"]["segments"];
    const auto& updatedPath = variants[10]["properties"]["segments"];
    // 两类段分别有明确的端点形状，客户端可从工具列表构造嵌套输入。
    const auto& createSegments = createdPath["items"]["oneOf"];
    const auto& updateSegments = updatedPath["items"]["oneOf"];
    // 删除变体仍无几何输入；创建拒绝引用已有段 ID，更新才公开该字段。
    // 工具列表因此能区分新建路径与按原 ID 保留属性的替换。
    if ( flick["properties"]["op"]["const"] != "flick.create" ||
         flick["required"] != Json::array({ "op", "lane", "endLane" }) ||
         variants[9]["properties"]["op"]["const"] != "polyline.create" ||
         variants[11]["required"] != Json::array({ "op", "objectId" }) ||
         createdPath["minItems"] != 1 || createdPath["maxItems"] != 128 ||
         createSegments[0]["properties"]["type"]["const"] != "hold" ||
         !createSegments[0]["properties"].contains("endPosition") ||
         createSegments[0]["properties"].contains("segmentId") ||
         createSegments[1]["required"] != Json::array({ "type", "endLane" }) ||
         !updateSegments[1]["properties"].contains("segmentId") )
        return 54;
    // 时间线和音符仍属于同一个 operations 数组。BPM 命名沿用查询字段，
    // 其余事件使用 value，曲线只在支持连续段落的效果上开放。
    // 遍历每个效果的三个变体，能发现增加类型时漏掉更新或删除的回归。
    // 轨道只属于音符，效果参数也不能借用音符的身份字段。
    for ( int i = 12; i < 27; i += 3 ) {
        const auto& create   = variants[i]["properties"];
        const auto& update   = variants[i + 1]["properties"];
        const auto& erase    = variants[i + 2]["required"];
        const auto* valueKey = i == 12 ? "bpm" : "value";
        if ( create.contains("lane") || create.contains("timingId") ||
             !create.contains(valueKey) || !update.contains("position") ||
             !update.contains("timingId") || update.contains("objectId") ||
             erase != Json::array({ "op", "timingId" }) )
            return 54;
    }
    // 秒坐标允许位于音频原点之前。STOP 必须提供正数秒，避免无效冻结事件。
    // 时间原点限制与音符不同，BPM 范围仍与播放引擎的规范化边界一致。
    if ( variants[12]["properties"]["timeSeconds"].contains("minimum") ||
         variants[12]["properties"]["bpm"]["minimum"] != 0.1 ||
         variants[24]["properties"]["value"]["exclusiveMinimum"] != 0 )
        return 54;
    // 红线允许秒域曲线。拍域字段只适用于其它支持曲线的效果。
    // 同一操作名保留原有发现位置；支持曲线的变体增加字段，点编辑入口无需更换。
    // BPM 的插值终值由原值描述复用，不能用效果倍率的任意实数替代。
    // 创建需要段长，修改可只提交局部字段，清除使用 null。
    const auto& bpmCurve = variants[12]["properties"]["interpolation"];
    if ( bpmCurve["required"] != Json::array({ "duration" }) ||
         bpmCurve["properties"]["variable"]["const"] != "time" ||
         bpmCurve["properties"].contains("beat_step") ||
         bpmCurve["properties"].contains("beat_duration") ||
         variants[14]["properties"].contains("interpolation") )
        return 54;
    for ( const int index : { 15, 18, 21 } ) {
        const auto& curve = variants[index]["properties"]["interpolation"];
        const auto& patch =
            variants[index + 1]["properties"]["interpolation"]["oneOf"];
        // 查询返回的 beat_duration 无法回写；分拍分子和分母必须为正。
        // 分拍实际需要符合最终红线的预算，在协议单测中只确认成对整数形状。
        // 局部更新与新建是不同分支，防止修改密度时也被强制填写段长。
        if ( curve["properties"]["beat_step"]["items"]["minimum"] != 1 ||
             patch[0]["properties"].contains("beat_duration") ||
             patch[0].contains("required") || patch[1]["type"] != "null" )
            return 54;
    }
    // 保留 STOP 离散等待的契约，不能以空曲线制造一项虚假的清除请求。
    if ( variants[24]["properties"].contains("interpolation") ||
         variants[25]["properties"].contains("interpolation") )
        return 54;
    // 变换以正式根 ID 形成集合，一次操作可关联多条预览和回执记录。
    // 移动和复制使用有符号偏移。量化的网格由请求给出，镜像没有额外参数。
    const auto& move   = variants[27];
    const auto& copy   = variants[28];
    const auto& mirror = variants[29];
    // 检查显式网格和上限，防止分母由客户端默认为零。
    // 组内 ID 的重复约束由发现与领域同时实施。
    const auto& quantize = variants[30];
    // 量化只接受一个明确网格，防止客户端误把秒或轨偏移填进此变体。
    // 镜像同样只需根 ID 集合，方向和宽度由目标谱面决定。
    // 集合的重复身份限制应在工具发现中和实际校验一致。
    if ( move["properties"]["op"]["const"] != "objects.move" ||
         !move["properties"]["objectIds"]["uniqueItems"].get<bool>() ||
         move["anyOf"].size() != 2 ||
         copy["properties"]["op"]["const"] != "objects.copy" ||
         copy.contains("anyOf") ||
         mirror["properties"]["op"]["const"] != "objects.mirror" ||
         mirror["properties"].contains("deltaLanes") ||
         quantize["required"] !=
             Json::array({ "op", "objectIds", "divisionsPerBeat" }) ||
         quantize["properties"]["divisionsPerBeat"]["maximum"] != 192 )
        return 54;
    // 属性补丁可以单独清除绑定或改批注，根身份必填，子段身份按需提供。
    // 发现结果必须区分省略字段与显式空值，使只改一个属性的客户端可保留另一项。
    // 使用独立的输入变体，客户端无法把几何动作中的 ref 当作子段身份。
    const auto& properties = variants[31];
    const auto& edit       = properties["properties"]["edits"]["items"];
    const auto& binding    = edit["properties"]["sampleBinding"]["oneOf"];
    // 锁定资源 ID 的来源字段和可清除的形状，不用实际存在的项目通过协议单测。
    // anyOf 允许同时提供两个属性，避免把合法混合补丁错误声明为互斥字段。
    if ( properties["properties"]["op"]["const"] != "objects.set_properties" ||
         properties["required"] != Json::array({ "op", "edits" }) ||
         edit["required"] != Json::array({ "objectId" }) ||
         edit["anyOf"].size() != 2 ||
         edit["properties"]["segmentId"]["type"] != "string" ||
         binding[0]["required"] != Json::array({ "resourceId" }) ||
         binding[0]["properties"]["volume"]["minimum"] != 0 ||
         binding[1]["type"] != "null" )
        return 54;
    // 自动采样由自己的身份域寻址。创建需要锚点和资源；删除只根据身份完成。
    // 单独核对更新的任选字段，允许仅替换资源或把有符号偏移清零。
    // 追加变体不得挤掉既有能力，采样身份也不复用玩家物件的字段名。
    // 轨道上限随谱面变化，发现只声明零基下界，预览核对实际布局。
    // 创建和局部更新分别核对，避免默认值意外覆盖省略的字段。
    // 删除形状不允许传入资源等条件，重合事件仍按身份逐条寻址。
    const auto& sampleCreate = variants[32];
    const auto& sampleUpdate = variants[33];
    const auto& sampleDelete = variants[34];
    if ( sampleCreate["properties"]["op"]["const"] != "sample.create" ||
         sampleCreate["required"] !=
             Json::array({ "op", "bgmTrack", "resourceId" }) ||
         sampleCreate["properties"]["offsetMs"]["type"] != "integer" ||
         sampleCreate["properties"]["bgmTrack"]["minimum"] != 0 ||
         sampleUpdate["properties"]["op"]["const"] != "sample.update" ||
         sampleUpdate["allOf"][1]["anyOf"].size() != 6 ||
         sampleDelete["properties"]["op"]["const"] != "sample.delete" ||
         sampleDelete["required"] != Json::array({ "op", "sampleId" }) ||
         sampleDelete["properties"].contains("resourceId") )
        return 54;
    // 谱面设置通过外层基线定位，操作内不接受物件标识或另一个谱面 ID。
    // 三个域的零值规则不同，BGM 可清空而草稿至少保留一轨。
    // 写入必须带至少一个明确字段，也能在同一补丁里填齐所有设置。
    // 保持既有操作在发现列表的次序，设置变体只追加到枚举尾部。
    const auto& chartUpdate = variants[35];
    const auto& fields      = chartUpdate["properties"];
    if ( fields["op"]["const"] != "chart.update" ||
         fields["difficulty"]["type"] != "string" ||
         fields["playerLaneCount"]["maximum"] != 32 ||
         fields["bgmLaneCount"]["minimum"] != 0 ||
         fields["draftLaneCount"]["minimum"] != 1 ||
         chartUpdate["required"] != Json::array({ "op" }) ||
         chartUpdate["anyOf"].size() != 7 || fields.contains("chartId") )
        return 54;
    // 逐项核对操作判别字段，保证四类草稿的三种动作可被客户端正确发现。
    // 以已有玩家变体推导草稿名称，同时锁定追加的顺序和前缀。
    for ( std::size_t i = 0; i < 12; ++i ) {
        const auto& formal = variants[i]["properties"]["op"]["const"];
        const auto& draft  = variants[36 + i]["properties"]["op"]["const"];
        if ( draft != "draft." + formal.get<std::string>() ) return 54;
    }
    // 创建身份由服务分配；更新和删除只识别 draftId。
    // 左界随布局变化，发现阶段只固定靠右的草稿列。
    for ( std::size_t i = 0; i < 12; i += 3 ) {
        const auto& create = variants[36 + i]["properties"];
        const auto& update = variants[37 + i];
        const auto& erase  = variants[38 + i];
        if ( create["lane"]["maximum"] != -1 ||
             create["lane"].contains("minimum") || create.contains("draftId") ||
             update["properties"].contains("objectId") ||
             update["required"] != Json::array({ "op", "draftId" }) ||
             erase["required"] != Json::array({ "op", "draftId" }) )
            return 54;
    }
    // 独立 Flick 和折线的横段各有终点约束，根轨的测试无法覆盖它们。
    // 创建路径没有可复用的段，更新时才公布已有段 ID。
    // 按负轨边界校验形状，不需要从工程加载实体或宽度。
    // 更新路径可复用子段 ID，用于保留原段的采样绑定和批注。
    // 本断言只核对 schema，轨道和旧段的可达性由运行时预览处理。
    // 发现中的左界不写死，以同批 chart.update 的最终宽度为准。
    // 负号也适用于独立横键，避免客户端误用玩家区的终点字段定义。
    const auto& draftPath =
        variants[46]["properties"]["segments"]["items"]["oneOf"];
    const auto& newPath =
        variants[45]["properties"]["segments"]["items"]["oneOf"];
    if ( variants[42]["properties"]["endLane"]["maximum"] != -1 ||
         draftPath[1]["properties"]["endLane"]["maximum"] != -1 ||
         newPath[1]["properties"].contains("segmentId") ||
         !draftPath[1]["properties"].contains("segmentId") )
        return 54;
    // 只允许编辑原生支持的来源域，未知来源和整体 null 替换不在发现契约内。
    // 字段级 null 区分删除属性与写入空文本，整个来源必须是对象。
    // 发现结果必须能直接构造 chart.update。普通 metadata 的同名文本字段
    // 仍保留原有 schema，来源属性组不会在客户端被误展平成通用字段。
    const auto& format = fields["formatMetadata"];
    if ( format["additionalProperties"] != false ||
         format["properties"].size() != 4 ||
         format["properties"]["bms"]["additionalProperties"]["type"] !=
             Json::array({ "string", "null" }) )
        return 54;
    // 创建目标能区分时间戳、正式根及嵌套段、采样；不会混用三种身份。
    // 附加的是独立变体，保留已有设置、轨道与物件操作的原索引。
    // 这里检查实际 tools/list 回包，避免协议层在序列化时丢弃专用字段。
    const auto& annotation = variants[48]["properties"];
    const auto& targets    = annotation["target"]["oneOf"];
    if ( annotation["op"]["const"] != "annotation.create" ||
         annotation["content"]["maxLength"] != 8192 ||
         annotation.contains("annotationId") || targets.size() != 3 ||
         targets[0]["properties"]["kind"]["const"] != "timestamp" ||
         targets[1]["required"] != Json::array({ "kind", "objectId" }) ||
         !targets[1]["properties"].contains("segmentId") ||
         targets[2]["required"] != Json::array({ "kind", "sampleId" }) )
        return 54;
    // 现有批注只写正文，更新不会覆盖作者或移到另一个目标。
    // 删除仍使用批注的稳定 ID，不需要提供回退锚点或别的完整旧值。
    // 这两种变体共有 annotationId，正文只在更新时出现。
    // 检查形状即可覆盖 tools/list；目标是否仍有效则属于独立工程实测。
    if ( variants[49]["properties"]["op"]["const"] != "annotation.update" ||
         variants[49]["required"] !=
             Json::array({ "op", "annotationId", "content" }) ||
         variants[49]["properties"].contains("target") ||
         variants[49]["properties"].contains("author") ||
         variants[50]["properties"]["op"]["const"] != "annotation.delete" ||
         variants[50]["required"] != Json::array({ "op", "annotationId" }) ||
         variants[50]["properties"].contains("content") )
        return 54;
    // 从 MCP 请求包络调用，确保客户端字段不会在 JSON 路由转换过程中丢失。
    // 每次调用重新构造请求，结果不依赖前一个 HTTP 连接保持开启。
    const auto call = [&](const char* name, Json args) -> Json {
        return MMM::Mcp::dispatch(
            request("tools/call",
                    { { "name", name }, { "arguments", std::move(args) } })
                .dump(),
            registry)["result"]["structuredContent"];
    };
    // 保留调用者提供的准确布局和基线，终态冲突仍属于可读取的回执。
    // 演示夹具故意传具体 Hold 操作，能发现把 operations
    // 内部重编码成文本的回归。 此处无需实际渲染谱面或启动 HTTP
    // 监听，端到端几何由独立项目验证。
    const Json arguments{ { "chartId", "chart" },
                          { "generation", "2" },
                          { "baseRevision", 13 },
                          { "operations",
                            Json::array({ Json{ { "op", "hold.create" },
                                                { "lane", 1 },
                                                { "timeSeconds", 1.0 },
                                                { "endSeconds", 2.0 } } }) } };
    // 使用同一个 ID 贯通排队和失败结果；冲突应始终出现在结构化成功包络内。
    // 验证只读查询和实际提交的参数键没有反置，否则客户端重试会丢失计划身份。
    if ( call("edit_preview", arguments)["received"] != arguments ||
         call("edit_commit", { { "planId", "edit-1" } })["operationId"] !=
             "edit-1" ||
         call("edit_result", { { "operationId", "edit-1" } })["state"] !=
             "conflict" )
        return 55;
    // 不借用未开启的编辑状态，旧的只读发现测试可在同一进程接着运行。
    return 0;
}
}  // namespace

/// @brief 通过实际 JSON 入口验证只读工具发现、结果及错误语义。
/// @details 谱面来源使用计数回调。通过次数判断参数无效时不会访问会话。
int main()
{
    // 拍位用例使用独立注册表，避免污染下方协议分派的调用计数。
    if ( !verifyObjectBeatPositions() ) return 56;
    // 工具发现与底层拍位换算分别报告，便于区分协议和算法问题。
    if ( !verifyResolveBeatTool() ) return 69;
    // 有无自动化能力分别构造实例，不提供长图的旧宿主仍应只发现八项。
    // 之后的既有测试继续验证该实例不含未注入的写任务。
    if ( const int failed = verifyStemAutomationTools() ) return failed;
    if ( const int failed = verifyChartEditTools() ) return failed;
    // 计数同时判定非法请求是否绕过校验进入谱面接口。
    int  reads     = 0;
    bool available = true;
    // 捕获回调收到的页宽，响应条数由小夹具决定，不能用于判断参数是否被改写。
    std::size_t requestedLimit = 0;
    std::string requestedKey;
    // 记录读取器实际收到的模式，以区别参数校验和领域读取。
    auto       requestedMode = MMM::Editor::ChartQueryMode::All;
    const auto registry      = MMM::Mcp::makeBeatmapToolRegistry(
        [&](std::size_t                 offset,
            std::size_t                 limit,
            std::string_view            key,
            MMM::Editor::ChartQueryMode mode)
            -> std::optional<MMM::Editor::ChartSnapshot> {
            // 无 key 的旧工具仍调用相同夹具，回调可按选择返回不同来源。
            requestedKey = key;
            // 包括兼容调用在内，每次都应携带清楚的查询枚举。
            requestedMode  = mode;
            requestedLimit = limit;
            ++reads;
            if ( !available ) return std::nullopt;
            // 同一份夹具可同时验证元数据和页结果各自应读到的字段。
            MMM::Editor::ChartSnapshot chart{
                { "chart-1", "open-3", 42, "测试谱面", 4 }, 1, true, {}
            };
            // 仅上下文调用不要求物件页，查第一页才附带最小音符数据。
            if ( offset == 0 && limit != 0 )
                chart.m_objects.push_back(
                    { "note", 2.0, 0.0, 3, false, false });
            // 模拟命中未打开谱面，文件来源应通过结构化结果交付。
            if ( !key.empty() ) {
                chart.m_projectKey = key;
                chart.m_source     = "file";
            }
            // 可见统计与原全谱口径有独立字段，测试不能用页长推断匹配总数。
            if ( mode == MMM::Editor::ChartQueryMode::Visible )
                chart.m_viewport =
                    MMM::Editor::ChartViewport{ { 1.5, 2.5 }, 1 };
            return chart;
        },
        []() -> std::optional<MMM::Editor::ProjectChartCatalog> {
            // 目录同时含已打开焦点和未打开谱面。后者不应凭空得到实时会话信息。
            return MMM::Editor::ProjectChartCatalog{
                "Project",
                "chart-1",
                { { "one.osu",
                    "one.osu",
                    "3:one.osu",
                    "osu",
                    "chart-1",
                    true,
                    "Focus",
                    4,
                    false },
                  { "two.osu", "charts/two.osu", "3:charts/two.osu", "osu" } }
            };
        },
        timelineFixture,
        { {},
          {},
          {},
          [](const Json& args) -> MMM::Editor::ProjectMediaResult {
              // 二进制夹具跨越 Base64 的三个字节分组，并含一个嵌入的零字节。
              if ( args.value("resourceKey", "") != "3:master" )
                  return { { { "error", "Unknown main audio." } }, {} };
              return { { { "source", "original" }, { "frameCount", 1 } },
                       std::string("RIFF\0", 5) };
          },
          [](const Json& args) -> MMM::Editor::ProjectMediaResult {
              // 使用协议夹具隔离传输逻辑。真实 PNG 的压缩和像素由画布测试验证。
              // 特意在失败时也携带非空的二进制残片，验证适配器按错误位丢弃，
              // 不能仅凭字节串非空就把不可用的图片发送给客户端。
              if ( args.value("projectKey", "") == "expired" )
                  return { { { "error", "Unknown chart." } }, {}, "partial" };
              // 回传原始参数以检查路由不会把谱面时间改成音频帧坐标，
              // 也不会因为两个工具都用秒数就把长图按音频的区间规则处理。
              auto metadata     = args;
              metadata["width"] = 1;
              // 首字节超出有符号 char 的正范围，尾部零字节要求使用显式长度。
              // 数据长度不能整除三，预期 Base64 结果还应带一个填充符。
              return { std::move(metadata), {}, std::string("\x89PNG\0", 5) };
          } });
    // 使用编码后的消息进入公开入口，确保 Unicode 和结构类型经由 JSON 解析。
    // 每次调用都建立新的解析树，同一读取器也不会产生协议会话。
    const auto dispatch = [&](const Json& message) {
        return MMM::Mcp::dispatch(message.dump(), registry);
    };

    // 工具列表可直接调用，发现能力随后仍返回相同的版本及服务身份。
    const auto tools = dispatch(request("tools/list"));
    // 正常调用的名字取自本次发现结果，以验证目录与分派没有发生漂移。
    // 发现增加时间线能力，也须保留只读标记与旧有上下文工具。
    // 只有标准结果的 tools 数组用于组装后续调用。
    const auto& definitions = tools["result"]["tools"];
    // 确认目录只包含明确登记的能力，后续测试不依赖伪造的列表条目。
    // 新工具追加到现有目录，协议也继续发现全部已发布的旧工具。
    if ( !definitions.is_array() || definitions.size() != 9 ) return 1;
    // 区间参数由音频和谱面长图共用，只有音频必须显式选择资源。
    // 独立检查两份 required，避免共用适配器后把 resourceKey 带入长图。
    if ( definitions[4]["name"] != "project_resources" ||
         definitions[5]["name"] != "chart_settings" ||
         definitions[6]["name"] != "audio_list_stems" ||
         definitions[7]["name"] != "audio_slice" ||
         definitions[7]["inputSchema"]["required"] !=
             Json::array({ "resourceKey", "startSeconds", "endSeconds" }) )
        return 25;
    // 下游可能直接按工具发现表生成输入框。缺省列长、网格与倍率均应和实际导出一致。
    // 这里保留字段的数值类型，防止生成器把合法的小数倍率约束成整数。
    const auto& schema  = definitions[8]["inputSchema"];
    const auto& options = schema["properties"];
    // 图片由程序直接返回，任何文件路径都不属于工具输入契约。
    // 限定只读能力，避免客户端将一次查看排列的调用误判为持久化编辑。
    if ( definitions[8]["name"] != "chart_export_long_image" ||
         definitions[8]["annotations"]["readOnlyHint"] != true ||
         schema["required"] != Json::array({ "startSeconds", "endSeconds" }) ||
         schema["additionalProperties"] != false || options.contains("path") ||
         options["columnSeconds"]["default"] != 15 ||
         options["columnSeconds"]["maximum"] != 600 ||
         options["drawBeatLines"]["default"] != true ||
         options["timelineZoomPercent"]["type"] != "number" ||
         options["timelineZoomPercent"]["default"] != 100 ||
         options["timelineZoomPercent"]["minimum"] != 1 ||
         options["timelineZoomPercent"]["maximum"] != 1000 )
        return 70;
    // 通过发现后的工具名走同一分派路径，避免脱离公共结果 envelope
    // 测私有编码函数。 夹具的 frameCount 代表结构化数据，而 PCM
    // 表示只存在于第二个内容块。
    // 参数类型和范围由生产读取器负责，本测试只验证适配层保持输入和媒体键的契约。
    // 用固定字节序列检查尾组填充和零字节，测试与宿主机实际音频格式无关。
    // 结构化字段可独立由客户端查询，Base64 只在标准内容数组中出现。
    const auto clip =
        dispatch(request("tools/call",
                         { { "name", "audio_slice" },
                           { "arguments",
                             { { "resourceKey", "3:master" },
                               { "startSeconds", 0 },
                               { "endSeconds", 0.1 } } } }))["result"];
    // 文本和结构化元数据独立，音频只出现一次且不截断零字节。
    if ( clip["isError"] != false ||
         clip["structuredContent"]["frameCount"] != 1 ||
         clip["content"].size() != 2 ||
         clip["content"][1] != Json({ { "type", "audio" },
                                      { "mimeType", "audio/wav" },
                                      { "data", "UklGRgA=" } }) )
        return 26;
    // 失效资源通过工具错误返回，仍然保留原工具调用的响应结构。
    // 该情况下无音频内容，也不能产生可能被误解为成功的结构化元数据。
    // 失败夹具只返回领域错误；该对象不能从正常结果中遗留音频内容。
    // 校验失败也以普通工具结果交给调用端，客户端仍可继续使用同一连接。
    const auto badClip = dispatch(request(
        "tools/call",
        { { "name", "audio_slice" },
          { "arguments", { { "resourceKey", "expired" } } } }))["result"];
    if ( badClip["isError"] != true || badClip.contains("structuredContent") ||
         badClip["content"].size() != 1 )
        return 27;
    // 长图保留结构化尺寸，并把含零字节 PNG 编为一个 image/png 内容项。
    // 使用非默认分列、网格和小数倍率，任何遗漏字段都会改变回传对象。
    // 片段从负偏移开始，覆盖普通音频切片无法表达的谱面引导区间。
    const Json imageArgs{
        { "projectKey", "3:chart" }, { "startSeconds", -2.0 },
        { "endSeconds", 39.0 },      { "timelineZoomPercent", 25.5 },
        { "columnSeconds", 9 },      { "drawBeatLines", false }
    };
    // 用这次发现的名称执行，确保 schemas 与实际分派表指向同一个实例。
    const auto image =
        dispatch(request("tools/call",
                         { { "name", definitions[8]["name"] },
                           { "arguments", imageArgs } }))["result"];
    // 元数据只包含读取器的结构化输出，不重复嵌入 Base64 以免放大响应。
    // 另一个内容项是正常客户端可读的文本，两项之外不能再追加音频或附件。
    // 这里使用手工构造的响应预期，不调用生产编码器生成测试基准。
    // 原始数据中的 0x89 与末尾空字节均应在跨客户端传输后无损保留。
    auto expected     = imageArgs;
    expected["width"] = 1;
    if ( image["isError"] != false || image["structuredContent"] != expected ||
         image["content"][0]["type"] != "text" ||
         image["content"].size() != 2 ||
         image["content"][1] != Json({ { "type", "image" },
                                       { "mimeType", "image/png" },
                                       { "data", "iVBORwA=" } }) )
        return 71;
    // 领域错误绝不追加已经生成的图片字节。
    // 即使之前的调用成功，本次失败只应包含工具错误文本。
    // 过期键由宿主判断，不属于 JSON-RPC 格式错误，仍有 result 包络。
    const auto badImage =
        dispatch(request("tools/call",
                         { { "name", "chart_export_long_image" },
                           { "arguments",
                             { { "projectKey", "expired" },
                               { "startSeconds", 2.0 },
                               { "endSeconds", 9.0 } } } }))["result"];
    if ( badImage["isError"] != true ||
         badImage.contains("structuredContent") ||
         badImage["content"].size() != 1 )
        return 72;
    // 新增媒体工具不能改变原工具顺序。后续的名称、参数及权限断言保持原有覆盖。
    // 此处未启动真实服务，网络传输授权仍由原协议入口和实际客户端回归覆盖。
    const auto& tool = definitions[0];
    if ( tools["id"] != "round-trip" || tool["name"] != "chart_context" ||
         tool["inputSchema"]["additionalProperties"] != false ||
         tools["result"]["ttlMs"] != 0 ||
         tools["result"]["cacheScope"] != "private" ||
         tools["result"].contains("nextCursor") )
        return 1;

    // 客户端可晚些发现能力，服务不应要求先完成连接握手。
    const auto discover = dispatch(request("server/discover"));
    // 发现结果里的协议版本可直接用于后续请求的元数据。
    // 服务端登记了 tools 能力，客户端可据此发出 tools/list。
    if ( discover["result"]["supportedVersions"] !=
             Json::array({ "2026-07-28" }) ||
         !discover["result"]["capabilities"]["tools"].is_object() )
        return 2;

    // 成功时将同一版谱面的字段作为结构化结果，并给旧渲染器可读的文本内容。
    const auto call   = request("tools/call", { { "name", tool["name"] } });
    const auto result = dispatch(call);
    // 协议层的完成结果包着工具结果，客户端可在统一入口处理。
    // 四个读取字段与修订组合应来自同一次快照，而非多个回调结果。
    // 成功结果中的信息来自同一份快照，版本号与会话修订各自独立。
    const auto& context = result["result"]["structuredContent"];
    if ( result["result"]["resultType"] != "complete" ||
         context["chartId"] != "chart-1" || context["generation"] != "open-3" ||
         context["title"] != "测试谱面" || context["playerLaneCount"] != 4 ||
         context["revision"] != 42 || context["schemaVersion"] != 1 ||
         reads != 1 )
        return 3;
    // 文本和结构化内容应该能互相还原，且共用同一份领域 schema。
    // 比较解析后的 JSON，字段顺序不属于领域结果契约。
    const auto serialized =
        result["result"]["content"][0]["text"].get<std::string>();
    if ( Json::parse(serialized, nullptr, false) != context ) return 4;

    // 工具参数错误与 JSON-RPC 错误各自归位，二者都不能触发谱面读取。
    // 发送路径字段模拟客户端试图自行选择快照，即使路径存在也应被拒绝。
    const auto invalidArgs =
        dispatch(request("tools/call",
                         { { "name", "chart_context" },
                           { "arguments", { { "path", "/ignored" } } } }));
    // 用路线中未来的写入类工具名验证未登记能力暂不可执行。
    const auto unknownTool =
        dispatch(request("tools/call", { { "name", "chart_export" } }));
    if ( invalidArgs["result"]["isError"] != true ||
         unknownTool["error"]["code"] != -32602 || reads != 1 )
        return 5;

    // 每次调用独立取快照，读权限被撤回后响应不携带上次的谱面身份。
    // 在同一服务实例上撤回授权，用同样的请求覆盖重新计算可见性。
    available         = false;
    const auto absent = dispatch(call);
    // 客户端可读到失败原因，但服务器不给出任何之前已经返回过的谱面字段。
    if ( absent["result"]["isError"] != true ||
         absent["result"].contains("structuredContent") || reads != 2 )
        return 6;

    // 版本冲突提供协商信息，缺少元数据属于参数错误而非版本不匹配。
    // 只调换协议版本，其余字段均保持合法，避免得到无关的参数错误。
    // 客户端依据 supported 列表决定是否能找到共同版本。
    const auto metaKey      = "io.modelcontextprotocol/protocolVersion";
    auto       wrongVersion = call;
    wrongVersion["params"]["_meta"][metaKey] = "2030-01-01";
    // 版本错误在解析工具名之前产生，能力发现和工具调用遵循同一规则。
    const auto versionError = dispatch(wrongVersion);
    auto       missingMeta  = call;
    // 仅移除 _meta，保留业务参数以覆盖逐请求校验。
    missingMeta["params"].erase("_meta");
    if ( versionError["error"]["code"] != -32022 ||
         versionError["error"]["data"]["supported"] !=
             Json::array({ "2026-07-28" }) ||
         dispatch(missingMeta)["error"]["code"] != -32602 )
        return 7;

    // 单向消息不产生响应。破损输入和批量包络依照协议单独报告。
    auto notification = call;
    // 使用有意义的工具名测试单向消息，避免仅因未知方法没有副作用。
    // 通知保留参数和工具名，唯一区别是它没有可供回传的请求 ID。
    notification.erase("id");
    // 批量消息是无效请求，截断的 JSON 需要单独报告解析失败。
    if ( !dispatch(notification).is_null() ||
         dispatch(Json::array({ call }))["error"]["code"] != -32600 ||
         MMM::Mcp::dispatch("{", registry)["error"]["code"] != -32700 ||
         reads != 2 )
        return 8;
    // 数字 ID 探活应回显相同类型；探活无需授权读取器。
    auto ping       = request("ping");
    ping["id"]      = 17;
    const auto pong = dispatch(ping);
    // 浮点 ID 虽然可解析为 JSON 数字，但不符合 MCP 请求标识类型。
    ping["id"]           = 1.5;
    const auto invalidId = dispatch(ping);
    if ( pong["id"] != 17 || pong["result"]["resultType"] != "complete" ||
         !invalidId["id"].is_null() || invalidId["error"]["code"] != -32600 ||
         reads != 2 )
        return 9;

    // 分页工具返回共享快照中同一批次的未保存状态及物件。
    available = true;
    // 调用客户端发现的第二个工具以验证不同入参能经同一分派到达。
    const auto query = request(
        "tools/call",
        { { "name", "chart_query" }, { "arguments", { { "limit", 1 } } } });
    const auto page = dispatch(query);
    // 采样时间使用秒，玩家轨道是零基索引。
    // 测试成功页的对象内容，不只看 RPC 是否返回。
    // 读取页与未保存标记来自一个共同数据源，便于 Lua 和 MCP 使用同一语义。
    // 工具查询不需要建立连接状态或为先前的上下文请求分配句柄。
    const auto& pageData = page["result"]["structuredContent"];
    // 统计值来自同一份夹具快照，读取计数确保查询只调用一次。
    if ( pageData["dirty"] != true || pageData["objects"][0]["lane"] != 3 ||
         pageData["objects"][0]["timeSeconds"] != 2.0 || reads != 3 )
        return 10;
    // 路由头与工具名称不一致时，必须在快照读取前拒绝请求。
    // 使用另一条合法工具名构造不一致，避免仅因名称未知而触发错误。
    const MMM::Mcp::RequestHeaders wrongHeaders{ "tools/call",
                                                 "chart_context",
                                                 "2026-07-28" };
    const auto                     rejected =
        MMM::Mcp::dispatch(query.dump(), registry, &wrongHeaders);
    // 失败时保留不同退出码，以便定位是页输出还是路由校验。
    if ( rejected["error"]["code"] != -32020 || reads != 3 ) return 11;

    // 校验目录中关闭的谱面保留选择键，焦点仍关联现有 chart_context 标识。
    // 工具发现之后直接调用目录，不依赖先读取焦点上下文。
    const auto catalog =
        dispatch(request("tools/call", { { "name", "project_charts" } }));
    // 目录字段从正式工具结果读取，测试夹具不能绕过 JSON 的字段省略逻辑。
    const auto& resultData = catalog["result"]["structuredContent"];
    // 第二个条目保持关闭，防止测试只覆盖焦点谱面。
    const auto& entry = resultData["charts"][1];
    // 顶层标识必须与条目中的焦点相符，避免客户端根据位置猜测。
    // 关闭条目省略 dirty，客户端能够区分干净的会话和关闭的文件。
    // 原样使用目录键可覆盖带子目录的选择值。
    if ( resultData["focusedChartId"] != "chart-1" ||
         resultData["charts"][0]["focused"] != true || entry["open"] != false ||
         entry.contains("dirty") || entry["projectKey"] != "3:charts/two.osu" )
        return 12;
    // 将发现值原样传回，确认查询分派不会悄悄读取焦点谱面。
    auto selected                                 = query;
    selected["params"]["arguments"]["projectKey"] = entry["projectKey"];
    const auto lookup                             = dispatch(selected);
    // 检查回调获得的原值和客户端看到的来源，分别覆盖入参与出参。
    if ( requestedKey != "3:charts/two.osu" ||
         lookup["result"]["structuredContent"]["source"] != "file" )
        return 13;
    // 非法键必须在领域读取前拒绝，同一目录键用于下一页时继续传入。
    // 显式空字符串不代表省略参数，以免错误选择悄悄查到另一张谱面。
    // 复用已通过的请求，只改变目录键以隔离校验行为。
    selected["params"]["arguments"]["projectKey"] = "";
    // 回调计数确认空键在触发任何读取前被拒绝。
    if ( dispatch(selected)["result"]["isError"] != true || reads != 4 )
        return 14;

    // 发现结果允许客户端区分缺省页宽和需要显式请求的大页。
    const auto& limitSchema =
        definitions[1]["inputSchema"]["properties"]["limit"];
    // 用字面量锁定公开契约，防止实现和测试同时继承错误的常量。
    if ( limitSchema["default"] != 65'536 ||
         limitSchema["maximum"] != 1'000'000 )
        return 15;

    // 对象页与时间线是独立能力，显式页宽不会改变后面的时间线结果。
    // 夹具只有一个物件。记录实际传给领域层的页宽，避免为测试分配百万物件。
    auto  boundary = query;
    auto& args     = boundary["params"]["arguments"];
    // 删除字段来验证缺省语义，传 null 或显式传 65,536 都不能覆盖这条路径。
    args.erase("limit");
    if ( dispatch(boundary)["result"]["isError"] != false ||
         requestedLimit != 65'536 || reads != 5 )
        return 16;
    // 精确上限应被转发，避免客户端在合法最大值上撞到执行器旧限制。
    args["limit"] = 1'000'000;
    if ( dispatch(boundary)["result"]["isError"] != false ||
         requestedLimit != 1'000'000 || reads != 6 )
        return 17;
    // 上限按物件计数，与请求中的 JSON 字节数没有关系。
    // 多一个物件就拒绝，并确认仍未进入编辑器读取回调。
    // 两个边界请求只改变 limit，其他路由和版本条件保持一致。
    args["limit"] = 1'000'001;
    if ( dispatch(boundary)["result"]["isError"] != true || reads != 6 )
        return 18;

    // 测试新模式通过原工具入口，并保留旧查询的返回形状。
    // 查全谱时不增加 viewport，避免原有调用把全谱总量误认成画布总量。
    if ( pageData.contains("viewport") ||
         definitions[1]["inputSchema"]["properties"]["mode"]["default"] !=
             "all" )
        return 25;
    // 同一请求校验中只加入 mode，观察原 offset 和 limit 行为。
    auto  viewportCall   = query;
    auto& viewportArgs   = viewportCall["params"]["arguments"];
    viewportArgs["mode"] = "visible";
    // 页对象和值元数据共同跨过工具序列化边界。
    const auto visibleResult = dispatch(viewportCall);
    // 视野需要三个字段，不能把页长度作为区域的总量。
    const auto& visible = visibleResult["result"]["structuredContent"];
    if ( requestedMode != MMM::Editor::ChartQueryMode::Visible ||
         visible["viewport"] != Json{ { "startSeconds", 1.5 },
                                      { "endSeconds", 2.5 },
                                      { "objectCount", 1 } } ||
         // 可见返回仍包含原有页对象字段，调用方可复用解析器。
         visible["objects"].size() != 1 || reads != 7 )
        return 26;
    // 显式项目键属于全谱查询，不能用来读取背景画布的旧范围。
    viewportArgs["projectKey"] = "3:one.osu";
    if ( dispatch(viewportCall)["result"]["isError"] != true || reads != 7 )
        return 27;
    // 错误模式用数字覆盖，检验发现声明与执行校验都采用字符串。
    viewportArgs.erase("projectKey");
    viewportArgs["mode"] = 42;
    // 失败在调用读取器前发生，不得静默以全谱读取非法模式。
    if ( dispatch(viewportCall)["result"]["isError"] != true || reads != 7 )
        return 28;

    // CTest 以独立进程运行此入口，避免读取器或计数影响其他套件用例。
    // 返回码直接交给 CTest，测试运行不需要启动应用或配置网络权限。
    // 所有断言共用一个只读夹具，测试结束后没有会话状态需要复位。
    // 将领域检查置于原对象查询测试后，使原退出码仍能单独定位。
    // 新测试独立返回退出码，仍用同一个服务实例验证发现与调用。
    return checkTimeline(definitions, registry);
}
