#include "ChartNoteTool.h"

#include "Tool.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include "mmm/note/Note.h"
#include "mmm/timing/BpmNormalization.h"
#include "mmm/timing/TimingInterpolation.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

/// @file ChartNoteTool.cpp
/// @brief 定义拍位读取、Notes 提交和回执查询的 MCP 适配器。
/// @details 每个对象绑定一个域服务。工具列表可以发布其参数与副作用，
/// 执行器不读取 HTTP 连接、编辑器线程、ECS 或脚本虚拟机。
namespace MMM::Mcp
{
namespace
{
/// @brief 仅用于描述 schema 和结构化回包的 JSON 值。
using Json = nlohmann::json;

/// 工具注册只保留函数地址，由宿主确保回调的运行环境随服务存活。
/// 客户端可用读工具获得秒坐标后再决定是否走写入工具。
/// 这两个请求彼此独立，调用查询不会隐式提交操作。
/// @brief 三种入口共享参数定义和回包策略，依赖各自独立的领域操作。
enum class NoteToolKind { Resolve, Add, Status };

/// @brief 适配器只负责 MCP 的工具发现、schema 和结构化回包。
/// @details 发现与执行使用同一实例，不能用查询入口转交写回调。
/// 工具形状和只读标记只取决于构造时的种类，客户端参数不会改变工具职责。
class ChartNoteTool final : public Tool
{
public:
    /// @brief 名称、说明和只读提示随工具实例固定。
    /// @details 发现结果说明调用工具是否改动当前谱面。
    /// 动态会话状态属于域层，不作为注册表状态常驻。
    /// @param name MCP 协议中的稳定方法名。
    /// @param description 描述输入、应用和查询流程的简短可发现文本。
    /// @param kind 决定参数对象和只读注解。
    /// @param callback 对应该能力的稳定域入口，调用期不持有状态对象。
    ChartNoteTool(std::string_view name, std::string_view description,
                  NoteToolKind kind, Editor::ChartNoteTool callback)
        : Tool(name, description, kind != NoteToolKind::Add)
        , m_kind(kind)
        , m_callback(callback)
    {
    }

    /// @brief 描述拍号的整数坐标、分数字符串与秒坐标选项。
    /// @details 单 Note
    /// 和批量工具共享小节、拍和分拍含义；单次工具保留已发布的扁平字段。
    /// 单次入口看不到批量计划及其状态，因此不会误把计划 ID 当作旧操作编号。
    /// @return 参数名到 schema 的映射，由基类封装成完整对象。
    /// @note 互斥模式由共享服务校验，Lua 也不能绕过。
    Json parameters() const override
    {
        const Json key{ { "type", "string" }, { "minLength", 1 } };
        // 回执轮询只需要提交返回的字符串标识。
        if ( m_kind == NoteToolKind::Status ) return { { "operationId", key } };
        // 整数坐标范围与域层解析一致；定义时不会访问当前谱面。
        // 分拍保留字符串，避免 schema 激励客户端先计算近似浮点值。
        const Json index{ { "type", "integer" },
                          { "minimum", 1 },
                          { "maximum", 1'000'000 } };
        Json params{ { "measure", index },
                     { "beat", index },
                     { "subdivision",
                       { { "type", "string" },
                         { "pattern", "^[0-9]+/[0-9]+$" },
                         { "description",
                           "Offset within the beat, e.g. 1/16 of a beat; omit "
                           "for beat start." } } } };
        // 查询使用目录键，创建仅允许明确指定已打开的模型代次。
        if ( m_kind == NoteToolKind::Resolve ) {
            // 目录键支持未打开项，和写入必须绑定打开代次不同。
            params["projectKey"] = key;
            // 反查的时间属于谱面坐标。零秒之前也可能有有效红线。
            // 查询回显源时间，schema 保留小数精度以供后续精确定位。
            params["timeSeconds"] = {
                { "type", "number" },
                { "description",
                  "Reverse lookup of the actual beatPosition. Use signed "
                  "chart seconds without measure, beat or subdivision." }
            };
        } else {
            // 代次使用字符串，旧的宿主句柄或时间戳不能替代这一字段。
            // 精确秒和拍号可择一，二者同时提交由域入口拒绝。
            params["chartId"]     = key;
            params["generation"]  = key;
            params["lane"]        = { { "type", "integer" }, { "minimum", 0 } };
            params["timeSeconds"] = {
                { "type", "number" },
                { "minimum", 0 },
                { "description",
                  "Exact chart seconds; mutually exclusive with measure, beat "
                  "and subdivision." }
            };
        }
        return params;
    }

    /// @brief 两种坐标择一，领域入口统一校验参数组合。
    /// @return 发现协议公开的固定必填字段，分拍在两种入口中都可省略。
    /// @note 定位和创建的两种坐标都需择一；字段描述说明该条件。
    Json requiredParameters() const override
    {
        // 回执与提交使用不同的标识域，状态查询不读取谱面选择。
        switch ( m_kind ) {
        case NoteToolKind::Resolve: return Json::array({ "projectKey" });
        case NoteToolKind::Add:
            return Json::array({ "chartId", "generation", "lane" });
        case NoteToolKind::Status: return Json::array({ "operationId" });
        }
        return Json::array();
    }

    /// @brief 直接调用与 Lua 共用的入口，传输线程不保存数据对象。
    /// @param args 当前工具的已解析参数对象，其所有权不转移给回调。
    /// @return MCP 结构化数据和兼容文本均由基础接口包装。
    /// @note 局部失败回执仍是有效查询，使用 state 字段表明编辑失败。
    Json invoke(const Json& args) const override
    {
        auto data = m_callback(args);
        // 操作回执的失败态是有效查询，只有本次工具请求错误才设 isError。
        const bool failed = data.contains("error");
        return toolResult(std::move(data), failed);
    }

private:
    NoteToolKind          m_kind;      ///< 发现时生成相应参数集合。
    Editor::ChartNoteTool m_callback;  ///< 宿主的稳定入口，登记后不可为空。
};
/// @brief 三个批量入口共享通用包络；只有提交会修改谱面。
/// @details 预览虽会登记一个短期计划，但不会应用模型变更。
/// 结果工具只是查看回执，在持有计划 ID 的多个连接之间可以重复调用。
enum class EditToolKind { Preview, Commit, Result };

/// @brief 遵守工具发现与执行的同一个参数契约，并把领域回包统一封装。
/// @details 适配器只声明能力和分派参数，实际会话代次和坐标校验在逻辑层。
/// 同一个传输请求可以读取结果；执行工作由编辑器队列独立完成。
/// @note 客户端可使用发现得到的 schema 自动补全字段，领域执行仍校验所有输入。
/// 可由测试宿主注入回调，不依赖编辑应用是否打开窗口或启用服务。
class ChartEditTool final : public Tool
{
public:
    /// @brief 固定工具用途和服务回调，预览与回执均标为只读。
    /// @param name 客户端从工具目录获得的稳定方法名。
    /// @param description 介绍本动作的时序和与其他工具的交接方式。
    /// @param kind 决定参数结构和是否会改变谱面。
    /// @param callback 绑定对应的领域服务，不依赖连接对象的寿命。
    ChartEditTool(std::string_view name, std::string_view description,
                  EditToolKind kind, Editor::ChartNoteTool callback)
        : Tool(name, description, kind != EditToolKind::Commit)
        , m_kind(kind)
        , m_callback(callback)
    {
    }

    /// @brief 发布音符和时间线的批量增删改字段，坐标组合由领域层严格检查。
    /// @return 参数名到类型描述的映射，调用框架统一添加最外层对象约束。
    /// @details 每个物件操作在 oneOf 中自带明确的字符串判别字段。
    /// 创建的既有物件键和删除的几何均不在变体内。
    /// @details 组操作使用正式根 ID 数组，支持混合音符类型。每组可生成
    /// 多条可查看的前后变化；共用外层基线以防交叉操作引入歧义。
    /// 镜像和量化的实际轨道域与 BPM 必须在同一个修订上读取。
    /// 复制不接受自选新 ID，由逻辑历史生成根及子段的稳定身份。
    /// @note JSON Schema 用于让客户端发现并构造合法请求；领域服务还会校验
    /// 会话存在性、修订是否相等以及跨段连续性和玩家轨边界。
    /// 时间线使用有符号源秒，允许首条红线位于音频原点之前。
    /// 同类曲线的范围冲突依赖现有谱面及本批最终状态，留给领域层判断。
    /// BPM 和 STOP 的数值限制对发现和实际执行保持一致。
    /// @details 属性组使用根 ID 和可选子段 ID 指定目标。每个补丁只包含调用方
    /// 需要改动的字段。使用同一个 edit_commit 回执，属性不需要独立的写入权限。
    /// 发现阶段不能检查某段是否属于指定根，也无法读取项目登记表；
    /// 这些动态条件在领域预览检查，提交前还会核对谱面修订与绑定资源。
    /// @details 自动采样有独立的 ID 和 BGM 轨道字段。用 chart_settings
    /// 读取事件身份及同批修订，用 project_resources 获取要设置的新声源。
    /// 同一时刻、同轨可有多个合法事件，协议不以位置推断修改对象。
    /// 实际起播时间是预览派生值，输入只接受谱面锚点和独立的毫秒偏移。
    /// 资源类别、BGM 布局和暂停状态留给实时域校验。
    /// @details 草稿根对象使用 chart_query 提供的 draftId，独立于 objectId。
    /// 创建由编辑器分配身份；更新路径可携带该根已有的 segmentId。
    /// 根轨、独立 Flick 尾轨和折线内横段尾轨都采用负轨坐标。
    /// @details 谱面级批注用 chart_settings 返回的 annotationId 寻址。
    /// 该身份独立于物件注记，更新既有值仅编辑正文。
    /// 创建需给出 Creator 与一个目标，不能传入已有的批注身份。
    /// 玩家子段目标还需要父物件身份，不能靠相同拍位猜测归属。
    /// 目标同批移动时，其回退锚点用该目标的实际后态。
    /// 通用文本与来源属性可共用 chart.update，来源值采用原生字符串。
    /// 发现阶段不读取会话，无法判断具体身份是否有效或在同批被删除。
    /// 是否落在保留的草稿区取决于同批最终布局，不能在发现阶段给出固定左边界。
    Json parameters() const override
    {
        const Json key{ { "type", "string" }, { "minLength", 1 } };
        // 编号查找是单一键；它不接受可用来替换已冻结差异的位置参数。
        // 预览独立声明整批基线字段，以便客户端先读再规划。
        if ( m_kind != EditToolKind::Preview ) return { { idField(), key } };
        // 秒数使用 JSON number，保留亚毫秒精度。拍位索引则必须是整数。
        // 尾点 schema 复用这份结构，服务端用相同坐标规则解析两端。
        const Json seconds{ { "type", "number" }, { "minimum", 0 } };
        const Json index{ { "type", "integer" },
                          { "minimum", 1 },
                          { "maximum", 1'000'000 } };
        // 与单 Note 工具共用小节、拍号和拍内分数的表示。
        const Json position{ { "type", "object" },
                             { "properties",
                               { { "measure", index },
                                 { "beat", index },
                                 { "subdivision",
                                   { { "type", "string" },
                                     { "pattern", "^[0-9]+/[0-9]+$" } } } } },
                             { "required", Json::array({ "measure", "beat" }) },
                             { "additionalProperties", false } };
        // 同一坐标词汇用于根和路径终点；动态轨数始终由目标谱面的修订决定。
        const Json lane{ { "type", "integer" }, { "minimum", 0 } };
        // 草稿从 -1 向左编号，具体左界由谱面和同批布局决定。
        const Json draftLane{ { "type", "integer" }, { "maximum", -1 } };
        // 时间线的合法源秒可以为负。数值类型跟效果绑定，不能把 JUMP 毫秒
        // 当成 STOP 秒数，也不能把 BPM 当成无界倍率回填。
        const Json number{ { "type", "number" } };
        const Json bpmValue{ { "type", "number" },
                             { "minimum", MIN_NORMALIZED_BPM },
                             { "maximum", MAX_NORMALIZED_BPM } };
        const Json stopValue{ { "type", "number" }, { "exclusiveMinimum", 0 } };
        auto       variants = Json::array();
        // 草稿物件复用玩家物件的几何规则，只替换稳定 ID 字段与轨号范围。
        const auto appendVariant = [&](std::string_view name) {
            // 判别项保存完整名称；去掉领域前缀后再识别几何形状。
            auto       operation = name;
            const bool draft     = operation.starts_with("draft.");
            if ( draft )
                operation.remove_prefix(std::string_view("draft.").size());
            const auto& track  = draft ? draftLane : lane;
            const bool  create = operation.ends_with(".create");
            const bool  erase  = operation.ends_with(".delete");
            const bool  hold   = operation.starts_with("hold.");
            // 各领域从自己的类型前缀选择有效几何，删除一律只靠查询返回的身份。
            const bool flick    = operation.starts_with("flick.");
            const bool polyline = operation.starts_with("polyline.");
            const bool bpm      = operation.starts_with("bpm.");
            const bool stop     = operation.starts_with("stop.");
            const bool timing =
                bpm || stop || operation.starts_with("scroll.") ||
                operation.starts_with("jump.") || operation.starts_with("hs.");
            const auto id = timing  ? "timingId"
                            : draft ? "draftId"
                                    : "objectId";
            // 字段明确区分时间线、草稿和玩家物件的查询身份。
            const auto value = bpm ? "bpm" : "value";
            Json properties{ { "op", { { "const", name } } }, { "ref", key } };
            auto required = Json::array({ "op" });
            // 修改和删除使用从查询取得的稳定 ID；创建 ID 由编辑器分配。
            if ( !create ) {
                properties[id] = key;
                required.push_back(id);
            }
            auto rules = Json::array();
            if ( !erase ) {
                if ( timing ) {
                    properties[value] = bpm    ? bpmValue
                                        : stop ? stopValue
                                               : number;
                    // STOP 是离散等待；其变体完全不提供插值字段。
                    // 可插值的效果仍使用原有起值键；不把分拍或端点挪到顶层。
                    // 删除变体不进入几何分支，只需时间点 ID；清除曲线则是更新。
                    // 红线端值使用和起值相同的规范化区间。
                    if ( !stop )
                        properties["interpolation"] =
                            interpolationSchema(properties[value], bpm, create);
                } else {
                    properties["lane"] = track;
                }
                properties["timeSeconds"] = timing ? number : seconds;
                properties["position"]    = position;
                rules.push_back(
                    endpointRule("timeSeconds", "position", create));
                // 从各类型实际开放的字段生成更新约束，使单独改尾轨或换路径都合法。
                if ( hold ) {
                    properties["endSeconds"]  = seconds;
                    properties["endPosition"] = position;
                    rules.push_back(
                        endpointRule("endSeconds", "endPosition", create));
                }
                // Flick 不包含尾点时间，Polyline
                // 由明确的有序数组给出完整的路径。
                if ( flick ) properties["endLane"] = track;
                // 路径复用根轨域的 schema，避免允许横段跨出根物件的区域。
                if ( polyline )
                    properties["segments"] =
                        pathSchema(create, track, seconds, position, key);
                if ( create ) {
                    // create 时没有可继承的旧值。update
                    // 仍可省略终端以移动已有几何。
                    if ( timing && !stop ) {
                        // 自定义曲线可以推导 f(0)，普通过程仍必须显式提供起值。
                        // 这里使用 anyOf，以便兼容显式起值和公式并存的请求；
                        // 域层负责确认两者给出的 f(0) 一致。
                        rules.push_back(
                            { { "anyOf",
                                Json::array(
                                    { { { "required",
                                          Json::array({ value }) } },
                                      { { "required",
                                          Json::array({ "interpolation" }) },
                                        { "properties",
                                          { { "interpolation",
                                              { { "required",
                                                  Json::array(
                                                      { "functio"
                                                        "n" }) } } } } } } }) } });
                    } else {
                        required.push_back(timing ? value : "lane");
                    }
                    if ( flick ) required.push_back("endLane");
                    if ( polyline ) required.push_back("segments");
                } else {
                    // ref 仅用于回显，只有几何字段才能构成有效的更新。
                    auto atLeastOne = Json::array();
                    for ( const auto& field : properties.items() ) {
                        if ( field.key() == "op" || field.key() == id ||
                             field.key() == "ref" )
                            continue;
                        atLeastOne.push_back(
                            { { "required", Json::array({ field.key() }) } });
                    }
                    rules.push_back({ { "anyOf", std::move(atLeastOne) } });
                }
            }
            // 不认识的属性在具体变体上拒绝，避免把 Hold 尾点误用于 Note。
            // 分离字段规则便于客户端在提交前识别缺少 ID 或混用坐标。
            Json schema{ { "type", "object" },
                         { "properties", std::move(properties) },
                         { "required", std::move(required) },
                         { "additionalProperties", false } };
            if ( !rules.empty() ) schema["allOf"] = std::move(rules);
            variants.push_back(std::move(schema));
        };
        for ( const auto* name :
              { "note.create",     "note.update",     "note.delete",
                "hold.create",     "hold.update",     "hold.delete",
                "flick.create",    "flick.update",    "flick.delete",
                "polyline.create", "polyline.update", "polyline.delete",
                "bpm.create",      "bpm.update",      "bpm.delete",
                "scroll.create",   "scroll.update",   "scroll.delete",
                "jump.create",     "jump.update",     "jump.delete",
                "hs.create",       "hs.update",       "hs.delete",
                "stop.create",     "stop.update",     "stop.delete" } )
            appendVariant(name);
        // 变换组一次声明目标和共同参数。工具仍将它与增删改放在同一个历史批次。
        // id 数组同时表达成员集合与回执顺序，不能用 UI 选区或画布区域替代。
        // 领域层也限制所有展开条目的总数，客户端无法靠多组绕过批次预算。
        // 使用唯一 ID 明确每组成员，预览按输入顺序报告每个对象的结果。
        const Json targets{ { "type", "array" },
                            { "items", key },
                            { "minItems", 1 },
                            { "maxItems", 128 },
                            { "uniqueItems", true } };
        // 各变换只接受对应字段，域校验仍限制合并后的整批大小。
        for ( const auto* name : { "objects.move",
                                   "objects.copy",
                                   "objects.mirror",
                                   "objects.quantize" } ) {
            // 组内没有统一的音符类型，由读到的正式根决定对象实际形状。
            // 不为移动、镜像和量化建立独立队列工具。
            const std::string_view op(name);
            Json                   properties{ { "op", { { "const", name } } },
                                               { "objectIds", targets },
                                               { "ref", key } };
            // 查询到的根 ID 为必填；ref 只需在组级提供一次，允许逐成员回显。
            auto required = Json::array({ "op", "objectIds" });
            if ( op == "objects.move" || op == "objects.copy" ) {
                // 秒和轨偏移可以为负。谱面边界和 Flick 尾轨由领域层校验。
                // 位移字段对每个成员一致，允许负值，不要求读屏幕上的插入点。
                properties["deltaSeconds"] = number;
                properties["deltaLanes"]   = { { "type", "integer" } };
            }
            if ( op == "objects.quantize" ) {
                // 一个拍内可以均分为一格，等价于只对齐整拍及红线边界。
                properties["divisionsPerBeat"] = {
                    { "type", "integer" },
                    { "minimum", 1 },
                    { "maximum", Editor::MAX_CHART_QUANTIZE_DIVISIONS }
                };
                // 不指定网格时拒绝量化，避免软件或皮肤配置改变同一请求的结果。
                required.push_back("divisionsPerBeat");
            }
            Json schema{ { "type", "object" },
                         { "properties", std::move(properties) },
                         { "required", std::move(required) },
                         { "additionalProperties", false } };
            // 镜像不接受片段轨宽参数，领域直接读取当前谱面玩家轨数量。
            // 移动的两个字段可以同时存在，只需其中一个不是零。
            if ( op == "objects.move" ) {
                // 与复制不同，原地移动必须包含有效偏移，空组不能生成历史。
                schema["anyOf"] = Json::array(
                    { Json{ { "required", Json::array({ "deltaSeconds" }) },
                            { "properties",
                              { { "deltaSeconds",
                                  { { "not", { { "const", 0 } } } } } } } },
                      Json{ { "required", Json::array({ "deltaLanes" }) },
                            { "properties",
                              { { "deltaLanes",
                                  { { "not", { { "const", 0 } } } } } } } } });
            }
            // 变换与已有每种音符和效果变体共用同一个判别数组，因此能原子混用。
            variants.push_back(std::move(schema));
        }
        // 子段 ID 只能限定指定根的内嵌路径。补丁必须提供至少一个属性，
        // 以便调用方略过需要保留的字段。
        // 绑定对象只接受登记资源 ID。项目自己的 resourceKey 和路径不存入谱面。
        // 实例音量范围反映 float 存储上界，域层仍须检查有限值和实际舍入结果。
        // 缺省倍率使用 1.0；零倍率保留资源引用，只有 null 才执行解绑。
        const Json volume{ { "type", "number" },
                           { "minimum", 0 },
                           { "maximum", std::numeric_limits<float>::max() },
                           { "default", 1 } };
        const Json binding{ { "type", "object" },
                            { "required", Json::array({ "resourceId" }) },
                            { "properties",
                              { { "resourceId", key }, { "volume", volume } } },
                            { "additionalProperties", false } };
        // Schema 只能以字符表示 maxLength，由服务端以 UTF-8
        // 字节数落实存档限制。 字符串允许空值，使清空批注不必带一个状态开关。
        const Json annotation{
            { "type", "string" },
            { "maxLength", MAX_NOTE_ANNOTATION_BYTES },
            { "description",
              "Up to 8192 UTF-8 bytes. Empty clears the annotation." }
        };
        // 沿用原生编辑器的音效类型规则。绑定应从工程音频登记表发现，不能推断文件。
        // Null 只清除目标自身的绑定；折线根的播放回退规则仍由播放端解释。
        const Json sampleBinding{
            { "oneOf", Json::array({ binding, { { "type", "null" } } }) },
            { "description",
              "Use an effect resourceId from project_resources. "
              "Null clears the binding." }
        };
        const Json edit{
            { "type", "object" },
            { "required", Json::array({ "objectId" }) },
            { "properties",
              { { "objectId", key },
                { "segmentId", key },
                { "annotation", annotation },
                { "sampleBinding", sampleBinding } } },
            { "anyOf",
              Json::array({
                  { { "required", Json::array({ "annotation" }) } },
                  { { "required", Json::array({ "sampleBinding" }) } },
              }) },
            { "additionalProperties", false }
        };
        // 同根补丁在预览时归并，预算仍按每个目标计数。
        // 不能用 uniqueItems 检查身份，两个对象键相同而属性不同的补丁也算重复。
        // 一个根的多个子段会共享动作快照。输入仍采用独立补丁，以便为各段
        // 指定不同音效或音量，也可以只清除其中一段的批注。
        // 只读查询返回的根和子段 ID 可直接带回此接口，无须转换到 ECS 句柄。
        // 外层关联值会原样回显到各根，可将预览列表对应到同一个原始请求组。
        // 将属性作为另一种操作加入同一组枚举，客户端无需单独开启第二个原子批次。
        variants.push_back(
            { { "type", "object" },
              { "required", Json::array({ "op", "edits" }) },
              { "properties",
                { { "op", { { "const", "objects.set_properties" } } },
                  { "ref", key },
                  { "edits",
                    { { "type", "array" },
                      { "minItems", 1 },
                      { "maxItems", 128 },
                      { "items", edit } } } } },
              { "additionalProperties", false } });
        // 自动播放的采样实体独立于玩家键音，位置使用这条 BGM 轨自己的零基索引。
        // 创建必须提供轨道、谱面锚点及项目登记资源；更新只提交需要修改的字段。
        // 删除形状不接收事件属性，防止客户端尝试按播放时刻删除多条重合采样。
        // 偏移下界允许事件在谱面原点前起播，映射原生有符号毫秒范围。
        // 只在新建时默认零偏移，更新注入零会修改实际起播时间。
        const Json offset{
            { "type", "integer" },
            { "minimum", std::numeric_limits<std::int64_t>::min() },
            { "maximum", std::numeric_limits<std::int64_t>::max() },
            { "default", 0 }
        };
        // 部分字段和正式音符共用坐标校验，采样偏移保持独立的毫秒单位。
        // 上限依赖谱面轨道布局，发现阶段只公布非负轨号，预览再核对是否可达。
        // 客户端可以沿用 audioSamples 里的 bgmTrack；absolute track
        // 不属于协议。
        // 通过同一编辑工具队列，可在一个请求里提交采样、音符和时间线操作。
        // 空更新在形状校验拒绝，值与旧状态相同的更新由预览识别。
        for ( const auto* name :
              { "sample.create", "sample.update", "sample.delete" } ) {
            const std::string_view operation(name);
            const bool             create = operation.ends_with(".create");
            const bool             erase  = operation.ends_with(".delete");
            Json properties{ { "op", { { "const", name } } }, { "ref", key } };
            auto required = Json::array({ "op" });
            if ( !create ) {
                properties["sampleId"] = key;
                required.push_back("sampleId");
            }
            auto rules = Json::array();
            if ( !erase ) {
                properties["timeSeconds"] = seconds;
                properties["position"]    = position;
                properties["bgmTrack"]    = lane;
                properties["resourceId"]  = key;
                properties["offsetMs"]    = offset;
                properties["volume"]      = volume;
                // 起点沿用物件坐标规则，秒和拍位不能同时出现在一个事件补丁。
                // BGM 相对轨道与绝对索引的换算只在目标会话使用真实玩家轨宽度。
                rules.push_back(
                    endpointRule("timeSeconds", "position", create));
                if ( create ) {
                    // 新事件都要绑定可自动播放的资源；乐曲提示不能作为隐式默认值。
                    required.push_back("bgmTrack");
                    required.push_back("resourceId");
                } else {
                    // 必须有一项实际补丁键。默认值仅用于新建，省略更新字段表示继承。
                    // 去除默认值后，按 schema
                    // 提交的客户端也能进行真正的局部修改。
                    properties["offsetMs"].erase("default");
                    properties["volume"].erase("default");
                    auto updates = Json::array();
                    // 任选字段使用 anyOf，不限制同一个补丁只修改一个属性。
                    // 资源切换、移动与音量调整可以在一次事件更新中一起完成。
                    for ( const auto* field : { "timeSeconds",
                                                "position",
                                                "bgmTrack",
                                                "resourceId",
                                                "offsetMs",
                                                "volume" } )
                        updates.push_back(
                            { { "required", Json::array({ field }) } });
                    rules.push_back({ { "anyOf", std::move(updates) } });
                }
            }
            Json schema{ { "type", "object" },
                         { "properties", std::move(properties) },
                         { "required", std::move(required) },
                         { "additionalProperties", false } };
            if ( !rules.empty() ) schema["allOf"] = std::move(rules);
            variants.push_back(std::move(schema));
        }
        // 谱面补丁与物件修改共用会话及修订。它只接收六个通用字段，
        // 不开放媒体路径、资源关联或格式元数据覆写。
        // 输入字段和 chart_settings 对齐；难度由原生 version 保存。
        // 文本允许显式清空，省略时保留预览读到的原值。
        // Schema 的 maxLength 按字符计数，实际 UTF-8
        // 字节数及控制字符由域层检查。 玩家轨数上下限沿用新建谱面的键数约束。
        const Json metadataText{ { "type", "string" },
                                 { "maxLength", 8192 },
                                 { "description",
                                   "Single-line UTF-8, at most 8192 bytes." } };
        const Json playerCount{ { "type", "integer" },
                                { "minimum", 1 },
                                { "maximum", 32 } };
        const Json bgmCount{ { "type", "integer" },
                             { "minimum", 0 },
                             { "maximum",
                               std::numeric_limits<std::int32_t>::max() } };
        const Json draftCount{ { "type", "integer" },
                               { "minimum", 1 },
                               { "maximum",
                                 std::numeric_limits<std::int32_t>::max() } };
        // 只提交需要覆盖的字段。预览根据最终布局检查占用，不以 Schema
        // 中轨数边界代替对根、内嵌段和自动采样的检查。
        // 三个区域各自维护数量与坐标原点，不能以总轨数表达三者的重分配。
        // BGM 可以为零；旧项目里草稿的零值表示未独立设置默认宽度。
        // 同一批可以先列设置，也可先列对物件的处置，域层统一验证最终占用。
        // anyOf 要求存在实际编辑字段，同时允许填写多个字段。
        // 每批只接受一个设置项，避免两个不同目标布局影响轨道迁移次序。
        // 此操作没有 objectId，因为谱面由外层 chartId 和代次寻址。
        // 可选 ref 只关联设置回执，不参与物件匹配或布局选择。
        // 缩轨诊断与普通预览共享差异形状，阻断批次不会分配 planId。
        // 各来源接受同名原生键，值仅为原始字符串或删除标记。
        // 某些原生字符串封装数字或结构体。发现接口保持其文本表示，
        // 客户端无需解析后再写入任意 JSON 类型。
        // null 删除一个键。给一个来源传空组或 null 不会隐式清空它。
        // 每组 maxProperties 是本地上界，所有来源合计仍由预览校验。
        const Json formatGroup{
            { "type", "object" },
            { "minProperties", 1 },
            { "maxProperties", 128 },
            { "propertyNames", { { "minLength", 1 } } },
            { "additionalProperties",
              { { "type", Json::array({ "string", "null" }) } } }
        };
        // 源名称与 chart_settings 的输出一致，便于客户端把差异回写给同一谱面。
        const Json formatMetadata{ { "type", "object" },
                                   { "minProperties", 1 },
                                   { "properties",
                                     { { "osu", formatGroup },
                                       { "malody", formatGroup },
                                       { "rm", formatGroup },
                                       { "bms", formatGroup } } },
                                   { "additionalProperties", false } };
        auto       settingsFields = Json::array();
        for ( const auto* field : { "title",
                                    "author",
                                    "difficulty",
                                    "playerLaneCount",
                                    "bgmLaneCount",
                                    "draftLaneCount",
                                    "formatMetadata" } )
            settingsFields.push_back(
                { { "required", Json::array({ field }) } });
        variants.push_back({ { "type", "object" },
                             { "properties",
                               { { "op", { { "const", "chart.update" } } },
                                 { "ref", key },
                                 { "title", metadataText },
                                 { "author", metadataText },
                                 { "difficulty", metadataText },
                                 { "playerLaneCount", playerCount },
                                 { "bgmLaneCount", bgmCount },
                                 { "draftLaneCount", draftCount },
                                 { "formatMetadata", formatMetadata } } },
                             { "required", Json::array({ "op" }) },
                             { "anyOf", std::move(settingsFields) },
                             { "additionalProperties", false } });
        // 保持已发现的操作顺序，草稿变体复用同一组几何和必填字段约束。
        // 草稿可以和 chart.update 共用一个批次，不能声明为独立请求。
        for ( const auto* name : { "draft.note.create",
                                   "draft.note.update",
                                   "draft.note.delete",
                                   "draft.hold.create",
                                   "draft.hold.update",
                                   "draft.hold.delete",
                                   "draft.flick.create",
                                   "draft.flick.update",
                                   "draft.flick.delete",
                                   "draft.polyline.create",
                                   "draft.polyline.update",
                                   "draft.polyline.delete" } )
            appendVariant(name);
        // 多批注独立于物件属性。创建新 ID；修改与删除只用批注自身的 ID。
        // 目标使用带判别字段的对象，以区分自由时间、正式物件和自动采样。
        // 字符串上限来自原生常量；领域层按 UTF-8 字节复核客户端的字符长度。
        // 创作者会使用原有的单行 Creator 规则；不提供伪造默认身份的回退。
        // 批注身份与目标都可能来自旧文件，不能限定成新生成的十六进制形状。
        // 对象目标和批注本身分别有身份，使用相同的长度约束保证可落盘。
        const Json annotationKey{ { "type", "string" },
                                  { "minLength", 1 },
                                  { "maxLength",
                                    MAX_BEATMAP_ANNOTATION_ID_BYTES } };
        const Json author{ { "type", "string" },
                           { "minLength", 1 },
                           { "maxLength",
                             MAX_BEATMAP_ANNOTATION_AUTHOR_BYTES } };
        const Json content{ { "type", "string" },
                            { "minLength", 1 },
                            { "maxLength",
                              MAX_BEATMAP_ANNOTATION_CONTENT_BYTES } };
        // 时间批注直接用秒或同一批读取的拍轴。物件目标由服务端计算回退时间。
        // 时间目标共享音符的坐标互斥规则，可填秒数或拍位。
        // 玩家物件目标从 chart_query 获取，segmentId 不接受为独立根。
        // 采样目标用 chart_settings 的 sampleId，起播偏移自动计入回退值。
        // 各目标关闭 additionalProperties，避免传入来自其它目标的坐标字段。
        // 是否随同批动作被删除或移出路径由实时预览判断。
        // 目标结构的判别键为 kind，与输出中的 targetKind 值对应。
        // 使用 target 子对象可以单独验证目标形状，保留外层公共的 ref 字段。
        const Json annotationTarget{
            { "oneOf",
              Json::array(
                  { { { "type", "object" },
                      { "properties",
                        { { "kind", { { "const", "timestamp" } } },
                          { "timeSeconds", seconds },
                          { "position", position } } },
                      { "required", Json::array({ "kind" }) },
                      { "allOf",
                        Json::array({ endpointRule(
                            "timeSeconds", "position", true) }) },
                      { "additionalProperties", false } },
                    { { "type", "object" },
                      { "properties",
                        { { "kind", { { "const", "player_object" } } },
                          { "objectId", annotationKey },
                          { "segmentId", annotationKey } } },
                      { "required", Json::array({ "kind", "objectId" }) },
                      { "additionalProperties", false } },
                    { { "type", "object" },
                      { "properties",
                        { { "kind", { { "const", "audio_sample" } } },
                          { "sampleId", annotationKey } } },
                      { "required", Json::array({ "kind", "sampleId" }) },
                      { "additionalProperties", false } } }) }
        };
        // 现有批注的作者和目标只读，与编辑器已有批注行为一致。
        // 如需更换作者或目标，可把删除旧批注和创建新批注放在同一历史批次。
        // 删除只需要 annotationId；旧正文或时间不会成为隐式删除条件。
        // 可选 ref 关联原请求和提交回执，不进入原生批注字段。
        for ( const std::string_view verb : { "create", "update", "delete" } ) {
            const auto name = "annotation." + std::string(verb);
            Json fields{ { "op", { { "const", name } } }, { "ref", key } };
            auto required = Json::array({ "op" });
            if ( verb == "create" ) {
                // 新增的目标与作者描述附着，外层谱面身份决定存储归属。
                fields["author"] = author;
                fields["target"] = annotationTarget;
                required.push_back("author");
                required.push_back("target");
            } else {
                // 两条现有批注即使目标相同，也必须凭各自的批注身份修改。
                fields["annotationId"] = annotationKey;
                required.push_back("annotationId");
            }
            if ( verb != "delete" ) {
                // 新建和更新都需要显式正文，省略时不能靠保留旧文本来改别的字段。
                fields["content"] = content;
                required.push_back("content");
            }
            variants.push_back({ { "type", "object" },
                                 { "properties", std::move(fields) },
                                 { "required", std::move(required) },
                                 { "additionalProperties", false } });
        }
        // 模板使用原生目录导出的定义，保存格式的元数据和曲线不走单点补丁。
        // 输入先选择锚点，范围两端再独立选择各自的坐标表示。
        // 下界缺省等于锚点；显式下界用于容纳原模板中早于基准的点。
        // 上界必须声明，以免一个空范围被解释为不限制写入。
        // 定义中的 offset 和 end 使用统一的相对轴，所以可以为负，
        // 外层三个绝对坐标沿用现有的非负秒数与小节位置约束。
        // 普通点的 end 采用原生导出格式；段落必须携带完整原生 interpolation，
        // 不能使用更新既有事件时的局部补丁或 null。
        // STOP 使用正秒数参数，范围边界只校验它的触发位置。
        // 元数据是按来源分组的原生数组，字段值完整性由模板读取器检查。
        // 曲线的缓存和目标拍长不属于 MCP 要求调用方重复计算的数据。
        const Json nativePoint{
            { "type", "object" },
            { "properties",
              { { "offset", { { "type", "number" } } },
                { "end", { { "type", "number" } } },
                { "effect",
                  { { "enum", { "bpm", "scroll", "jump", "hs", "stop" } } } },
                { "value", { { "type", "number" } } },
                { "metadata", { { "type", "array" }, { "maxItems", 3 } } },
                { "interpolation", { { "type", "object" } } } } },
            { "required", { "offset", "end", "effect", "value" } }
        };
        // v1 是模板定义的版本，不随工具协议日期变化。
        // anchor 指向数组中零偏移的点，允许数组开头为基准之前的对象。
        // 数组成员上限受这项工具能提交的历史容量限制，独立于个人目录容量。
        // 名称供客户端及原生目录辨识，不能用它替代实际定义或从本机隐式查找。
        const Json timingTemplate{
            { "type", "object" },
            { "properties",
              { { "version", { { "const", 1 } } },
                { "name",
                  { { "type", "string" },
                    { "minLength", 1 },
                    { "maxLength", 256 } } },
                { "variable", { { "enum", { "time", "beat" } } } },
                { "anchor", { { "type", "integer" }, { "minimum", 0 } } },
                { "points",
                  { { "type", "array" },
                    { "minItems", 1 },
                    { "maxItems", 128 },
                    { "items", nativePoint } } } } },
            { "required",
              { "version", "name", "variable", "anchor", "points" } }
        };
        // 范围为闭区间，节点结束恰好在上界时也能应用。
        // 只约束候选范围，不能因范围长度不同而缩放偏移或裁剪段落。
        // 两种坐标同时给出仍不允许，和普通时间线编辑保持一致。
        // 范围上界是坐标，不能把长度数值直接当作终点偏移。
        const Json timingTemplateRange{
            { "type", "object" },
            { "properties",
              { { "startSeconds", seconds },
                { "startPosition", position },
                { "endSeconds", seconds },
                { "endPosition", position } } },
            { "allOf",
              Json::array(
                  { endpointRule("startSeconds", "startPosition", false),
                    endpointRule("endSeconds", "endPosition", true) }) },
            { "additionalProperties", false }
        };
        // 原生模板结构中的段落细节和相对位置由领域读取器验证。
        // 数组内每个模板点都计入展开预算，而不是整组只占一个名额。
        // 预览结果按模板原序返回新增项，可直接与提交后的 timingId 对应。
        // 编辑前 BPM 用于定位，曲线运行时的拍轴由整批结束后的 BPM 决定。
        // 不单独注册模板提交工具，计划仍能与音符或已有时间点编辑组合。
        // 外层关闭额外属性，避免不识别的参数静默改变放置语义。
        variants.push_back(
            { { "type", "object" },
              { "properties",
                { { "op", { { "const", "timing.apply_template" } } },
                  { "ref", key },
                  { "timeSeconds", seconds },
                  { "position", position },
                  { "template", timingTemplate },
                  { "range", timingTemplateRange } } },
              { "required", { "op", "template" } },
              { "allOf",
                Json::array(
                    { endpointRule("timeSeconds", "position", true) }) },
              { "additionalProperties", false } });
        // 保速改 BPM 是区间操作。两端分别使用秒或拍位，和已有时间线动作
        // 共用秒值定义，因此可编辑音频原点之前的谱面。
        // 范围终点恢复旧状态，生成的恢复点同样计入整批展开名额。
        // 调用方只提供目标 BPM，补偿倍率及其生效时刻来自谱面的旧红绿线。
        // 参考 BPM 必须已显式设置，避免最长 BPM 段变化影响区间外速度。
        // 曲线能否避免交集仅能由预览根据具体谱面及两端实际秒数决定。
        // 回包以原操作下标关联红线和所有补偿绿线，保留独立的事件 ID。
        // 其它 BPM/SV 写入与补偿目标相冲突，混合批次在领域层检查。
        variants.push_back(
            { { "type", "object" },
              { "description",
                "Set BPM in [start, end) and preserve its existing base scroll "
                "speed." },
              { "properties",
                { { "op", { { "const", "bpm.set_with_scroll_compensation" } } },
                  { "ref", key },
                  { "bpm", bpmValue },
                  { "startSeconds", number },
                  { "startPosition", position },
                  { "endSeconds", number },
                  { "endPosition", position } } },
              { "required", { "op", "bpm" } },
              { "allOf",
                Json::array(
                    { endpointRule("startSeconds", "startPosition", true),
                      endpointRule("endSeconds", "endPosition", true) }) },
              { "additionalProperties", false } });
        // 上限与领域预览保持一致，帮助客户端在发送前分清可提交的批次大小。
        // 分批提交会产生独立历史，不能用多个请求模拟一个原子批次。
        return { { "chartId", key },
                 { "generation", key },
                 { "baseRevision",
                   { { "type", "integer" }, { "minimum", 0 } } },
                 { "operations",
                   { { "type", "array" },
                     { "minItems", 1 },
                     { "maxItems", 128 },
                     { "items", { { "oneOf", std::move(variants) } } } } } };
    }

    /// @brief 预览显式绑定会话修订；提交与回执各只接收一个稳定编号。
    /// @return 固定必填项；各操作内部的前置字段由独立变体声明。
    /// @note baseRevision 与 chart_query 的 revision
    /// 相同；工具描述不提供隐式最新值。
    /// 需要重试时提交原计划，而无需重新发送可能已过时的编辑列表。
    Json requiredParameters() const override
    {
        if ( m_kind == EditToolKind::Preview )
            return Json::array(
                { "chartId", "generation", "baseRevision", "operations" });
        return Json::array({ idField() });
    }

    /// @brief 协议适配不接触编辑线程，执行终态由逻辑层提供。
    /// @param args 协议传入的参数对象，直接交给已注入的领域服务。
    /// @return 能力级错误设置 isError；冲突仍是一条合法的执行结果。
    /// @note 早期拒绝和排队后失败可由客户端区分对待。
    Json invoke(const Json& args) const override
    {
        auto       data   = m_callback(args);
        const bool failed = data.contains("error");
        return toolResult(std::move(data), failed);
    }

private:
    /// @brief 生成端点的互斥约束；新建需要一个坐标，更新可以省略。
    /// @param seconds 代表该端点绝对秒数的字段名。
    /// @param beat 代表该端点小节位置的字段名。
    /// @param required 创建时为真，两种坐标必须选其一；更新可沿用原值。
    /// @return 可放进相应操作 allOf 的子 schema。
    static Json endpointRule(const char* seconds, const char* beat,
                             bool required)
    {
        // oneOf 同时表达缺省不合法和提供两种坐标不合法。
        // 更新使用 not 拒绝两种键同现，但允许两者一同缺省。
        if ( required )
            return {
                { "oneOf",
                  Json::array(
                      { Json{ { "required", Json::array({ seconds }) } },
                        Json{ { "required", Json::array({ beat }) } } }) }
            };
        return { { "not",
                   { { "required", Json::array({ seconds, beat }) } } } };
    }

    /// @brief 声明时间线插值补丁的工具参数形状。
    /// @details 新建时间点和给既有点附加曲线共用字段名称；状态依赖的必填项
    /// 由当前曲线是否存在决定，不能强制所有 update 重复传整个曲线。
    /// 数字枚举和默认值与查出的原生结构对应，便于客户端局部回写。
    /// 发现不暴露数学缓存或已派生的拍长，避免旧返回值覆盖同批红线的结果。
    /// @param endValue 所属效果的数值 schema，BPM 终值仍在红线范围内。
    /// @param bpm 红线只允许秒域，不依赖自己的拍位。
    /// @param create 新曲线须声明长度和终值或函数；更新允许部分字段或 null。
    /// @return 仅含实际可编辑字段的 schema，派生拍长始终由后态红线积分。
    /// @note 更新是否给普通点附着新曲线取决于现有状态，由预览复核。
    static Json interpolationSchema(const Json& endValue, bool bpm, bool create)
    {
        const Json unit{ { "type", "number" },
                         { "minimum", 0 },
                         { "maximum", 1 } };
        // 数值曲线编号和数组顺序与 chart_timeline 及原生存储一致。
        // 秒域的采样参数是导出频度而非动画速度；拍域采用有理分拍，两者不能混用。
        // 是否符合总采样预算要结合段长与 BPM，对只改一个字段的请求也一样。
        // 贝塞尔控制的数值界限可以在发现阶段公布，横坐标顺序由域层验证。
        // 自定义函数是解释 t 的数学表达式，文本域不能代替模型编译与端值校验。
        Json fields{
            { "duration", { { "type", "number" }, { "minimum", .001 } } },
            { "end_value", endValue },
            { "samples_per_second",
              { { "type", "number" }, { "exclusiveMinimum", 0 } } },
            { "curve",
              { { "type", "integer" },
                { "minimum", 0 },
                { "maximum", static_cast<int>(TimingCurve::Custom) } } },
            { "control",
              { { "type", "array" },
                { "minItems", 4 },
                { "maxItems", 4 },
                { "items", unit } } },
            { "function", { { "type", "string" }, { "minLength", 1 } } },
            { "variable",
              bpm ? Json{ { "const", "time" } }
                  : Json{ { "enum", Json::array({ "time", "beat" }) } } }
        };
        if ( !bpm ) {
            // 分拍由成对的正整数表达。每秒密度和分拍是否适用于最终轴由域层检查。
            fields["beat_step"] = { { "type", "array" },
                                    { "minItems", 2 },
                                    { "maxItems", 2 },
                                    { "items",
                                      { { "type", "integer" },
                                        { "minimum", 1 },
                                        { "maximum", 65536 } } } };
        }
        Json patch{ { "type", "object" },
                    { "minProperties", 1 },
                    { "properties", std::move(fields) },
                    { "additionalProperties", false } };
        // null 只用于更新：释放区间但保留拥有曲线的原时间点及其身份。
        // 普通更新可在同一个操作里移动时间点、修改起值或设置曲线，
        // null 分支只清除插值自身，动作字段仍由外层各效果的变体约束。
        if ( !create )
            return { { "oneOf",
                       Json::array({ std::move(patch),
                                     Json{ { "type", "null" } } }) } };
        // 新建明确指定段长；公式可为终值提供来源，使它无需重复声明。
        // 只清除曲线时禁止新建变体的 null，以免产生一个没有曲线的意外事件。
        // 普通预设没有公式推导，应使用与所属效果单位一致的显式终值。
        patch["required"] = Json::array({ "duration" });
        patch["anyOf"] =
            Json::array({ { { "required", Json::array({ "end_value" }) } },
                          { { "required", Json::array({ "function" }) } } });
        return patch;
    }

    /// @brief 声明折线路径的两种端点及允许保留的已有段身份。
    /// @param create 新建根物件时没有可用的旧段 ID。
    /// @param lane 玩家轨索引的 schema，实际谱面的上限由领域服务确定。
    /// @param seconds 端点按源谱面秒数书写时的 schema。
    /// @param position 端点采用小节和拍位时的 schema。
    /// @param key 可选的稳定段 ID schema。
    /// @return 一个非空有序数组，起点由根或前一段的尾点隐式给出。
    /// @note 相邻段的交替、时间先后和段 ID 归属由领域服务校验。
    static Json pathSchema(bool create, const Json& lane, const Json& seconds,
                           const Json& position, const Json& key)
    {
        // Hold 的时间端点可用秒或拍位。Flick 始终在同一时刻到另一条轨。
        // 起点若另行暴露给输入，客户端可能提交与实际连接不一致的坐标。
        Json hold{ { "type", { { "const", "hold" } } },
                   { "endSeconds", seconds },
                   { "endPosition", position } };
        Json flick{ { "type", { { "const", "flick" } } }, { "endLane", lane } };
        // 允许更新时逐段复用身份及元数据；新建只能由编辑器分配身份。
        if ( !create ) {
            hold["segmentId"]  = key;
            flick["segmentId"] = key;
        }
        // 限定每段只允许对应类型的端点。段类型由名称判别，不按键名猜测。
        auto variants = Json::array({
            Json{ { "type", "object" },
                  { "properties", std::move(hold) },
                  { "required", Json::array({ "type" }) },
                  { "additionalProperties", false },
                  { "allOf",
                    Json::array({ endpointRule(
                        "endSeconds", "endPosition", true) }) } },
            Json{ { "type", "object" },
                  { "properties", std::move(flick) },
                  { "required", Json::array({ "type", "endLane" }) },
                  { "additionalProperties", false } },
        });
        // 路径至少要有一个有效端点，空数组不能表示删除根物件。
        // 整批历史预算还会计入旧路径，只有领域层能判断是否超额。
        return { { "type", "array" },
                 { "minItems", 1 },
                 { "maxItems", Editor::MAX_CHART_POLYLINE_SEGMENTS },
                 { "items", { { "oneOf", std::move(variants) } } } };
    }

    /// @brief 区分预览标识与可轮询的操作标识，两个值实际相同。
    /// @details 两个工具沿用同一个底层计划，给出的唯一键具有不同的外部语义。
    /// @pre 只由提交和结果工具调用；预览不以既有计划作为输入。
    /// @return 对应工具唯一的参数键。
    const char* idField() const
    {
        // 响应把同一编号转换为轮询角色，客户端不会为每次重试分配新的 ID。
        return m_kind == EditToolKind::Commit ? "planId" : "operationId";
    }

    EditToolKind m_kind;  ///< 生成参数和读写声明。
    /// @brief 绑定唯一领域入口，回调无权扩展或重新登记工具。
    Editor::ChartNoteTool m_callback;
};

}  // namespace

/// @brief 将可用服务追加到原有目录，保留既有工具的发现顺序。
/// @param tools 已登记只读和媒体能力的工具集合。
/// @param services 独立可选的定位、提交和状态读取方法。
/// @details 附加在旧目录尾部，现有工具的可发现顺序和定义不受影响。
void appendChartNoteTools(std::vector<std::unique_ptr<const Tool>>& tools,
                          Editor::ChartNoteTools                    services)
{
    // 查询可以单独开放，宿主不必提供编辑方法就能解释谱面坐标。
    // 缺省服务完全不修改此前的工具清单。
    if ( services.m_resolveBeat ) {
        tools.push_back(std::make_unique<ChartNoteTool>(
            "chart_resolve_beat",
            "Convert coordinates for a project chart. Provide measure and "
            "beat with optional subdivision to get exact timeSeconds, or "
            "provide only timeSeconds with projectKey to get the actual "
            "beatPosition. Off-grid positions keep their original offset.",
            NoteToolKind::Resolve,
            services.m_resolveBeat));
    }
    // 仅在能跟踪操作是否真正生效时，才暴露提交工具。
    // 只有提交与观察成对存在，调用方才能从 accepted 获取真实执行结果。
    // 操作被会话拒绝时，回执可保留原因，不需要靠对象数量反推。
    if ( services.m_addNote && services.m_noteStatus ) {
        tools.push_back(std::make_unique<ChartNoteTool>(
            "chart_add_note",
            "Queue one undoable tap Note on an open chart. Provide exact "
            "timeSeconds or measure and beat with optional subdivision. Poll "
            "chart_note_status for the actual result.",
            NoteToolKind::Add,
            services.m_addNote));
        tools.push_back(std::make_unique<ChartNoteTool>(
            "chart_note_status",
            "Check whether a queued Note was applied, and return its exact "
            "seconds and lane.",
            NoteToolKind::Status,
            services.m_noteStatus));
    }
    // 批次必须同时具备预览、排队和回执；缺失任何入口均不提供部分能力。
    // 现有单 Note 和只读工具不要求批次宿主回调，保持原能力的发现顺序。
    // 批次预览和结果不会直接变更谱面，仅提交工具声明写入副作用。
    // 已启用批次的宿主按操作顺序公开三个入口，方便发现结果中的说明交叉引用。
    if ( services.m_previewEdit && services.m_commitEdit &&
         services.m_editResult ) {
        tools.push_back(std::make_unique<ChartEditTool>(
            "edit_preview",
            "Preview one mixed batch of player and draft note edits, object "
            "transforms, chart annotations, object properties, automatic BGM "
            "samples, timing points, interpolation, timeline templates, "
            "bounded BPM edits with scroll compensation, "
            "and chart settings. "
            "Preview reports objects affected by track reductions. "
            "Resolve beat positions against the current chart revision. "
            "Preview does not modify the chart.",
            EditToolKind::Preview,
            services.m_previewEdit));
        tools.push_back(std::make_unique<ChartEditTool>(
            "edit_commit",
            "Queue one prepared edit as a single undoable action. Retrying the "
            "same plan is safe.",
            EditToolKind::Commit,
            services.m_commitEdit));
        tools.push_back(std::make_unique<ChartEditTool>(
            "edit_result",
            "Read whether a batch was applied, rejected or conflicted, and get "
            "the resulting object IDs.",
            EditToolKind::Result,
            services.m_editResult));
    }
}
}  // namespace MMM::Mcp
