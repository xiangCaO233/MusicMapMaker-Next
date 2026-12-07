#include "logic/ChartEditService.h"

#include "common/LogicCommands.h"
#include "common/PolylineGeometry.h"
#include "config/CreatorIdentity.h"
#include "logic/BeatmapSession.h"
#include "logic/ChartContentJson.h"
#include "logic/ChartNoteService.h"
#include "logic/ChartReadService.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectController.h"
#include "logic/ProjectResourceService.h"
#include "logic/ProjectUiState.h"
#include "logic/ecs/components/InteractionComponent.h"
#include "logic/ecs/components/NoteColorUtils.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/ecs/components/SampleComponent.h"
#include "logic/ecs/components/TimelineComponent.h"
#include "logic/session/BeatmapAnnotationAction.h"
#include "logic/session/EditorAction.h"
#include "logic/session/NoteAction.h"
#include "logic/session/NoteIdentity.h"
#include "logic/session/SampleAction.h"
#include "logic/session/TimelineAction.h"
#include "logic/session/TimelinePlacement.h"
#include "logic/session/TimelineSpeedCompensation.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/beatmap/BeatmapMutationObserver.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ChartRead.h"
#include "mmm/editor/ChartTimeline.h"
#include "mmm/metadata/BaseMapMeta.h"
#include "mmm/metadata/MapMetadata.h"
#include "mmm/note/Note.h"
#include "mmm/project/AudioResource.h"
#include "mmm/project/AudioTrackType.h"
#include "mmm/project/Project.h"
#include "mmm/sample/AudioSample.h"
#include "mmm/timing/BpmNormalization.h"
#include "mmm/timing/Timing.h"
#include "mmm/timing/TimingFunction.h"
#include "mmm/timing/TimingInterpolation.h"
#include "mmm/timing/TimingInterpolationAlgorithms.h"
#include "mmm/timing/TimingTemplate.h"

#include <entt/entity/entity.hpp>
#include <entt/entity/registry.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

/// @file ChartEditService.cpp
/// @brief 将已预览的外部编辑应用为单个本地历史动作。
/// @details 预览持锁复制必要的会话数据，计算拍位和生成差异均在锁外完成。
/// 线程规则为先会话后计划目录；运行时处理器不访问回执目录。
/// 收到响应可以直接断开连接，计划仍由编辑器持有并绑定原模型。
/// 计划不保活谱面，提交时复用原会话队列。回执查询不访问可变 ECS。
namespace MMM::Logic
{
namespace
{
/// @brief 工具参数与回执都由调用者在线程间按值交接。
using Json = nlohmann::json;
/// @brief 限制执行一次命令时的实体复制、索引失效及回执体积。
/// @details 单独计入每个目标子段，不能通过反复寻址同一根扩大回执。
constexpr std::size_t MAX_OPERATIONS = 128;
/// @brief 批次的前态与后态子段共享预算，限制同步执行及历史快照的规模。
/// @details 修改的旧段和新段均与动作同寿命；只限制新路径无法覆盖整批删除。
constexpr std::size_t MAX_BATCH_SEGMENTS = 2048;
/// @brief 活跃计划及近期终态共用一个有界目录。
constexpr std::size_t MAX_PLANS = 32;
/// @brief 源格式包含毫秒坐标，换算后也必须可表示。
constexpr double MAX_SECONDS = std::numeric_limits<double>::max() / 1000.0;

/// @brief 请求可以使用秒或用与单 Note 工具一致的有理拍位。
/// @details 解析阶段保留分数，避免先四舍五入到网格再计算长条尾点。
/// 变体只在预览期间使用，提交载荷以绝对秒存放，无需求值 JSON。
using Position = std::variant<double, Editor::ChartBeatPosition>;
/// @brief 单独记录根音符及其子段的几何基线。
/// @details 根几何与内嵌路径直接对应 ECS。
/// 计划比较这组值，以发现同一实体被就地调整的情况。
/// 颜色、采样和注记不会在预览快照里往返，提交从对象的正式组件继承。
/// 折线的子段顺序有语义，故相等比较也会发现相同节点被重排。
/// 锁内比较只读取这些字段，更新时再从当前完整组件取注释等业务值。
/// 相同值不视为一个编辑动作，以免无效批次使其他计划过期。
struct Geometry {
    /// @brief 起点秒数。
    double m_time{};
    /// @brief Note 为零，Hold 为正。
    double m_duration{};
    /// @brief 零起点玩家轨。
    int m_lane{};
    /// @brief Flick 的有符号轨差，移动起点时可以保持相对方向。
    int m_trackDelta{};
    /// @brief 折线的顺序路径，包含段标识以区分几何相同但身份不同的节点。
    std::vector<Editor::ChartSegment> m_segments{};
    /// @brief 以实际存储的几何比对预览基线，不做容差吸附。
    bool operator==(const Geometry&) const = default;
};

/// @brief 折线的每一段只描述终点，起点由根或前一段终点决定。
/// @details Hold 改变时间，Flick 改变轨道。分开存放可在锁外完成 JSON 解析。
/// 未指定段 ID 时保留空视图，只有提交成功的新段才会取得公开身份。
/// 字符串视图借用本次 RPC；写入计划前复制成拥有所有权的几何数据。
struct SegmentInput {
    /// @brief 更新时可以从旧路径保留一个同类型的段及其非几何属性。
    std::string_view m_id;
    /// @brief Hold 的绝对尾点，Flick 的目标轨；两者不可混用。
    std::variant<Position, int> m_endpoint;
};

/// @brief 针对一组已存在的正式音符执行同一种变换。
/// @details 移动、镜像、量化写回已有对象；复制只读取源并创建新根和新段。
/// 各种变换同步绑定到同一个编辑计划，不能分次读取当前谱面。
enum class TransformKind { Move, Copy, Mirror, Quantize };

/// @brief 组内共享的数值约束，不访问现有选区或剪贴板。
/// @details 同一组使用完全相同的位移或网格。不在组内转换相对轨或秒数，
/// 每个来源最终仍在实际玩家轨和真实 BPM 范围内独立验证。
struct Transform {
    /// @brief 决定几何变换及是否需要建立新身份。
    TransformKind m_kind;
    /// @brief 源谱面秒偏移，负值向前移动。
    double m_seconds{};
    /// @brief 有符号玩家轨偏移，正值向右。
    int m_lanes{};
    /// @brief 量化每拍格数；其它操作不读取。
    int m_divisions{};
};

/// @brief 同一根对象内的一项属性编辑，字段缺省表示继承旧值。
/// @details 省略段 ID 时编辑根；为采样传 null 时移除绑定。
/// 批注和资源 ID 由通过协议校验的值构造，不能借用路径或可变工程状态。
/// 未指定采样时，即使旧资源已不在登记表也保留原值，便于只修改批注。
/// 此类型只在解析和预览期间存活，逻辑线程不接收借用请求的字段。
struct PropertyEdit {
    /// @brief 临时借用原请求中的子段 ID，空值指根。
    std::string_view m_segmentId;
    /// @brief 显式空字符串清除批注。
    std::optional<std::string> m_annotation;
    /// @brief 外层为空表示保留，内层为空表示解绑。
    std::optional<std::optional<AudioSampleBinding>> m_sampleBinding;
};

/// @brief 预览冻结的属性差异，提交时用段索引对同一条已核验路径定位。
/// @details 逻辑根与投影在同一历史动作更新。段 ID
/// 不存成第二份，取自已冻结路径。
/// 前后态只记录公开属性；生成历史时另从当前组件继承颜色、来源格式和父子关系。
/// 音量使用实际存储精度比较，舍入后相同的请求不会产生多余历史。
struct PropertyChange {
    /// @brief 无值为根，否则索引内嵌子段。
    std::optional<std::size_t> m_segment;
    /// @brief 原有属性，用于复核及回显。
    Editor::ChartObjectProperties m_before;
    /// @brief 同时保留请求未修改的属性，供提交和完整差异展示使用。
    Editor::ChartObjectProperties m_after;
};

/// @brief 自动采样的可选字段补丁，位置沿用操作的起点及轨道字段。
/// @details 资源使用项目登记 ID。省略的字段从同批捕获的旧事件继承。
/// 偏移保持整数毫秒，不能在解析坐标前混入谱面锚点。
/// 此值只存在于预览请求期间，发布计划前会把资源标识和具体数值复制到最终组件。
struct SampleEdit {
    /// @brief 借用请求的已登记资源 ID，空表示未指定。
    std::string_view m_resource;
    /// @brief 相对锚点的有符号毫秒，零也是显式设置。
    std::optional<std::int64_t> m_offsetMs;
    /// @brief 实例音量倍率，独立于工程资源本身的增益。
    std::optional<float> m_volume;
};

/// @brief 本次只修改的单个来源属性，空值表示删除该键。
/// @details 校验阶段借用 JSON 的属性键和值，以免在请求错误时预先复制文本。
/// 冻结为计划前必须转成自有字符串。
struct FormatFieldInput {
    /// @brief 同一来源内的原始键。
    std::string_view m_key;
    /// @brief 借用当前 JSON 请求的文本。
    std::optional<std::string_view> m_value;
};

/// @brief 按来源管理局部属性变更，同名键不会跨来源覆盖。
/// @details 来源枚举用于模型索引，静态名称用于序列化计划差异。
/// 只有显式给出的键会参与比较；补丁不会替换整个来源。
struct FormatSourceInput {
    /// @brief 原生扩展属性所属来源。
    MapMetadataType m_kind;
    /// @brief 公共字段名，生命周期为静态。
    std::string_view m_name;
    /// @brief 非空的有界局部补丁。
    std::vector<FormatFieldInput> m_fields;
};

/// @brief 新建批注的目标和可编辑正文，更新只使用正文。
/// @note 已有批注保留创建时的作者和目标。重新定位须通过删建表达，
/// 使撤销可以分别恢复旧身份、旧锚点和新建对象。
/// @details 物件引用借用输入字符串；拍位使用 Operation 共用的起点字段。
/// 作者先经 Creator 规则规范化，保存时按原生批注限制校验字节数。
struct AnnotationInput {
    /// @brief 时间戳是缺省目标，解析物件目标时选择其持久化枚举。
    BeatmapAnnotationTargetKind m_kind{
        BeatmapAnnotationTargetKind::TIMESTAMP
    };
    /// @brief 新建时使用的规范化 Creator。
    std::string m_author;
    /// @brief 保留 Markdown 正文的全部原始空白。
    std::string_view m_content;
    /// @brief 已有玩家根或自动采样 ID。
    std::string_view m_target;
    /// @brief 指定玩家根上的一个折线子段。
    std::string_view m_segment;
};

/// @brief chart.update 可填写的文本、格式属性和三个独立轨道域。
/// @details 文本暂借请求，冻结后使用拥有所有权的值。数量不相加成为一个总轨数。
/// 各字段独立区分缺省与显式零值，尤其是未填写 BGM 数量和清空 BGM 区。
/// 这里只借用 JSON 文本，不能让运行线程从原请求回填元数据。
struct SettingsEdit {
    std::optional<std::string_view> m_title;       ///< 谱面歌曲标题。
    std::optional<std::string_view> m_author;      ///< 谱面作者。
    std::optional<std::string_view> m_difficulty;  ///< 原生 version 难度标签。
    std::optional<int>              m_player;      ///< 玩家轨道数。
    std::optional<int>              m_bgm;         ///< BGM 轨道数，可为零。
    std::optional<int>              m_draft;       ///< 持久草稿轨道数。
    /// @brief 属性补丁按来源分组，省略的域和键继续使用原值。
    std::vector<FormatSourceInput> m_format;
};

/// @brief 从请求读取的可选曲线字段，不含派生拍长或积分映射。
/// @note 秒域字段与拍域字段的互斥依赖合并后的轴；解析时不能把缺省轴理解成秒。
/// 字段用 optional 区分省略和显式零值，避免更新时抹掉已有的终值或控制点。
/// @details 省略整个补丁保留曲线，null 用 clear
/// 表示；对象只覆盖明确给出的属性。
/// 自定义表达式在真实段长已确定后编译，当前只借用请求文本。
struct InterpolationEdit {
    /// @brief 清空所属时间点的曲线，保留该点和它的起值。
    /// @note 是否还修改起值由时间点补丁决定，曲线清除本身不修改其他字段。
    bool m_clear{};
    /// @brief 段长始终以秒输入，即便函数自变量按拍计算。
    std::optional<double> m_duration;
    /// @brief 预设曲线的终值，或对自定义函数终值的显式校验值。
    std::optional<double> m_endValue;
    /// @brief 秒域的输出密度，拍域密度由分拍和最终 BPM 派生。
    std::optional<double> m_samples;
    /// @brief 使用原生保存的曲线枚举。
    std::optional<TimingCurve> m_curve;
    /// @brief 四个贝塞尔控制坐标按原生顺序排列。
    /// @note 控制点的单位区间约束独立于时长和效果参数。
    std::optional<std::array<double, 4>> m_control;
    /// @brief 缺省沿用现有自变量，新曲线默认为秒。
    std::optional<TimingVariable> m_variable;
    /// @brief 有界的正有理分拍，拍域专用。
    std::optional<std::array<int, 2>> m_step;
    /// @brief 显式提供时采用自定义曲线，仍须在对应定义域内通过编译。
    std::string_view m_function;
};

/// @brief 一次模板应用的共同坐标，由同一谱面基线反解。
/// @details 范围为闭区间，只限制写入位置；未指定下界时从锚点起算。
/// 基准可以是组内任一点，范围下界独立于基准以容纳负偏移。
/// 一个组只保留一份定义；各成员借组号和下标寻址。
/// @note 只在预览构造期间存在。提交冻结后的组件，不重新读取或定位模板。
struct TemplateApplication {
    TimingTemplate          m_definition;    ///< 原生定义，包含负偏移和曲线。
    Position                m_anchor;        ///< 模板零偏移对应的目标位置。
    std::optional<Position> m_start;         ///< 有范围时可覆盖默认下界。
    std::optional<Position> m_end;           ///< 缺省时不限制整体范围。
    std::size_t             m_requestIndex;  ///< 模板级校验失败的原始输入索引。
};

/// @brief 用稳定的组内索引展开模板，不让预览令牌持有调用方 JSON。
/// @details 原始请求下标用于定位操作，点序号用于在该操作内定位成员。
/// 分开储存可避免前面有对象变换时将展开下标误认为模板下标。
struct TemplateMember {
    std::size_t m_group;      ///< 当前请求中已解码的模板组。
    std::size_t m_point;      ///< 原模板的点序号，用于回执和错误定位。
    bool        m_beatCurve;  ///< 捕获不变红线以便在最终拍轴上重建曲线。
};

/// @brief 一次保速改红线请求，坐标在同一编辑前节拍上解析。
/// @details 只改变半开区间内的节奏。红线和补偿绿线都展开成完整的时间线差异。
/// @note 区间端点可能使用拍位；请求关联值只在同步预览期间借用。
struct BpmCompensation {
    Position         m_start;         ///< 包含左边界。
    Position         m_end;           ///< 右边界恢复原 BPM 和有效 SV。
    double           m_bpm;           ///< 区间内统一的新 BPM。
    std::string_view m_ref;           ///< 生成的成员共享调用方关联值。
    std::size_t      m_requestIndex;  ///< 生成的成员共享原始输入下标。
};

/// @brief 保留未求值的请求，使 JSON 解析与节奏计算无需持有会话锁。
/// @details 字符串视图只在当前 previewChartEdit 调用中使用。
/// 捕获目标对象前先验证整个请求的字段形状，拒绝无效请求无需借用会话。
/// 删除路径只带身份，交给预览冻结前态而无需反解坐标。
struct Operation {
    /// @brief 借用本次请求中已验证的操作名。
    std::string_view m_name;
    /// @brief 新建时为空。
    std::string_view m_objectId;
    /// @brief 可选调用方关联值，不充当对象身份。
    std::string_view m_ref;
    /// @brief 由操作名确定的根物件类型。
    NoteType m_type{};
    /// @brief 草稿的身份与几何均属于独立轨道域。
    bool m_draft{};
    /// @brief 删除无需目标坐标。
    bool m_delete{};
    /// @brief 更新时省略则沿用原轨。
    std::optional<int> m_lane;
    /// @brief 更新时省略则沿用原起点。
    std::optional<Position> m_start;
    /// @brief Hold 更新时省略则保留原长度。
    std::optional<Position> m_end;
    /// @brief 明确设定 Flick 终轨；省略时保留已有轨差。
    std::optional<int> m_endLane;
    /// @brief 尾点序列；空 optional 表示只平移原折线。
    std::optional<std::vector<SegmentInput>> m_segments;
    /// @brief 非空表示时间线操作；参数由该效果类型解释。
    std::optional<TimingEffect> m_timingEffect;
    /// @brief 普通点创建必填；自定义曲线可从 f(0) 推导。
    std::optional<double> m_timingValue;
    /// @brief 局部改动或清除插值，不覆盖所属事件的格式元数据。
    std::optional<InterpolationEdit> m_interpolation;
    /// @brief 模板成员使用完整原生值，不经单点的字段补丁。
    std::optional<TemplateMember> m_templateMember;
    /// @brief 有值表示自动采样增删改，删除不含任何后态字段。
    std::optional<SampleEdit> m_sample;
    /// @brief 非空表示谱面级补丁，无物件 ID 可寻址。
    std::optional<SettingsEdit> m_settings;
    /// @brief 谱面级批注有独立 ID，不能当作物件属性补丁。
    /// @note 按原始批次输入索引回显，不会展开为目标对象的变更。
    /// 同批若修改目标，两条记录各自持有前态和后态。
    std::optional<AnnotationInput> m_annotation;
    /// @brief 批量变换已展开为按源物件寻址的操作。
    std::optional<Transform> m_transform;
    /// @brief 同一根的各项目标汇入一个动作，避免更新子段时相互覆盖。
    std::vector<PropertyEdit> m_properties;
    /// @brief 批量成员共享调用方在 operations 中的原始下标。
    /// @note 展开后的索引只用于内部数组，不泄露给协议回执。
    std::size_t m_requestIndex{};
};

/// @brief 可撤销的完整时间线状态，包括已有曲线及格式字段。
/// @details 保存实际组件，供逻辑线程建立正式历史。
/// 对象类型、参数单位和曲线定义的合法性在预览阶段确定。
/// 提交只需复核目标，就能用这组值构造 BatchTimelineAction。
/// @warning 只在低频预览和提交复制曲线缓存的所有权；即使原事件在等待
/// 中删除，复核和预览回执也不需要访问已失效的组件地址。
struct TimingChange {
    /// @brief 时间线实体的固定效果；本操作不会跨类型转换。
    TimingEffect m_effect;
    /// @brief 新建没有前态，既有点须与冻结值匹配。
    std::optional<TimelineComponent> m_before{};
    /// @brief 删除没有后态，更新只覆盖本次指定的字段。
    std::optional<TimelineComponent> m_after{};
};

/// @brief 冻结自动采样值，交给独立的采样注册表与 BatchSampleAction。
/// @details 保留来源格式属性和稳定 ID，撤销更新或删除时可完整恢复。
/// 与其它领域共用队列和修订，实体槽仍只在所属注册表有效。
/// 前态保存原始资源引用。回执的规范 ID 不会覆盖尚未修改的旧引用。
struct SampleChange {
    /// @brief 新建仅有后态；原实体会在提交时用此值复核。
    std::optional<SampleComponent> m_before;
    /// @brief 删除仅有前态；创建与更新均使用同一个已冻结的后态。
    std::optional<SampleComponent> m_after;
};

/// @brief 和谱面设置查询相同的一组可撤销值。
/// @details 标题 Unicode 值若原来只是标题镜像，可随标题同步；单独的译名保留。
/// 不复制路径、主音频绑定、引用或整个 BaseMapMeta，避免历史覆盖无关设置。
/// 文本和数量都是会话真实值；磁盘元数据中的轨数可能尚未同步。
/// 批注、项目资源指针和显示名称不属于这一组字段，保存器处理它们的既有生命周期。
struct SettingsValues {
    std::string m_title;         ///< 标准歌曲标题。
    std::string m_titleUnicode;  ///< 现有 Unicode 标题。
    std::string m_author;        ///< 作者。
    std::string m_difficulty;    ///< 难度标签。
    int         m_player{};      ///< 玩家轨道数。
    int         m_bgm{};         ///< BGM 轨道数。
    int         m_draft{};       ///< 项目草稿轨道数。
    /// @brief 用真实字段值比对修订外变化。
    bool operator==(const SettingsValues&) const = default;
};

/// @brief 区别三个互不重叠的轨道域及其公开坐标。
enum class LaneArea { Player, Bgm, Draft };

/// @brief 一个根物件对缩轨的影响，不重复报告折线投影。
/// @details 只收集违反目标域的轨号，足以诊断横段末端和被删除的草稿左侧边界。
/// BGM 轨使用区内索引；草稿沿用持久化转换后的实际负轨。
struct LaneImpact {
    LaneArea         m_area;    ///< 用于区分正式物件、自动采样、草稿的域。
    std::string      m_id;      ///< 所属轨道域中的稳定 ID。
    std::string_view m_type;    ///< 物件类型，不借用会话字符串。
    double           m_time{};  ///< 锚点源秒，用来定位重合物件。
    std::vector<std::int64_t> m_lanes;  ///< 移除区中的实际轨道。
};

/// @brief 一个扩展属性对应的前态和后态，区分缺失与空字符串。
/// @details 前态既是乐观提交条件，也用于撤销恢复；后态只来自验证后的请求。
/// 容器在预览和提交之间可能有其它写入，计划不持有实时容器地址。
struct FormatFieldChange {
    /// @brief 保存原拼写避免换键。
    std::string m_key;
    /// @brief 复核与撤销采用的已冻结值。
    std::optional<std::string> m_before;
    /// @brief 空值表示移除此键。
    std::optional<std::string> m_after;
};

/// @brief 扩展属性动作按来源成组写入，只保存请求触及的字段。
/// @details 原先有空组与完全不存在的来源需要分别处理。
/// 一组的所有字段写入后再清理空组，结果不依赖补丁内的键顺序。
struct FormatSourceChange {
    /// @brief 原生存储的命名空间。
    MapMetadataType m_kind;
    /// @brief 查看的协议名称。
    std::string_view m_name;
    /// @brief 允许撤销恢复原先的空组。
    bool m_existed{};
    /// @brief 不包含未被寻址的属性。
    std::vector<FormatFieldChange> m_fields;
};

/// @brief 冻结已寻址的谱面批注和新建时依附物件的前态锚点。
/// @note 时间批注没有物件句柄。拍位坐标使用同批操作的 BPM 前态。
/// 物件句柄只在当前打开代次内用于复核，持久化始终使用稳定目标 ID。
/// @details 旧批注的索引只用于同一修订下的提交复核，历史仍按稳定 ID 编辑。
/// 新建仅有后态，谱面级批注原样保留作者、目标和毫秒回退锚点。
struct AnnotationChange {
    /// @brief 新建时为空。
    std::optional<BeatmapAnnotation> m_before;
    /// @brief 删除时为空。
    std::optional<BeatmapAnnotation> m_after;
    /// @brief 原始批注在会话列表中的位置。
    std::optional<std::size_t> m_index;
    /// @brief 新建的物件目标所属注册表句柄。
    entt::entity m_anchor{ entt::null };
    /// @brief 折线子段的所属根，采样则为自身。
    std::string m_rootId;
    /// @brief 锚点引用折线内嵌子段。
    bool m_subNote{};
    /// @brief 提交时验证的原始回退锚点。
    double m_anchorMs{};
};

/// @brief 冻结谱面级参数及其对 ECS 对象的影响。
/// @details 采样迁移表只记录玩家宽度变化时受影响的绝对轨号；
/// 唯一可写的草稿内容仍由项目服务维护，独立版本必须在提交时复核。
/// 原占用的轨道信息只活到预览回包，执行只借助修订和已冻结的迁移表。
/// 迁移表按实体保存绝对前后轨号，不能按时间或音频资源反查重合采样。
struct SettingsChange {
    SettingsValues m_before;           ///< 同一会话修订的完整旧值。
    SettingsValues m_after;            ///< 用户指定字段覆盖后的最终值。
    std::uint64_t  m_draftRevision{};  ///< 共享草稿组在捕获时的版本。
    bool           m_bgmExplicit{};    ///< 本批显式指定的最终 BGM
                                       ///< 宽度优先于放置时的自动扩轨。
    /// @brief 缩轨时收集原本占用将消失轨道的物件，后续按批次结果解释。
    std::vector<LaneImpact> m_impacts;
    /// @brief 被同批显式编辑的自动采样由自己的动作处理，不重复迁移。
    std::vector<TrackCountAction::SampleTrackChange> m_sampleTracks;
    /// @brief 扩展属性只复制被修改的键，用于复核、差异显示和选择性历史恢复。
    /// @note 保留请求指定但未发生变化的键，用于完整回显和提交复核。
    /// 是否产生元数据动作由实际键差异或通用文本变化决定。
    std::vector<FormatSourceChange> m_format;
};

/// @brief 对某个实体的冻结差异，原始实体句柄仅保留在会话内部。
/// @details 新建只有后态、删除只有前态，更新两者都存在。
/// 内部句柄只可用于所属会话；即使尚未失效也要重新核对逻辑 ID。
/// 保留原操作次序，客户端可凭 index 将预览和实际新建的 ID 对应起来。
struct Change {
    /// @brief 复核句柄仍指向同一物件。
    std::string m_objectId;
    /// @brief 回显调用方提供的关联值。
    std::string m_ref;
    /// @brief 用于预览和回执标识操作。
    std::string m_operation;
    /// @brief 新建实体直到提交都未分配。
    entt::entity m_entity{ entt::null };
    /// @brief 预览时核对种类，执行时再次核对。
    NoteType m_type{};
    /// @brief 草稿的身份与几何均属于独立轨道域。
    bool m_draft{};
    /// @brief 新建时为空。
    std::optional<Geometry> m_before;
    /// @brief 删除时为空。
    std::optional<Geometry> m_after;
    /// @brief 旧路径的子实体按段索引排列；缺失投影时留空槽。
    std::vector<entt::entity> m_children{};
    /// @brief 整体平移保持段次序，旧存档没有段 ID 时也可按原位置保留属性。
    bool m_translatePolyline{};
    /// @brief 时间线走独立注册表，不能与音符几何同时存在。
    std::optional<TimingChange> m_timing{};
    /// @brief BGM 采样修改使用独立身份域，不能索引音符或时间线注册表。
    std::optional<SampleChange> m_sample{};
    /// @brief 谱面批注使用模型列表，与音符和采样注册表分开。
    /// @note 同一批可并存独立批注、物件旧式注记和格式字段。
    /// 有批注时，注册表实体的其它分支不处理本条差异。
    std::optional<AnnotationChange> m_annotation{};
    /// @brief 同一根及其子段的属性差异；属性批次不变更路径。
    std::vector<PropertyChange> m_properties;
    /// @brief 源操作下标；组内每个成员各返回一条差异。
    std::size_t m_requestIndex{};
    /// @brief 有值时标识同一输入操作中生成的第几个原生模板点。
    std::optional<std::size_t> m_templateIndex;
    /// @brief 保留 m_before 作源复核，历史仍记录为创建。
    /// @note 前态存在不意味着源会被修改或恢复。复制的新 ID 在成功后才公开。
    bool m_copy{};
    /// @brief 已经符合变换规则的成员只出现在回执中。
    bool m_unchanged{};
};

/// @brief 计划仅允许从 prepared 进入一次队列，其余状态是可查询结果。
/// @details Prepared 可以逐出，Pending 必须保留到命令执行或销毁；
/// Succeeded、Conflict、Failed 均为终态，重试提交不会再执行。
enum class EditState { Prepared, Pending, Succeeded, Conflict, Failed };

/// @brief 独立于当前画布编辑历史的草稿组基线。
/// @details 同一项目内多个会话可读取同一草稿组。其它会话修改侧车后，
/// 本会话的编辑版本可能仍与计划匹配，因此不能用它替代草稿版本。
/// 宽度另作快照，覆盖首次写入、尚未持久化草稿组的谱面。
struct DraftBaseline {
    int           m_laneCount{};  ///< 确定负轨左边界的宽度。
    std::uint64_t m_revision{};   ///< 项目侧车组的同步版本。
};

/// @brief 冻结的编辑差异及它的执行回执。
/// @details ID 在目录发布前写入，差异也在发布前冻结。
/// 会话队列与目录分别持有所有权；目录可保留已销毁会话的结果。
/// 一次排队只产生一个回执，且不会借用已关闭谱面的可变数据。
struct EditPlan {
    /// @brief 跨进程实例区分的公开编号，也是提交幂等键。
    std::string m_id;
    /// @brief 始终按显式画布寻找目标。
    std::string m_chartId;
    /// @brief 打开代次，不随焦点切换。
    std::string m_generation;
    /// @brief 仅比较所有权，不延长模型生命周期。
    std::weak_ptr<BeatMap> m_source;
    /// @brief 预览使用的编辑历史修订。
    std::uint64_t m_revision{};
    /// @brief 轨道布局改变使预览失效。
    int m_trackCount{};
    /// @brief 采样操作才捕获 BGM 布局，轨道变更后旧计划失效。
    /// @note 空表示批次不涉及采样，零表示没有持久化 BGM 轨。
    std::optional<int> m_bgmTrackCount;
    /// @brief 有草稿物件操作时捕获并校验侧车组，含纯创建请求。
    std::optional<DraftBaseline> m_draft;
    /// @brief 同批改红线后实际发生派生变化的既有拍域曲线。
    /// @details 旧谱面可能没有主动选择的曲线条目，其状态仍依赖被编辑的 BPM。
    /// 批次完成前不发布准备好的拍轴，依赖项在预览只以原时间点 ID 展示。
    /// 与显式请求共用 BatchTimelineAction，以免撤销红线时仍显示后态函数。
    /// @note 不占请求的操作下标，并在成功前随批次一次性复核。
    std::vector<BatchTimelineAction::Entry> m_reboundCurves;
    /// @brief 仅有批注操作时捕获原条数，用于复核同批增删后的总容量。
    /// @note 没有批注操作时保持空 optional，不会在提交时触碰批注列表。
    /// 值为零则说明首次写入依赖空表基线。
    std::optional<std::size_t> m_annotationCount;
    /// @brief 计划发布后只读；顺序与请求相同。
    std::vector<Change> m_changes;
    /// @brief 每批至多一个谱面级补丁；索引用于回执，其他领域仍共用同一历史。
    /// @note 此处索引分辨布局元数据和其它无既有对象的新建操作。
    /// 创建物件时会生成 ID；设置补丁无需分配 ECS 实体。
    std::optional<std::size_t> m_settingsIndex;
    /// @brief settingsIndex 存在时由预览冻结的布局与元数据。
    /// @note 计划发布后仍保持原样，逻辑动作会取得自己的前后态副本。
    std::optional<SettingsChange> m_settings;
    /// @brief 本次显式请求绑定的音效 ID，逻辑线程提交前再次核验。
    /// @note 不包含继承的旧绑定，属性编辑不会阻止修复有缺失资源的旧谱面。
    /// 在计划发布前收集并去重，之后无需从属性回执反推需校验的资源。
    std::unordered_set<std::string> m_requiredEffects;
    /// @brief 自动采样的新引用可选择 Main 或 Effect，和玩家采样的约束分开。
    /// @note 只收集显式提供的 ID，修复或删除旧事件无需原资源仍在工程中。
    std::unordered_set<std::string> m_requiredBgmAudio;
    /// @warning 外部提交者发布 Pending，逻辑线程或最终析构者发布终态；
    /// acquire/release 保护下面的回执字段，常规渲染和更新不访问。
    std::atomic<EditState> m_state{ EditState::Prepared };
    /// @brief 终态失败说明，发布后只读。
    const char* m_error{};
    /// @brief 完成动作后的新修订。
    std::uint64_t m_resultRevision{};
    std::vector<std::string>
        /// @brief 按原始操作下标记录新建对象的实际身份。
        m_newIds;

    /// @brief 发布失败或成功；调用时已填妥所有回执数据。
    /// @warning 只在显式命令执行及丢弃时写，release 使轮询无需锁会话。
    void finish(EditState state, const char* reason = nullptr)
    {
        m_error = reason;
        m_state.store(state, std::memory_order_release);
    }
};

/// @brief 目录锁只管理短时计划查找、登记和从预览切换至排队。
/// @details 目录不从逻辑执行路径读取，避免外部轮询反向阻塞编辑器。
/// 批次容量与目录容量独立，分别控制单个动作和积压请求的上限。
/// 同一计划的新连接通过目录判断是否已被接受，既不重建也不重放。
struct EditPlans {
    /// @brief 不从此锁反向进入会话。
    std::mutex m_mutex;
    /// @brief 淘汰最早的非排队计划。
    std::deque<std::shared_ptr<EditPlan>> m_items;
};

/// @brief 所有连接共享目录，重复连接可以查询原提交结果。
/// @return 当前进程内的唯一目录。
/// @note 编辑器进程重启后旧 ID 不可恢复；客户端应重新查询谱面。
EditPlans& plans()
{
    static EditPlans catalog;
    return catalog;
}

/// @brief 查找仍保留的计划；调用方已持有目录锁。
/// @param catalog 受调用方已持有的短时目录锁保护。
/// @param id MCP 回传的普通字符串，不被解释为路径或对象地址。
/// @return 只在同一目录临界区内有效的迭代器，未找到时为 end。
auto findPlan(EditPlans& catalog, std::string_view id)
{
    return std::ranges::find(catalog.m_items, id, [](const auto& plan) {
        return std::string_view(plan->m_id);
    });
}

/// @brief 为拒绝接收的工具请求生成错误，与已执行的失败回执区分。
/// @param reason 领域错误说明，不包含本机绝对路径。
/// @return 工具级错误；已经排队的终态经 edit_result 风格返回。
Json fail(const char* reason)
{
    return { { "error", reason } };
}

/// @brief 从请求借用字符串，错误类型不会隐式转换。
/// @param object 从协议层解析得到的值对象。
/// @param field 固定的键名，由服务内部指定。
/// @return 借用同次 RPC 的字符串；字段缺省或不合法时为空。
std::string_view text(const Json& object, const char* field)
{
    const auto it = object.find(field);
    return it != object.end() && it->is_string()
               ? std::string_view(it->get_ref<const std::string&>())
               : std::string_view{};
}

/// @brief 识别四种物件变换，基础增删改仍使用各自的类型前缀。
/// @param name 原样借用的 op 字段，再由调用者验证对应的形状。
/// @return 属于正式根物件变换时返回其类型；其它名称由旧解析路径处理。
std::optional<TransformKind> transformKind(std::string_view name)
{
    if ( name == "objects.move" ) return TransformKind::Move;
    if ( name == "objects.copy" ) return TransformKind::Copy;
    if ( name == "objects.mirror" ) return TransformKind::Mirror;
    if ( name == "objects.quantize" ) return TransformKind::Quantize;
    return std::nullopt;
}

/// @brief 在锁外把变换组展开为有限数量的独立目标。
/// @param value 当前批次中的一个请求对象。
/// @param kind 已识别的变换类型。
/// @param index 原始请求下标，预览和回执均用此下标关联结果。
/// @param remaining 将每个属性目标和几何操作计入后的剩余展开槽位。
/// @param parsed 按调用方提供的目标顺序追加的操作。
/// @return 非空时为拒绝理由；任何成员无效都会放弃整批解析结果。
const char* parseTransform(const Json& value, TransformKind kind,
                           std::size_t index, std::size_t remaining,
                           std::vector<Operation>& parsed)
{
    // 请求组在扩展前计入剩余预算，避免单个操作描述符生成无限动作或预览结果。
    // 数组顺序决定同组回执顺序，不从散列索引的迭代次序回推。
    const auto ids = value.find("objectIds");
    if ( ids == value.end() || !ids->is_array() || ids->empty() ||
         ids->size() > remaining )
        return "Provide objectIds within the 128-object batch limit.";
    const auto ref = text(value, "ref");
    if ( value.contains("ref") && (ref.empty() || ref.size() > 128) )
        return "ref must be a non-empty string of at most 128 bytes.";
    Transform   transform{ kind };
    std::size_t fields = 2 + value.contains("ref");
    if ( kind == TransformKind::Move || kind == TransformKind::Copy ) {
        // 偏移只由请求控制，不从画布插入点或项目配置读取。
        if ( const auto seconds = value.find("deltaSeconds");
             seconds != value.end() ) {
            if ( !seconds->is_number() )
                return "deltaSeconds must be a number.";
            // 偏移在此可以为负。施加后的所有时刻才按绝对谱面边界判断。
            transform.m_seconds = seconds->get<double>();
            if ( !std::isfinite(transform.m_seconds) ||
                 std::abs(transform.m_seconds) > MAX_SECONDS )
                return "deltaSeconds is outside the supported range.";
            ++fields;
        }
        if ( const auto lanes = value.find("deltaLanes");
             lanes != value.end() ) {
            if ( !lanes->is_number_integer() ||
                 lanes->get<double>() < std::numeric_limits<int>::min() ||
                 lanes->get<double>() > std::numeric_limits<int>::max() )
                return "deltaLanes must be a signed integer in range.";
            // 仅保存无损整数偏移，加上旧轨道时仍用宽整数独立检查尾轨。
            transform.m_lanes = lanes->get<int>();
            ++fields;
        }
        if ( kind == TransformKind::Move && transform.m_seconds == 0.0 &&
             transform.m_lanes == 0 )
            return "Move requires a nonzero time or lane offset.";
    }
    if ( kind == TransformKind::Quantize ) {
        // 精度显式声明，防止当前皮肤的分拍线改变同一请求的语义。
        const auto divisions = value.find("divisionsPerBeat");
        if ( divisions == value.end() || !divisions->is_number_integer() ||
             divisions->get<double>() < 1 ||
             divisions->get<double>() > Editor::MAX_CHART_QUANTIZE_DIVISIONS )
            return "divisionsPerBeat must be an integer from 1 to 192.";
        transform.m_divisions = divisions->get<int>();
        ++fields;
    }
    // 变换字段互斥。无关键必须报错，以免把镜像和量化的命令混当成无效参数。
    // 构造每个操作前核对所有已识别的字段，未知键不会被悄悄丢弃。
    if ( value.size() != fields )
        return "Unexpected field for object transform.";

    // 同一复制组不能重复列出来源；不同复制组可以读取同一源的基线。
    std::unordered_set<std::string_view> seen;
    // 不允许在同一组中重复源，跨组则由全批的读写索引约束。
    for ( const auto& id : *ids ) {
        if ( !id.is_string() ) return "Each objectId must be a string.";
        const std::string_view source = id.get_ref<const std::string&>();
        if ( source.empty() || !seen.insert(source).second )
            return "The transform group contains an empty or repeated "
                   "objectId.";
        Operation op;
        op.m_name         = text(value, "op");
        op.m_objectId     = source;
        op.m_ref          = ref;
        op.m_transform    = transform;
        op.m_requestIndex = index;
        parsed.push_back(std::move(op));
    }
    return nullptr;
}

/// @brief 验证单项补丁，区分采样缺省、解绑和新绑定。
/// @param value 根据正式根与可选子段 ID 寻址的单项目标。
/// @return 可用于冻结的补丁，或不依赖会话状态的入参错误。
/// @details 批注按底层存储的 UTF-8 字节上限检查，数值按实例音量类型约束。
/// 只解析绑定的项目身份，不接受路径，也不在协议线程加载音频。
/// @note 零倍率仍是有效绑定，由项目登记表判断资源类型。
std::expected<PropertyEdit, const char*> parsePropertyEdit(const Json& value)
{
    const auto rootId    = text(value, "objectId");
    const auto segmentId = text(value, "segmentId");
    const auto noteText  = value.find("annotation");
    const auto sample    = value.find("sampleBinding");
    // 内部用空子段 ID 代表根，显式空串必须拒绝，防止误改父对象。
    if ( rootId.empty() || (value.contains("segmentId") && segmentId.empty()) )
        return std::unexpected("Provide objectId and an optional segmentId.");
    if ( noteText == value.end() && sample == value.end() )
        return std::unexpected("Provide annotation or sampleBinding.");
    // 拒绝未知键，避免拼错属性时意外应用同一补丁的另一部分。
    if ( value.size() != 1U + !segmentId.empty() + (noteText != value.end()) +
                             (sample != value.end()) )
        return std::unexpected("Unexpected field for object properties.");

    PropertyEdit edit{ .m_segmentId = segmentId };
    if ( noteText != value.end() ) {
        // Schema 的 maxLength 以字符计数，存档和协作协议使用 UTF-8 字节数。
        if ( !noteText->is_string() ||
             noteText->get_ref<const std::string&>().size() >
                 MAX_NOTE_ANNOTATION_BYTES )
            return std::unexpected(
                "annotation must be a string of at most 8192 UTF-8 bytes.");
        edit.m_annotation = noteText->get_ref<const std::string&>();
    }
    if ( sample != value.end() ) {
        // 显式 null 不读取旧资源，把后态直接冻结为无绑定。
        edit.m_sampleBinding.emplace();
        if ( !sample->is_null() ) {
            // 持久化的是项目资源标识，不是用于切片等入口的临时 resourceKey。
            // 不允许补丁覆盖资源文件和项目级混音配置。
            const auto id     = text(*sample, "resourceId");
            const auto volume = sample->find("volume");
            if ( id.empty() ||
                 sample->size() != 1U + (volume != sample->end()) ||
                 (volume != sample->end() && !volume->is_number()) )
                return std::unexpected(
                    "sampleBinding must be null or provide resourceId and "
                    "optional volume.");
            // 双精度域先校验，再转为实际可保存的浮点倍率。
            // 缺省使用中性倍率，播放时仍会应用工程资源音量。
            const double gain =
                volume == sample->end() ? 1.0 : volume->get<double>();
            if ( !std::isfinite(gain) || gain < 0.0 ||
                 gain > std::numeric_limits<float>::max() )
                return std::unexpected("Sample volume is outside range.");
            edit.m_sampleBinding->emplace(std::string(id),
                                          static_cast<float>(gain));
        }
    }
    return edit;
}

/// @brief 保持根首次出现的顺序，把同一组内的子段合成一份根快照。
/// @param value 包含一组目标及可选关联值的 JSON 操作。
/// @param index 外层 operations 下标，同组不同根使用它关联回执。
/// @param expanded 与几何和时间线动作共享的展开目标数。
/// @param parsed 按根首次出现顺序记录解析后的批次。
/// @param plan 收集调用方显式设置的音效身份。
/// @return 空值代表整组通过形状校验；失败时调用方丢弃全部暂存结果。
/// @details 每个子段也占用一个展开槽，避免借同一根上的许多补丁绕开批次上限。
/// 同一根或子段不能有两份补丁，否则请求顺序会决定最终状态。
const char* parseProperties(const Json& value, std::size_t index,
                            std::size_t&            expanded,
                            std::vector<Operation>& parsed, EditPlan& plan)
{
    // 在复制批注和值之前限制目标数，多个子段不能绕过批次上限。
    const auto edits = value.find("edits");
    if ( edits == value.end() || !edits->is_array() || edits->empty() ||
         edits->size() > MAX_OPERATIONS - expanded )
        return "Provide edits within the 128-target batch limit.";
    const auto ref = text(value, "ref");
    if ( value.contains("ref") && (ref.empty() || ref.size() > 128) )
        return "ref must be a non-empty string of at most 128 bytes.";
    if ( value.size() != 2U + !ref.empty() )
        return "Unexpected field for the object property group.";

    std::unordered_map<std::string_view, std::size_t> roots;
    for ( const auto& valueEdit : *edits ) {
        auto edit = parsePropertyEdit(valueEdit);
        if ( !edit ) return edit.error();
        const auto id              = text(valueEdit, "objectId");
        const auto [root, created] = roots.try_emplace(id, parsed.size());
        if ( created ) {
            // 记录展开位置而非地址，后续追加其他根可能移动容器。
            Operation op;
            op.m_name         = text(value, "op");
            op.m_objectId     = id;
            op.m_ref          = ref;
            op.m_requestIndex = index;
            parsed.push_back(std::move(op));
        }
        // 此处合并同组根和子段；跨组仍使用外层的根级写入约束。
        auto& properties = parsed[root->second].m_properties;
        if ( std::ranges::find(properties,
                               edit->m_segmentId,
                               &PropertyEdit::m_segmentId) != properties.end() )
            return "Each object or segment may be edited once in the group.";
        // 缺省或解绑无需校验旧音效，允许修复引用已丢失的旧谱面。
        if ( edit->m_sampleBinding && *edit->m_sampleBinding )
            plan.m_requiredEffects.insert(
                (**edit->m_sampleBinding).m_audioResourceId);
        properties.push_back(std::move(*edit));
    }
    expanded += edits->size();
    return nullptr;
}

/// @brief 确认新绑定仍然指向当前工程允许的音频资源。
/// @param plan 含去重后的新绑定身份，继承的旧值不参与核验。
/// @param project 同一次检验所用的不可变工程快照，可为空。
/// @return 全部新引用有效时为空；否则返回对应领域的错误。
/// @warning 只在显式预览和命令提交时调用，不读取音频文件。
/// @details BGM 自动播放允许主音轨和音效；玩家物件仍只允许音效。
/// 工程资源表可在谱面历史之外改变，不能用谱面修订替代此次检查。
/// 写入 ID 必须精确匹配工程登记，旧格式的路径解析只用于生成读模型。
/// 同一资源只需复核一次，即使两个或更多采样使用它同时起播。
/// 绑定前态故意不参与此门禁，用户可以清理声源已移除的旧谱面。
const char* editResourceError(const EditPlan&       plan,
                              const ProjectUiState* project)
{
    const auto valid = [&](const auto& ids, bool allowMain) {
        // 空集合无需项目资源，普通音符或删除旧采样不因此失效。
        return std::ranges::all_of(ids, [&](const auto& id) {
            if ( !project || !project->m_details ) return false;
            const auto& resources = project->m_details->m_audioResources;
            const auto  resource =
                std::ranges::find(resources, id, &AudioResource::m_id);
            return resource != resources.end() &&
                   (resource->m_type == AudioTrackType::Effect ||
                    (allowMain && resource->m_type == AudioTrackType::Main));
        });
    };
    if ( !valid(plan.m_requiredEffects, false) )
        return "sampleBinding must refer to a registered project effect.";
    if ( !valid(plan.m_requiredBgmAudio, true) )
        return "resourceId must refer to a registered Main or Effect resource.";
    return nullptr;
}

/// @brief 与 Note 创建保持一致，坐标必须非负且可换成毫秒。
/// @param seconds 源谱面的绝对时间或计算出的尾点，单位为秒。
/// @return 保持有限且可以无溢出地转换到文件毫秒单位时为真。
/// @note 拍位解析结果也要复用此检查，首条红线可在零秒之前。
bool validSeconds(double seconds)
{
    return std::isfinite(seconds) && seconds >= 0 && seconds <= MAX_SECONDS;
}

/// @brief 时间线允许音频原点之前的秒数，保存成毫秒也不能溢出。
/// @param seconds 引擎源时间，允许为负，必须有有限的毫秒表示。
/// @return 绝对值位于读写模型允许的范围。
bool validTimingSeconds(double seconds)
{
    return validSeconds(std::abs(seconds));
}

/// @brief 解析可省略的秒或拍位坐标；同一端点只能选择一种表示。
/// @param object 一项创建或更新操作。
/// @param secondsKey 该端点接受的绝对秒数键。
/// @param beatKey 该端点接受的拍位键。
/// @param allowNegative 时间线可使用音频原点之前的秒数，音符不允许。
/// @return 空 optional 表示调用者省略端点，unexpected 表示提供了无效端点。
/// @note 必需端点由动作形状决定，更新没有提供端点是保留原值的指令。
std::expected<std::optional<Position>, const char*> parsePosition(
    const Json& object, const char* secondsKey, const char* beatKey,
    bool allowNegative = false)
{
    // 某一端点没有字段时仍允许更新其他几何；调用者负责验证创建的必填端点。
    // 字段存在但无效是明确错误，不能被当作留空并沿用旧坐标。
    const auto seconds = object.find(secondsKey);
    const auto beat    = object.find(beatKey);
    if ( seconds != object.end() ) {
        // 避免重叠输入让工具暗自选择其中一种坐标。
        if ( beat != object.end() || !seconds->is_number() )
            return std::unexpected(
                "Use either time in seconds or one beat position.");
        // 音符必须在音频原点之后；早于零秒的 BPM 仍能为开头提供拍位。
        const auto time = seconds->get<double>();
        if ( !(allowNegative ? validTimingSeconds(time) : validSeconds(time)) )
            return std::unexpected(
                "Time in seconds is outside the supported range.");
        return Position(time);
    }
    if ( beat == object.end() ) return std::nullopt;
    if ( !beat->is_object() ||
         beat->size() != (beat->contains("subdivision") ? 3 : 2) )
        return std::unexpected(
            "Beat position requires measure, beat and optional subdivision.");
    if ( const auto parsed = Editor::parseChartBeatPosition(*beat) )
        return Position(*parsed);
    return std::unexpected("Invalid beat position.");
}

/// @brief 校验模板、锚点和可选的目标范围，原生格式不经过有损转换。
/// @details 在读取可能包含公式的定义前先检查展开预算。缺少范围上界时
/// 不接受孤立的下界，两个端点可分别使用绝对秒或拍位。
/// @param value 由批次解析器确认操作名的单项 JSON 请求。
/// @param index 未展开的请求下标，后续定位失败仍返回这个编号。
/// @param budget 此批剩余的展开名额，模板的每个点占一个。
/// @return 拥有原生定义和未求值坐标；无效输入不会捕获会话或生成计划。
std::expected<TemplateApplication, std::string> parseTemplateApplication(
    const Json& value, std::size_t index, std::size_t budget)
{
    // 入口读取实际定义，无须访问用户目录。
    // 同一份 JSON 能用在多个宿主，名称不参与定位。
    const auto definition = value.find("template");
    if ( definition == value.end() || !definition->is_object() )
        return std::unexpected("A native timing template object is required.");
    // 仅模板有明确且非空的 points 数组时才读公式。已展开的其它操作也占预算。
    const auto points = definition->find("points");
    if ( points != definition->end() && points->is_array() &&
         points->size() > budget )
        return std::unexpected("Batch exceeds 128 expanded operations.");
    const auto anchor = parsePosition(value, "timeSeconds", "position");
    if ( !anchor ) return std::unexpected(anchor.error());
    if ( !*anchor )
        return std::unexpected("A timing template anchor is required.");
    const auto ref = text(value, "ref");
    if ( value.contains("ref") && (ref.empty() || ref.size() > 128) )
        return std::unexpected("ref requires 1 to 128 bytes.");
    const auto range = value.find("range");
    // 内层模板允许原生读取器兼容扩展字段，外层编辑操作严格检查字段，
    // 防止拼错边界或位置键的请求仍可写入谱面。
    if ( value.size() != 3U + !ref.empty() + (range != value.end()) )
        return std::unexpected("Unknown timing template application field.");
    // 保留可选端点直到拍位解析。未提供下界时沿用实际锚点，而非固定零秒。
    std::optional<Position> start;
    std::optional<Position> end;
    if ( range != value.end() ) {
        // 显式范围即使含错误键也不能退回无边界模式。
        // 两个端点各自互斥，允许锚点、下界和上界使用不同表示。
        if ( !range->is_object() )
            return std::unexpected("Timing template range must be an object.");
        const auto lower =
            parsePosition(*range, "startSeconds", "startPosition");
        if ( !lower ) return std::unexpected(lower.error());
        const auto upper = parsePosition(*range, "endSeconds", "endPosition");
        if ( !upper ) return std::unexpected(upper.error());
        if ( !*upper || range->size() != 1U + lower->has_value() )
            return std::unexpected(
                "Timing template range requires an end and accepts one start.");
        // 未声明下界时允许从锚点起算；有负偏移的模板可显式向前扩展。
        start = *lower;
        end   = *upper;
    }
    // 由原生解析器统一解释枚举、存储单位和数学表达式。
    // MCP 只新增定位约束，不重新实现模板文件格式。
    auto loaded = readTimingTemplate(*definition);
    if ( !loaded ) return std::unexpected(std::move(loaded.error()));
    return TemplateApplication{
        std::move(*loaded), **anchor, start, end, index
    };
}

/// @brief 仅接受可无损表示且符号符合轨道域的整数；谱面范围稍后校验。
/// @param value 已通过外部对象类型检查的操作或子段。
/// @param field 根轨道或 Flick 终轨的字段名。
/// @param draft 草稿轨号必须为负。
/// @return 可表示的轨道；字段缺失和数值非法交给上层按上下文区分。
/// @details 先检查数值再转成 int，防止大于范围的无符号 JSON 整数经截断
/// 落入合法轨道。int 的全部有效值可用 double 精确比较。
std::optional<int> readLane(const Json& value, const char* field,
                            bool draft = false)
{
    const auto lane = value.find(field);
    if ( lane == value.end() || !lane->is_number_integer() )
        return std::nullopt;
    // 先比较范围，避免 JSON 的无符号大整数截断后变成合法负轨。
    const auto number = lane->get<double>();
    if ( draft ? number >= 0 || number < std::numeric_limits<int>::min()
               : number < 0 || number > std::numeric_limits<int>::max() )
        return std::nullopt;
    return lane->get<int>();
}

/// @brief 验证路径输入形状，将每段解析为其唯一可以改变的坐标。
/// @param input 已提供的非空段数组。
/// @param create 新折线没有旧段，因此禁止引用已有段标识。
/// @param draft 子段与根物件属于同一轨道域。
/// @return 端点序列，保持原序以便后续用真实 BPM 或秒数计算几何。
std::expected<std::vector<SegmentInput>, const char*> parseSegments(
    const Json& input, bool create, bool draft)
{
    if ( !input.is_array() || input.empty() ||
         input.size() > Editor::MAX_CHART_POLYLINE_SEGMENTS )
        return std::unexpected("segments must contain 1 to 128 entries.");
    // 同一请求也可能在两个新位置指名同一旧段。解析时拦截它，
    // 确保后续一条路径不能让单个子实体对应两个目的下标。
    std::vector<SegmentInput> segments;
    segments.reserve(input.size());
    std::unordered_set<std::string_view> retained;
    for ( const auto& item : input ) {
        if ( !item.is_object() )
            return std::unexpected("A polyline segment must be an object.");
        // 提交依赖稳定身份而非时间上的近似匹配。错误类型和空 ID 与省略不同。
        const auto id = text(item, "segmentId");
        if ( item.contains("segmentId") &&
             (create || id.empty() || !retained.insert(id).second) )
            return std::unexpected(
                "Each retained segmentId must be unique and can only be used "
                "in an update.");
        // 类型与端点组成严格形状，隐式段首总由前一段的实际终点给出。
        if ( item.size() != 2U + static_cast<std::size_t>(!id.empty()) )
            return std::unexpected(
                "Each segment needs its type and one endpoint.");
        const auto kind = text(item, "type");
        if ( kind == "hold" ) {
            // 纵段尾点必须沿用统一的拍位解析器；裸位置字段属于根 schema。
            const auto end = parsePosition(item, "endSeconds", "endPosition");
            if ( !end || !*end )
                return std::unexpected(
                    "A Hold segment requires endSeconds or endPosition.");
            segments.push_back({ id, **end });
        } else if ( kind == "flick" ) {
            // 横段终点时间由段首继承，不能做成跨时间和跨轨的斜段。
            const auto endLane = readLane(item, "endLane", draft);
            if ( !endLane )
                return std::unexpected(
                    "A Flick segment requires an integer endLane.");
            segments.push_back({ id, *endLane });
        } else {
            return std::unexpected(
                "Polyline segment type must be hold or flick.");
        }
    }
    return segments;
}

/// @brief 只解析真实的五种效果，避免文件兼容解析器把未知名称当成 SCROLL。
/// @param name 由动作字符串拆出的领域前缀，按公开协议使用小写。
/// @return 对应效果；给出未知前缀时交给调用方验证音符类型。
/// @note 红线的 osu! 效果行是查询投影，没有单独可编辑的组件。
std::optional<TimingEffect> editTimingEffect(std::string_view name)
{
    if ( name == "bpm" ) return TimingEffect::BPM;
    if ( name == "scroll" ) return TimingEffect::SCROLL;
    if ( name == "jump" ) return TimingEffect::JUMP;
    if ( name == "hs" ) return TimingEffect::HS;
    if ( name == "stop" ) return TimingEffect::STOP;
    return std::nullopt;
}

/// @brief 检查显式参数的范围，避免预览与播放、保存使用不同数值。
/// @details BPM 使用节拍引擎的可计算范围。STOP 是正的冻结秒数，
/// JUMP 保留有符号毫秒，其它效果保留零和有符号倍率。
/// @param effect 从不可变的操作类型或已有点取得。
/// @param value 待冻结的原始值，和查询采用同一单位。
/// @return 参数可直接写入原生组件，不需要在应用阶段钳制或换单位。
bool validTimingValue(TimingEffect effect, double value)
{
    if ( !std::isfinite(value) ) return false;
    // 使用已有规范化边界做比较，之后预览和保存可对同一 BPM 使用同一数值。
    if ( effect == TimingEffect::BPM ) return value == normalizeBpmValue(value);
    if ( effect == TimingEffect::STOP ) return value > 0.0;
    return true;
}

/// @brief 校验保速编辑的参数形状、数值和互斥端点。
/// @param value 已识别了操作名的请求对象。
/// @param index 外层批次位置，所有生成的事件均回显此索引。
/// @return 有效时保留两端的原始坐标；跨度和实际占用在捕获谱面后检查。
std::expected<BpmCompensation, const char*> parseBpmCompensation(
    const Json& value, std::size_t index)
{
    // 采用普通红线编辑的数值约束，避免运行时规范化使实际 BPM 偏离请求。
    const auto bpm = value.find("bpm");
    if ( bpm == value.end() || !bpm->is_number() ||
         !validTimingValue(TimingEffect::BPM, bpm->get<double>()) )
        return std::unexpected("A normalized numeric BPM is required.");
    // 与普通时间线动作一样允许音频零点之前的事件。两端各自使用秒或拍位，
    // 不允许同时给出两种位置，也不会隐式限制在谱面声明长度内。
    const auto start =
        parsePosition(value, "startSeconds", "startPosition", true);
    if ( !start ) return std::unexpected(start.error());
    const auto end = parsePosition(value, "endSeconds", "endPosition", true);
    if ( !end ) return std::unexpected(end.error());
    if ( !*start || !*end )
        return std::unexpected(
            "A compensated BPM edit requires both endpoints.");
    // 端点已独立检查，按已知字段数可拒绝容易被误解为补偿选项的未知键。
    const auto ref = text(value, "ref");
    if ( (value.contains("ref") && (ref.empty() || ref.size() > 128)) ||
         value.size() != 4U + !ref.empty() )
        return std::unexpected(
            "Unexpected BPM compensation field or invalid ref.");
    return BpmCompensation{ **start, **end, bpm->get<double>(), ref, index };
}

/// @brief 校验曲线补丁的字段形状；最终范围、拍轴和函数在预览后段求值。
/// @details 只读取公开的原生字段。解析不持锁，也不能从当前画布获取默认轴。
/// 缺省定义可以用于新建，已有定义则在之后按字段合并。
/// @warning 数学表达式只做文本形状检查，不能在捕获之前按猜测的拍长编译。
/// @param value 明确提供的 interpolation 对象或清除标记。
/// @param effect 起终值和可用轴受所属效果的既有领域规则限制。
/// @param create 新建时不接受清除，也不能借用旧曲线的几何。
/// @return 只含显式提供字段的补丁；不接受可从时间线推导的 beat_duration。
std::expected<InterpolationEdit, const char*> parseInterpolationEdit(
    const Json& value, TimingEffect effect, bool create)
{
    // STOP 是冻结脉冲。给它加插值会将单次等待转换成一串等待事件。
    if ( effect == TimingEffect::STOP )
        return std::unexpected("STOP does not support interpolation.");
    if ( value.is_null() && !create )
        return InterpolationEdit{ .m_clear = true };
    if ( !value.is_object() || value.empty() )
        return std::unexpected(
            "Provide a non-empty interpolation object or null on update.");

    InterpolationEdit edit;
    // 计数验证所有键均已被识别，避免写入或静默忽略派生/内部字段。
    std::size_t fields = 0;
    for ( const auto& [key, member] :
          { std::pair{ "duration", &InterpolationEdit::m_duration },
            std::pair{ "end_value", &InterpolationEdit::m_endValue },
            std::pair{ "samples_per_second",
                       &InterpolationEdit::m_samples } } ) {
        const auto property = value.find(key);
        if ( property == value.end() ) continue;
        if ( !property->is_number() || !std::isfinite(property->get<double>()) )
            return std::unexpected(
                "Interpolation duration, value and sample density must be "
                "finite numbers.");
        edit.*member = property->get<double>();
        ++fields;
    }
    // 在进入拍轴和函数编译之前剔除不可用时长或不在领域内的显式终值。
    if ( (edit.m_duration && *edit.m_duration < .001) ||
         (edit.m_samples && *edit.m_samples <= 0) ||
         (edit.m_endValue && !validTimingValue(effect, *edit.m_endValue)) )
        return std::unexpected(
            "Invalid interpolation duration, end value or sample density.");
    if ( const auto curve = value.find("curve"); curve != value.end() ) {
        // 先用宽表示验证无符号 JSON 整数，不能窄化为另一个合法枚举。
        if ( !curve->is_number_integer() || curve->get<double>() < 0 ||
             curve->get<double>() > static_cast<int>(TimingCurve::Custom) )
            return std::unexpected("Unknown interpolation curve.");
        edit.m_curve = static_cast<TimingCurve>(curve->get<int>());
        ++fields;
    }
    if ( const auto control = value.find("control"); control != value.end() ) {
        if ( !control->is_array() || control->size() != 4 )
            return std::unexpected("control requires four coordinates.");
        auto& points = edit.m_control.emplace();
        // 控制点以 x1,y1,x2,y2 保存；横坐标顺序约束确保时间参数有唯一反解。
        for ( std::size_t index = 0; index < points.size(); ++index ) {
            const auto& item = (*control)[index];
            if ( !item.is_number() || !std::isfinite(item.get<double>()) ||
                 item.get<double>() < 0 || item.get<double>() > 1 )
                return std::unexpected(
                    "Control coordinates must be in [0, 1].");
            points[index] = item.get<double>();
        }
        if ( points[0] > points[2] )
            return std::unexpected("Control point times must be ordered.");
        ++fields;
    }
    if ( value.contains("variable") ) {
        const auto variable = text(value, "variable");
        if ( variable != "time" && variable != "beat" )
            return std::unexpected(
                "Interpolation variable must be time or beat.");
        edit.m_variable =
            variable == "beat" ? TimingVariable::Beat : TimingVariable::Time;
        ++fields;
    }
    if ( const auto step = value.find("beat_step"); step != value.end() ) {
        // 分拍数量是分数，不通过取整或约分接受超出原生范围的成分。
        if ( !step->is_array() || step->size() != 2 ||
             !std::ranges::all_of(*step, [](const Json& part) {
                 return part.is_number_integer() && part.get<double>() >= 1 &&
                        part.get<double>() <= 65536;
             }) )
            return std::unexpected(
                "beat_step requires two integers from 1 to 65536.");
        edit.m_step =
            std::array{ (*step)[0].get<int>(), (*step)[1].get<int>() };
        ++fields;
    }
    if ( value.contains("function") ) {
        edit.m_function = text(value, "function");
        if ( edit.m_function.empty() ||
             (edit.m_curve && *edit.m_curve != TimingCurve::Custom) )
            return std::unexpected(
                "function requires a non-empty custom expression.");
        edit.m_curve = TimingCurve::Custom;
        // 新公式可直接选中自定义曲线；调用方指定了其它曲线时不吞掉公式。
        ++fields;
    }
    // 拍长是最终红线积分的派生量，即使读取接口返回它也不能作为编辑字段。
    if ( fields != value.size() )
        return std::unexpected("Unknown or derived interpolation field.");
    return edit;
}

/// @brief 解析时间线的专有字段，动作、身份和关联值已通过公共校验。
/// @details 拍位稍后按基线红线解释。更新未提供时间或值时沿用原字段。
/// 曲线省略时沿用原值。局部补丁和清除均不会改写其它格式属性。
/// @param value 已确定为对象的当前操作。
/// @param op 已解析动作、类型及关联值的工作副本。
/// @param create 新点必须给出位置和参数，自定义函数可提供起值。
/// @param identityFields 公共字段数量，用于拒绝时间线以外的输入。
/// @return 可冻结的操作值，或用于指出首个无效操作的错误文字。
std::expected<Operation, const char*> parseTimingFields(
    const Json& value, Operation op, bool create, std::size_t identityFields)
{
    const auto start = parsePosition(value, "timeSeconds", "position", true);
    if ( !start ) return std::unexpected(start.error());
    op.m_start = *start;
    // 使用与 chart_timeline 相同的值字段，BPM 和效果量不混用。
    const auto effect = *op.m_timingEffect;
    const auto key    = effect == TimingEffect::BPM ? "bpm" : "value";
    // 字段存在却不是合法数字时必须拒绝整项，不能静默按省略字段处理。
    if ( const auto parameter = value.find(key); parameter != value.end() ) {
        if ( !parameter->is_number() ||
             !validTimingValue(effect, parameter->get<double>()) )
            return std::unexpected(
                "Invalid value for the requested timing effect.");
        op.m_timingValue = parameter->get<double>();
    }
    // 不能把 null 与字段缺省合并：前者撤去段占用，后者保留原有插值。
    // 因此只有确实出现该键时才进入曲线补丁解析器。
    if ( const auto curve = value.find("interpolation");
         curve != value.end() ) {
        auto parsed = parseInterpolationEdit(*curve, effect, create);
        if ( !parsed ) return std::unexpected(parsed.error());
        op.m_interpolation = std::move(*parsed);
    }
    // 未知字段或空更新不能形成计划。自定义函数可以直接提供新点的起值。
    const auto fieldCount = op.m_start.has_value() +
                            op.m_timingValue.has_value() +
                            op.m_interpolation.has_value();
    // 只允许显式给出的函数提供新点起值；普通预设没有可用于推导的 f(0)。
    const bool definesStart =
        op.m_timingValue ||
        (op.m_interpolation && !op.m_interpolation->m_function.empty());
    if ( value.size() != identityFields + fieldCount || fieldCount == 0 ||
         (create && (!op.m_start || !definesStart)) )
        return std::unexpected(
            "Create requires a position and a value or custom function; update "
            "requires an editable field.");
    return op;
}

/// @brief 解析自动采样补丁，关闭对播放器状态和工程资源的读取。
/// @param value 已识别为 sample.create 或 sample.update 的操作。
/// @param op 带同一批次通用字段的解析结果。
/// @param create 新建必须给出锚点、BGM 轨和资源 ID。
/// @param identityFields 已校验的通用字段数量。
/// @return 完整补丁或形状错误；任何不认识的字段都不会被默默忽略。
/// @note 此处只验证能否表示输入；BGM 轨数、拍位及资源类别由预览后续确定。
/// @warning 外部协议线程不持会话锁，不触发音频读取或设备初始化。
std::expected<Operation, const char*> parseSampleFields(
    const Json& value, Operation op, bool create, std::size_t identityFields)
{
    // 位置用秒或拍位，但不接受带偏移的起播时间，防止偏移被重复叠加。
    const auto start = parsePosition(value, "timeSeconds", "position");
    if ( !start ) return std::unexpected(start.error());
    op.m_start        = *start;
    op.m_lane         = readLane(value, "bgmTrack");
    auto& sample      = *op.m_sample;
    sample.m_resource = text(value, "resourceId");
    if ( value.contains("bgmTrack") && !op.m_lane )
        return std::unexpected("bgmTrack must be a non-negative integer.");
    // 显式空资源不能变成隐式继承，否则换绑请求会被误判为成功。
    if ( value.contains("resourceId") && sample.m_resource.empty() )
        return std::unexpected("resourceId must be a non-empty string.");
    if ( create && (!op.m_start || !op.m_lane || sample.m_resource.empty()) )
        return std::unexpected(
            "Create requires a position, bgmTrack and resourceId.");

    if ( const auto offset = value.find("offsetMs"); offset != value.end() ) {
        // 正整数可能在 JSON 内部使用无符号表示，在转换前单独检查上界。
        // 不借助 double 读取，避免接近 64 位边界的整数偏移被舍入或回绕。
        if ( !offset->is_number_integer() ||
             (offset->is_number_unsigned() &&
              offset->get<std::uint64_t>() >
                  std::numeric_limits<std::int64_t>::max()) )
            return std::unexpected("offsetMs must be a signed 64-bit integer.");
        sample.m_offsetMs = offset->get<std::int64_t>();
    }
    if ( const auto gain = value.find("volume"); gain != value.end() ) {
        // 资源自身的混音增益独立于此处的事件实例倍率。
        if ( !gain->is_number() )
            return std::unexpected("volume must be a number.");
        const auto volume = gain->get<double>();
        // 校验目标存储精度的范围后再窄化，零倍率合法且不解除绑定。
        if ( !std::isfinite(volume) || volume < 0.0 ||
             volume > std::numeric_limits<float>::max() )
            return std::unexpected("Sample volume is outside range.");
        sample.m_volume = static_cast<float>(volume);
    }
    // 起点两种写法互斥，计数前都已收敛成一个位置值。
    // 这样未知字段既不能被忽略，也不能补齐更新所需的有效字段。
    const auto fields = identityFields + op.m_start.has_value() +
                        op.m_lane.has_value() + !sample.m_resource.empty() +
                        sample.m_offsetMs.has_value() +
                        sample.m_volume.has_value();
    if ( value.size() != fields )
        return std::unexpected("Unexpected field for an automatic sample.");
    if ( fields == identityFields )
        return std::unexpected("Update requires at least one sample field.");
    return op;
}

/// @brief 将扩展属性补丁拆成已知来源与局部字段。
/// @param value chart.update 的 formatMetadata 对象。
/// @pre 旧值尚未读取；删除缺失键或设置相同值是合法请求。
/// @warning 低频请求解析，只借用本次 JSON，不访问项目或会话。
/// @details 字符串原样往返，JSON null
/// 删除单个键。禁止整组替换以免清除未提及值。
/// @return 有效的非空补丁；复用批次字段预算，防止单项携入无界编辑。
std::expected<std::vector<FormatSourceInput>, const char*> parseFormatFields(
    const Json& value)
{
    if ( !value.is_object() || value.empty() )
        return std::unexpected("formatMetadata requires at least one source.");
    std::vector<FormatSourceInput> sources;
    // 各来源合计使用同一个预算，避免多个小组绕过单次操作的字段上限。
    std::size_t fieldCount = 0;
    for ( const auto& [name, fields] : value.items() ) {
        const auto source = std::ranges::find(
            FORMAT_METADATA_SOURCES,
            name,
            &std::pair<MapMetadataType, std::string_view>::second);
        if ( source == FORMAT_METADATA_SOURCES.end() || !fields.is_object() ||
             fields.empty() || fields.size() > MAX_OPERATIONS - fieldCount )
            return std::unexpected(
                "Use osu, malody, rm or bms with 1 to 128 total metadata "
                "fields.");
        fieldCount += fields.size();
        // 按原生字符串类型存储，不把数字、对象等输入隐式转换为文本。
        auto& group = sources.emplace_back(
            FormatSourceInput{ source->first, source->second, {} });
        for ( const auto& [key, field] : fields.items() ) {
            // 空字符串是有效的属性值；拒绝的是无法用作属性名的空键。
            if ( key.empty() || (!field.is_null() && !field.is_string()) )
                return std::unexpected(
                    "Format properties require a non-empty key and a string or "
                    "null.");
            group.m_fields.push_back(
                { key,
                  field.is_null() ? std::nullopt
                                  : std::optional<std::string_view>(
                                        field.get_ref<const std::string&>()) });
        }
    }
    return sources;
}

/// @brief 只解析通用文本、轨数与独立的来源属性补丁。
/// @param value 已确认是 chart.update 的 JSON 对象。
/// @param op 已检查关联字段的批次操作。
/// @return 一份局部补丁，空补丁和任何无效字段都会在读取会话前拒绝。
/// @details 文本允许清空，空字符串仍是显式补丁值。
/// 玩家宽度采用新建谱面的范围，其它轨道数沿用相同的有符号存储边界。
/// @note 对 BGM 轨允许零；草稿的零值属于旧项目的未声明语义。
/// @warning 只解析请求，所有动态轨道占用在读取会话后才能检查。
std::expected<Operation, const char*> parseSettingsFields(const Json& value,
                                                          Operation   op)
{
    auto& edit = op.m_settings.emplace();
    // op 和 ref 只标识请求及关联回执，不算可编辑字段。
    const std::size_t identityFields = 1 + !op.m_ref.empty();
    std::size_t       fieldCount     = identityFields;
    // 和新建谱面的文本约束一致，避免控制字符在行式外部格式中改变字段含义。
    // 作者和难度编辑不会触发路径重命名，只有列出的字段可进入补丁。
    for ( const auto& [name, member] :
          { std::pair{ "title", &SettingsEdit::m_title },
            std::pair{ "author", &SettingsEdit::m_author },
            std::pair{ "difficulty", &SettingsEdit::m_difficulty } } ) {
        const auto input = value.find(name);
        if ( input == value.end() ) continue;
        if ( !input->is_string() )
            return std::unexpected(
                "Chart title, author and difficulty must be strings.");
        // 发现阶段的 maxLength 以字符计数，领域层限制实际 UTF-8 字节数。
        const auto& content = input->get_ref<const std::string&>();
        if ( content.size() > 8192 ||
             std::ranges::any_of(content, [](unsigned char ch) {
                 return ch < 32 || ch == 127;
             }) )
            return std::unexpected(
                "Chart text must be at most 8192 UTF-8 bytes without control "
                "characters.");
        // 在可为空的文本上一律保存 optional 的存在性，避免误当成省略字段。
        edit.*member = content;
        ++fieldCount;
    }
    for ( const auto& [name, member] :
          { std::pair{ "playerLaneCount", &SettingsEdit::m_player },
            std::pair{ "bgmLaneCount", &SettingsEdit::m_bgm },
            std::pair{ "draftLaneCount", &SettingsEdit::m_draft } } ) {
        if ( !value.contains(name) ) continue;
        // 沿用零基轨号读取的安全整数转换，再按数量域判断零轨是否可用。
        const auto count = readLane(value, name);
        if ( !count || (member != &SettingsEdit::m_bgm && *count == 0) ||
             (member == &SettingsEdit::m_player && *count > 32) )
            return std::unexpected(
                "Invalid playerLaneCount, bgmLaneCount or draftLaneCount.");
        edit.*member = count;
        ++fieldCount;
    }
    // 来源属性独立于通用设置，即使属性名与 title 等字段相同也不会覆盖通用值。
    if ( const auto format = value.find("formatMetadata");
         format != value.end() ) {
        auto fields = parseFormatFields(*format);
        if ( !fields ) return std::unexpected(fields.error());
        edit.m_format = std::move(*fields);
        ++fieldCount;
    }
    // 任何未知字段都会拒绝整份补丁，不能因还有一个有效字段而部分成功。
    if ( value.size() != fieldCount || fieldCount == identityFields )
        return std::unexpected(
            "Provide only supported chart settings and at least one field.");
    return op;
}

/// @brief 验证谱面级批注的身份、正文和创建目标。
/// @param value 预览批次中一个 annotation.* 项。
/// @param op 已获得操作名和 ref 的输入值，交由此处填充批注领域字段。
/// @return 通过形状校验的操作或错误；目标存在性留给会话捕获。
/// @warning 只解析 JSON，不读写 Creator 配置、选择状态或谱面。
/// @details 编辑已有批注沿用界面规则，只修改正文；作者或目标变化由删建表达。
/// 对象目标采用类型专属字段，避免把草稿、轨号或投影句柄写进持久化引用。
std::expected<Operation, const char*> parseAnnotation(const Json& value,
                                                      Operation   op)
{
    const bool create = op.m_name == "annotation.create";
    op.m_delete       = op.m_name == "annotation.delete";
    if ( !create && !op.m_delete && op.m_name != "annotation.update" )
        return std::unexpected(
            "Use annotation.create, annotation.update or annotation.delete.");
    // 已有批注只按稳定 ID 寻址，不能使用不存在的 ID 隐式补建批注。
    op.m_objectId = text(value, "annotationId");
    if ( create ? value.contains("annotationId")
                : op.m_objectId.empty() ||
                      op.m_objectId.size() > MAX_BEATMAP_ANNOTATION_ID_BYTES )
        return std::unexpected(
            "Only annotation update or delete requires an annotationId.");
    auto& edit = op.m_annotation.emplace();
    // 限定形状可阻止更新附加作者或另一个目标。字段计数还需和实际类型校验一起使用。
    const auto expectedFields =
        1U + !op.m_ref.empty() + (create ? 3U : 1U + !op.m_delete);
    if ( value.size() != expectedFields )
        return std::unexpected("Unexpected or missing annotation fields.");
    if ( op.m_delete ) return op;

    // 保留 Markdown 换行、空格和 Unicode。文本控件无法显示 NUL；按原生字节限制
    // 过滤正文则能避免保存后加载时被丢弃。
    edit.m_content = text(value, "content");
    if ( edit.m_content.empty() ||
         edit.m_content.size() > MAX_BEATMAP_ANNOTATION_CONTENT_BYTES ||
         edit.m_content.contains('\0') )
        return std::unexpected(
            "Annotation content requires 1 to 8192 UTF-8 bytes with no NUL.");
    if ( !create ) return op;

    // 使用已存在的 Creator 规范化，写入作者时不修改用户默认 Creator。
    edit.m_author     = Config::normalizeCreatorIdentity(text(value, "author"));
    const auto target = value.find("target");
    if ( edit.m_author.empty() || target == value.end() ||
         !target->is_object() )
        return std::unexpected(
            "Annotation creation requires a Creator author and a target.");
    const auto kind = text(*target, "kind");
    if ( kind == "timestamp" ) {
        // 自由时间不具有持久化物件身份，坐标留到本批的基线拍轴确定后解析。
        // 与物件批注不同，此值将直接决定标记显示的位置。
        // 与其它几何编辑共享拍位和秒数的互斥、范围和有限值规则。
        const auto start = parsePosition(*target, "timeSeconds", "position");
        if ( !start || !*start || target->size() != 2 )
            return std::unexpected(
                "Timestamp annotations require one timeSeconds or position.");
        op.m_start = **start;
        return op;
    }
    // 不同目标域使用独立 ID，只有玩家物件还允许从父折线寻址指定子段。
    if ( kind == "player_object" ) {
        edit.m_kind    = BeatmapAnnotationTargetKind::PLAYER_OBJECT;
        edit.m_target  = text(*target, "objectId");
        edit.m_segment = text(*target, "segmentId");
    } else if ( kind == "audio_sample" ) {
        edit.m_kind   = BeatmapAnnotationTargetKind::AUDIO_SAMPLE;
        edit.m_target = text(*target, "sampleId");
    } else {
        return std::unexpected("Unknown annotation target kind.");
    }
    // 已识别字段数必须匹配。否则显式空串或非字符串段 ID 可能退化成根批注。
    if ( target->size() != 2U + !edit.m_segment.empty() ||
         edit.m_target.empty() ||
         edit.m_target.size() > MAX_BEATMAP_ANNOTATION_ID_BYTES ||
         edit.m_segment.size() > MAX_BEATMAP_ANNOTATION_ID_BYTES )
        return std::unexpected(
            "Provide the stable target ID and, for a player object, an "
            "optional segmentId.");
    return op;
}

/// @brief 校验单个操作的严格形状，拒绝不支持的字段及错误种类。
/// @param value 操作列表中的单个 JSON 项。
/// @return 已规范化的动作类别及可选几何，错误保留为本次预览的诊断。
/// @note ref 只用于回显，已有对象使用其领域查询返回的 ID。
/// @warning HTTP 请求线程在未获取会话锁时调用，不访问任何编辑器状态。
std::expected<Operation, const char*> parseOperation(const Json& value)
{
    if ( !value.is_object() )
        return std::unexpected("An operation must be an object.");
    Operation op;
    op.m_name = text(value, "op");
    op.m_ref  = text(value, "ref");
    if ( value.contains("ref") && (op.m_ref.empty() || op.m_ref.size() > 128) )
        return std::unexpected(
            "ref must be a non-empty string of at most 128 bytes.");
    // 谱面已由外层 chartId 和代次确定，不能把设置补丁当作新建一个音符。
    if ( op.m_name == "chart.update" )
        return parseSettingsFields(value, std::move(op));
    if ( op.m_name.starts_with("annotation.") )
        return parseAnnotation(value, std::move(op));
    op.m_draft = op.m_name.starts_with("draft.");
    // 草稿前缀只改变物件域，四种根物件继续使用相同几何字段。
    // 保留完整操作名供回执回显；截去前缀只影响类型和动作后缀的解析。
    auto name = op.m_name;
    if ( op.m_draft ) name.remove_prefix(std::string_view("draft.").size());
    const auto delimiter = name.find('.');
    if ( delimiter == std::string_view::npos )
        return std::unexpected(
            "An operation requires an object type and verb.");
    // 用类型前缀选用领域数据而非根据字段反推类型；
    // 这样只更改起点等共用字段时仍能在提交前核对目标对象类型。
    const auto kind = name.substr(0, delimiter);
    // 草稿组只保存音符，不能借此前缀编辑时间线和自动采样。
    if ( !op.m_draft ) {
        op.m_timingEffect = editTimingEffect(kind);
        if ( kind == "sample" ) op.m_sample.emplace();
    }
    if ( !op.m_timingEffect && !op.m_sample ) {
        if ( kind == "note" )
            op.m_type = NoteType::NOTE;
        else if ( kind == "hold" )
            op.m_type = NoteType::HOLD;
        else if ( kind == "flick" )
            op.m_type = NoteType::FLICK;
        else if ( kind == "polyline" )
            op.m_type = NoteType::POLYLINE;
        else
            return std::unexpected(
                "Unknown note, timing effect or sample type.");
    }
    // 现有时间线 ID 与音符 ID 各自属于自己的注册表。
    // 时间线键包含所属打开代次，单独的实体号不能从其他会话移用。
    const auto* idField = op.m_timingEffect ? "timingId"
                          : op.m_sample     ? "sampleId"
                          : op.m_draft      ? "draftId"
                                            : "objectId";
    op.m_objectId       = text(value, idField);
    // 使用完整后缀区分动作，保证新增类似类型时不会意外把前缀当作创建。
    const auto verb   = name.substr(delimiter + 1);
    const bool create = verb == "create";
    op.m_delete       = verb == "delete";
    if ( !create && !op.m_delete && verb != "update" )
        return std::unexpected("Use create, update or delete.");
    // 建立对象由服务分配 ID；已有对象只能通过读谱返回的标识寻址。
    if ( create ? value.contains(idField) : op.m_objectId.empty() )
        return std::unexpected(
            op.m_timingEffect ? "Only update or delete requires a timingId."
            : op.m_sample     ? "Only update or delete requires a sampleId."
            : op.m_draft      ? "Only update or delete requires a draftId."
                              : "Only update or delete requires an objectId.");
    const std::size_t identityFields = 1 + !op.m_ref.empty() + !create;
    // 删除仅记录原对象身份；额外的几何参数即使合法也容易误导调用者。
    // 预览稍后从实体捕获可恢复的前态，不接受客户端自行提供替代值。
    if ( op.m_delete ) {
        if ( value.size() != identityFields )
            return std::unexpected("Delete accepts no geometry fields.");
        return op;
    }
    // 从这里开始两类输入各自验证，物件的轨道和尾点不会进入时间线解析。
    if ( op.m_timingEffect )
        return parseTimingFields(value, std::move(op), create, identityFields);
    if ( op.m_sample )
        return parseSampleFields(value, std::move(op), create, identityFields);

    // 这里只检查数字能否无损进入轨号类型，实际轨道数量由目标谱面确认。
    // 对没有提供轨号的更新，在锁内捕获旧值后再进行布局校验。
    op.m_lane = readLane(value, "lane", op.m_draft);
    // 收集存在性与值分别检查，显式传入非法值不能退化为沿用已有轨道。
    op.m_endLane = readLane(value, "endLane", op.m_draft);
    if ( (value.contains("lane") && !op.m_lane) ||
         (value.contains("endLane") && !op.m_endLane) )
        return std::unexpected(
            op.m_draft ? "Draft lane and endLane must be negative integers."
                       : "lane and endLane must be non-negative integers.");
    // 分开验证起尾字段允许秒与拍位混用，也能准确拒绝同一端的两种输入。
    // 旧时长的填充发生在捕获基线之后，此阶段不能从尚未读取的谱面推断。
    const auto start = parsePosition(value, "timeSeconds", "position");
    if ( !start ) return std::unexpected(start.error());
    op.m_start     = *start;
    const auto end = parsePosition(value, "endSeconds", "endPosition");
    if ( !end ) return std::unexpected(end.error());
    op.m_end = *end;
    // 路径输入先保持尾点原始形式；拍位需要等线程安全的红线快照。
    if ( const auto path = value.find("segments"); path != value.end() ) {
        // 按创建和更新分别限制段身份，避免经由新根伪造既有逻辑 ID。
        // 所有嵌套字段先在请求线程过滤，后续捕获谱面时不解释 JSON。
        auto parsed = parseSegments(*path, create, op.m_draft);
        if ( !parsed ) return std::unexpected(parsed.error());
        op.m_segments = std::move(*parsed);
    }
    // 各类型只接受自己的几何；更新必须至少提供一个可修改字段。
    const auto geometryFields =
        op.m_lane.has_value() + op.m_start.has_value() + op.m_end.has_value() +
        op.m_endLane.has_value() + op.m_segments.has_value();
    if ( value.size() !=
             identityFields + static_cast<std::size_t>(geometryFields) ||
         (op.m_end && op.m_type != NoteType::HOLD) ||
         (op.m_endLane && op.m_type != NoteType::FLICK) ||
         (op.m_segments && op.m_type != NoteType::POLYLINE) ||
         (create && (!op.m_lane || !op.m_start ||
                     (op.m_type == NoteType::HOLD && !op.m_end) ||
                     (op.m_type == NoteType::FLICK && !op.m_endLane) ||
                     (op.m_type == NoteType::POLYLINE && !op.m_segments))) ||
         geometryFields == 0 )
        return std::unexpected(
            "Invalid geometry fields for this object type or operation.");
    return op;
}

/// @brief 拷贝可预览的 ECS 几何，保留原组件中的非几何属性。
/// @param note 属于预览或提交正在核对的同一 ECS 会话。
/// @return 无所有权依赖的秒、时长与轨道，可在释放锁后安全使用。
Geometry geometry(const NoteComponent& note)
{
    // 使用与比较相同的秒单位；保存格式的毫秒不参与预览和提交之间的比较。
    Geometry out{
        note.m_timestamp, note.m_duration, note.m_trackIndex, note.m_dtrack
    };
    // 子段从根的持久化结构读取。子实体是可重建投影，不能用注册表遍历
    // 的顺序决定折线从哪里开始或哪一段的属性可以复用。
    out.m_segments.reserve(note.m_subNotes.size());
    for ( const auto& segment : note.m_subNotes ) {
        out.m_segments.push_back({ segment.type,
                                   segment.timestamp,
                                   segment.duration,
                                   segment.trackIndex,
                                   segment.dtrack,
                                   segment.collaborationId });
    }
    return out;
}

/// @brief 编辑目标必须是对应该轨道域和类型的根物件。
/// @param note registry 中当前实际存在的组件。
/// @param change 预览所期待的实体类型及稳定逻辑标识。
/// @return 同一个可编辑根物件时为真；位置校验由调用者独立完成。
bool matches(const NoteComponent& note, const Change& change)
{
    return note.m_isDraft == change.m_draft && !note.m_isSubNote &&
           note.m_type == change.m_type &&
           note.m_collaborationId == change.m_objectId;
}

/// @brief 检查当前是否存在可能临时修改几何或接管历史的交互。
/// @param ctx 当前读取或执行的会话，调用者拥有其访问权限。
/// @return 临时移动、框选、笔刷、橡皮擦或创作教学仍活跃时为真。
/// @note 不强制结束当前交互，避免批量写入使用户正在编辑的临时几何落入历史。
bool hasActiveGesture(const SessionContext& ctx)
{
    return ctx.isDragging || ctx.isSelecting || ctx.brushState.isActive ||
           ctx.eraserState.isActive ||
           ctx.composeLessonInputMode != ComposeLessonInputMode::Off;
}

/// @brief 把可编辑 ID 解析为当前代次的带版本实体，拒绝其它会话的 ID。
/// @details 只接受查询生成的规范十进制表示，前导零不能成为同一实体的别名。
/// @param id 从公开时间线查询获取的身份，不根据显示时间反查。
/// @param generation 由当前会话验证过的谱面打开代次。
/// @return 可查找的实体提示；是否实际拥有正确组件由调用方验证。
/// @note 转换保留 entt 完整版本，已释放槽位不能命中新一代事件。
std::optional<entt::entity> timingEntity(std::string_view id,
                                         std::string_view generation)
{
    if ( !id.starts_with(generation) || id.size() <= generation.size() ||
         id[generation.size()] != ':' )
        return std::nullopt;
    // 先严格核对分隔符，代次 1 与代次 12 不可共享前缀。
    id.remove_prefix(generation.size() + 1);
    if ( id.empty() || (id.size() > 1 && id.front() == '0') )
        return std::nullopt;
    std::uint32_t value{};
    const auto [end, error] =
        std::from_chars(id.data(), id.data() + id.size(), value);
    if ( error != std::errc{} || end != id.data() + id.size() )
        return std::nullopt;
    return static_cast<entt::entity>(value);
}

/// @brief 仅供本次预览使用的时间线基线，已排除待替换事件。
struct TimingBaseline {
    /// @brief 未被本批改变的范围，用于校验最终时间线。
    /// @note 这些是秒域范围。绑定拍轴只改变派生密度，不会改变占用时间区间。
    std::vector<TimelinePlacement> m_placements;
    /// @brief 可能涉及拍域时才复制未变更的红线，供构建拍轴。
    std::vector<Timing> m_redLines;
    /// @brief
    /// 原红线将变化时捕获依赖曲线，防止组合出不可播放或不可保存的时间线。
    /// @note 前态包含实体版本，后态在锁外准备；派生差异仍归入同一个历史动作。
    std::vector<BatchTimelineAction::Entry> m_dependents;
    /// @brief 保速范围依赖生效的所有红绿线，保留同刻真实事件的注册表顺序。
    /// @note 只有显式保速请求会收集，普通时间线预览不复制其它效果的曲线或数据。
    std::vector<SpeedTimingPoint> m_speedPoints;
    /// @brief 保速使用与 ScrollCache 一致的显式固定参考 BPM。
    std::optional<double> m_speedReference;
};

/// @brief 查明是否需要按红线重新绑定指定效果的曲线自变量。
/// @details 判定只读取轴类型；旧曲线的派生字段存在也不能跳过绑定。
/// @param point 捕获的现有或已准备的时间线组件。
/// @note 普通点和秒域曲线不复制拍轴源时间线。
bool hasBeatCurve(const TimelineComponent& point)
{
    return point.m_interpolation &&
           point.m_interpolation->m_variable == TimingVariable::Beat;
}

/// @brief 将 ECS 红线投影为构建拍轴所需的领域值。
/// @note 低频预览使用；秒转毫秒与保存路径一致，持续时长仍以秒计。
Timing redLine(const TimelineComponent& point)
{
    Timing timing;
    timing.m_timestamp = point.m_timestamp * 1000.0;
    // 顶层红线提供唯一实际节奏，领域转换无需附带这个点的格式元数据。
    timing.m_bpm                   = point.m_value;
    timing.m_timingEffectParameter = point.m_value;
    timing.m_interpolation         = point.m_interpolation;
    return timing;
}

/// @brief 捕获待修改事件和未动范围，用于锁外校验预计的最终时间线。
/// @param plan 按请求顺序存储操作及最终复核用的实体身份。
/// @param operations 与变更同序，供识别新建或由秒改为拍的曲线。
/// @param registry 同一会话的时间线；只在尝试锁内借用。
/// @param baseline 接收不变点的轻量区间及可能需要的原红线。
/// @return 空值表示捕获完成；错误描述无效或重复的时间点身份。
/// @details 更新和删除记录完整组件，但旧范围从新状态的冲突检查中排除。
/// @warning 仅显式预览使用。至多扫描一次时间线范围，跳过纯音符批次。
const char* captureTimingBaseline(EditPlan&                     plan,
                                  const std::vector<Operation>& operations,
                                  const entt::registry&         registry,
                                  TimingBaseline&               baseline)
{
    // 保速动作尚未展开，但一定需要红绿线，并有可能重绑其它拍域曲线。
    bool hasTiming     = baseline.m_speedReference.has_value();
    bool needsBeatAxis = false;
    bool editsRedLine  = hasTiming;
    std::unordered_set<entt::entity> replaced;
    for ( std::size_t index = 0; index < plan.m_changes.size(); ++index ) {
        auto& change = plan.m_changes[index];
        if ( !change.m_timing ) continue;
        hasTiming = true;
        editsRedLine |= change.m_timing->m_effect == TimingEffect::BPM;
        // 红线删除也会改变后续 BPM，因此必须在看到删除项时捕获依赖项。
        const auto& curve = operations[index].m_interpolation;
        // 新建拍域曲线没有旧组件，仍需要同一基线的未改红线。
        // 局部补丁未指定轴时在捕获前态后补查，普通点及秒域仍走原来的轻量检查。
        needsBeatAxis |= curve && curve->m_variable == TimingVariable::Beat;
        // 模板携带完整曲线，没有 interpolation 补丁可用于判断自变量。
        // 拍轴仍需要不变红线，即使整个批次没有显式修改任何 BPM。
        const auto& member = operations[index].m_templateMember;
        needsBeatAxis |= member && member->m_beatCurve;
        if ( change.m_objectId.empty() ) continue;
        const auto  entity = timingEntity(change.m_objectId, plan.m_generation);
        const auto* point =
            entity ? registry.try_get<const TimelineComponent>(*entity)
                   : nullptr;
        // 同刻、同效果的多个普通点也依靠独立实体定位，避免按时间猜测。
        if ( !point || point->m_effect != change.m_timing->m_effect )
            return "Timing identity is missing or does not match the requested "
                   "effect and chart.";
        if ( !replaced.insert(*entity).second )
            return "Each timingId may occur only once.";
        // 冻结带版本的句柄和完整组件；应用线程可以定点复核而不全表搜索。
        change.m_entity           = *entity;
        change.m_timing->m_before = *point;
        needsBeatAxis |= hasBeatCurve(*point);
    }
    // 只按拍位定位的音符操作另走既有红线快照，不会扫描效果列表。
    if ( !hasTiming ) return nullptr;
    // 后续两种计算均在锁外进行，这里只捕获范围和必要的节奏参数。
    const auto view = registry.view<const TimelineComponent>();
    baseline.m_placements.reserve(view.size());
    for ( const auto entity : view ) {
        // 剔除更新、删除的旧范围，即使该操作出现在请求末尾，也可腾出区间。
        if ( replaced.contains(entity) ) continue;
        const auto& point = view.get<const TimelineComponent>(entity);
        // 普通范围查询只拷贝数值；改红线则同时留存未显式操作的拍域依赖项。
        // 显式操作的曲线已从旧范围剔除，并在锁外按照其终态准备一次。
        // 旧拍域只在红线有操作时保留整组件，以免普通秒域编辑复制无关函数。
        baseline.m_placements.push_back(timelinePlacement(point));
        // 保速操作在锁外才知道哪些红线变化，此时留存带实体版本的原组件，
        // 后续过滤将被覆盖的红线，避免旧点与最终拍轴同时生效。
        if ( baseline.m_speedReference &&
             (point.m_effect == TimingEffect::BPM ||
              point.m_effect == TimingEffect::SCROLL) )
            baseline.m_speedPoints.push_back({ entity, point });
        if ( !baseline.m_speedReference && (needsBeatAxis || editsRedLine) &&
             point.m_effect == TimingEffect::BPM )
            baseline.m_redLines.push_back(redLine(point));
        if ( editsRedLine && hasBeatCurve(point) )
            baseline.m_dependents.push_back({ entity, point, std::nullopt });
    }
    return nullptr;
}

/// @brief 从权威根组件读取指定属性，投影不会成为持久化前态。
/// @param note 已核对会话身份的正式根组件。
/// @param segment 为空则借用根字段，有值则定位已确认的内嵌路径。
/// @details 两个字段的引用只在当前组件借用期间有效，预览随后以值留存。
/// 提交复核路径几何和段顺序后可沿用该索引，不必重新搜索段 ID。
auto noteProperties(const NoteComponent&              note,
                    const std::optional<std::size_t>& segment)
{
    if ( segment ) {
        const auto& sub = note.m_subNotes[*segment];
        return std::tie(sub.annotation, sub.sampleBinding);
    }
    return std::tie(note.m_annotation, note.m_sampleBinding);
}

/// @brief 按已定位根的稳定段身份冻结补丁，保留未指定的原值。
/// @param op 应用于该根及其子段的完整补丁组。
/// @param note 会话中捕获的当前根组件。
/// @param change 保存实际前后属性和整根是否存在变化。
/// @pre change 已捕获根几何，子段索引对应同一份组件。
/// @return 空值表示根和所有子段都成功解析。
/// @note 旧谱面可能含非标准段。属性编辑只确认已有身份，保留几何和顺序。
/// @warning 在预览持会话锁时运行，字符串与段查找成本受批次数和路径预算限制。
/// 子段身份解析只发生一次，后续提交直接通过已定位的路径下标进行核对。
const char* captureProperties(const Operation& op, const NoteComponent& note,
                              Change& change)
{
    const auto& segments = change.m_before->m_segments;
    change.m_properties.reserve(op.m_properties.size());
    for ( const auto& edit : op.m_properties ) {
        std::optional<std::size_t> index;
        if ( !edit.m_segmentId.empty() ) {
            // 必须从指定父路径查找，不能用另一条折线上相同坐标的投影代替。
            const auto segment = std::ranges::find(
                segments, edit.m_segmentId, &Editor::ChartSegment::m_id);
            if ( segment == segments.end() )
                return "The segmentId does not belong to the selected object.";
            // 旧文件可能在同一路径保存重复 ID，不能默认把补丁落在第一段。
            if ( std::ranges::find(std::next(segment),
                                   segments.end(),
                                   edit.m_segmentId,
                                   &Editor::ChartSegment::m_id) !=
                 segments.end() )
                return "The selected segmentId is ambiguous.";
            index = static_cast<std::size_t>(segment - segments.begin());
        }
        const auto& [annotation, sampleBinding] = noteProperties(note, index);
        // 两侧均从同一个真源继承未提到的值，客户端可核对未修改的绑定。
        auto& state = change.m_properties.emplace_back(
            PropertyChange{ index,
                            { annotation, sampleBinding },
                            { annotation, sampleBinding } });
        if ( edit.m_annotation )
            state.m_after.m_annotation = *edit.m_annotation;
        if ( edit.m_sampleBinding )
            state.m_after.m_sampleBinding = *edit.m_sampleBinding;
    }
    // 无变化目标仍可在预览中核对，整个根无变化时才跳过历史条目。
    change.m_unchanged =
        std::ranges::all_of(change.m_properties, [](const auto& property) {
            return property.m_before == property.m_after;
        });
    return nullptr;
}

/// @brief 预览临时使用的工程资源和谱面路径，用于锁外解析旧采样引用。
/// @details 只持有不可变快照，已登记计划不继续持有工程或本机谱面路径。
/// 同一份快照验证新资源的类别，并解析继承自旧谱面的引用。
struct SamplePreviewContext {
    /// @brief 用于将资源引用解析为可公开的项目登记 ID。
    std::shared_ptr<const ProjectUiState> m_project;
    /// @brief 为旧格式谱面相对引用提供解析基准。
    std::filesystem::path m_chartPath;
};

/// @brief 用稳定事件 ID 查找本批触及的 BGM 采样，并冻结完整组件。
/// @param plan 按原始顺序保存采样变更及其绑定的轨道布局。
/// @param ctx 目标会话；调用方已获得会话锁并核对修订。
/// @param preview 局部上下文，记录旧音频引用的解析基准。
/// @return 找不到、重复或播放中时返回诊断；纯新建无需扫描注册表。
/// @warning 只在显式编辑预览执行一次，不同步播放器或读文件。
/// @note 同刻、同轨、同资源的重合事件合法，不能据此合并历史条目。
/// 不读取或复制 UI
/// 选区。删除的选中状态在应用时记录，避免清理选区后撤销复活旧选择。
const char* captureSampleBaseline(EditPlan& plan, const SessionContext& ctx,
                                  SamplePreviewContext& preview)
{
    std::unordered_map<std::string_view, Change*> targets;
    for ( auto& change : plan.m_changes ) {
        if ( !change.m_sample ) continue;
        // 即使整批只是创建，也要冻结当前轨道布局并执行暂停门禁。
        plan.m_bgmTrackCount = ctx.bgmTrackCount;
        // sampleId 与 note 的 objectId 可具有相同文本，查找只针对采样表。
        if ( !change.m_objectId.empty() &&
             !targets.try_emplace(change.m_objectId, &change).second )
            return "Each sampleId may be modified only once.";
    }
    if ( !plan.m_bgmTrackCount ) return nullptr;
    // 即使纯删除也需要刷新播放时间线，因此暂停门禁适用于整个采样批次。
    if ( ctx.isPlaying )
        return "Pause playback before editing automatic samples.";
    if ( ctx.trackCount <= 0 || ctx.bgmTrackCount < 0 )
        return "The BGM track layout is invalid.";
    // 旧谱面的路径仅提供锁外解析基准，计划回包不会公开这个值。
    preview.m_chartPath = ctx.currentBeatmap->m_baseMapMetadata.map_path;
    if ( targets.empty() ) return nullptr;

    // 只在涉及已有目标时扫描一次；提交使用捕获的带版本句柄定点复核。
    const auto view = ctx.sampleRegistry.view<const SampleComponent>();
    for ( const auto entity : view ) {
        const auto& sample = view.get<const SampleComponent>(entity);
        const auto  found  = targets.find(sample.m_collaborationId);
        if ( found == targets.end() ) continue;
        auto& change = *found->second;
        // 有缺失资源或越过旧 BGM 轨数的事件仍能修复，但玩家区不属于此操作域。
        if ( change.m_sample->m_before ||
             sample.m_track < static_cast<std::uint32_t>(ctx.trackCount) )
            return "Sample identity is ambiguous or outside BGM tracks.";
        change.m_entity           = entity;
        change.m_sample->m_before = sample;
    }
    // 不能从音符索引、同一时间的事件或旧文件中的相似路径替代缺失目标。
    for ( const auto& [id, change] : targets )
        if ( !change->m_sample->m_before )
            return "An editable sample is missing from the chart.";
    return nullptr;
}

/// @brief 读取可能被谱面级补丁修改的实际值，不从持久化文件猜测当前宽度。
/// @pre 会话存在当前谱面，访问由调用方在编辑器线程或锁内串行化。
/// @param ctx 目标谱面的实时会话。
/// @return 足以比较计划基线、显示前后状态的拥有值快照。
/// @note 项目草稿数与原生谱面分开持久化，此处从同一临界区取两者。
SettingsValues chartSettingsValues(const SessionContext& ctx)
{
    const auto& base = ctx.currentBeatmap->m_baseMapMetadata;
    return { base.title,         base.title_unicode, base.author,
             base.version,       ctx.trackCount,     ctx.bgmTrackCount,
             ctx.draftTrackCount };
}

/// @brief 添加落在新布局外的起轨和 Flick 尾轨。
/// @details 用宽整数计算尾点，损坏存档的旧轨差也不产生有符号溢出。
/// @param lanes 收集同一根在指定区间外的起轨或尾轨。
/// @param type 决定是否有横向终点，Hold 的时长不改变轨道。
/// @param lane 节点原轨，草稿字段保留负数。
/// @param delta Flick 的相对尾轨。
/// @param first 保留区的起轨，包含此边界。
/// @param last 保留区右端，不包含此边界。
void appendOutsideLanes(std::vector<std::int64_t>& lanes, NoteType type,
                        int lane, int delta, int first, int last)
{
    if ( lane < first || lane >= last ) lanes.push_back(lane);
    if ( type != NoteType::FLICK ) return;
    const auto end = static_cast<std::int64_t>(lane) + delta;
    if ( end < first || end >= last ) lanes.push_back(end);
}

/// @brief 查询某来源的一项文本，区分缺失和显式空字符串。
/// @param metadata 当前谱面的原生扩展属性表。
/// @param kind 与公开名称一一对应的枚举。
/// @param key 原始属性键，保持其大小写。
/// @return 键不存在时为空，否则返回现有文本的视图。
/// @details 透明哈希查询不创建默认组或复制字符串。
/// @note 结果借用模型，仅在当前锁或同步历史应用中使用。
std::optional<std::string_view> formatFieldValue(const MapMetadata& metadata,
                                                 MapMetadataType    kind,
                                                 std::string_view   key)
{
    const auto source = metadata.map_properties.find(kind);
    if ( source == metadata.map_properties.end() ) return std::nullopt;
    const auto field = source->second.find(key);
    if ( field == source->second.end() ) return std::nullopt;
    return field->second;
}

/// @brief 冻结被寻址的格式字段，而非复制整个来源属性表。
/// @param change 计划持有的设置差异。
/// @param edit 仍引用有效 JSON 的设置请求。
/// @param metadata 会话锁保护的实时扩展属性。
/// @warning 仅在显式预览中调用，复制量跟本次寻址的键和值大小相关。
/// @note 记录原命名空间是否存在，使新建来源的撤销能清理空组。
void captureFormatFields(SettingsChange& change, const SettingsEdit& edit,
                         const MapMetadata& metadata)
{
    // 在锁内只抓取已被寻址的原值；后态和原值均不再借用实时属性或请求。
    for ( const auto& source : edit.m_format ) {
        auto& patch = change.m_format.emplace_back(
            FormatSourceChange{ source.m_kind,
                                source.m_name,
                                metadata.map_properties.contains(source.m_kind),
                                {} });
        for ( const auto& field : source.m_fields )
            patch.m_fields.push_back(
                { std::string(field.m_key),
                  std::optional<std::string>(
                      formatFieldValue(metadata, source.m_kind, field.m_key)),
                  std::optional<std::string>(field.m_value) });
    }
}

/// @brief 判定格式补丁是否至少改变一个原始属性。
/// @param settings 保存双方字段值的设置计划。
/// @return 可构成历史动作时为真，输入非空不等于实际发生变化。
/// @note 发送相同文本或删除缺失键不创建空历史。
bool hasFormatChanges(const SettingsChange& settings)
{
    return std::ranges::any_of(settings.m_format, [](const auto& source) {
        return std::ranges::any_of(source.m_fields, [](const auto& field) {
            return field.m_before != field.m_after;
        });
    });
}

/// @brief 冻结元数据、缩轨触及的根物件和相对 BGM 轨的迁移前态。
/// @note 仅在改键时保存未受编辑的 BGM
/// 事件轨道，因为改变玩家区会重编码其绝对轨。
/// 改动草稿数量则只改变左边界，保留区中的负轨编号无需重新映射。
/// @param change 写入计划中的单个谱面级补丁。
/// @param edit 已通过形状校验的选填字段。
/// @param ctx 所属可写会话，调用者持有相同基线的会话锁。
/// @warning 只有显式轨道变化才扫描对应注册表；不在锁内构造 JSON 或读文件。
/// @pre 计划关联的谱面代次及历史修订已经核对，轨数来自有效加载的会话。
/// @details 轨道边界直接由补丁的最终参数决定，不依赖请求中其它操作先后顺序。
/// 该阶段只收集旧占用和旧绝对音轨，拟删除、移动、复制在后态生成后才判定。
/// 扩展玩家数只需迁移自动采样，原音符和草稿在各自内在编号下不动。
void captureSettings(SettingsChange& change, const SettingsEdit& edit,
                     const SessionContext& ctx)
{
    auto& before = change.m_before;
    auto& after  = change.m_after;
    before       = chartSettingsValues(ctx);
    after        = before;
    captureFormatFields(change, edit, ctx.currentBeatmap->m_metadata);
    // 草稿组可被同谱面其它画布同步，版本不总是伴随本会话历史推进。
    change.m_draftRevision = ctx.m_draftLaneGroupRevision;
    if ( edit.m_title ) {
        // 只同步原本相等的标题字段，保留已有独立的 Unicode 译名。
        if ( before.m_titleUnicode == before.m_title )
            after.m_titleUnicode = *edit.m_title;
        after.m_title = *edit.m_title;
    }
    if ( edit.m_author ) after.m_author = *edit.m_author;
    if ( edit.m_difficulty ) after.m_difficulty = *edit.m_difficulty;
    // 轨道域分别继承省略值。玩家宽度变动不把草稿或 BGM 数量一起重设。
    after.m_player          = edit.m_player.value_or(before.m_player);
    after.m_bgm             = edit.m_bgm.value_or(before.m_bgm);
    change.m_bgmExplicit    = edit.m_bgm.has_value();
    after.m_draft           = edit.m_draft.value_or(before.m_draft);
    const bool shrinkPlayer = after.m_player < before.m_player;
    const bool shrinkDraft  = after.m_draft < before.m_draft;
    // 扩轨保留物件位置，因此只扫描确实失去轨道的玩家或草稿区域。
    if ( shrinkPlayer || shrinkDraft ) {
        const auto view = ctx.noteRegistry.view<const NoteComponent>();
        for ( const auto entity : view ) {
            const auto& note = view.get<const NoteComponent>(entity);
            // 根持有完整折线。跳过投影实体以免同一个末端被报告两次。
            if ( note.m_isSubNote ||
                 !(note.m_isDraft ? shrinkDraft : shrinkPlayer) )
                continue;
            // 玩家继续从零开始，草稿保留靠右的负轨编号，缩掉的是左侧列。
            const int first = note.m_isDraft ? -after.m_draft : 0;
            const int last  = note.m_isDraft ? 0 : after.m_player;
            std::vector<std::int64_t> lanes;
            // 根本身也可为独立 Flick，需要检查它的两端而不只看起轨。
            appendOutsideLanes(lanes,
                               note.m_type,
                               note.m_trackIndex,
                               note.m_dtrack,
                               first,
                               last);
            // 折线的每段都可能越出边界，即使根起点仍在保留区。
            for ( const auto& part : note.m_subNotes )
                appendOutsideLanes(lanes,
                                   part.type,
                                   part.trackIndex,
                                   part.dtrack,
                                   first,
                                   last);
            // 旧路径可多次接触同一条越界列，回包在锁外统一去重。
            if ( !lanes.empty() )
                change.m_impacts.push_back(
                    { note.m_isDraft ? LaneArea::Draft : LaneArea::Player,
                      note.m_collaborationId,
                      chartObjectTypeName(note.m_type),
                      note.m_timestamp,
                      std::move(lanes) });
        }
    }

    // 玩家边界变化改写采样的绝对轨，单独调整 BGM 宽度只需检查占用。
    const bool migrate   = after.m_player != before.m_player;
    const bool shrinkBgm = after.m_bgm < before.m_bgm;
    // 单独扩展 BGM 区不会改变旧采样的绝对编号。
    if ( !migrate && !shrinkBgm ) return;
    const auto samples = ctx.sampleRegistry.view<const SampleComponent>();
    // 需要迁移时先收集完整基线；等同批拟修改项求值后才剔除已覆盖的句柄。
    if ( migrate ) change.m_sampleTracks.reserve(samples.size());
    for ( const auto entity : samples ) {
        const auto& sample = samples.get<const SampleComponent>(entity);
        // 先保留绝对轨的原值，稍后将同批显式变更的采样从迁移表排除。
        if ( migrate )
            change.m_sampleTracks.push_back(
                { entity, sample.m_track, sample.m_track });
        // BGM 诊断始终以区内轨号报告，与改键后的绝对轨编码无关。
        const auto player = static_cast<std::uint32_t>(before.m_player);
        // 兼容旧格式落入玩家区的采样。仅在改键时沿用迁移入口的首条 BGM 轨回退。
        if ( shrinkBgm && (sample.m_track >= player || migrate) ) {
            const auto lane =
                sample.m_track >= player ? sample.m_track - player : 0U;
            if ( lane >= static_cast<std::uint32_t>(after.m_bgm) )
                change.m_impacts.push_back({ LaneArea::Bgm,
                                             sample.m_collaborationId,
                                             "sample",
                                             sample.m_timestamp,
                                             { lane } });
        }
    }
}

/// @brief 按持久化 ID 获取正式物件或折线子段的毫秒锚点。
/// @param note 通过玩家根句柄获得的实时组件。
/// @param rootId 预览指定的正式根 ID。
/// @param segmentId 为空时以根为锚点，否则在根的原始路径中找该段。
/// @pre 请求指定的根和段必须已有协作身份，查找不会在预览阶段分配 ID。
/// @warning 显式预览和提交才调用，只有段锚点需要扫描所属路径。
/// @return 存在唯一目标时的毫秒值；投影不能当作根，草稿不在该身份域。
std::optional<double> playerAnnotationAnchor(const NoteComponent& note,
                                             std::string_view     rootId,
                                             std::string_view     segmentId)
{
    // 实体句柄可能重用，先以正式根域和稳定 ID 校验再读取路径。
    if ( note.m_isDraft || note.m_isSubNote ||
         note.m_collaborationId != rootId )
        return std::nullopt;
    if ( segmentId.empty() ) return note.m_timestamp * 1000.0;
    if ( note.m_type != NoteType::POLYLINE ) return std::nullopt;
    // 子投影可能被重建，根路径内的稳定 ID 和时间才是持久化真源。
    const auto segment = std::ranges::find(
        note.m_subNotes, segmentId, &NoteComponent::SubNote::collaborationId);
    // 旧路径若有重复 ID，不能默认绑定第一段并将该引用写进谱面。
    if ( segment == note.m_subNotes.end() ||
         std::ranges::find(
             std::ranges::subrange(std::next(segment), note.m_subNotes.end()),
             segmentId,
             &NoteComponent::SubNote::collaborationId) !=
             note.m_subNotes.end() )
        return std::nullopt;
    return segment->timestamp * 1000.0;
}

/// @brief 一次查找本批旧批注和创建所指的物件，不复制未触及的正文或几何。
/// @param plan 已按展开顺序构建 Change 的计划。
/// @param operations 与计划同序的请求，ID 视图只借用到捕获结束。
/// @param ctx 当前会话，源模型与修订已核对。
/// @return 成功时为空；目标缺失、匹配有歧义或容量超限时拒绝整批。
/// @details 各目标域分别扫描一次。新增和删除按最终条数计算，已满的谱面
/// 仍能在同批替换一条批注。现有批注即使原目标已删除也允许编辑正文或删除。
/// @warning 仅在持有会话尝试锁的显式预览中执行，跳过没有批注操作的批次。
const char* captureAnnotations(EditPlan&                     plan,
                               const std::vector<Operation>& operations,
                               const SessionContext&         ctx)
{
    if ( !std::ranges::any_of(operations, [](const auto& op) {
             return op.m_annotation.has_value();
         }) )
        return nullptr;
    const auto& list       = ctx.currentBeatmap->m_annotations;
    plan.m_annotationCount = list.size();
    // 三个查找表分别绑定批注、玩家根和自动采样，不能拿同名 ID 跨域匹配。
    std::unordered_map<std::string_view, std::size_t>      existing;
    std::unordered_multimap<std::string_view, std::size_t> playerTargets,
        sampleTargets;
    // 原容量用于提交复核，最终容量按照实际命中的已有删除和新建计算。
    auto finalCount = list.size();
    for ( std::size_t index = 0; index < operations.size(); ++index ) {
        const auto& op = operations[index];
        if ( !op.m_annotation ) continue;
        const auto& edit   = *op.m_annotation;
        auto&       change = *plan.m_changes[index].m_annotation;
        if ( !op.m_objectId.empty() ) {
            // 已有的独立批注可以远离原物件存活，不要求能再次查到旧目标。
            existing.emplace(op.m_objectId, index);
            continue;
        }
        ++finalCount;
        // 正文在锁外解析，捕获时冻结作者和目标，不借用请求进入计划目录。
        change.m_after =
            BeatmapAnnotation{ .m_targetKind = edit.m_kind,
                               .m_targetId = std::string(edit.m_segment.empty()
                                                             ? edit.m_target
                                                             : edit.m_segment),
                               .m_author   = edit.m_author,
                               .m_content  = std::string(edit.m_content) };
        change.m_rootId  = edit.m_target;
        change.m_subNote = !edit.m_segment.empty();
        // 多条批注可以同时附着一个目标，目标索引需保留全部请求。
        if ( edit.m_kind == BeatmapAnnotationTargetKind::PLAYER_OBJECT )
            playerTargets.emplace(edit.m_target, index);
        if ( edit.m_kind == BeatmapAnnotationTargetKind::AUDIO_SAMPLE )
            sampleTargets.emplace(edit.m_target, index);
    }
    if ( !existing.empty() ) {
        // 原表只扫一次，保存索引和枚举时取得的完整值。
        // 复核用索引确认原记录，历史用稳定 ID 承受撤销增删后的列表重排。
        for ( std::size_t index = 0; index < list.size(); ++index ) {
            const auto found = existing.find(list[index].m_id);
            if ( found == existing.end() ) continue;
            const auto& op     = operations[found->second];
            auto&       change = *plan.m_changes[found->second].m_annotation;
            if ( change.m_before ) return "Annotation identity is ambiguous.";
            change.m_index  = index;
            change.m_before = list[index];
            if ( op.m_delete ) {
                // 仅命中唯一现有条目时释放容量，缺失的删除不能抵消新增。
                --finalCount;
            } else {
                // 更新正文保留旧作者、对象目标和原 fallback 时间。
                change.m_after            = list[index];
                change.m_after->m_content = op.m_annotation->m_content;
            }
        }
        for ( const auto& [id, index] : existing )
            if ( !plan.m_changes[index].m_annotation->m_before )
                return "An annotation is missing from the chart.";
    }
    // 前态条数本身不能判断能否新增；同批资源释放也计入最终总数。
    if ( finalCount > MAX_BEATMAP_ANNOTATION_COUNT )
        return "The batch exceeds the chart's 4096-annotation limit.";

    // 已加载的正式根与采样提供公开身份。不要给缺失身份的实体原地分配 ID，
    // 因为预览不能改变原谱面，也不能从目标的位置猜测要附着哪个物件。
    // 无物件挂载时不用遍历音符或采样注册表，纯文本和拍位批注可直接退出捕获阶段。
    if ( !playerTargets.empty() ) {
        const auto notes = ctx.noteRegistry.view<const NoteComponent>();
        for ( const auto entity : notes ) {
            const auto& note = notes.get<const NoteComponent>(entity);
            if ( note.m_isDraft || note.m_isSubNote ) continue;
            // 子投影可能被刷新和复用，子段锚点始终由父物件的内嵌数据提供。
            const auto [first, last] =
                playerTargets.equal_range(note.m_collaborationId);
            for ( auto match = first; match != last; ++match ) {
                const auto index  = match->second;
                auto&      change = *plan.m_changes[index].m_annotation;
                const auto time   = playerAnnotationAnchor(
                    note,
                    change.m_rootId,
                    operations[index].m_annotation->m_segment);
                if ( !time || change.m_anchor != entt::null )
                    return "Player annotation target is missing or ambiguous.";
                change.m_anchor   = entity;
                change.m_anchorMs = *time;
            }
        }
    }
    // 采样以带有符号偏移的起播时间为锚点；样本仍保留自己的放置时间。
    if ( !sampleTargets.empty() ) {
        const auto samples = ctx.sampleRegistry.view<const SampleComponent>();
        // chart_settings 只公开 BGM 区的稳定采样 ID。
        // 解析批注目标用相同的轨域下界，不能把玩家区资源当作自动采样对象。
        for ( const auto entity : samples ) {
            const auto& sample = samples.get<const SampleComponent>(entity);
            if ( sample.m_track < static_cast<std::uint32_t>(ctx.trackCount) )
                continue;
            const auto [first, last] =
                sampleTargets.equal_range(sample.m_collaborationId);
            for ( auto match = first; match != last; ++match ) {
                auto& change = *plan.m_changes[match->second].m_annotation;
                if ( change.m_anchor != entt::null )
                    return "Sample annotation target is ambiguous.";
                change.m_anchor   = entity;
                change.m_anchorMs = sample.effectiveTime() * 1000.0;
            }
        }
    }
    // 未命中的 ID 必须报错，不能把暂存的零秒作为目标位置。
    for ( const auto* targets : { &playerTargets, &sampleTargets } )
        for ( const auto& [id, index] : *targets )
            if ( plan.m_changes[index].m_annotation->m_anchor == entt::null )
                return "An annotation target is missing from the chart.";
    return nullptr;
}

/// @brief 在会话锁内仅捕获指定对象及需要的红线，整批共享同一基线。
/// @warning 只在显式预览扫描现存对象，命令提交时直接复核已定位的实体。
/// @param plan 含请求的 chartId、generation 和 revision；输出模型身份及前态。
/// @param targets 本批指定的已有对象标识到操作下标的映射。
/// @param operations 与变更同序的请求；属性补丁用它冻结根或子段的前后态。
/// @param needsTempo 仅当请求使用拍位时捕获 BPM 定义。
/// @param tempo 承载在会话锁外使用的红线值列表。
/// @param fallbackBpm 无红线时取同一模型的首选 BPM。
/// @param timingBaseline 输出未被替换的范围及拍轴所需红线，均用于锁外计算。
/// @param samplePreview 保存采样引用解析所需的工程快照和谱面路径。
/// @return 空值表示已捕获完整基线，否则返回拒绝原因。
/// @details 对象查找只走一次注册表，多个 update/delete 不重复扫描同一谱面。
/// @note 用尝试锁处理编辑繁忙；调用方仍可在同一修订上重试。
const char* captureBaseline(
    EditPlan&                                                     plan,
    const std::unordered_multimap<std::string_view, std::size_t>& targets,
    const std::vector<Operation>& operations, bool needsTempo, bool keepSpeed,
    std::vector<Editor::ChartTimingPoint>& tempo, double& fallbackBpm,
    TimingBaseline& timingBaseline, SamplePreviewContext& samplePreview)
{
    const auto&            engine = EditorEngine::instance();
    const std::unique_lock lock(engine.getSessionMutex(), std::try_to_lock);
    if ( !lock.owns_lock() ) return "Editor is busy. Retry this preview.";
    const auto* target =
        openChartNoteTarget(engine, plan.m_chartId, plan.m_generation);
    if ( !target ) return "The requested chart generation is not open.";
    // 同一把会话锁保护目标身份、当前修订、三个注册表和项目草稿基线。
    const auto& ctx = target->getContext();
    // 所有计划仅作用于可写本地谱面，联机权威结果尚未提供批次回执。
    if ( engine.isTemporaryProjectOpen() ||
         target->isCollaborationClipboardIsolated() ||
         ctx.collaborationProject )
        return "Batch editing requires a writable local chart.";
    if ( ctx.actionStack.captureSaveRevision() != plan.m_revision )
        return "Chart revision changed. Read the chart and preview again.";
    if ( hasActiveGesture(ctx) )
        return "Finish the current gesture or editing lesson.";
    // 逻辑载荷使用模型控制块识别重载，不用文件路径或可能被复用的裸指针。
    // 保存本次轨道数量，之后即使所有操作仍在范围内也须复核布局一致。
    plan.m_source     = ctx.currentBeatmap;
    plan.m_trackCount = ctx.trackCount;
    if ( std::ranges::any_of(plan.m_changes, &Change::m_draft) ) {
        // 其他画布可同步草稿而不推进本会话历史，纯创建也依赖原布局。
        // 路径是项目草稿组的绑定键；未绑定的会话无法保存此类写入。
        if ( ctx.m_draftLaneBeatmapPath.empty() )
            return "Draft editing requires a chart in a local project.";
        plan.m_draft =
            DraftBaseline{ ctx.draftTrackCount, ctx.m_draftLaneGroupRevision };
    }
    if ( plan.m_settingsIndex ) {
        // 实际宽度变化需要刷新布局与音频投影，播放中的纯文本修改不受这道门禁。
        auto& settings = plan.m_settings.emplace();
        captureSettings(
            settings, *operations[*plan.m_settingsIndex].m_settings, ctx);
        const auto& before = settings.m_before;
        const auto& after  = settings.m_after;
        if ( ctx.isPlaying &&
             (before.m_player != after.m_player ||
              before.m_bgm != after.m_bgm || before.m_draft != after.m_draft) )
            return "Pause playback before editing chart track counts.";
    }
    // 拍位坐标依赖编辑之前的红线。效果范围和拍域曲线使用最终时间线。
    fallbackBpm = Editor::chartBeatFallbackBpm(
        ctx.currentBeatmap->m_baseMapMetadata.preference_bpm);
    // 参考值与修订及红绿线快照共用会话锁。
    // 这项额外捕获仅在出现保速请求时启用。
    if ( keepSpeed ) {
        // 隐式参考值由最长 BPM 段决定；编辑它可能改变范围外全谱速度，
        // 固定参考值后才能保证不额外写入元数据或区间以外的补偿。
        const double reference =
            ctx.currentBeatmap->m_baseMapMetadata.preference_bpm;
        if ( !std::isfinite(reference) || reference <= 0 )
            return "BPM compensation requires an explicit chart reference BPM.";
        // 空时间线采用未叠加滑条倍率的后备速度，新写入红线会启用普通映射。
        if ( ctx.timelineRegistry.view<const TimelineComponent>().empty() )
            return "BPM compensation requires an existing chart timeline.";
        timingBaseline.m_speedReference = normalizeBpmValue(reference);
    }
    // 没有任何拍位输入时，不计算修改前的完整 BPM 分段。
    if ( needsTempo ) tempo = captureChartTempoPoints(ctx);
    // 三种领域从同一个修订捕获；例如同批红线变动迟于采样拍位解析生效。
    if ( const auto* reason = captureTimingBaseline(
             plan, operations, ctx.timelineRegistry, timingBaseline) )
        return reason;
    if ( const auto* reason = captureSampleBaseline(plan, ctx, samplePreview) )
        return reason;
    // 批注目标和正文旧值必须与物件、采样来自同一修订。
    // 捕获失败时本计划没有完整的候选状态，不能用锁外数据补猜。
    if ( const auto* reason = captureAnnotations(plan, operations, ctx) )
        return reason;
    // 只借用已发布的资源快照，引用归一化和回执编码在会话锁释放后执行。
    if ( plan.m_bgmTrackCount || !plan.m_requiredEffects.empty() )
        samplePreview.m_project = ProjectController::instance().uiSnapshot();
    if ( const auto* reason =
             editResourceError(plan, samplePreview.m_project.get()) )
        return reason;
    // 纯创建不查实体，不需要为大型谱面的无关音符付出扫描成本。
    if ( targets.empty() ) return nullptr;

    // 第一次扫描定位根对象。只有命中折线时，再单独索引旧子投影。
    std::unordered_map<entt::entity, Change*> polylines;
    // 变换的组已经展开，目标映射只借用本次请求中的 ID。
    // 仅在编辑句柄已经确认且状态一致时读取域组件。
    // 在拷贝完整路径之前验证旧数据长度，防止畸形存档使预览持会话锁
    // 复制大量动态字符串。后续在锁外结合新路径复查同一预算。
    std::size_t capturedSegments = 0;
    const auto  view             = ctx.noteRegistry.view<const NoteComponent>();
    for ( const auto entity : view ) {
        const auto& note = view.get<const NoteComponent>(entity);
        // 一个源可以被多个复制组读取并被一次原地变更使用；所有组共享旧基线。
        // 同一根的每个读操作都要保留前态，应用阶段据此核对它仍属于相同谱面修订。
        const auto [first, last] = targets.equal_range(note.m_collaborationId);
        for ( auto found = first; found != last; ++found ) {
            auto& change = plan.m_changes[found->second];
            // 正式谱面和草稿可使用相同的字符串 ID，各自在所属轨道域查找。
            if ( note.m_isDraft != change.m_draft ) continue;
            // 变换可以混合多种音符，实际根类型在定位后确定；单项增删改仍验明类型。
            if ( change.m_operation.starts_with("objects.") )
                change.m_type = note.m_type;
            if ( !matches(note, change) || change.m_before )
                return "Object identity is ambiguous or is not a matching root "
                       "object.";
            // 同一源多次复制会各占一份几何预算，不能通过重复引用放大提交资源。
            capturedSegments += note.m_subNotes.size();
            if ( capturedSegments > MAX_BATCH_SEGMENTS )
                return "Batch exceeds the 2048-segment geometry budget.";
            change.m_entity = entity;
            change.m_before = geometry(note);
            // 属性数据由该根提供，投影仅用于后续同步命中和读取。
            const auto& op = operations[found->second];
            if ( !op.m_properties.empty() ) {
                if ( const auto* reason = captureProperties(op, note, change) )
                    return reason;
            }
            // 复制只读父组件的原始路径，无需复用或删除源的拾取子实体。
            // 原地变换的子实体依旧由现有根管理，以保留拾取和选择身份。
            if ( change.m_type == NoteType::POLYLINE && !change.m_copy ) {
                change.m_children.resize(note.m_subNotes.size(), entt::null);
                polylines.emplace(entity, &change);
            }
        }
    }
    // 找不到已有对象是整批拒绝；不能让缺失项在执行时自动退化成创建。
    for ( const auto& [id, index] : targets ) {
        if ( !plan.m_changes[index].m_before )
            return "An editable object is missing from the chart.";
    }
    // 普通 Note、Hold、独立 Flick 不需要读取子实体；对含折线的整批
    // 只扫描一次投影，本批的顺序和实体遍历顺序互不影响。
    if ( polylines.empty() ) return nullptr;
    // 单查子项所属的已命中父实体。重叠几何和同一拍的不同折线保持独立。
    for ( const auto entity : view ) {
        const auto& note = view.get<const NoteComponent>(entity);
        if ( !note.m_isSubNote ) continue;
        const auto parent = polylines.find(note.m_parentPolyline);
        if ( parent == polylines.end() ) continue;
        auto& change = *parent->second;
        // 缺失投影可在更新时重建；重复或越界索引不能用于决定该节点的恢复身份。
        if ( note.m_subIndex < 0 ||
             static_cast<std::size_t>(note.m_subIndex) >=
                 change.m_children.size() ||
             change.m_children[note.m_subIndex] != entt::null )
            return "The selected polyline has ambiguous child projections.";
        change.m_children[note.m_subIndex] = entity;
    }
    return nullptr;
}

/// @brief 半开轨道域，草稿与正式物件共享几何校验。
/// @details 玩家从零向右增加列，草稿宽度则决定负轨左端。
/// 因此校验根和横段端点时使用同一组上下界，直到持久化才换算编码原点。
struct NoteLanes {
    int m_first{};  ///< 左侧首轨。
    int m_last{};   ///< 不包含的右边界。

    /// @brief 宽整数可检查由历史轨差推导的尾轨。
    bool contains(std::int64_t lane) const
    {
        return lane >= m_first && lane < m_last;
    }
};

/// @brief 将有符号轨差应用于当前轨道，在宽整数域内检查上下界。
/// @param lane 已校验的起轨。
/// @param delta 可能来自旧文件保存的任意轨差。
/// @param lanes 本次允许放置的轨道域。
/// @return 终轨仍在该域内且与起轨不同。
/// @note 宽化后再相加，保证无法用旧轨差绕过越界检查。
bool validFlick(int lane, int delta, NoteLanes lanes)
{
    // 验证实际轨，不把绝对值相等的左右滑键视为同一个目标。
    const auto end = static_cast<std::int64_t>(lane) + delta;
    return delta != 0 && lanes.contains(end);
}

/// @brief 比较会话中的段投影与冻结的父段，避免修改悬空或已复用的实体。
/// @param child 提交时由缓存句柄取出的当前组件。
/// @param root 同一批次即将编辑的父实体。
/// @param index 父路径的预览下标。
/// @param segment 根组件内预览时的段快照。
/// @param draft 父物件所属的轨道域。
/// @return 当前投影的归属、身份和几何都匹配时为真。
/// @note 批量动作也会读投影组件建立撤销记录，必须同时检查父快照和投影。
bool matchesChild(const NoteComponent& child, entt::entity root,
                  std::size_t index, const Editor::ChartSegment& segment,
                  bool draft)
{
    return child.m_isSubNote && child.m_parentPolyline == root &&
           child.m_subIndex == static_cast<int>(index) &&
           child.m_isDraft == draft &&
           child.m_collaborationId == segment.m_id &&
           child.m_type == segment.m_type &&
           child.m_timestamp == segment.m_time &&
           child.m_duration == segment.m_duration &&
           child.m_trackIndex == segment.m_lane &&
           child.m_dtrack == segment.m_trackDelta;
}

/// @brief 用编辑器的正交路径约束复核根位置、每一段及其相邻端点。
/// @param after 已求值的折线实例，段按路径顺序保存。
/// @param lanes 所有根、起点和尾轨都必须位于此域内。
bool validPolyline(const Geometry& after, NoteLanes lanes)
{
    // 公共校验统一接受 Hold/Flick 交替、连续且各端点在同一轨道域内的路径。
    // 只填几何字段，真实元数据在提交用旧段快照恢复。
    std::vector<NoteComponent::SubNote> canonical;
    canonical.reserve(after.m_segments.size());
    for ( const auto& segment : after.m_segments ) {
        // 单独限制可表示的时间范围。有限且为正的 duration 在巨大起点
        // 上仍可能舍入成同一时刻，不能据此生成无长度的一段。
        if ( !validSeconds(segment.m_time) ||
             (segment.m_type == NoteType::HOLD &&
              (!validSeconds(segment.m_time + segment.m_duration) ||
               segment.m_time + segment.m_duration <= segment.m_time)) )
            return false;
        // 临时只初始化几何，原生校验无需样本句柄或渲染状态。
        canonical.push_back({ .type       = segment.m_type,
                              .timestamp  = segment.m_time,
                              .duration   = segment.m_duration,
                              .trackIndex = segment.m_lane,
                              .dtrack     = segment.m_trackDelta });
    }
    return Common::isCanonicalPolyline(
        canonical, after.m_time, after.m_lane, lanes.m_first, lanes.m_last - 1);
}

/// @brief 解析路径或移动整条旧路径，并复用编辑器的原生正交校验。
/// @details 所有端点先放进值对象。锁外解析完毕前不接触任一 ECS 投影。
/// @param after 已确定根位置，返回时其 segments 为冻结的实际路径。
/// @param source 旧路径几何；没有旧路径时为 null。
/// @param requested 新的端点序列；为空时整体平移并保留原段身份。
/// @param lanes 当前物件所属轨道域的边界。
/// @param resolve 复用本批共同的时间线投影来解释绝对秒或拍位。
/// @return 所有端点均可达且满足原生连接规则。
/// @pre 已确定根起点及轨域；调用失败时丢弃整个 after。
/// @note 不对坏路径自动吸附、合并或降级，因为这些更改会改写请求顺序及身份。
bool makePolylinePath(Geometry& after, const Geometry* source,
                      const std::optional<std::vector<SegmentInput>>& requested,
                      NoteLanes lanes, const auto& resolve)
{
    // 某些历史文件可能重复使用同一个段 ID。删除仍可按投影索引清理，
    // 更新时必须拒绝歧义，否则同一个子实体可能同时进入两条历史记录。
    if ( source ) {
        std::unordered_set<std::string_view> ids;
        for ( const auto& segment : source->m_segments )
            if ( !segment.m_id.empty() && !ids.insert(segment.m_id).second )
                return false;
    }
    if ( requested ) {
        // 从父起点逐段推进。从构造上避免斜线和意外断口，顺序由原生规则再检查。
        after.m_segments.clear();
        // 当前端点只在合法段确定后向前推进；同一段不能包含两个相互竞争的终点。
        double time = after.m_time;
        int    lane = after.m_lane;
        for ( const auto& operation : *requested ) {
            // 首段从根位置开始，其余段使用上一段计算后的时刻与轨道。
            // 这也让预览输出的起点与各个子实体最终实际使用的起点一致。
            Editor::ChartSegment segment{ .m_time = time,
                                          .m_lane = lane,
                                          .m_id = std::string(operation.m_id) };
            // Hold 的尾点先解析再判断单调性。完整路径共享同一 BPM 捕获，
            // 因此可以在相邻纵段分别采用分拍和绝对秒，而不发生时间基线漂移。
            if ( const auto* endpoint =
                     std::get_if<Position>(&operation.m_endpoint) ) {
                const auto end = resolve(*endpoint);
                if ( !end || !validSeconds(*end) || *end <= time ) return false;
                segment.m_type     = NoteType::HOLD;
                segment.m_duration = *end - time;
                // 后继段使用实际可表示的尾点，与保存及渲染所用时长计算一致。
                time += segment.m_duration;
            } else {
                // 横段在当前时间完成，只推进轨道，时刻原样传给下一段。
                const auto endLane = std::get<int>(operation.m_endpoint);
                if ( !lanes.contains(endLane) || endLane == lane ) return false;
                segment.m_type       = NoteType::FLICK;
                segment.m_trackDelta = endLane - lane;
                lane                 = endLane;
            }
            // 保留属性必须明确引用同一根路径的同类型旧段，不能从其他物件继承。
            if ( !segment.m_id.empty() ) {
                if ( !source ) return false;
                const auto prior =
                    std::ranges::find(source->m_segments,
                                      segment.m_id,
                                      &Editor::ChartSegment::m_id);
                // 相同 ID 不能跨 Hold/Flick 转换，否则应用时会把旧段属性
                // 带入另一种交互结构。替换类型须删除旧段并交由编辑器分配新 ID。
                if ( prior == source->m_segments.end() ||
                     prior->m_type != segment.m_type )
                    return false;
            }
            after.m_segments.push_back(std::move(segment));
        }
    } else {
        if ( !source ) return false;
        // 平移在原段上施加同一个偏移，保留方向和时长。按段平移的结果
        // 仍要重验尾轨，因为向外的 Flick 可能先于其起点出界。
        const double deltaTime = after.m_time - source->m_time;
        const auto   deltaLane =
            static_cast<std::int64_t>(after.m_lane) - source->m_lane;
        for ( auto& segment : after.m_segments ) {
            // 旧轨可能来自旧文件，先用宽整数平移再转回组件所需类型。
            const auto lane = segment.m_lane + deltaLane;
            if ( !lanes.contains(lane) ) return false;
            segment.m_time += deltaTime;
            segment.m_lane = static_cast<int>(lane);
        }
    }

    return validPolyline(after, lanes);
}

/// @brief 使用批次冻结的红线解释时间坐标，绝对秒无需再次定位。
/// @param position 一端的原始时间坐标。
/// @param rows 此次预览基线的节奏分段，整批共享，BPM 修改尚未应用。
/// @param fallbackBpm 没有红线时使用默认节奏反解拍位。
/// @return 实际秒数，若所给拍位在当前拍号中无解则为空。
std::optional<double> resolveEditPosition(
    const Position& position, const std::vector<Editor::ChartTimelineRow>& rows,
    double fallbackBpm)
{
    // 绝对秒保留输入精度，不经过当前编辑器的网格和吸附设置。
    if ( const auto* seconds = std::get_if<double>(&position) ) return *seconds;
    return resolveChartBeatTime(
        rows, fallbackBpm, std::get<Editor::ChartBeatPosition>(position));
}

/// @brief 用同一批次前的红线冻结模板的绝对位置和完整组件。
/// @details 范围是写入边界；点或插值段越界即拒绝整批。原始偏移
/// 仍由模板的定位轴决定，尤其不能用范围长度缩放模板。
/// @param groups 在协议解析阶段保留的原始模板组。
/// @param baseline 捕获到的原始红线序列，用于积分连续拍偏移。
/// @param rows 由同一基线投影的小节和拍位，用于解释调用方坐标。
/// @param fallbackBpm 当前谱面的回退节奏。
/// @return 以组和原生点下标寻址的候选组件，尚未检查谱面内占用冲突。
/// @warning 只在显式预览的会话锁外运行，拍域曲线最终绑定由后态统一处理。
std::expected<std::vector<std::vector<TimelineComponent>>, Json>
prepareTemplateApplications(
    const std::vector<TemplateApplication>&      groups,
    const std::vector<Editor::ChartTimingPoint>& baseline,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm)
{
    // 无模板时跳过原生节奏转换，沿用普通批次的节拍投影开销。
    if ( groups.empty() ) return {};
    // 所有组共用同一次 BPM 捕获，前一组新增的 BPM 不应移动后一组的目标。
    std::vector<Timing> tempo;
    tempo.reserve(baseline.size());
    // 保留原红线及曲线，而不用查询结果中用于显示的离散采样替代拍轴积分。
    for ( const auto& point : baseline ) {
        Timing line;
        line.m_timestamp             = point.m_time * 1000.0;
        line.m_bpm                   = point.m_value;
        line.m_timingEffectParameter = point.m_value;
        line.m_interpolation         = point.m_interpolation;
        tempo.push_back(std::move(line));
    }
    // 预留组数，组内组件按模板点数分配。
    // 禁止部分组先转成可提交差异，直到每组均已找到合法放置范围。
    std::vector<std::vector<TimelineComponent>> result;
    result.reserve(groups.size());
    for ( const auto& group : groups ) {
        // 区分模板级错误和成员错误，同时保留原始请求位置。
        const auto reject = [&](const std::string& error) {
            return Json{ { "error", error },
                         { "index", group.m_requestIndex } };
        };
        const auto anchor =
            resolveEditPosition(group.m_anchor, rows, fallbackBpm);
        if ( !anchor || !validSeconds(*anchor) )
            return std::unexpected(reject("Invalid timing template anchor."));
        // 拍位解析可能返回首条红线之前的时间。即使坐标结构合法，
        // 换算后的锚点及上下界还须落在模板支持的非负时间轴。
        const auto start =
            group.m_start
                ? resolveEditPosition(*group.m_start, rows, fallbackBpm)
                : anchor;
        const auto end =
            group.m_end ? resolveEditPosition(*group.m_end, rows, fallbackBpm)
                        : std::optional<double>(MAX_SECONDS);
        if ( !start || !end || !validSeconds(*start) || !validSeconds(*end) ||
             (group.m_end && *start >= *end) )
            return std::unexpected(reject("Invalid timing template range."));
        auto placed = placeTimingTemplate(group.m_definition,
                                          *anchor,
                                          tempo,
                                          fallbackBpm,
                                          TimingTemplateBeatBinding::Deferred);
        if ( !placed ) return std::unexpected(reject(placed.error()));
        // 这里仍未触及会话状态；下一组无效时本组候选也会随错误销毁。
        auto& members = result.emplace_back();
        // 组内顺序必须与原生定义一致，不能在这里按时间排序。
        // 范围比较只读放置后的组件，不依赖模板源谱面的时长。
        members.reserve(placed->size());
        for ( auto& line : *placed ) {
            // 复制格式来源字段并保留原生表达式，最终状态及历史使用同一组件。
            TimelineComponent point{ .m_timestamp = line.m_timestamp / 1000.0,
                                     .m_effect    = line.m_timingEffect,
                                     .m_value    = line.m_timingEffectParameter,
                                     .m_metadata = std::move(line.m_metadata),
                                     .m_interpolation =
                                         std::move(line.m_interpolation) };
            const auto        placement = timelinePlacement(point);
            // 检查完整段而非仅段首。边界与同类段重叠检测用相同的秒误差。
            // STOP 只检查触发时刻，停顿时长属于效果参数，不延长谱面区间。
            // 域层保证起点非负。应用层还要约束尾点和引擎值域。
            // 目标使用同一时间线数值范围，模板不能绕开普通编辑的 BPM 限制。
            const bool invalid =
                !validSeconds(placement.m_end) ||
                (point.m_interpolation &&
                 placement.m_end <= placement.m_start) ||
                !validTimingValue(point.m_effect, point.m_value);
            const bool outside =
                group.m_end && (placement.m_start < *start - 1e-9 ||
                                placement.m_end > *end + 1e-9);
            if ( invalid || outside ) {
                // 候选只存在于本地，先前通过的成员不会因当前成员失败而落盘。
                // 使用已通过成员数可直接指向失败的定义行。
                auto error =
                    reject(invalid ? "Invalid timing template point or value."
                                   : "Timing template point is outside the "
                                     "requested range.");
                error["templateIndex"] = members.size();
                return std::unexpected(std::move(error));
            }
            members.push_back(std::move(point));
        }
    }
    return result;
}

/// @brief 将区间保速结果展开为现有批量时间线动作。
/// @param edit 保存范围、目标 BPM 及生成成员的原始请求下标。
/// @param baseline 编辑前的红绿线和用于重绑拍域的基线。
/// @param rows 与其它编辑共享的原始小节投影。
/// @param fallbackBpm 拍位查询使用的谱面缺省节奏。
/// @param budget 剩余展开名额，包括范围终点生成的恢复项。
/// @param plan 接收完整前后态；失败时不会发布计划。
/// @param operations 保持与 plan 中的差异同序，用于之后的拍域验证。
/// @return 空指针表示成功，否则返回不能精确完成的原因。
const char* appendBpmCompensation(
    const BpmCompensation& edit, TimingBaseline& baseline,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm,
    std::size_t budget, EditPlan& plan, std::vector<Operation>& operations)
{
    // 两端均使用原红线，即使终点本身将由一条新的恢复红线占用。
    const auto start = resolveEditPosition(edit.m_start, rows, fallbackBpm);
    const auto end   = resolveEditPosition(edit.m_end, rows, fallbackBpm);
    if ( !start || !end || !validTimingSeconds(*start) ||
         !validTimingSeconds(*end) || *end - *start <= 1e-9 )
        return "BPM compensation needs an increasing time range.";
    // 两端浮点时间已确定。规划器只读源快照，不读取任何活跃实体。
    auto changes =
        planBpmRangeWithScrollCompensation(baseline.m_speedPoints,
                                           *start,
                                           *end,
                                           edit.m_bpm,
                                           *baseline.m_speedReference,
                                           budget);
    if ( !changes ) return changes.error();
    if ( changes->empty() ) return "No BPM or SCROLL would change.";

    // 只把原地改写过的红线从拍轴基线移除。新旧红线不能同时参与积分，
    // 否则同刻覆盖顺序可能让预览中的派生段长与应用后不一致。
    // 同批普通编辑不会再触及红绿线；这里只需记住实际被补偿写入的旧红线。
    std::unordered_set<entt::entity> replacedRedLines;
    for ( auto& change : *changes ) {
        const auto effect = change.after->m_effect;
        if ( effect == TimingEffect::BPM && change.before )
            replacedRedLines.insert(change.entity);
        // 两种效果沿用同一套 timingId 回执。恢复点的 before 为空，
        // 仍作为同一用户操作的独立成员计费并显示在预览里。
        auto& diff          = plan.m_changes.emplace_back();
        diff.m_ref          = edit.m_ref;
        diff.m_operation    = "bpm.set_with_scroll_compensation";
        diff.m_requestIndex = edit.m_requestIndex;
        diff.m_entity       = change.entity;
        if ( change.before )
            diff.m_objectId = Editor::chartTimingId(
                plan.m_generation, entt::to_integral(change.entity));
        diff.m_timing.emplace(TimingChange{
            effect, std::move(change.before), std::move(change.after) });
        // 已展开的事件没有独立字段补丁。保持下标对应，让原有编译器继续
        // 用新的完整红线集验证同批提交或未显式改动的拍域曲线。
        operations.emplace_back();
    }
    // 未变更的红线保持快照中的相对顺序。
    // 保留未变红线的曲线定义，拍域依赖也可能跨越区间外的原有红线。
    for ( const auto& entry : baseline.m_speedPoints )
        if ( entry.m_component.m_effect == TimingEffect::BPM &&
             !replacedRedLines.contains(entry.m_entity) )
            baseline.m_redLines.push_back(redLine(entry.m_component));
    return nullptr;
}

/// @brief 比较同一采样的持久化值及身份，用于预览去重和提交复核。
/// @param lhs 当前值或者预览冻结的前态。
/// @param rhs 用于复核的前态或预览生成的后态。
/// @details 偏移和锚点需独立比较。实际起播时间相同也可能是两个不同的编辑结果。
/// 一并检查未公开的来源字段，避免用等待队列中的旧快照覆盖已写入的元数据。
bool matchesSample(const SampleComponent& lhs, const SampleComponent& rhs)
{
    return lhs.m_collaborationId == rhs.m_collaborationId &&
           lhs.m_timestamp == rhs.m_timestamp && lhs.m_track == rhs.m_track &&
           lhs.m_offsetMs == rhs.m_offsetMs && lhs.m_volume == rhs.m_volume &&
           lhs.m_audioResourceId == rhs.m_audioResourceId &&
           lhs.m_metadata.sample_properties == rhs.m_metadata.sample_properties;
}

/// @brief 生成完整采样后态，保留更新未指定的字段及来源元数据。
/// @param op 已校验形状的创建或更新动作。
/// @param change 同一修订捕获的原采样值；新建没有前态。
/// @param plan 包含转换相对 BGM 轨的玩家轨宽度和可写 BGM 范围。
/// @param rows 冻结的修改前红线，用于解释拍位。
/// @param fallbackBpm 缺少红线时使用的谱面首选 BPM。
/// @return 可直接构造历史动作的采样，或拒绝整批的合法性错误。
/// @pre 新建已提供轨道，更新的旧轨已验证位于玩家轨右侧。
/// @note 新建由组件提供零偏移与单位音量，更新则保留各个省略字段的实际值。
std::expected<SampleComponent, const char*> makeSampleAfter(
    const Operation& op, const SampleChange& change, const EditPlan& plan,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm)
{
    auto       after        = change.m_before.value_or(SampleComponent{});
    const auto playerTracks = static_cast<std::uint32_t>(plan.m_trackCount);
    // 只允许现有轨或紧邻的一个新轨。即使批内先后写入新轨，所有操作
    // 仍按同一布局解释，避免依靠列表顺序扩展出大量空轨。
    const auto track = op.m_lane ? static_cast<std::uint32_t>(*op.m_lane)
                                 : after.m_track - playerTracks;
    // 同批可显式扩展 BGM
    // 区。缩轨时先允许解析旧轨，随后对最终布局统一出具影响清单。
    // 保留旧轨用于解析移动和修复；最终设置的宽度在完整预览中成为硬边界。
    // 没有显式给出总数时，仍沿用单次采样批次允许写入首条新轨的规则。
    int lastTrack = *plan.m_bgmTrackCount;
    if ( plan.m_settings && plan.m_settings->m_bgmExplicit )
        lastTrack = std::max(lastTrack, plan.m_settings->m_after.m_bgm - 1);
    if ( track > static_cast<std::uint32_t>(lastTrack) ||
         track >= static_cast<std::uint32_t>(std::numeric_limits<int>::max()) )
        return std::unexpected(
            "bgmTrack must be an existing or the next BGM track.");
    // BGM 相对轨不计草稿轨，两个有符号布局字段相加仍可放入绝对轨号。
    after.m_track = playerTracks + track;
    if ( op.m_start ) {
        const auto time = resolveEditPosition(*op.m_start, rows, fallbackBpm);
        if ( !time || !validSeconds(*time) )
            return std::unexpected("Invalid automatic sample position.");
        // 保存真实锚点，不截断负偏移；播放侧负责处理音频原点前的片段。
        // 如果只修改偏移，原锚点仍保留，包括源存档中的亚毫秒精度。
        after.m_timestamp = *time;
    }
    const auto& edit = *op.m_sample;
    // 显式新 ID 已校验，继承旧引用则不会把文件别名改写为另一个值。
    if ( !edit.m_resource.empty() ) after.m_audioResourceId = edit.m_resource;
    if ( edit.m_offsetMs ) after.m_offsetMs = *edit.m_offsetMs;
    if ( edit.m_volume ) after.m_volume = *edit.m_volume;
    return after;
}

/// @brief 将曲线补丁合并到旧定义，保留事件其余数据。
/// @pre 已解析所有给定字段的类型，旧组件（如有）与所属时间点来自同一基线。
/// @note 时长改变不会以新公式的域覆盖旧值，旧缓存仍属于可撤销的前态。
/// @details 新段使用域模型默认曲线和采样粒度。切换自变量时不能将派生的
/// 秒采样密度当作新输入，也不能在秒域保留显式分拍。
/// @param point 已设置所属效果与新起点的候选时间点。
/// @param edit 提交的曲线补丁，清除时只移除 interpolation。
/// @return 输入能够结合现有定义时为空；数学函数另在真实定义域编译。
const char* applyInterpolationEdit(TimelineComponent&       point,
                                   const InterpolationEdit& edit)
{
    if ( edit.m_clear ) {
        // 不重建 ECS 时间点，便于同批新增其它事件后仍能用原身份查找或撤销。
        point.m_interpolation.reset();
        return nullptr;
    }
    const bool newCurve = !point.m_interpolation;
    // 附着到普通点也算新段，需要定义时长；改单个字段只针对已存在的段。
    if ( newCurve && !edit.m_duration )
        return "A new interpolation requires duration.";
    auto& curve =
        newCurve ? point.m_interpolation.emplace() : *point.m_interpolation;
    const auto previousVariable = curve.m_variable;
    // 轴可在任一个局部补丁里变化，密度约束必须按这个合并结果验证。
    if ( edit.m_variable ) curve.m_variable = *edit.m_variable;
    const bool beat = curve.m_variable == TimingVariable::Beat;
    // 红线曲线定义的是节拍映射本身。以它自己的拍位为参数会产生循环依赖。
    if ( beat && point.m_effect == TimingEffect::BPM )
        return "BPM interpolation only supports the time axis.";
    if ( (beat && edit.m_samples) || (!beat && edit.m_step) )
        return "Use beat_step for beat interpolation or samples_per_second for "
               "time interpolation.";
    // 由拍回到秒时使用普通秒域默认值，除非本批显式提供了新的密度。
    if ( !beat && previousVariable == TimingVariable::Beat ) {
        const TimingInterpolation defaults;
        curve.m_samplesPerSecond = defaults.m_samplesPerSecond;
        // 秒域不持有未使用的拍轴和分拍；日后再切到拍域使用明确的输入或默认值。
        curve.m_beatNumerator   = defaults.m_beatNumerator;
        curve.m_beatDenominator = defaults.m_beatDenominator;
        curve.m_beatDuration    = defaults.m_beatDuration;
        curve.m_beatAxis.reset();
    }
    if ( edit.m_duration ) curve.m_duration = *edit.m_duration;
    if ( edit.m_endValue ) curve.m_endValue = *edit.m_endValue;
    if ( edit.m_samples ) curve.m_samplesPerSecond = *edit.m_samples;
    if ( edit.m_curve ) curve.m_curve = *edit.m_curve;
    if ( edit.m_step ) {
        // 存储原分数，拍域绑定器以此计算全段采样数和展示用平均密度。
        curve.m_beatNumerator   = (*edit.m_step)[0];
        curve.m_beatDenominator = (*edit.m_step)[1];
    }
    if ( edit.m_control ) {
        // 只有明确指定控制点才覆盖，切换预设也保留已输入的控制形状。
        std::tie(curve.m_controlX1,
                 curve.m_controlY1,
                 curve.m_controlX2,
                 curve.m_controlY2) = std::tie((*edit.m_control)[0],
                                               (*edit.m_control)[1],
                                               (*edit.m_control)[2],
                                               (*edit.m_control)[3]);
    }
    // 自定义函数另从冻结旧值或请求取源式。拍轴绑定不能先拿旧式验新范围，
    // 否则同批替换为合法公式之前，旧公式可能已在延长后的定义域失效。
    curve.m_function.reset();
    if ( newCurve && curve.m_curve != TimingCurve::Custom && !edit.m_endValue )
        return "A new preset interpolation requires end_value.";
    return nullptr;
}

/// @brief 在已确定的秒域或拍域上准备自定义函数并校验所属效果。
/// @warning 显式预览在会话锁外调用。有界数学编译会构造积分缓存。
/// @pre 拍曲线已用最终 BPM 算出真实定义域；秒曲线使用实际时长。
/// @details 无曲线补丁时按原行为校验显式起值。修改曲线时端值由公式推导，
/// 用户显式提供的起终值是断言，仍须通过原生允许的数值误差检查。
/// @param point 应用了坐标、曲线字段和必要拍轴的候选组件。
/// @param op 只借用本次请求的显式字段。
/// @param before 冻结的旧组件，用于继承源式或字节码。
/// @return 成功为空，否则是公式或段定义错误。
std::string validateTimingCurve(TimelineComponent& point, const Operation& op,
                                const std::optional<TimelineComponent>& before)
{
    if ( !point.m_interpolation ) return {};
    auto& curve = *point.m_interpolation;
    if ( op.m_interpolation && curve.m_curve == TimingCurve::Custom ) {
        // 采用调用方给出的函数式，省略时仅从现有自定义函数继承。
        // 源文本来自请求或持有原组件的计划，不借用后面会被替换的函数缓存。
        auto                  expression = op.m_interpolation->m_function;
        const TimingFunction* old =
            before && before->m_interpolation
                ? before->m_interpolation->m_function.get()
                : nullptr;
        if ( expression.empty() && old )
            expression = timingFunctionExpression(*old);
        if ( expression.empty() )
            return "Custom interpolation requires function.";
        const double domain = timingInterpolationVariableDuration(curve);
        // 函数中 t 的单位就是这个域，不能用某个固定 Hz 推导替代。
        // 单改密度或控制参数时复用已验证的不可变函数，避免无谓重新积分。
        if ( old && timingFunctionDuration(*old) == domain &&
             timingFunctionExpression(*old) == expression ) {
            curve.m_function = before->m_interpolation->m_function;
            point.m_value    = evaluateTimingFunction(*old, 0);
            curve.m_endValue = evaluateTimingFunction(*old, domain);
        } else {
            std::string error;
            if ( !setTimingInterpolationFunction(
                     curve, expression, point.m_value, error) )
                return "Invalid timing function: " + error;
        }
        // 有显式起值时把它交给原生比较器。保留匹配的原文本精度，
        // 不悄悄把冲突输入改写成编译器计算的端值。
        if ( op.m_timingValue ) point.m_value = *op.m_timingValue;
        // 对终值也使用相同的原生容差。旧终值不应约束新的时长或函数定义域。
        if ( op.m_interpolation->m_endValue )
            curve.m_endValue = *op.m_interpolation->m_endValue;
    }
    // 校验原生采样预算、完整函数域及端值约束，不依靠曲线离散抽样判断。
    if ( !validTimingValue(point.m_effect, point.m_value) ||
         !isValidTimingInterpolation(curve, point.m_effect, point.m_value) )
        return "Invalid interpolation range, sampling budget or function "
               "endpoints.";
    return {};
}

/// @brief 解析候选时间点范围，秒域曲线立即准备，拍域等待本批最终红线。
/// @details BPM 本身只支持秒域，所以构建其完整定义不需要任何回填顺序。
/// 此阶段还不判断无变化：派生拍长变化只能在整批红线准备好后比较。
/// @param op 已过形状检查的时间点创建或更新。
/// @param change 保存既有时间点前态和所属效果。
/// @param rows 编辑前的节拍投影，说明调用方提供的起始拍位。
/// @param fallbackBpm 首选节奏，供无红线谱面定位。
/// @return 可参与重叠验证的候选组件，或无效字段的具体原因。
std::expected<TimelineComponent, std::string> makeTimingAfter(
    const Operation& op, const TimingChange& change,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm)
{
    // 更新从原生组件复制，来源格式字段及未被触及的曲线定义按值保留。
    auto after     = change.m_before.value_or(TimelineComponent{});
    after.m_effect = change.m_effect;
    if ( op.m_timingValue ) after.m_value = *op.m_timingValue;
    if ( op.m_start ) {
        const auto time = resolveEditPosition(*op.m_start, rows, fallbackBpm);
        if ( !time ) return std::unexpected("Invalid timing position.");
        after.m_timestamp = *time;
    }
    if ( op.m_interpolation )
        if ( const auto* reason =
                 applyInterpolationEdit(after, *op.m_interpolation) )
            return std::unexpected(reason);
    // 先判断实际秒域范围再编译函数，极端浮点时间不能把段首和段尾合并。
    const auto placement = timelinePlacement(after);
    // 普通负时间点可用于音频原点之前的红线。曲线的起止必须在可积分区间，
    // 不能因移动到负时间而静默退化成一个普通点。
    if ( !validTimingSeconds(placement.m_start) ||
         !validTimingSeconds(placement.m_end) ||
         (after.m_interpolation &&
          (placement.m_start < 0 || placement.m_end <= placement.m_start)) )
        return std::unexpected("Invalid timing or interpolation time range.");
    // 没有曲线的时间点继续应用普通值规则。清除旧段也不得留下非法起值。
    if ( !after.m_interpolation &&
         !validTimingValue(after.m_effect, after.m_value) )
        return std::unexpected(
            "Invalid value for the requested timing effect.");
    // 秒域包括 BPM 上的自定义函数，必须先准备有效红线，供后续的拍轴建立。
    if ( !hasBeatCurve(after) )
        if ( auto error = validateTimingCurve(after, op, change.m_before);
             !error.empty() )
            return std::unexpected(std::move(error));
    return after;
}

/// @brief 使用整批最终红线准备写入的拍域曲线，包括未显式修改的依赖项。
/// @warning 显式预览才按曲线绑定；先用轻量范围拒绝重叠，再进行较贵的轴积分。
/// @details 创建、修改和删除红线都作用在同一最终集合上，不依赖请求顺序。
/// 已经存在的拍域曲线在新轴不可用时必须阻止整个批次，否则原生保存可能失败。
/// @param plan 保存已按绝对秒求值的事件；曲线缓存由计划拥有。
/// @param operations 与变化同序的输入，用于自定义函数及显式端值。
/// @param baseline 只含不变的原红线与待复核的既有拍域依赖。
/// @param fallbackBpm 无红线时的谱面首选节奏。
/// @return 为空表示所有拍域均可提交，否则是保留请求下标或相关 timingId 的诊断。
/// @note 输入拍位仍由编辑前红线解释，只在这里根据后态决定段内拍数和分拍密度。
/// 发生重绑的依赖项仍按原实体复核，不允许此阶段分配新时间点身份。
std::optional<Json> prepareTimingBeatCurves(
    EditPlan& plan, const std::vector<Operation>& operations,
    TimingBaseline& baseline, double fallbackBpm)
{
    // 不变的 BPM 已在锁内冻结。被替换红线只从本批完整的后态追加。
    // 本轮只需要 redline 的起值、位置和时长，格式元数据不影响拍积分。
    // 改动属于普通点、秒域曲线、拍域曲线中的哪一类，以合并后的组件判定。
    if ( baseline.m_dependents.empty() &&
         !std::ranges::any_of(plan.m_changes, [](const Change& change) {
             return change.m_timing && change.m_timing->m_after &&
                    hasBeatCurve(*change.m_timing->m_after);
         }) )
        return std::nullopt;
    for ( const auto& change : plan.m_changes )
        if ( change.m_timing && change.m_timing->m_after &&
             change.m_timing->m_effect == TimingEffect::BPM )
            baseline.m_redLines.push_back(redLine(*change.m_timing->m_after));
    for ( std::size_t index = 0; index < plan.m_changes.size(); ++index ) {
        auto& change = plan.m_changes[index];
        if ( !change.m_timing || !change.m_timing->m_after ) continue;
        auto& point = *change.m_timing->m_after;
        if ( !hasBeatCurve(point) ) continue;
        // 绑定会先校验整段拍数和分拍预算。显式新公式只有在最终定义域确定后才编译，
        // 避免将预览基线的计算结果混进本次提交。
        if ( !bindTimingInterpolationBeatAxis(*point.m_interpolation,
                                              point.m_timestamp,
                                              baseline.m_redLines,
                                              fallbackBpm) )
            return Json{
                { "error",
                  "Cannot bind interpolation to the resulting BPM timeline." },
                { "index", change.m_requestIndex }
            };
        if ( auto error = validateTimingCurve(
                 point, operations[index], change.m_timing->m_before);
             !error.empty() )
            return Json{ { "error", std::move(error) },
                         { "index", change.m_requestIndex } };
    }
    // 仅校验受 BPM 编辑影响的旧拍域。若新 BPM 使旧公式超出定义域或分拍超预算，
    // 预览直接指出依赖曲线，允许使用同一批调整或清除它。
    for ( auto& entry : baseline.m_dependents ) {
        // 依赖项只受到轴变化，源函数、曲线形状和起始位置均维持旧状态。
        // 以副本绑定，即使后续另一条曲线失败，已准备的前几个项也没有写入会话。
        auto point = *entry.before;
        if ( !bindTimingInterpolationBeatAxis(*point.m_interpolation,
                                              point.m_timestamp,
                                              baseline.m_redLines,
                                              fallbackBpm) ||
             !isValidTimingInterpolation(
                 *point.m_interpolation, point.m_effect, point.m_value) )
            return Json{ { "error",
                           "The resulting BPM timeline invalidates an existing "
                           "beat interpolation." },
                         { "timingId",
                           Editor::chartTimingId(
                               plan.m_generation,
                               entt::to_integral(entry.entity)) } };
        // 派生字段无变化时不产生日志或历史项；播放缓存会沿用脏标记重新构建积分映射。
        // 比较独立的序列化语义，不用新建立的积分缓存地址判断是否发生编辑。
        // 有变化时保留完整旧组件，回退时不能按已经修改的 BPM 反推旧拍长。
        if ( point.m_interpolation != entry.before->m_interpolation ) {
            entry.after = std::move(point);
            plan.m_reboundCurves.push_back(std::move(entry));
        }
    }
    return std::nullopt;
}

/// @brief 只比较时间线的业务状态，排除运行时重建的曲线缓存地址。
/// @param current 从已核对会话及实体版本的注册表读出的当前值。
/// @param before 预览冻结的完整前态。
/// @return 两者描述同一可恢复事件时为真，冲突时不会构造实际动作。
bool matchesTiming(const TimelineComponent& current,
                   const TimelineComponent& before)
{
    // 前态包含完整来源字段，复核失败时不能以旧元数据覆盖新的会话内容。
    return current.m_effect == before.m_effect &&
           current.m_timestamp == before.m_timestamp &&
           current.m_value == before.m_value &&
           current.m_interpolation == before.m_interpolation &&
           current.m_metadata.timing_properties ==
               before.m_metadata.timing_properties;
}

/// @brief 前后态复用时间线读接口的字段，删除或新建缺失的一侧返回 null。
/// @param timing 预览已验证或捕获的事件值，序列化时不再访问会话。
/// @note 预览的身份放在外层操作上，不在前后态各复制一次同一 ID。
Json timingJson(const std::optional<TimelineComponent>& timing)
{
    if ( !timing ) return nullptr;
    return Editor::chartTimingPointJson(
        Editor::makeChartTimingPoint(timing->m_timestamp,
                                     timing->m_value,
                                     timing->m_effect,
                                     timing->m_metadata,
                                     timing->m_interpolation));
}

/// @brief 在同一红线投影中换算两端，冻结写入时的实际秒数。
/// @param op 已通过结构校验的创建或更新操作。
/// @param before 已有物件的几何；创建无前态。
/// @param lanes 预览针对该物件使用的轨道域。
/// @param rows 由该基线上的红线计算的拍段投影。
/// @param fallbackBpm 无有效红线时的源谱面首选 BPM。
/// @return 更新后完整几何，坐标无解、越轨或长条反向时为空。
/// @note 秒和拍位允许混用于不同端点，提交时仍复核预览所使用的修订。
std::optional<Geometry> makeAfter(
    const Operation& op, const std::optional<Geometry>& before, NoteLanes lanes,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm)
{
    // 本函数的解析闭包仅借用已冻结红线，解析所有尾点不必重新获得会话锁。
    const auto resolve = [&](const Position& position) {
        return resolveEditPosition(position, rows, fallbackBpm);
    };
    // 更新以真实旧值为起点，避免遗漏字段时意外将音符移到第零轨或零秒。
    // Hold 的尾点由确定后的起点换算，因而可以在一次操作内同时改动两端。
    auto after = before.value_or(Geometry{});
    if ( op.m_lane ) after.m_lane = *op.m_lane;
    if ( op.m_start ) {
        const auto start = resolve(*op.m_start);
        if ( !start ) return std::nullopt;
        after.m_time = *start;
    }
    // 尾点输入先换算为源谱面秒数，再用起点计算持续时间。
    // 只修改轨道或起点时沿用持续时间，能表达整体移动而无需重新采样尾点。
    if ( !lanes.contains(after.m_lane) || !validSeconds(after.m_time) )
        return std::nullopt;
    if ( op.m_type == NoteType::FLICK ) {
        // 协议使用绝对尾轨以便预览；组件仍保存相对于本次起轨的方向和跨轨距离。
        // 请求只移动根时，保留旧轨差并重新核对实际终轨。
        // 尾轨先检查所属域，再相减得到一定可表示的相对位移。
        if ( op.m_endLane ) {
            if ( !lanes.contains(*op.m_endLane) ) return std::nullopt;
            after.m_trackDelta = *op.m_endLane - after.m_lane;
        }
        if ( !validFlick(after.m_lane, after.m_trackDelta, lanes) )
            return std::nullopt;
    }
    if ( op.m_type == NoteType::POLYLINE &&
         !makePolylinePath(after,
                           before ? &*before : nullptr,
                           op.m_segments,
                           lanes,
                           resolve) )
        return std::nullopt;
    if ( op.m_end ) {
        const auto end = resolve(*op.m_end);
        if ( !end ) return std::nullopt;
        after.m_duration = *end - after.m_time;
    }
    // 移动 Hold 的起点而不指定终点时保留长度；调整后必须仍有独立可表示的尾点。
    if ( op.m_type == NoteType::HOLD &&
         (!validSeconds(after.m_time + after.m_duration) ||
          after.m_time + after.m_duration <= after.m_time) )
        return std::nullopt;
    return after;
}

/// @brief 在冻结的 BPM 时间线上寻找距源秒最近的分拍或下一条红线。
/// @param time 已有物件的时间，单位为源谱面秒。
/// @param divisions 每拍的步数，解析层已验证。
/// @param rows 按时间排序的有效红线及其节奏区间。
/// @param fallbackBpm 没有红线时以零秒和首选 BPM 形成网格。
/// @return 最近的可放置时间；无有限分拍坐标时为空。
/// @details 实际秒距离决定吸附结果；加速和减速曲线内不能只舍入拍数。
/// 给定一个非负时间，曲线拍数严格单调，向下和向上分拍足以包围该时间。
/// 邻接的旧段不会更近：当前红线本身已经有一个不晚于输入的网格端点。
/// @warning 仅显式预览调用，二分查找红线及曲线反解均在会话锁外。
/// 距离相同取早的点。切换红线会定义新网格，作为旧区间的末端候选。
std::optional<double> quantizedTime(
    double time, int divisions,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm)
{
    if ( !validSeconds(time) ) return std::nullopt;
    const auto next = std::upper_bound(
        rows.begin(), rows.end(), time, [](double seconds, const auto& row) {
            return seconds < row.m_point.m_time;
        });
    // 空谱的节奏原点是零，和 chart_resolve_beat 的回退规则一致。
    TimelineComponent bpm{ 0.0, TimingEffect::BPM, fallbackBpm };
    if ( !rows.empty() ) {
        // 首红线前延用其节奏；同刻红线取最后一条，与拍位定位一致。
        const auto& point =
            (next == rows.begin() ? rows.front() : *std::prev(next)).m_point;
        bpm.m_timestamp     = point.m_time;
        bpm.m_value         = point.m_value;
        bpm.m_interpolation = point.m_interpolation;
    }
    // 先积分得到连续拍数，再反解两个相邻格。直接用标称 BPM 会丢失连续曲线。
    const double steps = timelineBeatsAt(bpm, time, fallbackBpm) * divisions;
    // 累计拍数的乘积可能在极端输入下超出有限范围；这时无法比较分拍。
    if ( !std::isfinite(steps) ) return std::nullopt;
    // 旧节奏的候选不能超过新节奏的第一拍，最后一个红线段只有谱面秒范围限制。
    const double limit =
        next == rows.end() ? MAX_SECONDS : next->m_point.m_time;
    // 下一红线即使截断旧拍，也可以参与选择；更远的未来网格不必枚举。
    // 若原位置位于下一红线前的截断拍，仍可选择该红线本身。
    const std::array candidates{
        timelineTimeAtBeat(bpm, std::floor(steps) / divisions, fallbackBpm),
        timelineTimeAtBeat(bpm, std::ceil(steps) / divisions, fallbackBpm),
        next == rows.end() ? std::numeric_limits<double>::infinity() : limit
    };
    std::optional<double> best;
    for ( double candidate : candidates ) {
        // 不跨入下一条红线之后的旧网格，也不把负时间夹成虚假的零秒网格。
        if ( !validSeconds(candidate) || candidate > limit ) continue;
        // 相同距离采用较早候选，保证同一基线在重试时结果可预测。
        if ( !best || std::abs(candidate - time) < std::abs(*best - time) ||
             (std::abs(candidate - time) == std::abs(*best - time) &&
              candidate < *best) )
            best = candidate;
    }
    // 曲线反解的浮点误差不能让已吸附的端点不断生成新历史。
    // 只保留足够接近同一格的输入秒，不能将其它无效候选回退为原时刻。
    if ( best && std::abs(*best - time) < 1e-9 ) return time;
    return best;
}

/// @brief 对一项根物件求值。折线路径只改变坐标，段次序保持不变。
/// @param change 包含已复核源类型和几何的计划条目。
/// @param transform 同组共享的偏移、镜像规则或量化精度。
/// @param lanes 当前完整玩家轨数量，镜像以玩家区中线为轴。
/// @param rows 冻结的节奏时间线，供量化使用。
/// @param fallbackBpm 无有效红线时的首选 BPM。
/// @return 可提交的完整几何，越界或坍缩则返回空。
/// @pre 已从 ECS 读取源且标明类型，路径按原段次序排列。
/// @note 复制不携带旧段身份。几何冻结后，子段的回填仍能按原下标找属性。
/// 横向变换使用整个玩家轨宽度，避免旧选区大小或侧面 BGM 轨影响计算。
std::optional<Geometry> transformGeometry(
    const Change& change, const Transform& transform, int lanes,
    const std::vector<Editor::ChartTimelineRow>& rows, double fallbackBpm)
{
    // 变换保留旧几何用于一致性复核；不能通过移动操作悄悄修复整个坏折线。
    const auto& source = *change.m_before;
    auto        after  = source;
    if ( change.m_type == NoteType::POLYLINE &&
         !validPolyline(source, { 0, lanes }) )
        return std::nullopt;
    if ( transform.m_kind == TransformKind::Quantize ) {
        const auto snap = [&](double time) {
            return quantizedTime(
                time, transform.m_divisions, rows, fallbackBpm);
        };
        // 根起点也是第一段起点。只计算一次，避免两次曲线反解导致细小缝隙。
        const auto start = snap(source.m_time);
        if ( !start ) return std::nullopt;
        after.m_time = *start;
        if ( change.m_type == NoteType::HOLD ) {
            // 分开吸附首尾，保留跨红线的长条。两个端点落同格会破坏类型约束。
            const auto end = snap(source.m_time + source.m_duration);
            if ( !end || *end <= *start ) return std::nullopt;
            after.m_duration = *end - *start;
        }
        // 每个共享端点只求一次。滑段不占时间，后续纵段沿用该时刻，
        // 确保折线即便跨 BPM 或拍内重置仍保持连续且不交换段次序。
        double cursor = *start;
        for ( auto& segment : after.m_segments ) {
            // 读取改写前的真实尾点再吸附，不能用已经对齐的起点叠旧时长。
            if ( segment.m_type == NoteType::HOLD ) {
                const auto end = snap(segment.m_time + segment.m_duration);
                if ( !end || *end <= cursor ) return std::nullopt;
                segment.m_duration = *end - cursor;
            }
            segment.m_time = cursor;
            // 下段使用可表示的实际秒位置，而非独立计算相同理论端点。
            if ( segment.m_type == NoteType::HOLD )
                cursor += segment.m_duration;
        }
    } else {
        // 镜像对根和段施加同一中轴，纯时间偏移则不会改变任何 Flick 方向。
        const bool mirror = transform.m_kind == TransformKind::Mirror;
        // 先以宽整数计算首尾轨，不能因无符号输入或坏存档轨差回绕到有效轨。
        // 镜像和轨偏移皆用同一映射处理首尾，避免向左 Flick 的方向被绝对值抹去。
        const auto mapLane = [&](std::int64_t lane) {
            return mirror ? static_cast<std::int64_t>(lanes) - 1 - lane
                          : lane + transform.m_lanes;
        };
        const auto map = [&](double& time, int& lane, int& delta, bool flick) {
            const auto head = mapLane(lane);
            const auto tail = mapLane(static_cast<std::int64_t>(lane) + delta);
            if ( head < 0 || head >= lanes ||
                 (flick && (tail < 0 || tail >= lanes || tail == head)) )
                return false;
            // 只在起轨和必要的终轨都可写时窄化，镜像自动翻转 Flick 方向。
            lane = static_cast<int>(head);
            if ( flick ) delta = static_cast<int>(tail - head);
            // 所有段使用同一秒偏移，不根据鼠标吸附或当前播放位置再换算。
            time += transform.m_seconds;
            return validSeconds(time);
        };
        if ( !map(after.m_time,
                  after.m_lane,
                  after.m_trackDelta,
                  change.m_type == NoteType::FLICK) )
            return std::nullopt;
        for ( auto& segment : after.m_segments ) {
            if ( !map(segment.m_time,
                      segment.m_lane,
                      segment.m_trackDelta,
                      segment.m_type == NoteType::FLICK) )
                return std::nullopt;
            // 新段尚未分配身份，预览不能把旧段 ID 当作复制结果。
            if ( change.m_copy ) segment.m_id.clear();
        }
    }
    // 几何在一次预览内通过全形约束，随后原子提交只执行验证过的值。
    if ( after.m_lane < 0 || after.m_lane >= lanes ||
         (change.m_type == NoteType::HOLD &&
          (!validSeconds(after.m_time + after.m_duration) ||
           after.m_time + after.m_duration <= after.m_time)) ||
         (change.m_type == NoteType::FLICK &&
          !validFlick(after.m_lane, after.m_trackDelta, { 0, lanes })) ||
         (change.m_type == NoteType::POLYLINE &&
          !validPolyline(after, { 0, lanes })) )
        return std::nullopt;
    return after;
}

/// @brief 把冻结几何编码为预览差异；null 表示这一侧不存在对象。
/// @param geometry 已冻结的前态或后态。
/// @return 固定字段的几何对象；输出中的 null 和省略字段语义不同。
/// @note 起点和时长均为秒，返回值无需了解谱面导出格式。
Json geometryJson(const std::optional<Geometry>& geometry)
{
    if ( !geometry ) return nullptr;
    Json data{ { "timeSeconds", geometry->m_time },
               { "durationSeconds", geometry->m_duration },
               { "lane", geometry->m_lane } };
    // 轨差是内部表示。客户端从实际头尾轨构造下一次改动，
    // 即使向左滑动，也无需自行解析带符号的位移语义。
    // 没有轨差的既有 Hold/Note 保留原响应形状。
    if ( geometry->m_trackDelta != 0 )
        data["endLane"] = static_cast<std::int64_t>(geometry->m_lane) +
                          geometry->m_trackDelta;
    if ( !geometry->m_segments.empty() ) {
        // 折线按几何自身顺序编码，预览中的相同时间节点也无需外部排序。
        auto segments = Json::array();
        for ( const auto& segment : geometry->m_segments ) {
            // 预览中新段尚无 ID。已有段仍显示 ID，便于和 query 的前态交叉比对。
            Json item{ { "timeSeconds", segment.m_time },
                       { "lane", segment.m_lane } };
            // 输出起点用于比对旧谱中的接缝；更新的输入只需尾点。
            if ( segment.m_type == NoteType::HOLD ) {
                item["type"]       = "hold";
                item["endSeconds"] = segment.m_time + segment.m_duration;
            } else if ( segment.m_type == NoteType::FLICK ) {
                item["type"]    = "flick";
                item["endLane"] = static_cast<std::int64_t>(segment.m_lane) +
                                  segment.m_trackDelta;
            } else {
                item["type"] = "note";
            }
            if ( !segment.m_id.empty() ) item["segmentId"] = segment.m_id;
            segments.push_back(std::move(item));
        }
        data["segments"] = std::move(segments);
    }
    return data;
}

/// @brief 对同一根输出完整的目标属性列表，根和子段不混用身份字段。
/// @param change 保存冻结的段身份和该根的补丁差异。
/// @param before 为真时取修改前属性，否则取以实际存储精度计算的后态。
/// @details 前后两侧使用相同的顺序，显式 null 代表没有采样绑定。
/// 组下标与 objectId 在外层，数组中的 segmentId 只用于标记对应的子段。
Json propertiesJson(const Change& change, bool before)
{
    auto rows = Json::array();
    for ( const auto& target : change.m_properties ) {
        const auto& properties = before ? target.m_before : target.m_after;
        // 省略只在请求中表达继承，响应始终给出实际属性值。
        const auto& sample = properties.m_sampleBinding;
        Json row{ { "annotation", properties.m_annotation },
                  { "sampleBinding",
                    sample ? Json{ { "resourceId", sample->m_audioResourceId },
                                   { "volume", sample->m_volume } }
                           : Json{} } };
        if ( target.m_segment )
            row["segmentId"] =
                change.m_before->m_segments[*target.m_segment].m_id;
        rows.push_back(std::move(row));
    }
    return rows;
}

/// @brief 将采样前后态的引用一次性解析为公开资源 ID。
/// @param plan 已冻结的采样创建、修改和删除。
/// @param preview 同代工程资源快照以及旧相对引用的解析基准。
/// @return 原引用到登记 ID 的映射，丢失或无绑定的引用不进入映射。
/// @details 与 chart_settings 使用相同解析器，避免回包泄露未登记的旧绝对路径。
/// @warning 在释放会话锁后构建解析索引；视图由本次不可变工程快照和计划持有。
std::unordered_map<std::string_view, std::string_view> samplePreviewIds(
    const EditPlan& plan, const SamplePreviewContext& preview)
{
    std::unordered_map<std::string_view, std::string_view> ids;
    if ( !plan.m_bgmTrackCount || !preview.m_project ||
         !preview.m_project->m_details )
        return ids;
    // 两侧最多各一条引用。只借用冻结组件字符串，项目解析器统一负责路径兼容。
    std::vector<std::string_view> references;
    for ( const auto& change : plan.m_changes ) {
        if ( !change.m_sample ) continue;
        // 各端参考同一项目目录。即使一侧引用失效，另一侧也可显示其真实资源。
        if ( change.m_sample->m_before )
            references.push_back(change.m_sample->m_before->m_audioResourceId);
        if ( change.m_sample->m_after )
            references.push_back(change.m_sample->m_after->m_audioResourceId);
    }
    const auto resolved =
        ProjectResourceService::resolveAudioResourceReferences(
            *preview.m_project->m_details, preview.m_chartPath, references);
    // 解析结果与输入逐项对应，返回的 ID 视图只在本次响应编码期间借用。
    for ( std::size_t i = 0; i < resolved.size(); ++i )
        if ( resolved[i] ) ids.emplace(references[i], resolved[i]->m_id);
    return ids;
}

/// @brief 编码单个采样的冻结值，对齐设置查询的相对轨道和增益。
/// @param sample 一侧完整值，新建前或删除后为空。
/// @param playerTracks 本批的玩家轨数，计算 BGM 相对轨时只减一次。
/// @param ids 旧引用与新引用共用的登记资源映射。
/// @note 无绑定或无法解析时 resourceId 为空；没有事件才返回整个 null。
/// 位置与起播时间均使用秒，偏移在编辑和回显中始终使用毫秒。
Json sampleJson(
    const std::optional<SampleComponent>& sample, int playerTracks,
    const std::unordered_map<std::string_view, std::string_view>& ids)
{
    if ( !sample ) return nullptr;
    // 未登记的原引用可能是旧的绝对路径，不作为替代值回显。
    // 客户端仍可根据同一事件 ID 进行换绑或删除。
    const auto id = ids.find(sample->m_audioResourceId);
    return { { "bgmTrack",
               sample->m_track - static_cast<std::uint32_t>(playerTracks) },
             { "timeSeconds", sample->m_timestamp },
             { "effectiveStartSeconds", sample->effectiveTime() },
             { "offsetMs", sample->m_offsetMs },
             { "resourceId", id == ids.end() ? Json{} : Json(id->second) },
             { "volume", sample->m_volume } };
}

/// @brief 可公开的谱面设置快照，保持与 chart_settings 的字段单位一致。
/// @param state 本批冻结的前态或最终后态。
/// @return 仅包含本操作管理的可公开设置；难度映射到原生版本名。
/// @note 不传入模型引用，编码可以在释放会话锁后执行。
Json settingsJson(const SettingsValues& state)
{
    return { { "title", state.m_title },
             { "titleUnicode", state.m_titleUnicode },
             { "author", state.m_author },
             { "difficulty", state.m_difficulty },
             { "playerLaneCount", state.m_player },
             { "bgmLaneCount", state.m_bgm },
             { "draftLaneCount", state.m_draft } };
}

/// @brief 编码本次请求指定的来源键，不泄露未修改的大型原始属性。
/// @param settings 提供可审阅的局部差异。
/// @param before 为真时序列化捕获的原值，否则使用计划后态。
/// @return 保留原名字和键的差异，可直接与提交请求对照。
/// @note null 表示该侧缺少此键，空字符串是实际存在的属性值。
Json formatFieldsJson(const SettingsChange& settings, bool before)
{
    auto result = Json::object();
    for ( const auto& source : settings.m_format ) {
        auto fields = Json::object();
        for ( const auto& field : source.m_fields ) {
            const auto& value   = before ? field.m_before : field.m_after;
            fields[field.m_key] = value ? Json(*value) : Json(nullptr);
        }
        result[std::string(source.m_name)] = std::move(fields);
    }
    return result;
}

/// @brief 针对拟提交的根几何列出所属区域最终无法容纳的轨道。
/// @details 与读取原物件的规则一致，Flick 终点和折线内嵌段均参与判断。
/// @param change 已经解析拍位、轨号和段结构的拟提交操作。
/// @param retained 同批最终保留的轨道域，可能比几何解析时的范围窄。
/// @return 不在保留区的列；删除与未提交几何的属性动作没有后态。
std::vector<std::int64_t> outsideNoteGeometry(const Change& change,
                                              NoteLanes     retained)
{
    std::vector<std::int64_t> lanes;
    if ( !change.m_after ) return lanes;
    const auto& root = *change.m_after;
    appendOutsideLanes(lanes,
                       change.m_type,
                       root.m_lane,
                       root.m_trackDelta,
                       retained.m_first,
                       retained.m_last);
    for ( const auto& part : root.m_segments )
        appendOutsideLanes(lanes,
                           part.m_type,
                           part.m_lane,
                           part.m_trackDelta,
                           retained.m_first,
                           retained.m_last);
    return lanes;
}

/// @brief 轨道预览只在本次响应中使用，不必在动作目录保留 JSON 副本。
/// @details 阻断状态适用于整批。即使其它操作均合法，也不会给出可提交的 ID。
/// 通过或阻断使用同一批次差异形状，客户端可调整原操作后用同一修订重新预览。
struct LayoutPreview {
    Json m_impacts = Json::array();  ///< 按对象报告的轨道受影响清单。
    bool m_blocked{};                ///< 尚有对象无法放进最终布局。
};

/// @brief 把轨道占用诊断编码成一条根物件记录。
/// @details 既有物件按域公开 ID；新建物件尚无身份，使用原操作下标定位。
/// @param preview 聚合整个设置批次的诊断和阻断状态。
/// @param impact 捕获自原谱面或从目标几何推导的占用。
/// @param disposition 区别需要处理、已移走或已删除。
/// @param operation 若与同批某项存在关联，记录该项外层请求下标。
void reportLaneImpact(LayoutPreview& preview, const LaneImpact& impact,
                      std::string_view disposition,
                      const Change*    operation = nullptr)
{
    const bool bgm   = impact.m_area == LaneArea::Bgm;
    const bool draft = impact.m_area == LaneArea::Draft;
    // 轨道以整数比较；展示不受对象原时间精度或吸附配置变化影响。
    // 一次折线跨轨可以让同一移除列同时成为前段终点和后段起点。
    auto lanes = impact.m_lanes;
    std::ranges::sort(lanes);
    lanes.erase(std::unique(lanes.begin(), lanes.end()), lanes.end());
    Json row{ { "area",
                bgm     ? "bgm"
                : draft ? "draft"
                        : "player" },
              { "type", impact.m_type },
              { "timeSeconds", impact.m_time },
              { "lanes", std::move(lanes) },
              { "disposition", disposition } };
    if ( !impact.m_id.empty() )
        row[bgm ? "sampleId" : draft ? "draftId" : "objectId"] = impact.m_id;
    // 单个阻断项也可用 index 回到原请求的修复操作或新增操作。
    if ( operation ) row["index"] = operation->m_requestIndex;
    preview.m_impacts.push_back(std::move(row));
    preview.m_blocked |= disposition == "blocked";
}

/// @brief 在所有物件后态确定之后完成缩轨决策与 BGM 迁移。
/// @details 老布局的占用可以由同批显式移走或删除。未处理的占用使整批无法提交。
/// 原本未占用待删除轨的物件也不能在同一批移到该区域，新物件同样检查最终轨道。
/// 对玩家宽度变化，保持每个存活采样的 BGM 相对轨，独立于播放时间和资源。
/// @warning 在会话锁外加工冻结的值；不接触注册表或修改选区。
/// @param plan 物件、采样、时间线和设置已经全部生成后态的计划。
/// @return 按轨道域分组的占用诊断，或遇到绝对轨转换失败的错误。
/// @pre 读取阶段已经保存原轨和设置基线。样本后态仍用旧玩家宽度编码。
/// @post 成功时迁移表只包含未被其它动作写入的样本句柄。
std::expected<LayoutPreview, const char*> completeSettingsPreview(
    EditPlan& plan)
{
    LayoutPreview preview;
    if ( !plan.m_settings ) return preview;
    auto&       settings = *plan.m_settings;
    const auto& before   = settings.m_before;
    const auto& after    = settings.m_after;
    // 同批至多一个原地写入；复制的来源和只改批注的操作都不能解决占用。
    std::unordered_map<std::string_view, const Change*> notes;
    std::unordered_map<std::string_view, const Change*> drafts;
    std::unordered_map<std::string_view, const Change*> samples;
    // 两个域各自取最终宽度。减少玩家轨或减少草稿轨都会保留原有的轨编号。
    const NoteLanes                  playerLanes{ 0, after.m_player };
    const NoteLanes                  draftLanes{ -after.m_draft, 0 };
    std::unordered_set<entt::entity> editedSamples;
    // 将真正执行的原地变更按领域关联，以便旧占用先于拟新增项被解释。
    for ( const auto& change : plan.m_changes ) {
        if ( change.m_unchanged ) continue;
        if ( change.m_sample && change.m_sample->m_before ) {
            samples.emplace(change.m_objectId, &change);
            // 更新和删除都拥有完整历史前态，不能再由 TrackCountAction 改写。
            editedSamples.insert(change.m_entity);
        } else if ( change.m_before && !change.m_copy &&
                    change.m_properties.empty() ) {
            (change.m_draft ? drafts : notes)
                .emplace(change.m_objectId, &change);
        }
    }
    // 端点检查不依赖真正的绝对迁移，避免在预览时提前改变应用后的编码。
    const auto bgmLane = [&](const SampleComponent& sample) {
        // 新采样及其编辑后态仍用旧宽度编码，直到建立历史条目才转换。
        return sample.m_track - static_cast<std::uint32_t>(before.m_player);
    };
    // ECS 枚举顺序不可公开为排序依据。按区域、时间、身份固定诊断顺序。
    std::ranges::sort(settings.m_impacts,
                      [](const LaneImpact& a, const LaneImpact& b) {
                          return std::tie(a.m_area, a.m_time, a.m_id) <
                                 std::tie(b.m_area, b.m_time, b.m_id);
                      });
    // 当前状态已经有记录的对象不会在检查最终后态时重复列出。
    // 原占用轨用来说明缩轨原因，修复后的轨号在对应物件差异中展示。
    std::unordered_set<const Change*> covered;
    for ( const auto& impact : settings.m_impacts ) {
        const Change* repair = nullptr;
        // 就算两个不同区域的旧谱面碰巧保存相同字符串 ID，也不能相互解除占用。
        const auto& byId  = impact.m_area == LaneArea::Bgm     ? samples
                            : impact.m_area == LaneArea::Draft ? drafts
                                                               : notes;
        const auto  found = byId.find(impact.m_id);
        if ( found != byId.end() ) repair = found->second;
        // 未提供替代操作时只报告阻断，不能为了缩轨自动删除或钳制物件。
        std::string_view disposition = "blocked";
        if ( repair ) {
            covered.insert(repair);
            // 已有关联操作时区分显式删除与保留对象的位移，撤销将恢复两者。
            // 只要有后态，就以保留区验证它。改单独音量或批注不能消除占用。
            // 草稿 Flick 与折线也须使全部横段尾轨回到保留区。
            if ( repair->m_sample ) {
                const auto& final = repair->m_sample->m_after;
                if ( !final )
                    disposition = "deleted";
                else if ( bgmLane(*final) <
                          static_cast<std::uint32_t>(after.m_bgm) )
                    disposition = "moved";
            } else if ( !repair->m_after ) {
                disposition = "deleted";
            } else if ( outsideNoteGeometry(
                            *repair, repair->m_draft ? draftLanes : playerLanes)
                            .empty() ) {
                disposition = "moved";
            }
        }
        // 诊断里的轨是移除前的列；具体移到哪一列由对应物件操作的 after 展示。
        reportLaneImpact(preview, impact, disposition, repair);
    }
    for ( const auto& change : plan.m_changes ) {
        if ( covered.contains(&change) || change.m_unchanged ) continue;
        // 覆盖原本不受影响却被同批移入待删除区的操作，包含新建和复制。
        // 已在旧占用里列出的操作只报告一次。此处补充本批新造成的越界。
        const bool shrinks = change.m_draft ? after.m_draft < before.m_draft
                                            : after.m_player < before.m_player;
        if ( shrinks && change.m_after ) {
            // 几何解析仍可使用较宽的旧布局，在此才应用所属域的最终范围。
            auto lanes = outsideNoteGeometry(
                change, change.m_draft ? draftLanes : playerLanes);
            if ( !lanes.empty() )
                reportLaneImpact(
                    preview,
                    { change.m_draft ? LaneArea::Draft : LaneArea::Player,
                      change.m_copy ? std::string{} : change.m_objectId,
                      chartObjectTypeName(change.m_type),
                      change.m_after->m_time,
                      std::move(lanes) },
                    "blocked",
                    &change);
        }
        // 显式设置 BGM 总数时，对同批全部采样采用该上界，禁用隐式扩轨。
        if ( settings.m_bgmExplicit && change.m_sample &&
             change.m_sample->m_after ) {
            // BGM 也使用最终边界，即使请求先放置再设置轨数，结果保持一致。
            const auto& final = *change.m_sample->m_after;
            const auto  lane  = bgmLane(final);
            if ( lane >= static_cast<std::uint32_t>(after.m_bgm) )
                reportLaneImpact(preview,
                                 { LaneArea::Bgm,
                                   change.m_objectId,
                                   "sample",
                                   final.m_timestamp,
                                   { lane } },
                                 "blocked",
                                 &change);
        }
    }
    // 显式采样动作负责处理自身前后态，原地迁移表只包含未被其它动作写入的句柄。
    // 没发生实质变化的采样不会进入样本动作，因此仍须保留在迁移清单中。
    // 借用句柄只在同一会话和修订有效，事务执行前还会复核真实绝对轨。
    std::erase_if(settings.m_sampleTracks, [&](const auto& track) {
        return editedSamples.contains(track.entity);
    });
    // 迁移结果基于捕获时的相对轨，历史往返不能从上一次迁移结果再次叠加。
    for ( auto& track : settings.m_sampleTracks ) {
        const auto oldCount = static_cast<std::uint32_t>(before.m_player);
        const auto lane =
            track.beforeTrack >= oldCount ? track.beforeTrack - oldCount : 0U;
        // 旧格式轨号可接近 uint32 上限，先用宽整数验证增长再写入动作快照。
        const auto newTrack = static_cast<std::uint64_t>(after.m_player) + lane;
        // 任何不可表示的旧采样都使整个设置补丁失效，不能只提交文本部分。
        if ( newTrack > std::numeric_limits<std::uint32_t>::max() )
            return std::unexpected(
                "New player track count would overflow an existing sample "
                "track.");
        track.afterTrack = static_cast<std::uint32_t>(newTrack);
    }
    return preview;
}

/// @brief 登记完成的预览，在容量内保留排队任务和可重连的近期结果。
/// @param plan 所有领域检查均完成的计划；函数设置它的公开 ID。
/// @return 目录有容量时发布计划；全部为 Pending 时显式拒绝本次预览。
/// @details ID 在锁内先分配后插入，其他连接不能看到半构造的计划。
bool rememberPlan(const std::shared_ptr<EditPlan>& plan)
{
    auto&                 catalog = plans();
    const std::lock_guard lock(catalog.m_mutex);
    if ( catalog.m_items.size() == MAX_PLANS ) {
        // 在途任务不可逐出，否则客户端失去已接受操作的追踪方式。
        const auto discard =
            std::ranges::find_if(catalog.m_items, [](const auto& candidate) {
                return candidate->m_state.load(std::memory_order_acquire) !=
                       EditState::Pending;
            });
        if ( discard == catalog.m_items.end() ) return false;
        catalog.m_items.erase(discard);
    }
    // 使用已有进程盐和单调计数器，旧连接在编辑器重启后不会误认新计划。
    plan->m_id = "edit-" + makeNoteCollaborationId();
    catalog.m_items.push_back(plan);
    return true;
}
/// @brief 用同一会话的旧批注索引和稳定物件锚点复核计划，避免提交悬空批注。
/// @param change 包含冻结的旧值或经解析的新建目标。
/// @param ctx 身份与修订已经过复核的目标会话。
/// @return 提交所依赖的前态仍匹配时为真。
/// @details 已有批注直接检查冻结索引，无须在提交时再扫描完整批注表。
/// @note 更新与删除不要求目标仍存在；新建才比较实际目标和时间。
bool matchesAnnotation(const AnnotationChange& change,
                       const SessionContext&   ctx)
{
    if ( change.m_before ) {
        const auto& list = ctx.currentBeatmap->m_annotations;
        // 仅相同编号不足以保护编辑者刚就地更新的正文、作者或回退位置。
        return *change.m_index < list.size() &&
               list[*change.m_index] == *change.m_before;
    }
    // 自由时间不引用可变化的物件。它的坐标由预览冻结，不论播放头停在哪里。
    const auto& after = *change.m_after;
    if ( after.m_targetKind == BeatmapAnnotationTargetKind::TIMESTAMP )
        return true;
    // 两种注册表各自分配句柄，使用冻结的目标域决定去哪个注册表复核。
    if ( after.m_targetKind == BeatmapAnnotationTargetKind::AUDIO_SAMPLE ) {
        const auto* sample =
            ctx.sampleRegistry.try_get<const SampleComponent>(change.m_anchor);
        return sample && sample->m_collaborationId == after.m_targetId &&
               sample->m_track >= static_cast<std::uint32_t>(ctx.trackCount) &&
               sample->effectiveTime() * 1000.0 == change.m_anchorMs;
    }
    const auto* note =
        ctx.noteRegistry.try_get<const NoteComponent>(change.m_anchor);
    return note &&
           playerAnnotationAnchor(
               *note,
               change.m_rootId,
               change.m_subNote ? std::string_view(after.m_targetId)
                                : std::string_view{}) == change.m_anchorMs;
}

}  // namespace

/// @brief 队列生命周期独立于连接；命令因关闭或权限被丢弃时结束回执。
/// @details 瞬态命令只能由逻辑线程消费一次。任务被会话权限门直接拒绝、
/// 清理命令队列或关闭谱面时，最终析构路径把同一回执从 pending 变为失败。
/// 已经完成应用的任务销毁时保持成功或冲突，查询不依赖命令对象仍存活。
struct ChartEditJob {
    /// @brief 编辑执行期间保活差异和回执。
    std::shared_ptr<EditPlan> m_plan;
    /// @brief 最后一个命令引用结束后，Pending 只能表示没有消费。
    /// @warning 仅显式命令消费或队列回收时检查原子状态；不访问目录锁或文件。
    /// @note 最后一个命令所有者释放后才运行，不会与仍在执行的命令争写结果。
    ~ChartEditJob()
    {
        if ( m_plan->m_state.load(std::memory_order_acquire) ==
             EditState::Pending )
            m_plan->finish(EditState::Failed,
                           "The target session closed or rejected this edit.");
    }
};

/// @brief 求最终的新批注锚点，保证它指向提交后仍存在的正式物件。
/// @param plan 正式物件和自动采样的前后态均已求值。
/// @param change 本批单条批注差异，成功时填充毫秒锚点。
/// @param op 该差异对应的原始操作。
/// @param rows 预览捕获的节拍；同批改 BPM 不改变请求坐标的解析基线。
/// @param fallbackBpm 无可用红线时用于解析拍位的谱面速度。
/// @return 为空表示可发布；否则给出整批不成立的原因。
/// @warning 在会话锁外只使用冻结数据，不访问注册表。
/// @details 时间批注沿用本次冻结的节拍。物件批注读取同批的最终几何；
/// 若其目标被删除或折线不再保有指定段，拒绝计划，不创建孤立引用。
/// 已有批注只允许编辑正文或删除，不随目标移动而改写保存的回退时间。
const char* prepareAnnotation(EditPlan& plan, Change& change,
                              const Operation&                             op,
                              const std::vector<Editor::ChartTimelineRow>& rows,
                              double fallbackBpm)
{
    auto& annotation = *change.m_annotation;
    // 原有批注可能使用不同于对象当前位置的退化锚点，更新只动正文。
    // 新建、删除分别只有一侧快照，只有正文不变的更新能得到相等的值。
    change.m_unchanged = annotation.m_before == annotation.m_after;
    if ( annotation.m_before ) return nullptr;

    auto& after = *annotation.m_after;
    if ( op.m_start ) {
        const auto seconds =
            resolveEditPosition(*op.m_start, rows, fallbackBpm);
        if ( !seconds || !validSeconds(*seconds) )
            return "Annotation beat position is outside the chart time range.";
        after.m_timestamp = *seconds * 1000.0;
    } else {
        after.m_timestamp = annotation.m_anchorMs;
        const bool sample =
            after.m_targetKind == BeatmapAnnotationTargetKind::AUDIO_SAMPLE;
        const auto edited =
            std::ranges::find_if(plan.m_changes, [&](const auto& target) {
                if ( target.m_entity != annotation.m_anchor ) return false;
                // 复制不改变来源；属性补丁不改变锚点。独立注册表的句柄可以同值。
                return sample ? target.m_sample && target.m_sample->m_before
                              : target.m_before && !target.m_copy &&
                                    target.m_properties.empty();
            });
        // 默认沿用捕获时的锚点；本批触及目标时才从真正写入的后态取值。
        if ( edited != plan.m_changes.end() ) {
            if ( sample ) {
                // 如果样本将消失，原起播时间不能用来保留一条新悬空引用。
                if ( !edited->m_sample->m_after )
                    return "The batch deletes a new annotation's sample "
                           "target.";
                after.m_timestamp =
                    edited->m_sample->m_after->effectiveTime() * 1000.0;
            } else {
                if ( !edited->m_after )
                    return "The batch deletes a new annotation's player "
                           "target.";
                if ( !annotation.m_subNote ) {
                    after.m_timestamp = edited->m_after->m_time * 1000.0;
                } else {
                    // 替换路径可重排子段。即使原下标仍存在，也要用持久化 ID
                    // 确认它是原目标，并取该段的最新时间。
                    const auto& segments = edited->m_after->m_segments;
                    const auto  segment =
                        std::ranges::find(segments,
                                          after.m_targetId,
                                          &Editor::ChartSegment::m_id);
                    if ( segment == segments.end() )
                        return "The batch removes a new annotation's segment "
                               "target.";
                    after.m_timestamp = segment->m_time * 1000.0;
                }
            }
        }
    }
    // 已有自动采样的提前偏移可使有效起点为负；其回退锚点只要求有限。
    // 乘以 1000 后也要复核：有限的输入秒数可能溢出原生毫秒范围。
    return std::isfinite(after.m_timestamp) ? nullptr
                                            : "Invalid annotation time.";
}

/// @brief 以原始请求的下标排列公开差异或回执。
/// @details BPM 保速成员须等其它操作完成求值才展开，故可以晚于请求尾项加入。
/// 仅排序输出，计划内部索引还用于批注、设置和新实体身份，不能在这里重排。
/// @param rows 包含数值 index 的回包数组，行由本服务构造。
/// @note 稳定排序让同一请求的多个成员仍保持原生模板顺序或补偿生成次序。
static void orderEditRows(Json& rows)
{
    std::stable_sort(
        rows.begin(), rows.end(), [](const Json& left, const Json& right) {
            return left["index"] < right["index"];
        });
}

/// @brief 预览一组变更并分配幂等计划标识；不分配实体及历史项。
/// @param args 必填显式会话、修订及一个非空操作数组。
/// @return 冻结后的 before/after 和可提交 ID，拒绝时带明确错误。
/// @details 先解析所有请求，再捕获同次会话内的已有对象和必要红线；
/// 最后一段在会话锁外冻结坐标并序列化差异。中间阶段不更新谱面。
/// @note 有效预览仍可能被后续编辑或重载做废，提交时重新复核。
/// @warning 只供低频工具请求调用，任何阶段都不等待逻辑线程完成一帧。
Json previewChartEdit(const Json& args)
{
    // 统一校验外层协议形状，避免能被 JSON 转换但无法与历史修订比较的数字。
    // 即使没有可读取的目标谱面，也先拒绝空批次或超出执行预算的请求。
    const auto chartId    = text(args, "chartId");
    const auto generation = text(args, "generation");
    const auto revision   = args.find("baseRevision");
    const auto operations = args.find("operations");
    if ( args.size() != 4 || chartId.empty() || generation.empty() ||
         revision == args.end() || !revision->is_number_integer() ||
         (!revision->is_number_unsigned() &&
          revision->get<std::int64_t>() < 0) ||
         operations == args.end() || !operations->is_array() ||
         operations->empty() || operations->size() > MAX_OPERATIONS )
        return fail(
            "Provide chartId, generation, baseRevision and 1 to 128 "
            "operations.");

    auto plan          = std::make_shared<EditPlan>();
    plan->m_chartId    = chartId;
    plan->m_generation = generation;
    plan->m_revision   = revision->get<std::uint64_t>();
    std::vector<Operation> parsed;
    parsed.reserve(operations->size());
    // 展开时以索引关联组和成员，数组扩容不影响成员寻址。
    std::vector<TemplateApplication> templateGroups;
    // 保速操作要等旧红绿线与范围冻结后才知道实际写入项数。
    // 生成点和普通操作共享展开上限；外层区间请求仍占原始请求数组中的一项。
    std::optional<BpmCompensation> compensation;
    std::size_t                    expanded = 0;
    // 第一轮只验证和展开协议形状。效果及音符等普通操作占用一个展开槽。
    // 属性的实际目标数可能多于合并后的根数，按子段和根各自计入展开预算。
    for ( std::size_t index = 0; index < operations->size(); ++index ) {
        const auto& value = (*operations)[index];
        const auto  name  = text(value, "op");
        if ( name == "objects.set_properties" ) {
            if ( const auto* error =
                     parseProperties(value, index, expanded, parsed, *plan) )
                return { { "error", error }, { "index", index } };
        } else if ( name == "bpm.set_with_scroll_compensation" ) {
            if ( compensation )
                return { { "error",
                           "Use one BPM compensation range per batch." },
                         { "index", index } };
            // 区间内的生效事件数取决于谱面，不能在字段验证阶段预先分配写入条目。
            auto requested = parseBpmCompensation(value, index);
            if ( !requested )
                return { { "error", requested.error() }, { "index", index } };
            compensation = *requested;
        } else if ( name == "timing.apply_template" ) {
            auto group = parseTemplateApplication(
                value, index, MAX_OPERATIONS - expanded);
            if ( !group )
                return { { "error", std::move(group.error()) },
                         { "index", index } };
            const auto& points = group->m_definition.m_points;
            // 每个原生点进入普通时间线动作，独立分配 ID 并一起写入历史。
            // 先登记事件类型，基线捕获才能在模板新增红线时发现原有拍域依赖项。
            for ( std::size_t point = 0; point < points.size(); ++point ) {
                const auto& line = points[point].m_timing;
                auto&       op   = parsed.emplace_back();
                op.m_name        = name;
                // 组内成员回显同一个调用方关联值，具体点另用原生下标区分。
                op.m_ref          = text(value, "ref");
                op.m_timingEffect = line.m_timingEffect;
                // 此处只记拍轴需求，不复制含缓存的曲线；最终组件在锁外构造。
                op.m_templateMember.emplace(
                    templateGroups.size(),
                    point,
                    line.m_interpolation && line.m_interpolation->m_variable ==
                                                TimingVariable::Beat);
                op.m_requestIndex = index;
            }
            // 先扣除展开名额，再继续解析同批输入。
            // 后续操作无法通过共用 ref 把独立写入合并成一个名额。
            expanded += points.size();
            templateGroups.push_back(std::move(*group));
        } else if ( const auto kind = transformKind(name) ) {
            const auto previousSize = parsed.size();
            if ( const auto* error = parseTransform(
                     value, *kind, index, MAX_OPERATIONS - expanded, parsed) )
                return { { "error", error }, { "index", index } };
            expanded += parsed.size() - previousSize;
        } else {
            if ( expanded == MAX_OPERATIONS )
                return { { "error", "Batch exceeds 128 expanded operations." },
                         { "index", index } };
            auto op = parseOperation(value);
            if ( !op ) return { { "error", op.error() }, { "index", index } };
            op->m_requestIndex = index;
            parsed.push_back(std::move(*op));
            ++expanded;
        }
    }
    if ( compensation ) {
        // 保速目标以提交前的速度为准。其它红绿线操作会改写同一持续状态，
        // 包括范围前的事件；在组合出两个不同来源的最终速度前拒绝歧义。
        for ( const auto& op : parsed )
            if ( op.m_timingEffect == TimingEffect::BPM ||
                 op.m_timingEffect == TimingEffect::SCROLL )
                return { { "error",
                           "BPM compensation cannot be combined with other BPM "
                           "or SCROLL edits." },
                         { "index", op.m_requestIndex } };
    }
    plan->m_changes.reserve(parsed.size());
    // 来源和原地写入分开索引。允许边复制旧值边修改来源，
    // 同一个实体仍只能有一条原地动作，避免撤销依赖请求顺序。
    // 多个属性补丁在此之前已按父实体合并，所以一起修改折线的根和若干
    // 子段只登记一个写入者。复制可读取同一根的批次前状态。
    std::unordered_multimap<std::string_view, std::size_t> targets;
    std::unordered_set<std::string_view>                   writes;
    std::unordered_set<std::string_view>                   draftWrites;
    std::unordered_set<std::string_view>                   annotationWrites;
    bool needsTempo = compensation.has_value();
    // 第二轮冻结来源引用和写入规则，决定哪些操作需要读取基线红线。
    // 采样使用同一份节拍基线，但身份独立于时间线和玩家物件。
    for ( const auto& operation : parsed ) {
        const auto* op = &operation;
        const bool  copying =
            op->m_transform && op->m_transform->m_kind == TransformKind::Copy;
        // 复制始终从基线读取，即使待提交的另一个动作随后移动或删除该源。
        // 相同目标可以有多条批注，但一个已有批注只允许一个写入者。
        if ( op->m_annotation ) {
            if ( !op->m_objectId.empty() &&
                 !annotationWrites.insert(op->m_objectId).second )
                return { { "error",
                           "Each annotationId may be modified only once." },
                         { "index", op->m_requestIndex } };
        } else if ( !op->m_timingEffect && !op->m_sample &&
                    !op->m_objectId.empty() ) {
            // 同批禁止对同一物件重复写入，两个存储域可各自使用相同 ID。
            auto& domainWrites = op->m_draft ? draftWrites : writes;
            if ( !copying && !domainWrites.insert(op->m_objectId).second )
                return { { "error",
                           op->m_draft
                               ? "Each draftId may be modified only once."
                               : "Each objectId may be modified only once." },
                         { "index", op->m_requestIndex } };
            targets.emplace(op->m_objectId, plan->m_changes.size());
        }
        needsTempo |= op->m_transform &&
                      op->m_transform->m_kind == TransformKind::Quantize;
        // 模板既可能以拍位定位锚点和范围，也可能用拍数表示内部偏移。
        needsTempo |= op->m_templateMember.has_value();
        needsTempo |=
            (op->m_start &&
             std::holds_alternative<Editor::ChartBeatPosition>(*op->m_start)) ||
            (op->m_end &&
             std::holds_alternative<Editor::ChartBeatPosition>(*op->m_end));
        if ( op->m_segments ) {
            // 只提供秒数时跳过时间线复制。仅嵌套尾点使用拍位的请求也必须捕获红线，
            // 即使根起点本身是绝对秒。
            // 利用同一份实际红线解析嵌套 Hold；Flick 的端点只有轨道。
            for ( const auto& segment : *op->m_segments ) {
                const auto* endpoint =
                    std::get_if<Position>(&segment.m_endpoint);
                needsTempo |= endpoint &&
                              std::holds_alternative<Editor::ChartBeatPosition>(
                                  *endpoint);
            }
        }
        auto& change = plan->m_changes.emplace_back(
            Change{ .m_objectId     = std::string(op->m_objectId),
                    .m_ref          = std::string(op->m_ref),
                    .m_operation    = std::string(op->m_name),
                    .m_type         = op->m_type,
                    .m_draft        = op->m_draft,
                    .m_requestIndex = op->m_requestIndex,
                    .m_copy         = copying });
        if ( op->m_templateMember )
            change.m_templateIndex = op->m_templateMember->m_point;
        // 每批只有一个最终布局，避免两个设置操作对空轨和迁移顺序给出相反定义。
        if ( op->m_settings ) {
            if ( plan->m_settingsIndex )
                return { { "error",
                           "Only one chart.update is allowed in a batch." },
                         { "index", op->m_requestIndex } };
            plan->m_settingsIndex = plan->m_changes.size() - 1;
        }
        if ( op->m_timingEffect )
            change.m_timing.emplace(TimingChange{ *op->m_timingEffect });
        if ( op->m_annotation ) change.m_annotation.emplace();
        if ( op->m_sample ) {
            change.m_sample.emplace();
            // 只校验新写入的资源，删除和局部编辑允许处理缺失资源的旧事件。
            if ( !op->m_sample->m_resource.empty() )
                plan->m_requiredBgmAudio.emplace(op->m_sample->m_resource);
        }
    }
    std::vector<Editor::ChartTimingPoint> tempo;
    double                                fallbackBpm{};
    TimingBaseline                        timingBaseline;
    SamplePreviewContext                  samplePreview;
    if ( const auto* reason = captureBaseline(*plan,
                                              targets,
                                              parsed,
                                              needsTempo,
                                              compensation.has_value(),
                                              tempo,
                                              fallbackBpm,
                                              timingBaseline,
                                              samplePreview) )
        return fail(reason);
    // 共用只读查询的分段规则；两端经过相同的拍号变化与曲线处理。
    // 大量依赖同一模板红线的操作共享一次排序及投影。
    // 普通批次移交红线容器。模板还需要原始红线解释连续拍偏移，
    // 不能从查询结果的小节序号推回旧的拍积分。
    // 仅含模板时保留原始红线；投影本身会排序并消耗传入容器，
    // 其它批次继续转移容器所有权。
    const auto rows = Editor::projectChartTimeline(
        templateGroups.empty() ? std::move(tempo) : tempo,
        Editor::ChartTimelineKind::Bpm);
    // 原生放置处理模板特有的偏移及函数缩放。
    // 会话占用由后续整批检测，此处不需要读取任何活跃实体。
    auto templatePlacements =
        prepareTemplateApplications(templateGroups, tempo, rows, fallbackBpm);
    if ( !templatePlacements ) return std::move(templatePlacements.error());
    // 几何验证使用同一份捕获的红线，更新不读取下一帧刚发生的新 BPM。
    // 物件 diff 在锁外构造；客户端可能收到已经过时的合法预览，由提交复核。
    // 只校验受本批影响的范围。既有旧谱面的未触及冲突不会被顺带改写。
    auto&       placements   = timingBaseline.m_placements;
    std::size_t segmentCount = 0;
    // 布局预算按最终占用上界计算，多个事件可以同时落在同一条新轨。
    int bgmTracksAfter = plan->m_bgmTrackCount.value_or(0);
    // 扩轨可用于同批新对象；缩轨先解析旧布局里的操作，再验证最终占用。
    // 允许在原布局中定位随后要修复的对象，还允许向扩展后的合法新轨放置。
    const int planningPlayerTracks =
        plan->m_settings
            ? std::max(plan->m_trackCount, plan->m_settings->m_after.m_player)
            : plan->m_trackCount;
    // 草稿域也考虑本批显式扩轨。缩轨则保留旧范围供预览生成完整占用报告，
    // 待所有几何求值后才按新左边界判定，不依赖 chart.update 的输入下标。
    const int oldDraftTracks = plan->m_draft ? plan->m_draft->m_laneCount : 0;
    const int planningDraftTracks =
        plan->m_settings
            ? std::max(oldDraftTracks, plan->m_settings->m_after.m_draft)
            : oldDraftTracks;
    for ( std::size_t index = 0; index < parsed.size(); ++index ) {
        const auto& op     = parsed[index];
        auto&       change = plan->m_changes[index];
        // 设置前后态已在会话锁内冻结，没有待解析的几何或播放资源引用。
        if ( op.m_settings ) {
            // 仍保留无变化行以关联
            // ref，整个批次都没有实质变化时继续拒绝空历史。
            change.m_unchanged =
                plan->m_settings->m_before == plan->m_settings->m_after &&
                !hasFormatChanges(*plan->m_settings);
            continue;
        }
        // 批注的对象锚点在所有几何和采样后态就绪后求值。
        // 跳过音符几何分支，避免把仅含引用的批注误解为无坐标的音符创建。
        if ( change.m_annotation ) continue;
        if ( auto& sample = change.m_sample ) {
            // 删除已经有可恢复的前态，不需要验证音量、偏移或旧音效是否还可播。
            if ( op.m_delete ) continue;
            auto after = makeSampleAfter(op, *sample, *plan, rows, fallbackBpm);
            if ( !after )
                return { { "error", after.error() },
                         { "index", op.m_requestIndex } };
            // 局部重复写入可与有效操作混在一批，回执标记但不会制造历史。
            change.m_unchanged =
                sample->m_before && matchesSample(*sample->m_before, *after);
            if ( !change.m_unchanged ) {
                const auto required =
                    after->m_track -
                    static_cast<std::uint32_t>(plan->m_trackCount) + 1U;
                bgmTracksAfter =
                    std::max(bgmTracksAfter, static_cast<int>(required));
            }
            sample->m_after = std::move(*after);
            continue;
        }
        if ( auto& timing = change.m_timing ) {
            if ( !op.m_delete ) {
                // 模板成员已在共同锚点求值，普通点才应用局部字段补丁。
                // 统一候选范围表处理两类来源的交叉冲突。
                // 拍轴绑定在冲突检查之后。此处先用实际秒边界拒绝重叠，
                // 无效方案不会为整个最终 BPM 序列重新构造所有拍域曲线。
                if ( const auto& member = op.m_templateMember ) {
                    timing->m_after = std::move((
                        *templatePlacements)[member->m_group][member->m_point]);
                } else {
                    auto after =
                        makeTimingAfter(op, *timing, rows, fallbackBpm);
                    if ( !after )
                        return { { "error", std::move(after.error()) },
                                 { "index", op.m_requestIndex } };
                    timing->m_after = std::move(*after);
                }
                const auto placement = timelinePlacement(*timing->m_after);
                // placements 仅含不变的旧点和先前操作的新点。所有被移动或删除的
                // 旧区间都已排除，允许一次迁移相邻事件，也不会由 JSON
                // 顺序决定成败。
                if ( std::ranges::any_of(placements, [&](const auto& other) {
                         return timelineRangesConflict(placement, other);
                     }) ) {
                    Json error{
                        { "error",
                          "Timing overlaps another point or interpolation "
                          "of the same effect." },
                        { "index", op.m_requestIndex }
                    };
                    // 同一组可包含多个同类点，局部下标可指出实际冲突的成员。
                    if ( change.m_templateIndex )
                        error["templateIndex"] = *change.m_templateIndex;
                    return error;
                }
                placements.push_back(placement);
            }
            continue;
        }
        if ( op.m_transform ) {
            // 组内每个成员独立校验，但失败从未进入可提交计划。
            // 复制和移动的共同偏移都应用在这一个冻结基线上。
            change.m_after = transformGeometry(change,
                                               *op.m_transform,
                                               planningPlayerTracks,
                                               rows,
                                               fallbackBpm);
            if ( !change.m_after )
                return { { "error",
                           "Object transform is outside the chart or collapses "
                           "a hold segment." },
                         { "index", op.m_requestIndex } };
            // 几何变换不重排路径，应用时可以按段位置保留原属性和子实体关系。
            change.m_translatePolyline = change.m_type == NoteType::POLYLINE;
            // 已对齐或位于镜像轴的成员保留对应行；原位复制仍然是新建。
            change.m_unchanged =
                !change.m_copy && change.m_after == change.m_before;
        } else if ( op.m_properties.empty() && !op.m_delete ) {
            // 任何一项不满足领域几何，整批都不会登记成可提交计划。
            // 保存整体平移意图。平移和显式替换可能几何相同，却对无 ID 的
            // 旧段有不同含义：平移沿用属性，替换的无 ID 段由编辑器新建。
            change.m_translatePolyline = change.m_before &&
                                         op.m_type == NoteType::POLYLINE &&
                                         !op.m_segments;
            const NoteLanes lanes = op.m_draft
                                        ? NoteLanes{ -planningDraftTracks, 0 }
                                        : NoteLanes{ 0, planningPlayerTracks };
            change.m_after =
                makeAfter(op, change.m_before, lanes, rows, fallbackBpm);
            if ( !change.m_after || change.m_after == change.m_before )
                return { { "error",
                           "Invalid or unchanged geometry for the selected "
                           "track or beat." },
                         { "index", op.m_requestIndex } };
        }
        // 新旧路径都需进入历史，评估变更后的预算而非只限制输入数组长度。
        if ( change.m_before )
            segmentCount += change.m_before->m_segments.size();
        if ( change.m_after ) segmentCount += change.m_after->m_segments.size();
        // 属性动作保存前后两个根组件，虽然预览只冻结一份几何。
        // 子段数维持和几何动作相同的快照预算，长路径不能只按补丁数计费。
        if ( !change.m_properties.empty() && !change.m_unchanged )
            segmentCount += change.m_before->m_segments.size();
        if ( segmentCount > MAX_BATCH_SEGMENTS )
            return { { "error",
                       "Batch exceeds the 2048-segment geometry budget." },
                     { "index", op.m_requestIndex } };
    }
    for ( std::size_t index = 0; index < parsed.size(); ++index ) {
        auto& change = plan->m_changes[index];
        if ( !change.m_annotation ) continue;
        if ( const auto* error = prepareAnnotation(
                 *plan, change, parsed[index], rows, fallbackBpm) )
            return { { "error", error }, { "index", change.m_requestIndex } };
    }
    // BPM 只改变拍轴的后态；本批其它按拍定位的操作已经按前态冻结完毕。
    // 补偿失败时，前面已验证的音符和效果也仍只是内存候选，整个计划未发布。
    // 先展开补偿，再进行通用的拍域重绑和新旧值校验。
    if ( compensation )
        if ( const auto* error =
                 appendBpmCompensation(*compensation,
                                       timingBaseline,
                                       rows,
                                       fallbackBpm,
                                       MAX_OPERATIONS - expanded,
                                       *plan,
                                       parsed) )
            return { { "error", error },
                     { "index", compensation->m_requestIndex } };
    // 完全没有变更时不分配计划；部分已对齐成员可读回但不产生历史条目。
    // 若同批有时间线事件或复制动作，仍提交其正常变化。
    // 复制始终产生新对象，只有每项都是原地无变化时才拒绝整个计划。
    if ( std::ranges::all_of(plan->m_changes, &Change::m_unchanged) )
        return fail("No objects would change.");
    // 拍域派生值必须在最终红线就绪后检查；早做相等比较会误判轴迁移为无变化。
    if ( auto error = prepareTimingBeatCurves(
             *plan, parsed, timingBaseline, fallbackBpm) )
        return std::move(*error);
    // 先求得最终派生值，再复用提交比较器检测内容完全相同的显式修改。
    // 比较不依赖函数缓存地址，重编译相同源式也不会产生一条空撤销。
    for ( const auto& change : plan->m_changes ) {
        if ( change.m_timing && change.m_timing->m_before &&
             change.m_timing->m_after &&
             matchesTiming(*change.m_timing->m_after,
                           *change.m_timing->m_before) )
            return { { "error", "Unchanged timing update." },
                     { "index", change.m_requestIndex } };
    }

    // 红线、几何和采样已全部求值，可以确定本批最后实际占用的列。
    auto layout = completeSettingsPreview(*plan);
    // 算术错误和占用冲突都不会发布计划；只有占用冲突需要返回对象清单。
    if ( !layout ) return fail(layout.error());
    // 拍轴绑定可能更新派生段长，此时才编码真正进入提交动作的前后状态。
    // 值的单位由时间线协议确定，音符仍以原有前后态形状回显几何。
    // 生成差异不推进修订，也不预留实体槽位。
    // 只转换预览回包中的资源身份；应用和撤销使用未改写的完整组件值。
    const auto sampleIds = samplePreviewIds(*plan, samplePreview);
    auto       diff      = Json::array();
    for ( std::size_t index = 0; index < plan->m_changes.size(); ++index ) {
        const auto& change = plan->m_changes[index];
        const auto& timing = change.m_timing;
        // 复制的冻结前态只用于校验来源，目标实体的公开前态和普通创建一样为空。
        Json row{ { "index", change.m_requestIndex },
                  { "op", change.m_operation } };
        // 同一原始输入下的多条差异仍能分别与模板点及新增实体对应。
        if ( change.m_templateIndex )
            row["templateIndex"] = *change.m_templateIndex;
        // 作为同批一条差异返回，受影响清单统合三个轨道域。
        if ( index == plan->m_settingsIndex ) {
            row["before"] = settingsJson(plan->m_settings->m_before);
            row["after"]  = settingsJson(plan->m_settings->m_after);
            // 不涉及格式补丁的设置操作继续返回原来的文本与布局形状。
            if ( !plan->m_settings->m_format.empty() ) {
                row["before"]["formatMetadata"] =
                    formatFieldsJson(*plan->m_settings, true);
                row["after"]["formatMetadata"] =
                    formatFieldsJson(*plan->m_settings, false);
            }
            row["affectedObjects"] = std::move(layout->m_impacts);
        } else if ( !change.m_properties.empty() ) {
            // 只回显该组明确寻址的属性，几何继续供计划内部复核。
            row["before"] = propertiesJson(change, true);
            row["after"]  = propertiesJson(change, false);
        } else if ( timing ) {
            row["before"] = timingJson(timing->m_before);
            row["after"]  = timingJson(timing->m_after);
            // 新建差异与查询共用编码；在提交成功之前不存在可写的新批注 ID。
        } else if ( const auto& annotation = change.m_annotation ) {
            row["before"] = annotation->m_before
                                ? chartAnnotationJson(*annotation->m_before)
                                : Json(nullptr);
            row["after"]  = annotation->m_after
                                ? chartAnnotationJson(*annotation->m_after)
                                : Json(nullptr);
        } else if ( const auto& sample = change.m_sample ) {
            row["before"] =
                sampleJson(sample->m_before, plan->m_trackCount, sampleIds);
            row["after"] =
                sampleJson(sample->m_after, plan->m_trackCount, sampleIds);
        } else {
            row["before"] =
                change.m_copy ? Json{} : geometryJson(change.m_before);
            row["after"] = geometryJson(change.m_after);
        }
        // 已有身份可在预览回显。复制来源具备独立键，避免与尚未创建的目标混淆。
        const auto* idField = change.m_draft ? "draftId" : "objectId";
        if ( timing ) idField = "timingId";
        if ( change.m_sample ) idField = "sampleId";
        if ( change.m_annotation ) idField = "annotationId";
        if ( change.m_copy ) idField = "sourceObjectId";
        if ( !change.m_objectId.empty() ) row[idField] = change.m_objectId;
        // 已对齐的成员仍映射到原请求组，用于解释为何没有实际动作。
        if ( change.m_unchanged ) row["changed"] = false;
        // 组可包含混合类型，客户端无需从操作名猜测某一成员的对象类型。
        if ( change.m_operation.starts_with("objects.") )
            row["type"] = chartObjectTypeName(change.m_type);
        if ( !change.m_ref.empty() ) row["ref"] = change.m_ref;
        diff.push_back(std::move(row));
    }
    orderEditRows(diff);
    // 仍返回完整差异供调用方修复目标，但此响应不会抢占计划目录的空间。
    if ( layout->m_blocked )
        return {
            { "state", "blocked" },
            { "error",
              "Some objects still occupy tracks outside the final layout." },
            { "baseRevision", plan->m_revision },
            { "changes", std::move(diff) }
        };
    auto rebound = Json::array();
    // 这些条目没有请求下标，若作为通常的修改条目回显会干扰客户端关联 ref。
    // 预览独立公开，已有 timingId 不被重新分配。
    // before/after 使用时间线查询的结构，可以直接看到派生拍长与终值的差异。
    for ( const auto& entry : plan->m_reboundCurves )
        rebound.push_back(
            { { "timingId",
                Editor::chartTimingId(plan->m_generation,
                                      entt::to_integral(entry.entity)) },
              { "before", timingJson(entry.before) },
              { "after", timingJson(entry.after) } });
    // 只有可提交计划入有界目录；影响列表已转交给预览响应。
    // 执行只需要安全结论、复核基线和绝对轨迁移表，不需要再次编码阻断诊断。
    if ( plan->m_settings ) plan->m_settings->m_impacts.clear();
    if ( !rememberPlan(plan) ) return fail("Edit queue is full.");
    Json result{ { "state", "prepared" },
                 { "planId", plan->m_id },
                 { "baseRevision", plan->m_revision },
                 { "changes", std::move(diff) } };
    if ( !rebound.empty() ) result["reboundCurves"] = std::move(rebound);
    // 新轨由采样动作加入同一条历史，预览同时公开这项布局变化。
    // 轨数是整批聚合值，不能从任意一条采样的前后态推断它是否会变化。
    if ( plan->m_bgmTrackCount && bgmTracksAfter != *plan->m_bgmTrackCount &&
         !(plan->m_settings && plan->m_settings->m_bgmExplicit) )
        // 显式布局的变化已在 chart.update 的前后态展示。
        result["bgmLaneCount"] = { { "before", *plan->m_bgmTrackCount },
                                   { "after", bgmTracksAfter } };
    return result;
}

/// @brief 原子取得一次排队权；已排队或完成的计划重试返回同一编号。
/// @param args 仅允许已发布的 planId，不可携入一份新差异覆盖旧计划。
/// @return 接收时返回稳定操作编号；结果由 edit_result 查询。
/// @details 先用目录观察重复提交；首次提交先尝试取得会话锁，随后复核目录。
/// Pending 在队列投递前发布，其他客户端只会得到同一操作编号。
/// @warning 无阻塞等待会话；自始至终不反向持有目录锁获取会话。
Json commitChartEdit(const Json& args)
{
    const auto id = text(args, "planId");
    if ( id.empty() || args.size() != 1 ) return fail("Provide planId.");
    auto&      catalog  = plans();
    const auto accepted = [&] {
        return Json{ { "state", "accepted" }, { "operationId", id } };
    };
    {
        // 已提交的重试无需等待会话，且切谱后仍可通过原编号查询。
        const std::lock_guard lock(catalog.m_mutex);
        const auto            item = findPlan(catalog, id);
        if ( item == catalog.m_items.end() )
            return fail("Unknown or expired edit plan.");
        if ( (*item)->m_state.load(std::memory_order_acquire) !=
             EditState::Prepared )
            return accepted();
    }
    const auto&            engine = EditorEngine::instance();
    const std::unique_lock sessionLock(engine.getSessionMutex(),
                                       std::try_to_lock);
    if ( !sessionLock.owns_lock() )
        return fail("Editor is busy. Retry this unqueued commit.");

    // 指针只在会话锁保护下借用。离开目录锁后再 enqueue，避免队列析构
    // 及权限检查反向经过目录，让终态观察可以独立完成。
    std::shared_ptr<ChartEditJob> job;
    BeatmapSession*               target = nullptr;
    {
        // 计划可能已被另一连接提交或淘汰，持锁复核后再更改状态。
        const std::lock_guard lock(catalog.m_mutex);
        const auto            item = findPlan(catalog, id);
        if ( item == catalog.m_items.end() )
            return fail("Unknown or expired edit plan.");
        // 目录在尝试获取会话前曾被释放，因此这一轮状态检查决定唯一排队者。
        const auto& plan = *item;
        if ( plan->m_state.load(std::memory_order_acquire) !=
             EditState::Prepared )
            return accepted();
        target =
            openChartNoteTarget(engine, plan->m_chartId, plan->m_generation);
        if ( !target )
            return fail("The requested chart generation is no longer open.");
        if ( engine.isTemporaryProjectOpen() ||
             target->isCollaborationClipboardIsolated() )
            return fail("Batch editing requires a writable local chart.");
        job         = std::make_shared<ChartEditJob>();
        job->m_plan = plan;
        plan->m_state.store(EditState::Pending, std::memory_order_release);
    }
    // 只持会话锁投递；权限门可能立即释放载荷，此时析构会完成失败回执。
    target->pushCommand(CmdApplyChartEdit{ std::move(job) });
    return accepted();
}

/// @brief 轮询独立回执；终态下可关联新建对象和原始操作下标。
/// @param args 编辑提交返回的 operationId，与预览 ID 对应。
/// @return 当前阶段，成功时包含对象映射和执行后修订。
/// @details 快速借用目录持有的所有权，释放目录锁后再编码终态详情。
/// 支持在第一次响应未送达时重新查询，不删除回执也不触发执行。
Json readChartEditResult(const Json& args)
{
    const auto id = text(args, "operationId");
    if ( id.empty() || args.size() != 1 ) return fail("Provide operationId.");
    // 从目录提取一个强引用以完成该次响应，允许同时有新预览淘汰旧槽位。
    // 锁释放后，全量回执编码不会拖延后续提交者取得计划锁。
    const auto plan = [&]() -> std::shared_ptr<EditPlan> {
        auto&                 catalog = plans();
        const std::lock_guard lock(catalog.m_mutex);
        const auto            item = findPlan(catalog, id);
        return item == catalog.m_items.end() ? nullptr : *item;
    }();
    if ( !plan ) return fail("Unknown or expired edit operation.");
    Json result{ { "operationId", id } };
    // acquire 之后才读取执行线程写入的详情；Prepared 和 Pending 没有详情。
    switch ( plan->m_state.load(std::memory_order_acquire) ) {
    case EditState::Prepared: result["state"] = "prepared"; break;
    case EditState::Pending: result["state"] = "pending"; break;
    case EditState::Conflict:
        result["state"]   = "conflict";
        result["message"] = plan->m_error;
        break;
    case EditState::Failed:
        result["state"]   = "failed";
        result["message"] = plan->m_error;
        break;
    case EditState::Succeeded: {
        result["state"]    = "succeeded";
        result["revision"] = plan->m_resultRevision;
        auto changes       = Json::array();
        for ( std::size_t index = 0; index < plan->m_changes.size(); ++index ) {
            const auto& change = plan->m_changes[index];
            // 删除和更新使用原身份；新建使用逻辑线程生成的真实 ID。
            // 条目索引照原请求回显，可以混查三个领域而无需按实体排序。
            const bool hadTarget =
                change.m_timing   ? change.m_timing->m_before.has_value()
                : change.m_sample ? change.m_sample->m_before.has_value()
                : change.m_annotation
                    ? change.m_annotation->m_before.has_value()
                    : change.m_before.has_value() && !change.m_copy;
            Json row{ { "index", change.m_requestIndex } };
            // 新建实体 ID 只在成功回执出现，模板点序号沿用预览的索引。
            if ( change.m_templateIndex )
                row["templateIndex"] = *change.m_templateIndex;
            // 谱面设置作用于计划绑定的谱面，不分配任何物件身份。
            // 设置回执沿用原操作下标和 ref，避免空字符串看起来像新对象 ID。
            // 批注和物件使用各自身份键，使调用方可从同一回执读取真正的新增项。
            if ( index != plan->m_settingsIndex )
                row[change.m_timing       ? "timingId"
                    : change.m_sample     ? "sampleId"
                    : change.m_draft      ? "draftId"
                    : change.m_annotation ? "annotationId"
                                          : "objectId"] =
                    hadTarget ? change.m_objectId : plan->m_newIds[index];
            // 复制回执同时返回来源和新根 ID，查询时不会把源当成新建的副本。
            if ( change.m_copy ) row["sourceObjectId"] = change.m_objectId;
            if ( change.m_unchanged ) row["changed"] = false;
            if ( !change.m_ref.empty() ) row["ref"] = change.m_ref;
            changes.push_back(std::move(row));
        }
        // 回执顺序与预览一致，晚展开的成员仍按原请求定位。
        orderEditRows(changes);
        result["changes"] = std::move(changes);
        break;
    }
    }
    return result;
}

/// @brief 将最终路径写入根快照，并为所有受影响的子实体准备历史条目。
/// @param registry 当前会话的音符注册表；调用前已验证整批。
/// @param change 冻结的几何与旧子实体句柄，不能从实时索引重新推断身份。
/// @param root 当前根动作；更新沿用根完整属性。
/// @param entries 整批历史项，包含根和子段，供统一撤销和持久化。
/// @details 旧段通过稳定 ID 匹配，重排后仍使用原来的实体及其元数据；
/// 移除的子项记录几何和选中状态，新增项先分配句柄再由动作挂接。
/// @pre change 已冻结且复核成功，root 的当前类型为正式折线。
/// @post 每个变化的实体最多有一条记录，根条目始终位于自己的投影之前。
/// @note 根携带非几何属性并写入持久化，子实体携带供拾取使用的原有身份。
/// 未变更的根属性不可从新路径第一段重新推断。
/// @warning 仅显式命令通过整批复核后调用，不遍历整个 ECS 注册表。
void appendPolylineEntries(entt::registry& registry, const Change& change,
                           BatchNoteAction::Entry               root,
                           std::vector<BatchNoteAction::Entry>& entries)
{
    const auto parent  = root.entity;
    const auto oldSize = change.m_children.size();
    // 局部快照不依赖随后可能扩容的 entries；根收录后可安全追加任意数量的子项。
    std::vector<std::optional<std::size_t>> sources;
    if ( root.after ) {
        const auto& segments = change.m_after->m_segments;
        sources.reserve(segments.size());
        auto& path = root.after->m_subNotes;
        // 复制模式下 after 已从源组件构造。先移开旧段，逐项保留注记及样本设置。
        // 这些源段只配对属性，不提供任何目标拾取句柄或旧身份。
        std::vector<NoteComponent::SubNote> copiedPath;
        // 移开后复用根的段容器来写新几何，避免读取已经被覆盖的段属性。
        if ( change.m_copy ) copiedPath = std::move(path);
        path.clear();
        path.reserve(segments.size());
        // 先建立根的完整路径，让下阶段新建投影可直接读取真实段内容。
        // sources 同步记录旧路径下标，重排后仍能定位保留的旧投影。
        for ( const auto& geometry : segments ) {
            std::optional<std::size_t> source;
            NoteComponent::SubNote     segment;
            // 平移的下标关系为一一对应；完全替换时以 ID 匹配，
            // 同一段在新路径里即使移动到另一位置也保留原来的组件数据。
            if ( change.m_translatePolyline ) {
                const auto index = sources.size();
                if ( change.m_copy ) {
                    // 克隆折线使用副本自带的旧段属性，新父和新子共享新分配的身份。
                    segment = copiedPath[index];
                    // Metadata 与注记保留，子段身份交给新根的创建动作统一分配。
                    segment.collaborationId.clear();
                } else {
                    source  = index;
                    segment = root.before->m_subNotes[index];
                }
            } else if ( !geometry.m_id.empty() && root.before ) {
                // 预览已验证段标识属于原折线；同一次 update 内不会重用同一段。
                const auto past =
                    std::ranges::find(root.before->m_subNotes,
                                      geometry.m_id,
                                      &NoteComponent::SubNote::collaborationId);
                if ( past != root.before->m_subNotes.end() ) {
                    source = static_cast<std::size_t>(
                        past - root.before->m_subNotes.begin());
                    segment = *past;
                }
            }
            // 仅覆盖协议允许设置的几何；旧段中的采样、颜色、批注直接随值保留。
            segment.type       = geometry.m_type;
            segment.timestamp  = geometry.m_time;
            segment.duration   = geometry.m_duration;
            segment.trackIndex = geometry.m_lane;
            segment.dtrack     = geometry.m_trackDelta;
            // 对更新的根必须先明确新增段身份，避免动作按旧下标补入另一个旧节点。
            // 新建根则由 BatchNoteAction 统一分配身份并传播给其子实体。
            // 显式的新 ID
            // 同时取代按下标继承的旧段，避免旧段被删除却仍有重用身份。
            if ( root.before && segment.collaborationId.empty() )
                segment.collaborationId = makeNoteCollaborationId();
            path.push_back(std::move(segment));
            sources.push_back(source);
        }
    }
    // 将根条目先收入动作。后续用下标访问，避免 entries 重新分配使根引用失效。
    const auto rootIndex = entries.size();
    entries.push_back(std::move(root));
    // 用旧下标记录真正复用的投影，区分缺槽、旧未选中项和真正要移除的项。
    std::vector<bool> retained(oldSize, false);
    for ( std::size_t index = 0; index < sources.size(); ++index ) {
        const auto source = sources[index];
        // 旧段可保留身份但无可复用的子实体；父数据完整时重建仍沿用其既有属性。
        // 旧谱面可缺少部分子投影，复用已有逻辑 ID 并补建投影即可。
        // 没有旧 ID 的投影由新根关联新 ID。若原地复用，动作会按旧子实体
        // 单独补齐身份，使其与根内已分配的段 ID 不一致。
        const bool hasPriorId =
            source && !change.m_before->m_segments[*source].m_id.empty();
        const auto existing =
            hasPriorId ? change.m_children[*source] : entt::null;
        const auto& sub = entries[rootIndex].after->m_subNotes[index];
        // 子段的父指针始终指向本批根；不重建根就能保持其他系统的父对象引用。
        auto after = makeNoteComponentFromSubNote(
            sub, true, parent, static_cast<int>(index));
        // 公共投影器不拷贝批注，保留段属性时同步可拾取组件中的展示值。
        after.m_annotation = sub.annotation;
        // 投影与根同域，草稿同步才能按段身份复用句柄。
        after.m_isDraft = change.m_draft;
        // 动作先处理根身份，再将新投影绑定到根内对应段；ID
        // 无需提前复制给客户端。
        if ( existing == entt::null ) {
            // 空句柄只预留 ECS 槽位，实体组件由动作执行统一发布。
            entries.push_back(
                { registry.create(), std::nullopt, std::move(after) });
        } else {
            // 复用实体保留其选择组件；改变下标和几何只更新对应 NoteComponent。
            retained[*source]   = true;
            const auto& current = registry.get<const NoteComponent>(existing);
            entries.push_back({ existing, current, std::move(after) });
        }
    }
    for ( std::size_t index = 0; index < oldSize; ++index ) {
        const auto child = change.m_children[index];
        // 删除或替换路径后没有被复用的旧子项必须入栈，不能只修改父数据。
        if ( retained[index] || child == entt::null ) continue;
        // 通过同一动作删除孤儿投影；撤销时也恢复被删除子实体拥有的可选选择状态。
        BatchNoteAction::Entry entry{ child,
                                      registry.get<const NoteComponent>(child),
                                      {} };
        if ( const auto* interaction =
                 registry.try_get<const InteractionComponent>(child) )
            entry.beforeSelected = interaction->isSelected;
        entries.push_back(std::move(entry));
    }
}

/// @brief 写入实际修改的字段，并报告对应的失效类别。
/// @param change 同一目标的已核验字段前后值。
/// @param annotation 该目标的批注存储，可以属于根、内嵌段或子投影。
/// @param binding 与 annotation 属于同一目标的采样存储。
/// @return 需要通知的谱面变更类别，批注和对象可同时出现。
/// @details 批注触发注释刷新，采样绑定触发物件与播放数据刷新。
/// 投影也只更新当前补丁涉及的字段，保留其它数据。
BeatmapMutationFlags applyProperties(const PropertyChange& change,
                                     std::string&          annotation,
                                     std::optional<AudioSampleBinding>& binding)
{
    // 比较实际变化，避免覆盖投影中不属于本次编辑的字段。
    auto flags = BeatmapMutationFlags::None;
    if ( change.m_before.m_annotation != change.m_after.m_annotation ) {
        annotation = change.m_after.m_annotation;
        flags |= BeatmapMutationFlags::Annotations;
    }
    if ( change.m_before.m_sampleBinding != change.m_after.m_sampleBinding ) {
        binding = change.m_after.m_sampleBinding;
        flags |= BeatmapMutationFlags::Objects;
    }
    return flags;
}

/// @brief 为权威根和实际受影响的子投影建立一组可撤销快照。
/// @param registry 读取子投影用于构造历史快照，动作执行前不改注册表。
/// @param change 根的冻结属性与投影实体映射。
/// @param root 带正式前态的唯一根条目，内嵌段随后写入其后态。
/// @param entries 整批历史列表，同时持有根及受影响的子投影。
/// @return 根和子段所涉及的属性变化类别。
/// @pre 该根、路径和已有投影已通过整批复核。
/// @details 缺失投影时只改存档使用的内嵌子段，属性编辑无须重建几何。
/// 根同批只写一次，多个子段的补丁不会覆盖先前写入的兄弟段。
BeatmapMutationFlags appendPropertyEntries(
    const entt::registry& registry, const Change& change,
    BatchNoteAction::Entry root, std::vector<BatchNoteAction::Entry>& entries)
{
    // 父后态先继承完整根，再应用属性，避免影响打击判定和路径持久化。
    root.after           = root.before;
    auto       flags     = BeatmapMutationFlags::None;
    const auto rootIndex = entries.size();
    entries.push_back(std::move(root));
    for ( const auto& property : change.m_properties ) {
        if ( property.m_before == property.m_after ) continue;
        // 后续追加入栈动作可能重新分配列表，必须重新按下标借用根条目。
        auto& after = *entries[rootIndex].after;
        if ( !property.m_segment ) {
            flags |= applyProperties(
                property, after.m_annotation, after.m_sampleBinding);
            continue;
        }
        const auto index = *property.m_segment;
        auto&      sub   = after.m_subNotes[index];
        flags |= applyProperties(property, sub.annotation, sub.sampleBinding);
        // 同一段的投影和模型一起进入历史，撤销后拾取也可读到旧属性。
        const auto child = change.m_children[index];
        if ( child == entt::null ) continue;
        const auto& before    = registry.get<const NoteComponent>(child);
        auto        projected = before;
        applyProperties(
            property, projected.m_annotation, projected.m_sampleBinding);
        entries.push_back({ .entity = child,
                            .before = before,
                            .after  = std::move(projected) });
    }
    return flags;
}

/// @brief 以可撤销字段补丁编辑谱面通用文本和格式扩展属性。
/// @details 轨道变动由原有轨道动作执行。文本动作不替换路径、资源关联，
/// 并保留其他入口后来编辑的无关数据。
/// 选择性历史比较可保护之后从旧 UI 表单提交的同字段值。
/// 路径等媒体字段仍由既有资源改名入口维护，本动作无路径可重映射。
class ChartMetadataAction final : public IEditorAction
{
public:
    /// @brief 绑定同一谱面预览的字段前态和后态。
    /// @param before 实时捕获的通用设置前态。
    /// @param after 局部补丁应用于通用设置的结果。
    /// @param format 按来源分组的字段级差异。
    /// @note 设置值里的布局宽度由轨道动作管理，元数据动作不写入宽度。
    ChartMetadataAction(SettingsValues before, SettingsValues after,
                        std::vector<FormatSourceChange> format)
        : m_before(std::move(before))
        , m_after(std::move(after))
        , m_format(std::move(format))
    {
    }

    /// @brief 把仍与基线匹配的目标字段应用为后态。
    /// @param ctx 已到达编辑器历史栈的目标会话。
    void execute(SessionContext& ctx) override
    {
        applyText(ctx, m_before, m_after);
        applyFormat(ctx, false);
    }
    /// @brief 仅恢复此次动作触及且仍对应后态的字段。
    /// @details 来源属性按键匹配当前模型中的预期状态。后来新增的其它键
    /// 不在本次快照里，撤销也不应将它们与原有快照共同替换。
    /// @param ctx 原会话；撤销时不从其它打开谱面读取元数据。
    void undo(SessionContext& ctx) override
    {
        applyText(ctx, m_after, m_before);
        applyFormat(ctx, true);
    }
    /// @brief 使用同一补丁重做，无需重新解析 JSON。
    /// @param ctx 原会话，按首次执行相同的字段方向恢复。
    void redo(SessionContext& ctx) override { execute(ctx); }
    /// @brief 返回历史列表中的操作名称。
    std::string getName() const override { return "MCP Chart Metadata Edit"; }
    /// @brief 扩展和通用文本统一产生元数据变更通知。
    /// @return Metadata 类别与普通设置保存使用相同的观察路径。
    /// @note 不请求重建正式音符或 BGM 装载数据。
    /// 原格式属性仍由格式自身解析；通用文本的保存路径无需查看补丁来源。
    BeatmapMutationFlags mutationFlags() const override
    {
        return BeatmapMutationFlags::Metadata;
    }

private:
    /// @brief 对相关文本应用方向明确的局部变更。
    /// @note 旧元数据入口可直接更新同一模型，不能无条件覆盖其后续修改。
    /// @param ctx 历史动作所属谱面的当前会话。
    /// @param from 本次方向期待存在的字段值。
    /// @param to 此动作实际写入的字段值，不含无关设置。
    /// @warning 此处不保存文件或锁工程，持久化复用会话的历史保存点。
    static void applyText(SessionContext& ctx, const SettingsValues& from,
                          const SettingsValues& to)
    {
        if ( !ctx.currentBeatmap ) return;
        auto& base = ctx.currentBeatmap->m_baseMapMetadata;
        for ( const auto& [field, member] :
              { std::pair{ &BaseMapMeta::title, &SettingsValues::m_title },
                std::pair{ &BaseMapMeta::title_unicode,
                           &SettingsValues::m_titleUnicode },
                std::pair{ &BaseMapMeta::author, &SettingsValues::m_author },
                std::pair{ &BaseMapMeta::version,
                           &SettingsValues::m_difficulty } } ) {
            // 只写入确定由本补丁产生差异的字段。
            if ( from.*member != to.*member && base.*field == from.*member )
                base.*field = to.*member;
        }
    }

    /// @brief 写回被此动作改动且仍匹配旧值的来源字段。
    /// @param ctx 动作所属的本地会话。
    /// @param undo true 时从后态向前态恢复；重做与执行方向相同。
    /// @warning 仅显式历史路径修改属性表，磁盘保存交给会话。
    /// @note 界面可以直接改属性，撤销时保留动作以外的新值和无关字段。
    void applyFormat(SessionContext& ctx, bool undo) const
    {
        if ( !ctx.currentBeatmap ) return;
        auto& metadata = ctx.currentBeatmap->m_metadata;
        for ( const auto& source : m_format ) {
            bool touched = false;
            for ( const auto& field : source.m_fields ) {
                const auto& expected = undo ? field.m_after : field.m_before;
                const auto& value    = undo ? field.m_before : field.m_after;
                // 历史重放缺少相匹配的旧值时保留后来通过界面就地改动的字段。
                if ( value == expected ||
                     formatFieldValue(metadata, source.m_kind, field.m_key) !=
                         expected )
                    continue;
                touched = true;
                // 设置时才创建新来源；删除已匹配非空 expected，来源必定存在。
                if ( value )
                    metadata.map_properties[source.m_kind][field.m_key] =
                        *value;
                else
                    metadata.map_properties.find(source.m_kind)
                        ->second.erase(field.m_key);
            }
            // 最后一个键删除后移除空组；撤销时保留原本就存在的空来源。
            // 若后续入口向同一来源追加其它键，非空组仍保留。
            if ( touched && (!undo || !source.m_existed) ) {
                auto found = metadata.map_properties.find(source.m_kind);
                if ( found != metadata.map_properties.end() &&
                     found->second.empty() )
                    metadata.map_properties.erase(found);
            }
        }
    }

    /// @brief 作为撤销目标的通用元数据原值。
    /// @note 原路径和媒体资源引用不在此快照中。
    SettingsValues m_before;
    /// @brief 正向执行用于比较的已审批通用设置结果。
    /// @note 重做沿用此状态，不读取原始预览请求。
    SettingsValues m_after;
    /// @brief 按来源分组的属性变更，保存每个被寻址的原值。
    /// @note 使用有无值区分已有空文本与缺失属性。
    std::vector<FormatSourceChange> m_format;
};

/// @brief 在写入前复核设置和迁移表，补足草稿同步的独立版本检查。
/// @warning 只在显式提交时读取冻结句柄，不在逻辑循环扫描全谱。
/// @param settings 已经决定最终布局和迁移表的预览基线。
/// @param ctx 当前会话上下文，普通修订与模型身份已通过检查。
/// @return 仍可应用时为空；若草稿或采样前态不再匹配，拒绝整批。
/// @note 草稿组是项目数据，旧会话的逻辑修订不保证其内容未发生变化。
const char* settingsConflict(const SettingsChange& settings,
                             const SessionContext& ctx)
{
    // 原模型文本可能被其它设置入口直接更新，草稿也有独立编排版本。
    // 两者都需要检查，即使外层 revision 与获取预览时恰好相同。
    if ( chartSettingsValues(ctx) != settings.m_before ||
         (settings.m_before.m_draft != settings.m_after.m_draft &&
          ctx.m_draftLaneGroupRevision != settings.m_draftRevision) )
        return "Chart settings or draft tracks changed after preview; preview "
               "again.";
    // 属性表可经旧界面入口原地更新；只复核请求触及的键。
    // 不能用通用元数据的相等比较覆盖独立属性表；在建立任何动作前按键补查。
    // 无关字段的后续变更不会阻止安全的局部补丁。
    // 空文本属于既有属性，比较时不能用默认构造的字符串代替未找到的值。
    for ( const auto& source : settings.m_format )
        for ( const auto& field : source.m_fields )
            if ( formatFieldValue(ctx.currentBeatmap->m_metadata,
                                  source.m_kind,
                                  field.m_key) != field.m_before )
                return "Format metadata changed after preview; preview again.";
    // 样本实体以实际版本检查，避免迁移列表写到已销毁或复用的槽。
    for ( const auto& move : settings.m_sampleTracks ) {
        const auto* sample =
            ctx.sampleRegistry.try_get<const SampleComponent>(move.entity);
        if ( !sample || sample->m_track != move.beforeTrack )
            return "An automatic sample track changed after preview; preview "
                   "again.";
    }
    return nullptr;
}

/// @brief 只对实际改变布局的设置补丁执行播放门禁。
/// @param settings 同一批次的前后轨道宽度。
/// @return 三个独立布局域有实际变化时为真，纯文本编辑可以保留播放。
bool layoutChanged(const SettingsChange& settings)
{
    const auto& before = settings.m_before;
    const auto& after  = settings.m_after;
    return std::tie(before.m_player, before.m_bgm, before.m_draft) !=
           std::tie(after.m_player, after.m_bgm, after.m_draft);
}

/// @brief 在会话队列上复核并提交单一历史，混合批次也只推进一次修订。
/// @param ctx 会话命令当前绑定的独占逻辑上下文。
/// @param cmd 独立拥有排队状态和冻结后的变更计划。
/// @param collaborating 当前会话已经切入联机，须在逻辑消费点重新复核。
/// @details 先检查模型、修订、轨道数和每一项目标，再构造前后快照。
/// 所有合法条目交给同一个历史动作，观察者同次接收实际变更类别。
/// 采样额外复核暂停状态与 BGM 布局，因为它们都可能在预览后变化。
/// @warning 仅处理显式出队命令；只访问本批实体，不等网络、文件或目录锁。
void applyChartEdit(SessionContext& ctx, const CmdApplyChartEdit& cmd,
                    bool collaborating)
{
    if ( !cmd.m_job ) return;
    auto& plan = *cmd.m_job->m_plan;
    // 任何检查失败时都还没有分配实体或改动历史。
    if ( collaborating || ctx.collaborationProject ||
         EditorEngine::instance().isTemporaryProjectOpen() ||
         hasActiveGesture(ctx) ) {
        plan.finish(EditState::Failed,
                    "The chart is no longer writable or has an active editing "
                    "gesture.");
        return;
    }
    // 任何已提交或已撤销的编辑都会推进修订，哪怕几何碰巧回到原值。
    // 计划不能跨过这种历史边界，否则重试可能应用到意料之外的时间线。
    if ( !ctx.currentBeatmap ||
         plan.m_source.owner_before(ctx.currentBeatmap) ||
         ctx.currentBeatmap.owner_before(plan.m_source) ||
         ctx.actionStack.captureSaveRevision() != plan.m_revision ||
         ctx.trackCount != plan.m_trackCount ) {
        plan.finish(
            EditState::Conflict,
            "The chart changed after preview; read it and preview again.");
        return;
    }
    // 即使纯草稿创建没有既有实体，外部同步后也须重新预览。
    // 若复用旧计划，项目合并器可能保留预览时不存在的物件并再次扩大草稿区，
    // 这会让提交结果与调用方审阅过的最终宽度不一致。
    if ( plan.m_draft &&
         (ctx.draftTrackCount != plan.m_draft->m_laneCount ||
          ctx.m_draftLaneGroupRevision != plan.m_draft->m_revision) ) {
        plan.finish(
            EditState::Conflict,
            "Draft tracks or objects changed after preview; preview again.");
        return;
    }
    auto& reg = ctx.noteRegistry;
    // 在建立任何新实体或历史记录前完成设置复核，失效时也不能部分编辑采样。
    const auto& settings = plan.m_settings;
    if ( settings ) {
        // 提交队列可能在 preview 后进入播放，必须在逻辑线程重新检查。
        if ( ctx.isPlaying && layoutChanged(*settings) ) {
            plan.finish(EditState::Failed,
                        "Pause playback before editing chart track counts.");
            return;
        }
        if ( const auto* reason = settingsConflict(*settings, ctx) ) {
            plan.finish(EditState::Conflict, reason);
            return;
        }
    }
    // 音频时间线只允许在暂停状态修改。布局变更使相对轨道的旧预览失效。
    if ( plan.m_bgmTrackCount ) {
        // 既有音符与时间线计划不携带此基线，其播放状态规则继续由原入口决定。
        if ( ctx.isPlaying ) {
            plan.finish(EditState::Failed,
                        "Pause playback before editing automatic samples.");
            return;
        }
        if ( ctx.bgmTrackCount != *plan.m_bgmTrackCount ) {
            plan.finish(EditState::Conflict,
                        "BGM tracks changed after preview; preview again.");
            return;
        }
    }
    // 资源表可能独立于谱面历史修订变化，必须在任何写入前再次读取。
    // 即使合法批注排在失效绑定前面，也不提交其中一部分或新建撤销项。
    if ( !plan.m_requiredEffects.empty() || !plan.m_requiredBgmAudio.empty() ) {
        // 逻辑线程读取当前发布槽，不能复用预览时为编码保留的旧工程快照。
        const auto project = ProjectController::instance().uiSnapshot();
        if ( const auto* reason = editResourceError(plan, project.get()) ) {
            plan.finish(EditState::Conflict, reason);
            return;
        }
    }
    // 列表大小与捕获的索引、最终容量约束共用同一个基线。
    if ( plan.m_annotationCount &&
         ctx.currentBeatmap->m_annotations.size() != *plan.m_annotationCount ) {
        plan.finish(EditState::Conflict,
                    "Chart annotations changed after preview; preview again.");
        return;
    }
    // 此轮只读，不允许边检查边分配实体。越靠后的无效项也能阻止整批应用。
    // 由冻结句柄直接访问组件，提交阶段不会为验证计划重新遍历整个谱面。
    for ( const auto& change : plan.m_changes ) {
        if ( const auto& annotation = change.m_annotation ) {
            if ( !matchesAnnotation(*annotation, ctx) ) {
                // 其它领域尚未分配实体或进入历史，此处退出不会留下部分变更。
                plan.finish(
                    EditState::Conflict,
                    "An annotation or its target changed after preview.");
                return;
            }
            continue;
        }
        if ( const auto& sample = change.m_sample ) {
            if ( sample->m_before ) {
                // 使用预览定位的带版本句柄，重合事件无须再次从时间或资源反查。
                // 比较完整前态，防止重新分配的句柄或静音资源修复绕过修订判断。
                const auto* current =
                    ctx.sampleRegistry.try_get<const SampleComponent>(
                        change.m_entity);
                if ( !current || !matchesSample(*current, *sample->m_before) ) {
                    plan.finish(EditState::Conflict,
                                "An automatic sample changed after preview; "
                                "preview again.");
                    return;
                }
            }
            continue;
        }
        if ( const auto& timing = change.m_timing ) {
            // 不能用音符注册表复核时间点：两个注册表的实体数值可以重合。
            // 匹配检查覆盖时间、参数、曲线及来源字段，防止应用过时快照。
            if ( timing->m_before ) {
                const auto* point =
                    ctx.timelineRegistry.try_get<const TimelineComponent>(
                        change.m_entity);
                if ( !point || !matchesTiming(*point, *timing->m_before) ) {
                    plan.finish(
                        EditState::Conflict,
                        "A timing event changed after preview; preview again.");
                    return;
                }
            }
            continue;
        }
        // 新建不拥有旧实体，创建根和投影都留给整批复核后的下一轮。
        // 复制也带已有源，因此和更新一样先验证旧根及版本，再生成新实体。
        if ( !change.m_before ) continue;
        const auto* note = reg.try_get<const NoteComponent>(change.m_entity);
        // 修订之外再核对实体身份及几何，避免历史重建或临时替换误写旧句柄。
        if ( !note || !matches(*note, change) ||
             geometry(*note) != *change.m_before ) {
            plan.finish(EditState::Conflict,
                        "An object changed after preview; preview again.");
            return;
        }
        // 属性也有真实基线。即使同一实体保留了几何和身份，也不能覆盖预览
        // 之后发生的就地字段变动，尤其是客户端本来省略、打算继承的字段。
        for ( const auto& property : change.m_properties ) {
            // 路径几何已确认一致，内嵌段下标仍指向同一逻辑身份。
            const auto& [annotation, sampleBinding] =
                noteProperties(*note, property.m_segment);
            if ( annotation != property.m_before.m_annotation ||
                 sampleBinding != property.m_before.m_sampleBinding ) {
                plan.finish(
                    EditState::Conflict,
                    "Object properties changed after preview; preview again.");
                return;
            }
        }
        // 投影缺失由预览记录为空槽，可以随合法的更新补建。
        // 已冻结的实体如果在预览后消失，则不能猜测它的新归属。
        for ( std::size_t index = 0; index < change.m_children.size();
              ++index ) {
            const auto child = change.m_children[index];
            if ( child == entt::null ) continue;
            // 保留句柄仅索引现有投影；逻辑根的段值已经在同一复核轮比较。
            // 整批执行仍未开始，发现投影异常无需回滚。
            const auto* projected = reg.try_get<const NoteComponent>(child);
            if ( !projected || !matchesChild(*projected,
                                             change.m_entity,
                                             index,
                                             change.m_before->m_segments[index],
                                             change.m_draft) ) {
                plan.finish(
                    EditState::Conflict,
                    "A polyline child changed after preview; preview again.");
                return;
            }
        }
    }

    // 依赖曲线虽没有独立请求下标，与显式时间线改动共享原子复核和历史。
    // 复核失败时任何其他领域的条目都尚未执行，也没有预留新实体。
    for ( const auto& entry : plan.m_reboundCurves ) {
        const auto* point =
            ctx.timelineRegistry.try_get<const TimelineComponent>(entry.entity);
        if ( !point || !matchesTiming(*point, *entry.before) ) {
            plan.finish(EditState::Conflict,
                        "A dependent timing curve changed after preview.");
            return;
        }
    }

    // 全部验证后才建立动作快照，新建实体先分配空句柄以便从动作后读取真实 ID。
    // 更新从当前完整组件复制，只修改几何；删除记录选中状态供撤销准确恢复。
    // 动作接受父和子混合的条目序列；根对象占用的下标不同于回执中的操作下标。
    // 创建映射单独使用操作下标，避免折线插入子项后使回执的 ID 顺序偏移。
    // 各子动作自有条目，所有领域的目标通过复核后才分配各自的实体。
    std::vector<BatchNoteAction::Entry> entries;
    entries.reserve(plan.m_changes.size());
    auto noteFlags = BeatmapMutationFlags::None;
    // 分别沿用编辑器原有批量动作的快照与注册表信号，由同一个栈条目拥有。
    // 包含由 BPM 驱动的派生更新，撤销整批时同样复原其准备好的拍域。
    // 同一个时间线动作最终才同步到谱面和渲染缓存，两种条目不会被分次发布。
    auto                                  timingEntries = plan.m_reboundCurves;
    std::vector<BatchSampleAction::Entry> sampleEntries;
    // 为各注册表单独收集条目，允许相同实体槽序号在不同领域中同时存在。
    std::vector<std::pair<std::size_t, entt::entity>> created;
    // 预留全操作下标空间，实际 ID 在身份由动作生成之后写入相同下标。
    // 逻辑线程填充时尚未发布终态，读端只能看到 Pending。
    plan.m_newIds.resize(plan.m_changes.size());
    for ( std::size_t index = 0; index < plan.m_changes.size(); ++index ) {
        const auto& change = plan.m_changes[index];
        // 无效果的采样和物件仍回显身份，既不触发重建，也不进入撤销记录。
        if ( change.m_unchanged || index == plan.m_settingsIndex ) continue;
        // 批注使用模型动作，待物件与元数据动作建好后再统一追加。
        if ( change.m_annotation ) continue;
        if ( const auto& sample = change.m_sample ) {
            auto& entry = sampleEntries.emplace_back(
                BatchSampleAction::Entry{ .entity = change.m_entity,
                                          .before = sample->m_before,
                                          .after  = sample->m_after });
            // 样本晚于玩家轨数动作，使用新布局下的绝对轨号。
            // 没有后态的删除条目只需要以旧绝对位置建立撤销快照。
            if ( settings && entry.after ) {
                // 玩家布局先应用，后态编码成新绝对轨；前态保留旧编码。
                // 迁移表不再触及这些采样，逆序撤销可直接恢复其原组件。
                const auto lane =
                    entry.after->m_track -
                    static_cast<std::uint32_t>(settings->m_before.m_player);
                entry.after->m_track =
                    static_cast<std::uint32_t>(settings->m_after.m_player) +
                    lane;
            }
            if ( !entry.before ) {
                // 只有整批验证完才分配实体和稳定事件 ID。历史重做沿用同一个
                // ID。
                entry.entity = ctx.sampleRegistry.create();
                // BatchSampleAction 接收已准备好身份的后态，重做无需重复生成。
                ensureSampleCollaborationIdentity(*entry.after);
                plan.m_newIds[index] = entry.after->m_collaborationId;
            } else if ( !entry.after ) {
                // 更新保留当前选择；删除要捕获选中值供撤销时重建辅助组件。
                const auto* interaction =
                    ctx.sampleRegistry.try_get<const InteractionComponent>(
                        entry.entity);
                if ( interaction )
                    entry.beforeSelected = interaction->isSelected;
            }
            continue;
        }
        if ( const auto& timing = change.m_timing ) {
            auto entity = change.m_entity;
            if ( !timing->m_before ) {
                // 此时所有类别已复核完毕。先预留实体槽以确定回执中的会话 ID。
                entity               = ctx.timelineRegistry.create();
                plan.m_newIds[index] = Editor::chartTimingId(
                    plan.m_generation, entt::to_integral(entity));
            }
            // 历史持有完整快照，删除后重做或撤销时都无需再查旧元数据。
            // 实体的版本已冻结，目标定位与时间点显示顺序无关。
            timingEntries.push_back(
                { entity, timing->m_before, timing->m_after });
            continue;
        }
        BatchNoteAction::Entry entry{ .entity = change.m_entity };
        if ( !change.m_properties.empty() ) {
            // 一次生成父子快照，没有新的实体或选择状态需要处理。
            entry.before = reg.get<const NoteComponent>(change.m_entity);
            noteFlags |=
                appendPropertyEntries(reg, change, std::move(entry), entries);
            continue;
        }
        // 草稿由 BatchNoteAction 标记侧车同步，正式物件另行标记谱面变更。
        // 纯草稿修改仍会推进编辑历史，正式音符保存和打击事件不需要重建。
        if ( !change.m_draft ) noteFlags |= BeatmapMutationFlags::Objects;
        if ( change.m_before && !change.m_copy ) {
            entry.before = reg.get<const NoteComponent>(change.m_entity);
        } else {
            entry.entity = reg.create();
            // 副本和普通创建使用相同的回执索引，ID 由历史动作正式分配。
            created.emplace_back(index, entry.entity);
        }
        // 复制完整当前组件应用更新，可保留预览不暴露的注释、采样和配色。
        // 新建走默认组件，与既有普通 Note 动作一致，不继承用户当前画笔。
        if ( change.m_after ) {
            // 复制读取动作之前的源属性，即使本批也修改或删除了该源。
            // 源的完整有效组件快照此时仍存在，所有条目准备后才执行历史。
            entry.after = change.m_copy
                              ? reg.get<const NoteComponent>(change.m_entity)
                              : entry.before.value_or(NoteComponent{});
            entry.after->m_type       = change.m_type;
            entry.after->m_isDraft    = change.m_draft;
            entry.after->m_timestamp  = change.m_after->m_time;
            entry.after->m_duration   = change.m_after->m_duration;
            entry.after->m_trackIndex = change.m_after->m_lane;
            entry.after->m_dtrack     = change.m_after->m_trackDelta;
            // 删除会移除选择组件；撤销时用下方快照恢复，仅改几何时保持原选择。
        } else if ( const auto* interaction =
                        reg.try_get<const InteractionComponent>(
                            entry.entity) ) {
            entry.beforeSelected = interaction->isSelected;
        }
        // 同一历史条目序列包含所有根和折线子项，保证撤销不会看到部分折线。
        if ( change.m_type == NoteType::POLYLINE ) {
            appendPolylineEntries(reg, change, std::move(entry), entries);
        } else {
            entries.push_back(std::move(entry));
        }
    }
    // 一个动作只推进一次编辑修订；索引、脏标记和撤销均走既有编辑器路径。
    // 全部未改变的父级在预览排除；部分无变化的父仍保留可查询的回执。
    // 无需归并多条独立历史，下一次 Undo 直接取到整个批次。
    const bool changesTimeline = !timingEntries.empty();
    // 单领域沿用原生批量动作，跨域使用复合动作统一交付变更类别。
    // 属性批次沿用正式物件标脏流程，下一次逻辑同步会更新保存数据和打击音缓存。
    // 合并的标志也交给撤销和重做复用，恢复以前的绑定后播放侧收到同类更新。
    std::vector<std::unique_ptr<IEditorAction>> actions;
    // 玩家宽度先确立，后续采样动作的相对轨与该宽度一致。
    // 逆序撤销先回退样本动作，再用迁移表恢复其他对象及原玩家宽度。
    if ( settings && settings->m_before.m_player != settings->m_after.m_player )
        actions.push_back(
            std::make_unique<TrackCountAction>(settings->m_before.m_player,
                                               settings->m_after.m_player,
                                               settings->m_sampleTracks));
    if ( !entries.empty() )
        actions.push_back(std::make_unique<BatchNoteAction>(
            std::move(entries), "MCP Chart Edit", noteFlags));
    if ( changesTimeline )
        actions.push_back(std::make_unique<BatchTimelineAction>(
            std::move(timingEntries), "MCP Chart Edit"));
    if ( !sampleEntries.empty() )
        actions.push_back(std::make_unique<BatchSampleAction>(
            std::move(sampleEntries), "MCP Chart Edit"));
    if ( settings ) {
        const auto& before = settings->m_before;
        const auto& after  = settings->m_after;
        // 先让各对象动作生成最终实体状态，再提交显式宽度。
        // 历史栈只有一个入口，撤销按相反顺序同步各区域的数据。
        // 显式 BGM 宽度在事件放置后提交，不让 BatchSampleAction
        // 的自动扩轨覆盖它。
        // 批量样本动作能自动扩展 BGM
        // 区，但撤销本复合动作必须恢复显式设置前的宽度。
        if ( before.m_bgm != after.m_bgm )
            actions.push_back(std::make_unique<BgmTrackCountAction>(
                before.m_bgm, after.m_bgm));
        // 草稿动作先移动或删除待移除轨上的物件，再应用最终宽度。
        // 逆序撤销先恢复宽度，让旧草稿能够放回原负轨。
        // 编辑历史统一同步侧车，一次只编码已经成对变更的物件和宽度。
        if ( before.m_draft != after.m_draft )
            actions.push_back(std::make_unique<DraftTrackCountAction>(
                before.m_draft, after.m_draft));
        // 普通文本动作不影响轨道和播放。放在末尾后仍由复合历史一起恢复。
        if ( std::tie(before.m_title,
                      before.m_titleUnicode,
                      before.m_author,
                      before.m_difficulty) != std::tie(after.m_title,
                                                       after.m_titleUnicode,
                                                       after.m_author,
                                                       after.m_difficulty) ||
             hasFormatChanges(*settings) )
            actions.push_back(std::make_unique<ChartMetadataAction>(
                before, after, settings->m_format));
    }
    // 在已确定对象动作和布局后建立批注历史；撤销按相反方向恢复整个批次。
    // 每条动作复用编辑器的批注缓存和持久化标志，只有最外层推进谱面修订。
    // 不走单项 UI 入栈入口，否则会把一个 MCP 事务拆成多个可撤销动作。
    // 目标已经移动或删除后才应用批注列表。复合动作完成后统一通知观察者。
    // 撤销依旧按原模型恢复曾经失去目标的旧批注，不重查它曾依附的物件。
    // 新增排在修改和删除之后，使已满批注表在任一子动作执行后都不超过上限。
    // 历史反向执行时先撤销新建，再恢复被删项，同样留出容量。
    std::vector<std::unique_ptr<IEditorAction>> newAnnotationActions;
    for ( std::size_t index = 0; index < plan.m_changes.size(); ++index ) {
        const auto& change = plan.m_changes[index];
        if ( !change.m_annotation || change.m_unchanged ) continue;
        const auto& annotation = *change.m_annotation;
        auto        after      = annotation.m_after;
        if ( !annotation.m_before ) {
            // 所有领域均验证通过后才分配身份；重做和重复提交沿用此 ID。
            after->m_id          = makeNoteCollaborationId();
            plan.m_newIds[index] = after->m_id;
        }
        auto& destination =
            annotation.m_before ? actions : newAnnotationActions;
        destination.push_back(
            makeBeatmapAnnotationAction(annotation.m_before,
                                        std::move(after),
                                        "MCP Chart Annotation Edit"));
    }
    // 一个批次可以把批注插在音符动作之前传入，但落盘逻辑不依赖请求顺序。
    // 边界复核失败时，相关 ID 不会被生成、更不会被登记成历史动作。
    // 实际执行顺序只用于容量约束，ID 回执永远按原操作下标关联调用方。
    // 同一旧 ID 预览时已确认只有一个写入者，动作重排不会改变任意批注的终态。
    std::move(newAnnotationActions.begin(),
              newAnnotationActions.end(),
              std::back_inserter(actions));
    // 各子动作延迟到本条历史执行，音频同步和布局扩展都包含在同一修订。
    // 子动作只负责写入和标脏，外层命令统一同步时间线，观察者不会收到中间结果。
    auto action = actions.size() == 1
                      ? std::move(actions.front())
                      : std::make_unique<CompositeEditorAction>(
                            std::move(actions), "MCP Chart Edit");
    ctx.actionStack.pushAndExecute(std::move(action), ctx);
    if ( changesTimeline ) {
        // 时间线注册表信号标脏滚动缓存；拍网格的红线指针由会话重新抓取。
        ctx.isBpmEventsDirty = true;
    }
    // 采样排序由 BatchSampleAction 标记失效，播放与存档通过现有采样同步读取。
    // 这里不重复建立音频时间线，也不把采样锚点和整数偏移写回成一个字段。
    // 音符动作分配新 ID，采样和时间线的回执身份已在动作构造时确定。
    // 草稿同步按已分配的根和子段 ID 复用实体，回执仍可从本批句柄读回。
    // 它们写入同一个按原始操作排列的回执，不需要遍历注册表恢复顺序。
    for ( const auto& [index, entity] : created )
        plan.m_newIds[index] =
            reg.get<const NoteComponent>(entity).m_collaborationId;
    // 回执记录动作实际入栈后的修订，不让客户端从预览修订推测执行成功。
    // 完成标志在此之后发布，查询不会读到未生成的对象映射。
    plan.m_resultRevision = ctx.actionStack.captureSaveRevision();
    plan.finish(EditState::Succeeded);
}
}  // namespace MMM::Logic
