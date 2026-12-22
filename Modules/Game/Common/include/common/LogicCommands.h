#pragma once

#include "common/ComparisonCanvas.h"

#include "common/AutoSaveTypes.h"
#include "common/LogicCommandFwd.h"

#include "common/ChartObjectKind.h"
#include "common/EditTool.h"
#include "common/NoteColor.h"
#include "common/NotePaletteStroke.h"
#include "common/ObjectDeletion.h"
#include "common/SelectionOperation.h"
#include "common/walkthrough/ComposeLessonNotes.h"
#include "config/EditorConfig.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include "mmm/beatmap/BmsPackageAlignmentMode.h"
#include "mmm/beatmap/MalodyMode.h"
#include "mmm/metadata/BaseMapMeta.h"
#include "mmm/metadata/TimingMetadata.h"
#include "mmm/project/AudioTrackConfig.h"
#include "mmm/project/AudioTrackType.h"
#include "mmm/timing/Timing.h"
#include "mmm/timing/TimingTemplate.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <entt/entity/entity.hpp>
#include <glm/glm.hpp>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

// 前置声明
namespace MMM
{
class BeatMap;
class Project;
}  // namespace MMM

namespace MMM::Logic
{

/**
 * @brief 更新编辑器配置指令
 */
struct CmdUpdateEditorConfig {
    Config::EditorConfig config;
};

/**
 * @brief 更新视口尺寸指令
 */
struct CmdUpdateViewport {
    std::string cameraId;
    float       width;
    float       height;

    /// @brief 含选项时创建或更新对比视口，零尺寸保留当前尺寸。
    std::optional<Common::ComparisonCanvasSettings> comparison{};
    /// @brief 关闭对比视口，释放相机与专属同步缓冲。
    bool closeComparison{ false };
};

/**
 * @brief 设置播放状态指令
 */
struct CmdSetPlayState {
    bool isPlaying;
};

/// @brief 创作教学当前允许的用户播放与定位方式。
enum class ComposeLessonInputMode : std::uint8_t {
    Off,           ///< 未运行创作教学，保持普通编辑行为。
    AutoPlayback,  ///< 首播或复播由教学驱动，忽略用户暂停和定位。
    Practice,      ///< 写谱可自行播放；定位和播放都限定在当前段落。
};

/// @brief 只对目标谱面会话生效的创作教学输入范围。
struct CmdSetComposeLessonInputLimit {
    ComposeLessonInputMode mode{ ComposeLessonInputMode::Off };
    double                 begin{ 0.0 };  ///< 段落音频时间起点，单位秒。
    double                 end{ 0.0 };    ///< 段落音频时间终点，单位秒。
};

/**
 * @brief 加载新谱面指令
 */
struct CmdLoadBeatmap {
    std::shared_ptr<MMM::BeatMap> beatmap;
};

/**
 * @brief 设置悬停实体指令
 */
struct CmdSetHoveredEntity {
    entt::entity entity;    // 如果为 entt::null 则表示取消悬停
    uint8_t      part;      // 悬停的具体部位 (HoverPart)
    int          subIndex;  // 悬停的具体子索引
    /// @brief 实体所在的独立 ECS 注册表。
    ChartObjectKind kind{ ChartObjectKind::PlayerNote };
    /// @brief 悬浮所属主画布；为空时兼容旧入口并路由到活动会话。
    std::string cameraId;
};

/**
 * @brief 选择实体指令
 */
struct CmdSelectEntity {
    entt::entity entity;
    bool         clearOthers;
    /// @brief 实体所在的独立 ECS 注册表。
    ChartObjectKind kind{ ChartObjectKind::PlayerNote };
    /// @brief 显式集合操作；为空时保留经典 clearOthers 与 Ctrl 切换语义。
    std::optional<SelectionOperation> selectionOperation;
};

/**
 * @brief 开始拖拽指令
 */
struct CmdStartDrag {
    entt::entity entity;
    std::string  cameraId;
    bool         isCtrlDown{ false };
    /// @brief 实体所在的独立 ECS 注册表。
    ChartObjectKind kind{ ChartObjectKind::PlayerNote };
    /// @brief 按下瞬间命中的部位；缺省时兼容非画布调用方的悬停状态。
    std::optional<std::uint8_t> hitPart;
    /// @brief 按下瞬间命中的折线子项索引，与 hitPart 一起锁定手势目标。
    std::optional<std::int32_t> hitSubIndex;
    /// @brief 触控节点起笔的身份校验；零值保留经典调用行为。
    std::uint64_t hitNodeToken{};
};

/**
 * @brief 更新拖拽位置指令
 */
struct CmdUpdateDrag {
    std::string cameraId;
    float       mouseX;
    float       mouseY;
    bool        isCtrlDown{ false };
};

/**
 * @brief 结束拖拽指令
 */
struct CmdEndDrag {
    std::string cameraId;
    /// @brief 输入被系统或导航手势接管时恢复预览，不新增撤销历史。
    bool cancel{ false };
};

/// @brief 将项目音频资源作为自动采样放入主画布 BGM 轨道区。
struct CmdCreateAudioSample {
    /// @brief 项目内稳定音频资源 ID。
    std::string audioResourceId;

    /// @brief 接收放置操作的主画布 ID。
    std::string cameraId;

    /// @brief 鼠标相对画布的横坐标。
    float mouseX{ 0.0F };

    /// @brief 鼠标相对画布的纵坐标。
    float mouseY{ 0.0F };

    /// @brief 是否临时禁用分拍吸附。
    bool isCtrlDown{ false };
};

/// @brief 原子更新一个自动采样的精确属性。
struct CmdUpdateAudioSampleProperties {
    /// @brief 自动采样在独立 Registry 中的实体。
    entt::entity entity{ entt::null };

    /// @brief 项目资源 ID 或待兼容解析的已有资源引用。
    std::string audioResourceId;

    /// @brief 相对玩家轨道区的零基 BGM 轨道索引。
    std::int32_t bgmLane{ 0 };

    /// @brief 相对锚点的有符号毫秒偏移。
    std::int64_t offsetMs{ 0 };

    /// @brief 自动采样物件音量。
    float volume{ 1.0F };
};

/// @brief 对一个已锁定的合法折线节点执行局部删除。
/// @details 沿用现有橡皮擦的断开路径语义，不重连左右余段。
struct CmdDeletePolylineNode {
    /// @brief 目标父实体，不能使用另一注册表中的同号句柄。
    entt::entity entity{ entt::null };
    /// @brief 玩家与草稿沿用各自编辑权限。
    ChartObjectKind kind{ ChartObjectKind::PlayerNote };
    /// @brief 节点索引必须与稳定令牌同时匹配。
    int subIndex{ -1 };
    /// @brief 菜单打开时冻结，节点被替换后拒绝旧命令。
    std::uint64_t nodeToken{};
};

/// @brief 将单个谱面物件移动到精确秒时间戳。
struct CmdUpdateObjectTimestamp {
    /// @brief 目标物件在对应独立 Registry 中的实体。
    entt::entity entity{ entt::null };

    /// @brief 目标物件所在的独立 ECS 注册表。
    ChartObjectKind kind{ ChartObjectKind::PlayerNote };

    /// @brief 新的非负物件起始时间，单位秒。
    double timestamp{ 0.0 };
};

/// @brief 更新主画布单个玩家绑定或自动采样的物件音量。
struct CmdUpdateObjectSampleVolume {
    /// @brief 目标物件在对应独立 Registry 中的实体。
    entt::entity entity{ entt::null };

    /// @brief 目标物件所在的独立 ECS 注册表。
    ChartObjectKind kind{ ChartObjectKind::PlayerNote };

    /// @brief Polyline 子物件索引；负值表示玩家物件本体或自动采样。
    std::int32_t subIndex{ -1 };

    /// @brief 要写入物件的非负音量倍率。
    float volume{ 1.0F };
};

/// @brief 批量更新当前选中物件所含音频绑定的音量。
struct CmdUpdateSelectedObjectSampleVolume {
    /// @brief 要写入全部受支持选中物件的非负音量倍率。
    float volume{ 1.0F };
};

/**
 * @brief 设置鼠标在视口中的位置指令
 */
struct CmdSetMousePosition {
    std::string cameraId;
    float       mouseX;
    float       mouseY;
    float       viewportWidth{ 0.0f };   ///< 视口宽度 (用于边缘滚动计算)
    float       viewportHeight{ 0.0f };  ///< 视口高度 (用于边缘滚动计算)
    bool        isHovering;
    bool        isDragging{ false };
    double      hoverTime{ -1.0 };  ///< 可选：直接指定悬停时间 (如果 >= 0)
    /// @brief 鼠标已由 UI 从真实视口逆投影到平面逻辑坐标。
    /// @note 平面坐标可能超出原二维视口；isHovering 已表示真实窗口边界。
    /// @note 启用时要求视口尺寸有限且为正，屏幕边缘滚动由 UI 按真实位置处理。
    bool isUnprojected{ false };
};

/**
 * @brief 开始框选指令
 */
struct CmdStartMarquee {
    std::string cameraId;
    float       mouseX;
    float       mouseY;
    bool        isCtrlDown{ false };
    /// @brief 本次框选锁存的集合操作；为空时沿用经典追加修饰键。
    std::optional<SelectionOperation> selectionOperation;
    /// @brief 可取消的触摸事务保存旧选择；桌面默认不承担复制成本。
    bool captureSelectionForCancel{ false };
};

/**
 * @brief 更新框选指令
 */
struct CmdUpdateMarquee {
    float mouseX;
    float mouseY;
};

/**
 * @brief 结束框选指令
 */
struct CmdEndMarquee {
    /// @brief 恢复起框前的选择及框序列，仅对保存了检查点的事务生效。
    bool cancel{ false };
};

/**
 * @brief 移除指定位置的框选区域
 */
struct CmdRemoveMarqueeAt {
    std::string cameraId;
    float       mouseX;
    float       mouseY;
};

/**
 * @brief 开始画笔操作指令
 */
struct CmdStartBrush {
    std::string cameraId;     ///< 发起画笔操作的视口 ID
    float       mouseX;       ///< 鼠标相对于视口的 X 坐标
    float       mouseY;       ///< 鼠标相对于视口的 Y 坐标
    bool        isShiftDown;  ///< 当前 Shift 键是否按下 (用于创建 Hold)
    bool        isCtrlDown;   ///< 当前 Ctrl 键是否按下 (用于禁用磁吸)
    /// @brief 练习新建独立物件时禁用从已有物件续接，避免失败手势改动原谱面。
    bool createStandalone{ false };
    /// @brief 纯鼠标临时忽略吸附时连起笔也使用连续时间；旧入口默认保持原行为。
    bool bypassSnapAtStart{ false };
    /// @brief 固定起轨且仅创建单键或长条；默认关闭，保留自由画笔与折线语义。
    /// 起笔时锁存，后续更新不依赖设备类型或实时键盘状态。
    bool m_noteHoldOnly{ false };
    /// @brief 续写只预览，释放时把删除与创建合成一次事务；旧入口默认关闭。
    /// 取消不改动注册表、撤销栈或重做栈，期间发生其他编辑则拒绝过期提交。
    bool m_transactionalResume{ false };
    /// @brief 新持续段须拖到不同吸附线；关闭或临时绕过吸附时允许连续时间。
    /// 默认关闭以保持旧方案解释，起笔后由会话锁存而不读取 UI 方案身份。
    bool m_requireSnappedHoldDrag{ false };
};

/**
 * @brief 更新画笔操作指令
 */
struct CmdUpdateBrush {
    std::string cameraId;     ///< 更新画笔操作的视口 ID
    float       mouseX;       ///< 鼠标相对于视口的 X 坐标
    float       mouseY;       ///< 鼠标相对于视口的 Y 坐标
    bool        isShiftDown;  ///< 当前 Shift 键是否按下 (用于创建 Hold)
    bool        isCtrlDown;   ///< 当前 Ctrl 键是否按下 (用于禁用磁吸)
};

/**
 * @brief 结束画笔操作指令
 */
struct CmdEndBrush {
    std::string cameraId;
    /// @brief 为 true 时丢弃当前临时画笔，不创建物件或撤销记录。
    bool cancel{ false };
    /// @brief 与起笔策略配对；独立放置不自动合并附近已有物件。
    bool createStandalone{ false };
    /// @brief 本轮教学步骤的唯一身份；零表示普通绘制，不参与引导回退。
    std::uint64_t walkthroughToken{ 0 };
    /// @brief 折线教学要求的最少最终子段数；普通绘制保持零。
    std::uint8_t walkthroughMinimumSubNotes{ 0 };
    /// @brief 纯鼠标取消时精确恢复本笔续写前的临时删除，旧入口默认不启用。
    bool restoreReplacedObjectOnCancel{ false };
};

/**
 * @brief 开始擦除操作指令
 */
struct CmdStartErase {
    std::string cameraId;
    bool        isShiftDown{ false };  ///< Shift 按下时整体删除 Polyline
};

/**
 * @brief 更新擦除操作指令
 */
struct CmdUpdateErase {
    std::string cameraId;
    float       mouseX;
    float       mouseY;
    bool        isShiftDown{ false };  ///< Shift 按下时整体删除 Polyline
};

/**
 * @brief 结束擦除操作指令
 */
struct CmdEndErase {
    std::string cameraId;
};


/**
 * @brief 更新轨道数量指令
 */
struct CmdUpdateTrackCount {
    int32_t trackCount;
};

/// @brief 更新持久化 BGM 轨道数量指令。
struct CmdUpdateBgmTrackCount {
    int32_t bgmTrackCount;  ///< 目标持久化 BGM 轨道数量。
    /// @brief 设置页命令绑定的载图实例；其它命令调用方沿用默认路由。
    std::optional<std::weak_ptr<const ::MMM::BeatMap>> settingsSource{};
};

/// @brief 更新当前谱面独占草稿区的持久化轨道数量。
struct CmdUpdateDraftTrackCount {
    int32_t draftTrackCount;  ///< 目标持久化草稿轨道数量。
    /// @brief 设置页命令绑定的载图实例；其它命令调用方沿用默认路由。
    std::optional<std::weak_ptr<const ::MMM::BeatMap>> settingsSource{};
};

/**
 * @brief 跳转时间指令
 */
struct CmdSeek {
    /// @brief 目标音频时间，单位为秒。
    double time;

    /// @brief 是否为拖动进度条期间的连续预览请求。
    bool isScrubbing{ false };
    /// @brief 可选谱面实例约束；零保留既有全局定位，非零拒绝切谱后的旧命令。
    std::uintptr_t beatmapInstanceId{ 0 };
};

/// @brief 在逻辑线程一次性截取指定教学段落的正式轨道根物件。
/// @warning 仅在创作教程进入编辑阶段或对象变更时投递；处理时遍历 ECS，
/// 不允许随普通帧轮询。结果通过发布标志无阻塞交给 UI。
struct CmdCaptureComposeLessonNotes {
    double                                m_begin{ 0.0 };  ///< 起点，单位秒。
    double                                m_end{ 0.0 };    ///< 终点，单位秒。
    std::shared_ptr<ComposeLessonCapture> m_result;  ///< 跨线程一次性结果。
};

/**
 * @brief 设置播放速度指令
 */
struct CmdSetPlaybackSpeed {
    double speed;
};

/// @brief 设置全局预览播放音高，不修改谱面资源配置。
struct CmdSetPlaybackPitch {
    double semitones;  ///< 相对原音高的半音偏移。
};

/// @brief Key 音所在的画布轨道区域。
enum class KeySoundTrackArea : std::uint8_t {
    Player,  ///< 玩家操作轨道区。
    Draft,   ///< 当前谱面的草稿轨道区。
    Bgm      ///< 自动采样 BGM 轨道区。
};

/// @brief 玩家打击音效的资源绑定类别。
enum class KeySoundEffectGroup : std::uint8_t {
    Unbound,  ///< 未绑定音效文件，使用皮肤默认音效。
    Bound     ///< 已绑定项目音效文件。
};

/// @brief 设置单条玩家、草稿或 BGM 轨道的运行时 Key 音静音状态。
struct CmdSetKeySoundTrackMute {
    /// @brief 目标轨道区域。
    KeySoundTrackArea area{ KeySoundTrackArea::Player };

    /// @brief 区域内零基轨道索引。
    std::uint32_t trackIndex{ 0U };

    /// @brief 是否静音。
    bool muted{ false };
};

/// @brief 设置单条玩家、草稿或 BGM 轨道的运行时 Key 音增益。
struct CmdSetKeySoundTrackGain {
    /// @brief 目标轨道区域。
    KeySoundTrackArea area{ KeySoundTrackArea::Player };

    /// @brief 区域内零基轨道索引。
    std::uint32_t trackIndex{ 0U };

    /// @brief 非负线性增益；音频层负责限制到支持范围。
    float gain{ 1.0F };
};

/// @brief 设置一类玩家打击音效的实时线性增益。
struct CmdSetKeySoundEffectGroupGain {
    /// @brief 目标资源绑定类别。
    KeySoundEffectGroup group{ KeySoundEffectGroup::Unbound };

    /// @brief 非负线性增益；音频层负责限制到支持范围。
    float gain{ 1.0F };
};

/// @brief 设置整个草稿轨道区的运行时 Key 音静音状态。
struct CmdSetDraftKeySoundAreaMute {
    /// @brief 是否静音。
    bool muted{ false };
};

/// @brief 设置整个 BGM 轨道区的运行时 Key 音静音状态。
struct CmdSetBgmKeySoundAreaMute {
    /// @brief 是否静音。
    bool muted{ false };
};

/**
 * @brief 切换编辑工具指令
 */
struct CmdChangeTool {
    EditTool tool;
};

/// @brief 设置画笔当前使用的自定义音符颜色。
struct CmdSetBrushNoteColor {
    /// @brief 要修改的音符颜色槽位。
    NoteColorSlot slot;
    /// @brief 自定义颜色；为空时新建物件继续跟随活动方案。
    std::optional<glm::vec4> color;
    /// @brief 是否把此槽作为新建物件的显式颜色；恢复调色盘快照时为 false。
    bool applyToNewNotes{ true };
};

/// @brief 将自定义音符颜色应用到当前选中物件。
struct CmdApplyNoteColorToSelection {
    /// @brief 要修改的音符颜色槽位。
    NoteColorSlot slot;
    /// @brief 自定义颜色；为空时清除该槽位并回退到皮肤默认色。
    std::optional<glm::vec4> color;
};

/// @brief 对当前选区一次性更新键音，未提交的字段按物件分别保留。
/// @details 零是明确的“未设置”，与多选时不修改该列的空值不同。
struct CmdApplyNoteHitSoundToSelection {
    /// @brief 采样组序号，1～3 依次对应 Normal、Soft、Drum。
    std::optional<int> m_bank{};
    /// @brief 单选音色的序号，1～4 对应基础音、口哨、镲、拍手。
    std::optional<int> m_sound{};
};

/// @brief 设置颜色画笔使用的完整方案，不把方案值视为物件显式染色。
struct CmdSetBrushNotePalette {
    /// @brief 完整方案颜色表，顺序与 NoteColorSlot 一致。
    std::array<glm::vec4, NOTE_COLOR_SLOT_COUNT> colors;
    /// @brief 选择新方案时清除显式绘制色；仅刷新颜色画笔时保留。
    bool resetDrawColors{ true };
};

/// @brief 设置画笔新建物件使用的项目音频资源。
struct CmdSetBrushAudioResource {
    /// @brief 项目内稳定音频资源 ID；空字符串表示清除选择。
    std::string audioResourceId;

    /// @brief 所选资源类型，用于限制玩家物件只能绑定 Effect。
    ::MMM::AudioTrackType audioTrackType{ ::MMM::AudioTrackType::Effect };

    /// @brief 新建玩家物件绑定或自动采样使用的物件音量倍率。
    float volume{ 1.0F };

    /// @brief 发出选择命令的项目实例，空值为非项目工具入口。
    std::optional<std::uint64_t> projectGeneration;
};

/// @brief 将完整音符调色盘应用到当前选中物件。
struct CmdApplyNotePaletteToSelection {
    /// @brief 完整自定义颜色表，顺序与 NoteColorSlot 一致。
    std::array<glm::vec4, NOTE_COLOR_SLOT_COUNT> colors;
    /// @brief 明确清除选区全部配色，默认保持桌面完整填色语义。
    bool m_clear{};
    /// @brief 移动显式确认入口额外复核播放和专业模式，不影响旧桌面入口。
    bool m_touch{};
};

/// @brief 将当前画笔调色盘应用到指定音符物件。
struct CmdApplyBrushPaletteToEntity {
    /// @brief 默认单目标沿用桌面连续染色语义。
    entt::entity entity{ entt::null };
    /// @brief 显式批次只在正常释放提交，一次命令形成一次颜色历史。
    std::optional<NotePaletteStroke> m_stroke;
};

/// @brief 清除指定音符物件的自定义配色覆写。
struct CmdClearNoteColorOverrides {
    /// @brief 目标音符实体。
    entt::entity entity{ entt::null };
};

/// @brief 清除当前谱面全部正式音符及折线子段的自定义颜色。
struct CmdClearAllNoteColorOverrides {};

/**
 * @brief 撤销指令
 */
struct CmdUndo {
    /// @brief 非零时只回滚对应教学创建，不执行普通栈顶撤销。
    std::uint64_t walkthroughToken{ 0 };
    /// @brief 显式撤销的原始画布；关闭后丢弃，空值沿用桌面活动会话。
    std::string cameraId;
};

/**
 * @brief 重做指令
 */
struct CmdRedo {
    /// @brief 触摸历史动作的画布身份；空值保留桌面活动会话路由。
    std::string cameraId;
};

/**
 * @brief 复制指令
 */
struct CmdCopy {};

/**
 * @brief 粘贴指令
 */
struct CmdPaste {
    /// @brief 是否在粘贴出的物件上立即应用轨道镜像。
    bool m_mirrored{ false };

    /// @brief 是否在粘贴后清空旧选择并选中新粘贴出的物件。
    bool m_selectPastedObjects{ false };
    /// @brief 显式粘贴锚点（秒）；为空时沿用用户的播放头或鼠标位置偏好。
    /// @details 上下文菜单锁存可见吸附线，避免执行时重新读取移动后的鼠标。
    std::optional<double> m_targetTime;
};

/// @brief 外部 Note 请求只在服务和会话执行文件中展开。
struct ChartNoteJob;

/// @brief 将一次显式创建移交给目标会话的撤销事务。
struct CmdInsertChartNote {
    /// @brief 请求生命周期与排队命令一致；丢弃时关闭未完成回执。
    std::shared_ptr<ChartNoteJob> m_job;
};

/// @brief 外部编辑计划及其执行回执在逻辑模块内定义。
struct ChartEditJob;

/// @brief 把已预览的 Note/Hold 变更交给会话，一次生成整批撤销项。
struct CmdApplyChartEdit {
    /// @brief 排队期间保活计划与回执，命令丢弃时结束未完成回执。
    std::shared_ptr<ChartEditJob> m_job;
};

/**
 * @brief 剪切指令
 */
struct CmdCut {};

/**
 * @brief 删除选中物件指令
 */
struct CmdDeleteSelected {
    /// @brief 空值保留桌面选择／悬浮语义；有值时仅删除明确目标。
    /// 空列表是无操作，不允许回退选择，也不为预览创建中间历史。
    std::optional<ObjectDeletion> m_objects;
};

/// @brief 删除创作教学红框指定的错误根物件，避免普通撤销误伤其它编辑。
struct CmdRemoveComposeLessonNote {
    entt::entity    entity{ entt::null };      ///< 本次查询取得的根实体。
    std::uintptr_t  beatmapInstanceId{ 0 };    ///< 限定当前谱面实例。
    std::uint64_t   composeNoteRevision{ 0 };  ///< 防止旧框删除后续更正的物件。
    double          timestamp{ 0.0 };          ///< 防止旧反馈删除已移动的实体。
    int             track{ 0 };                ///< 查询时的玩家轨道。
    ::MMM::NoteType type{ ::MMM::NoteType::NOTE };  ///< 查询时的根类型。
};

/**
 * @brief 镜像选中物件指令
 */
struct CmdMirrorSelected {};

/**
 * @brief 对齐选中物件至常用分拍指令
 */
struct CmdAlignSelectedToCommonBeats {};

/// @brief 全选命令的轨道区范围。
enum class SelectAllScope : std::uint8_t {
    /// @brief 只选中鼠标最后所在轨道区的可编辑物件。
    CurrentTrackArea,

    /// @brief 选中所有轨道区的可编辑物件。
    AllTrackAreas,
};

/// @brief 全选指令。
struct CmdSelectAll {
    /// @brief 本次全选覆盖的轨道区范围。
    SelectAllScope scope{ SelectAllScope::CurrentTrackArea };
};

/// @brief 本次保存对全局格式偏好的覆写方式。
enum class BeatmapSaveFormatOverride : std::uint8_t {
    /// @brief 使用编辑器设置中的保存格式偏好。
    Configured,
    /// @brief 仅本次保留当前谱面的原始格式。
    Original,
    /// @brief 仅本次将当前谱面保存为 MMM 格式。
    ForceMMM,
};

/// @brief 保存谱面指令。
struct CmdSaveBeatmap {
    /// @brief 是否允许覆盖哈希已变化或未知的强制 MMM 保存目标。
    bool allowExternallyModifiedOverwrite{ false };

    /// @brief 本次保存的格式覆写，不修改全局设置。
    BeatmapSaveFormatOverride formatOverride{
        BeatmapSaveFormatOverride::Configured
    };

    /// @brief 保存来源，用于选择自动保存调度和 UI 反馈策略。
    BeatmapSaveKind kind{ BeatmapSaveKind::Manual };
};

/**
 * @brief 另存为谱面指令
 */
struct CmdSaveBeatmapAs {
    /// @brief 导出 MC 时临时覆盖的 Malody 模式；其它格式忽略。
    std::optional<MMM::MalodyMode> malodyExportMode;

    /// @brief 导出 MC 时是否写入上架皮肤 mode_ext。
    bool addStoreModeExtForMalodyExport{ false };

    /// @brief BMS 单文件导出时整体后移事件对齐首拍，不允许改写音频文件。
    /// @note false 保持原时间位置；非 BMS 家族格式忽略本字段。
    bool bmsShiftEventsToGrid{ true };

    /// @brief 显式启用有损 MyO2 吸附；默认保留变速及物件的原精度。
    bool bmsMyO2Grid{ false };

    /// @brief 导出目标路径，使用 UTF-8 编码。
    std::string path;
};

/// @brief 将当前谱面导出为单谱面 RM/IMD 资源包。
struct CmdExportImdPackage {
    /// @brief 资源包输出路径，使用 UTF-8 编码。
    std::string path;

    /// @brief 打开资源包选择器时的项目实例。
    std::optional<std::uint64_t> projectGeneration;
};

/// @brief 打包转换时临时覆盖单个谱面的基础元数据。
struct PackageBeatmapMetadataOverride {
    /// @brief 项目相对谱面路径，使用 UTF-8 编码。
    std::string relativePath;

    /// @brief 转换导出时使用的基础谱面元数据。
    MMM::BaseMapMeta baseMeta;
};

/**
 * @brief 打包谱面指令
 */
struct CmdPackBeatmap {
    /// @brief 打包输出路径，使用 UTF-8 编码。
    std::string exportPath;

    /// @brief 需要写入包内的项目相对文件路径列表，使用 UTF-8 编码。
    std::vector<std::string> selectedProjectRelativePaths;

    /// @brief 仅由谱面覆盖音效自动选中的路径，写包前消失时可以跳过。
    /// @note 这是已选列表的子集，不能借此添加文件；同路径有强依赖时不列入。
    /// 显式选择的普通资源仍走原来的文件完整性检查。
    std::vector<std::string> optionalProjectRelativePaths;

    /// @brief 是否将转换出的目标谱面文件保存回项目目录。
    bool saveConvertedBeatmapsToProject{ false };

    /// @brief MCZ 打包时是否额外在包内写入旧皮肤兼容的 IMD 谱面。
    bool includeLegacyImdBeatmapsInPackage{ false };

    /// @brief MCZ 打包时是否为写出的 MC 谱面写入上架皮肤 mode_ext。
    bool addStoreModeExtForMalodyExport{ false };

    /// @brief MCZ 打包时是否删除 Main 音轨自动采样的 vol 字段。
    bool stripMainAudioVolumeFromMalodyExport{ false };

    /// @brief MCZ 打包时是否把非 OGG Main 音频和首 BPM 红线对齐到原点。
    bool alignNonOggMainAudioToOrigin{ false };

    /// @brief MCZ 包内 MC 谱面统一使用的 Malody 模式；其它包格式忽略。
    std::optional<MMM::MalodyMode> malodyExportMode;

    /// @brief BMS 两种对齐策略始终互斥，默认后移 BGM 与物件承担位移。
    /// @note 非 BMS 资源包忽略本字段，不能叠加两种补偿。
    MMM::BmsPackageAlignmentMode bmsAlignmentMode{
        MMM::BmsPackageAlignmentMode::ShiftEvents
    };

    /// @brief 显式启用有损 MyO2 吸附；默认保真且不修改源项目。
    bool bmsMyO2Grid{ false };

    /// @brief 转换指定谱面时临时覆盖的元数据列表。
    std::vector<PackageBeatmapMetadataOverride> metadataOverrides;

    /// @brief 文件候选扫描所属的项目实例。
    std::optional<std::uint64_t> projectGeneration;
};

/// @brief 滚轮指令的处理意图。
enum class ScrollCommandIntent {
    /// @brief 按滚轮增量移动画布时间。
    MoveTimeline,

    /// @brief 只应用“播放时滚动则停止播放”策略，不移动画布时间。
    ModifierAdjustment,
};

/// @brief 滚动指令（鼠标滚轮）。
struct CmdScroll {
    std::string cameraId;     ///< 接收滚轮的画布 ID。
    float       wheel;        ///< 滚轮增量。
    bool        isShiftDown;  ///< 是否按住 Shift 加速普通时间滚动。
    /// @brief 本条滚轮指令需要执行的逻辑意图。
    ScrollCommandIntent intent{ ScrollCommandIntent::MoveTimeline };
};

/// @brief 按逻辑像素增量二维平移主画布。
struct CmdPanCanvas {
    /// @brief 接收平移的主画布 ID。
    std::string cameraId;

    /// @brief 内容在屏幕上的横向逻辑像素位移。
    float deltaX{ 0.0F };

    /// @brief 内容在屏幕上的纵向逻辑像素位移。
    float deltaY{ 0.0F };

    /// @brief 产生本次输入时的视口逻辑宽度。
    float viewportWidth{ 0.0F };

    /// @brief 产生本次输入时的视口逻辑高度。
    float viewportHeight{ 0.0F };

    /// @brief 当前画布纵向渲染缩放。
    float renderScaleY{ 1.0F };
    /// @brief 直接导航的绝对缩放；零保留原鼠标平移语义，不改缓存倍率。
    float timelineZoom{ 0.0F };
    /// @brief 缩放前的双指中点纵坐标，相对于画布内容区域。
    float anchorY{ 0.0F };
    /// @brief 全部导航更新结束后清除局部缩放；配置发布必须先于此命令。
    bool finishNavigation{ false };

    /// @brief 本次触控临时取消吸附，不覆盖应用保存的滚动磁吸偏好。
    bool bypassScrollSnap{ false };

    /// @brief 预览专用范围倍率；正值启用 Preview 导航，不影响主画布缩放。
    float previewAreaRatio{ 0.0F };
    /// @brief 预览轻点按实际显示帧反投影，不消费滞后的鼠标悬浮时间。
    bool previewTap{ false };
    /// @brief 预览命令绑定谱面实例，切谱后拒绝旧手指剩余命令。
    std::uintptr_t previewInstanceId{ 0 };
    /// @brief 轻点对应快照的视觉时间，已包含有效视觉偏移。
    double previewVisualTime{ 0.0 };
};

/**
 * @brief 更新时间线事件指令
 */
struct CmdUpdateTimelineEvent {
    /// @brief 待更新的 Timeline 实体。
    entt::entity entity;
    /// @brief 新时间戳，单位秒。
    double newTime;
    /// @brief 新效果参数。
    double newValue;
    /// @brief 可选的新元数据；为空时由逻辑层保留或清理旧元数据。
    std::optional<::MMM::TimingMetadata> metadataOverride;
    /// @brief 非空时整体更新插值段落；为空时保留原段落定义。
    std::optional<::MMM::TimingInterpolation> interpolationOverride;
};

/**
 * @brief 批量更新时间线事件指令。
 */
struct CmdUpdateTimelineEvents {
    /// @brief 待合并为单个撤销步骤的 Timeline 更新列表。
    std::vector<CmdUpdateTimelineEvent> events;
};

/**
 * @brief 删除时间线事件指令
 */
struct CmdDeleteTimelineEvent {
    entt::entity entity;
};

/// @brief 将一次选择或擦除操作涉及的时间线删除合并为单条撤销记录。
struct CmdDeleteTimelineEvents {
    /// @brief 待删除实体；执行时忽略重复、失效和非 Timeline 句柄。
    std::vector<entt::entity> entities;
};

/**
 * @brief 创建时间线事件指令
 */
struct CmdCreateTimelineEvent {
    double              time;
    ::MMM::TimingEffect type;
    double              value;
    /// @brief 非空时创建一个插值段落，而非展开为独立时间点。
    std::optional<::MMM::TimingInterpolation> interpolation;
};

/**
 * @brief 原子更新 BPM 并新增或更新同时间戳的保持预设流速 SV。
 */
struct CmdUpdateBpmWithKeepSpeedSv {
    /// @brief 待更新的 BPM Timeline 实体。
    entt::entity bpmEntity{ entt::null };
    /// @brief BPM 的新时间戳，单位秒。
    double newTime{ 0.0 };
    /// @brief BPM 的新值。
    double newBpm{ 120.0 };
    /// @brief 根据预设 BPM 计算出的 Scroll 值。
    double scrollValue{ 1.0 };
};

/**
 * @brief 为选中的普通正 BPM 红线批量添加保持预设流速的 SV。
 * @details 逻辑层读取当前预设 BPM 和红线值，同时间已有普通 SV 时更新。
 * 红线保持原样，整批绿线修改共用一条撤销记录；插值段不参与补偿。
 */
struct CmdKeepSpeedForBpmEvents {
    /// @brief 当前会话的选中实体；失效句柄和非 BPM 项在执行时忽略。
    std::vector<entt::entity> bpmEntities;
};

/**
 * @brief 批量创建时间线事件指令
 */
struct CmdCreateTimelineEvents {
    /// @brief 单个待创建 Timeline 事件。
    struct Entry {
        /// @brief Timeline 时间戳，单位秒。
        double time{ 0.0 };

        /// @brief Timeline 类型。
        ::MMM::TimingEffect type{ ::MMM::TimingEffect::BPM };

        /// @brief Timeline 参数值。
        double value{ 0.0 };

        /// @brief 创建后写入 Timeline 组件的原始元数据。
        ::MMM::TimingMetadata metadata;
        /// @brief 剪贴板与批量创建保留段落形状和外部采样密度。
        std::optional<::MMM::TimingInterpolation> interpolation;
    };

    /// @brief 待创建 Timeline 事件列表。
    std::vector<Entry> events;
    /// @brief 模板放置必须全部合法；剪贴板保留逐项过滤的兼容行为。
    bool requireAllValid{ false };
    /// @brief 非空时由逻辑线程根据最新 BPM 计算条目，忽略 events 副本。
    std::optional<::MMM::TimingTemplate> templateDefinition;
    /// @brief 模板基准的目标秒数，不是第一条事件的时间。
    double templateAnchorSeconds{ 0.0 };
    /// @brief 模板工作副本绑定的谱面实例，切换或重开后禁止写入。
    std::uintptr_t templateBeatmapInstanceId{ 0 };
};

/**
 * @brief 批量替换当前谱面的 Timing 列表。
 */
struct CmdReplaceBeatmapTimings {
    /// @brief 替换后的 Timing 列表，时间戳单位为毫秒。
    std::vector<::MMM::Timing> timings;

    /// @brief 是否保留当前谱面中非 BPM 的流速/特效 Timing。
    bool keepNonBpmTimings{ false };

    /// @brief 应用时可选地设置目标谱面的显式参考 BPM；空值沿用已设置值。
    std::optional<double> referenceBpmToSet;
};

/// @brief 修改一个玩家物件或折线子物件的编辑器注释。
struct CmdSetNoteAnnotation {
    /// @brief 根玩家物件实体；折线子物件也通过父折线实体寻址。
    entt::entity entity{ entt::null };

    /// @brief -1 表示整个物件，非负值表示折线子物件索引。
    std::int32_t subIndex{ -1 };

    /// @brief 待保存的 UTF-8 注释；空字符串表示清除。
    std::string annotation;
};

/// @brief 新建或修改一条谱面批注。
struct CmdUpsertBeatmapAnnotation {
    /// @brief 空字符串表示新建；非空表示修改已有批注正文。
    std::string annotationId;

    /// @brief 新建批注所依附的位置类型；修改时保留原目标。
    ::MMM::BeatmapAnnotationTargetKind targetKind{
        ::MMM::BeatmapAnnotationTargetKind::TIMESTAMP
    };

    /// @brief 物件目标所在的独立 Registry；时间戳批注忽略。
    ChartObjectKind objectKind{ ChartObjectKind::PlayerNote };

    /// @brief 物件目标实体；时间戳批注忽略。
    entt::entity entity{ entt::null };

    /// @brief Polyline 子物件索引；负值表示玩家物件本体。
    std::int32_t subIndex{ -1 };

    /// @brief 新建独立时间戳批注的位置，单位秒。
    double timestamp{ 0.0 };

    /// @brief 新建批注时记录的规范化 Creator；修改时保留原作者。
    std::string author;

    /// @brief Markdown 正文。
    std::string content;
};

/// @brief 删除一条谱面批注。
struct CmdRemoveBeatmapAnnotation {
    /// @brief 待删除批注的稳定标识。
    std::string annotationId;
};

/// @brief 使用另一个谱面作为来源，直接替换当前会话指定类别的数据。
struct CmdReplaceBeatmapData {
    /// @brief 数据来源谱面。
    std::shared_ptr<MMM::BeatMap> sourceBeatmap;

    /// @brief 是否替换物件数据。
    bool replaceObjects{ false };

    /// @brief 可选的正式根物件替换时间窗，闭区间且单位为秒。
    /// 未设置时保持原有的整谱替换行为；草稿和时间线不受此范围影响。
    std::optional<std::pair<double, double>> objectTimeRange;

    /// @brief 是否替换时间线数据。
    bool replaceTimelines{ false };

    /// @brief 是否替换谱面元数据。
    bool replaceMetadata{ false };

    /// @brief 是否替换自动采样对象。
    bool replaceAudioSamples{ false };

    /// @brief 是否按稳定物件标识替换注释。
    bool replaceAnnotations{ false };

    /// @brief 是否把本次替换继续发布给外部谱面变化观察者。
    bool notifyMutationObserver{ true };

    /// @brief 是否为房主排序后下发的远端权威状态。
    /// 权威替换不进入本地撤销栈，并会废弃引用旧 ECS 实体的历史动作。
    bool authoritativeRemote{ false };

    /// @brief 历史补偿已同步动作栈时，跨类别权威替换保留该动作栈。
    bool preserveCollaborationHistory{ false };

    /// @brief 该权威状态已经包含的本机变化序号。
    /// 逻辑线程只允许覆盖不新于此序号的本地编辑，0 表示没有待确认本地变化。
    std::uint64_t includedLocalMutationSequence{ 0 };

    /// @brief 后台算出的根物件增删改稳定标识；空 optional 表示完整替换。
    std::optional<std::vector<std::string>> objectDeltaIdentities;

    /// @brief 后台物件编码基线对应的权威文档修订号。
    std::uint64_t authoritativeRevision{ 0 };

    /// @brief 是否可在应用后以常量时间安装对应的后台物件编码基线。
    bool objectEncodingBaselinePrepared{ false };
};

/// @brief 确认协作权威文档已经接纳指定本地谱面变化。
struct CmdAcknowledgeCollaborationMutation {
    /// @brief 已由房主提交的本地变化序号。
    std::uint64_t sequence{ 0 };
};

/// @brief 房主历史补偿后只调整本地动作栈，不再次执行领域编辑。
struct CmdReconcileCollaborationHistory {
    /// @brief 原动作首次创建对应的本地变化序号；零表示映射已过期。
    std::uint64_t sequence{ 0 };
    /// @brief true 将动作移回撤销栈；false 移入重做栈。
    bool redo{ false };
};

/// @brief 将已经完整校验的协作资源绑定到当前访客会话。
struct CmdSetCollaborationResources {
    /// @brief 以协作缓存为根的只读临时项目。
    std::shared_ptr<MMM::Project> project;

    /// @brief 房主谱面路径到本机内容缓存路径的映射。
    std::unordered_map<std::string, std::string> pathRemap;
};

/// @brief 切换协作访客会话的离线只读状态。
struct CmdSetCollaborationOfflineReadOnly {
    /// @brief 为 true 时取消未完成交互并只允许查看类命令。
    bool readOnly{ false };
};

/// @brief 切换协作会话的进程内剪贴板隔离范围。
struct CmdSetCollaborationClipboardIsolation {
    /// @brief 为 true 时禁止与系统剪贴板及其他 Session 交换谱面内容。
    bool isolated{ false };

    /// @brief 本次协作绑定的唯一范围标识；非隔离状态为零。
    std::uint64_t scopeId{ 0 };
};

/**
 * @brief 从模板创建谱面时可复制的数据类别。
 */
struct BeatmapTemplateCreateOptions {
    /// @brief 是否复制模板谱面的额外谱面元数据。
    bool copyMetadata{ false };

    /// @brief 是否复制模板谱面的全部 Timing/BPM/流速事件。
    bool copyTimelines{ false };

    /// @brief 是否复制模板谱面的全部物件。
    bool copyObjects{ false };
};

/// @brief 新建谱面向导的用户入口，用于跨异步命令保留操作归因。
/// @note 该值描述业务入口而非演练步骤，未知入口不会产生演练完成信号。
enum class BeatmapCreateOrigin : std::uint8_t {
    Unknown,   ///< 程序内部或未指定入口。
    FileMenu,  ///< 文件菜单中的新建谱面项。
    Shortcut   ///< Ctrl+N 快捷键。
};

/**
 * @brief 新建谱面指令
 */
struct CmdCreateBeatmap {
    /// @brief 发起向导的用户入口，随逻辑线程创建结果返回。
    BeatmapCreateOrigin origin{ BeatmapCreateOrigin::Unknown };

    /// @brief 新谱面的基础元数据。
    ::MMM::BaseMapMeta baseMeta;

    /// @brief 可选模板谱面；为空时创建空白谱面。
    std::shared_ptr<const MMM::BeatMap> templateBeatmap;

    /// @brief 从模板谱面复制的数据类别。
    BeatmapTemplateCreateOptions templateOptions;

    /// @brief 新建谱面时预置写入的 Timing 列表，时间戳单位为毫秒。
    std::vector<::MMM::Timing> initialTimings;

    /// @brief 向导绑定的工程代次；其他创建入口可沿用当前工程语义。
    std::optional<std::uint64_t> projectGeneration;
};

/// @brief 工具栏对玩家区轨道数的单字段编辑。
struct ToolbarTrackCountEdit {
    /// @brief 滑条或预设的目标键数，或滚轮相对于最新逻辑状态的有符号增量。
    int32_t value{};
    /// @brief 滚轮事件逐次累加，禁止用同一 UI 快照覆盖此前排队的增量。
    bool relative{};

    /// @brief 按工具栏既有的 1 至 32 键范围计算目标值。
    /// @param current 当前逻辑谱面的真实键数。
    [[nodiscard]] int32_t target(int32_t current) const noexcept
    {
        // 旧谱面可能包含宽布局，先提升整数再应用步长，防止在裁限前溢出。
        const auto candidate =
            relative ? static_cast<std::int64_t>(current) + value : value;
        return static_cast<int32_t>(std::clamp<std::int64_t>(candidate, 1, 32));
    }
};

/// @brief 更新整份谱面元数据，或对工具栏键数执行单字段修改。
struct CmdUpdateBeatmapMetadata {
    /// @brief 元数据窗口提交的完整替换对象，工具栏编辑不读取此字段。
    ::MMM::BaseMapMeta baseMeta;

    /// @brief 入队时会话已完成的媒体资源改名代次。
    /// @note 零值保留直接调用命令处理器的旧测试与聚合初始化兼容。
    std::uint64_t m_resourceRenameGeneration{ 0U };

    /// @brief 仅修改玩家键数时从消费时模型取基准，保留其它字段和待处理改名。
    std::optional<ToolbarTrackCountEdit> trackCountEdit{};

    /// @brief 设置页的载图身份与产生本次差量的编辑草稿。
    std::optional<std::weak_ptr<const ::MMM::BeatMap>> settingsSource{};
    /// @brief 非空时只应用相对该草稿改变的字段，保留消费前的其它编辑。
    /// @note 只在实际设置编辑时分配，避免把第二份元数据内联到每个逻辑指令槽。
    std::shared_ptr<const ::MMM::BaseMapMeta> settingsBaseline{};
};

/// @brief 标记直接修改的扩展谱面元数据，并请求尾随自动保存。
struct CmdMarkBeatmapMetadataDirty {};

/**
 * @brief 导入音频指令
 */
struct CmdImportAudio {
    std::string           path;
    ::MMM::AudioTrackType trackType;
};

/**
 * @brief 更新音轨资源类型指令
 */
struct CmdUpdateAudioResource {
    std::string           id;
    ::MMM::AudioTrackType newType;
};

/// @brief 同时重命名项目音频资源的逻辑轨道 ID 与物理文件名。
struct CmdRenameAudioResource {
    /// @brief 重命名前的稳定资源 ID。
    std::string id;

    /// @brief 不含目录的目标文件名；扩展名必须与源文件一致。
    std::string newFileName;

    /// @brief 项目音频工具的重命名目标所属工程实例。
    std::optional<std::uint64_t> projectGeneration;
};

/// @brief 更新项目音频资源的完整持久化 DSP 配置。
struct CmdUpdateAudioResourceConfig {
    /// @brief 待更新资源的稳定 ID。
    std::string id;

    /// @brief 替换写入的完整资源配置。
    ::MMM::AudioTrackConfig config;
};

/**
 * @brief 移除音轨资源指令
 */
struct CmdRemoveAudioResource {
    /// @brief 待删除资源的稳定 ID。
    std::string id;

    /// @brief 是否同时删除项目目录中的源音频文件。
    bool deleteSourceFile{ false };
};

/**
 * @brief 移除谱面指令
 */
struct CmdRemoveBeatmap {
    std::string filePath;
};

/// @brief 将当前临时项目保存为正式项目。
struct CmdSaveTemporaryProject {
    /// @brief 用户选择的保存目录，使用 UTF-8 编码。
    std::string destinationPath;
};


/// @brief 判断命令是否会修改谱面、项目资源或把当前谱面写入文件。
/// @param command 待检查的逻辑命令。
/// @return 离线协作谱面必须拦截该命令时返回 true。
/// @warning 命令入队热路径：只执行一次 variant 类型分派，不访问谱面或文件系统。
[[nodiscard]] inline bool isBeatmapEditingCommand(const LogicCommand& command)
{
    return std::visit(
        [](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr ( std::is_same_v<T, CmdReplaceBeatmapData> ) {
                return !value.authoritativeRemote;
            }
            const bool readOnlyCommand =
                std::is_same_v<T, CmdUpdateEditorConfig> ||
                std::is_same_v<T, CmdUpdateViewport> ||
                std::is_same_v<T, CmdSetPlayState> ||
                std::is_same_v<T, CmdSetHoveredEntity> ||
                std::is_same_v<T, CmdSelectEntity> ||
                std::is_same_v<T, CmdSetMousePosition> ||
                std::is_same_v<T, CmdStartMarquee> ||
                std::is_same_v<T, CmdUpdateMarquee> ||
                std::is_same_v<T, CmdEndMarquee> ||
                std::is_same_v<T, CmdRemoveMarqueeAt> ||
                std::is_same_v<T, CmdSeek> ||
                std::is_same_v<T, CmdCaptureComposeLessonNotes> ||
                std::is_same_v<T, CmdSetComposeLessonInputLimit> ||
                std::is_same_v<T, CmdSetPlaybackSpeed> ||
                std::is_same_v<T, CmdSetPlaybackPitch> ||
                std::is_same_v<T, CmdSetKeySoundTrackMute> ||
                std::is_same_v<T, CmdSetKeySoundTrackGain> ||
                std::is_same_v<T, CmdSetKeySoundEffectGroupGain> ||
                std::is_same_v<T, CmdSetDraftKeySoundAreaMute> ||
                std::is_same_v<T, CmdSetBgmKeySoundAreaMute> ||
                std::is_same_v<T, CmdChangeTool> ||
                std::is_same_v<T, CmdSetBrushNoteColor> ||
                std::is_same_v<T, CmdSetBrushNotePalette> ||
                std::is_same_v<T, CmdSetBrushAudioResource> ||
                std::is_same_v<T, CmdCopy> || std::is_same_v<T, CmdSelectAll> ||
                std::is_same_v<T, CmdScroll> ||
                std::is_same_v<T, CmdPanCanvas> ||
                std::is_same_v<T, CmdAcknowledgeCollaborationMutation> ||
                std::is_same_v<T, CmdReconcileCollaborationHistory> ||
                std::is_same_v<T, CmdSetCollaborationResources> ||
                std::is_same_v<T, CmdSetCollaborationOfflineReadOnly> ||
                std::is_same_v<T, CmdSetCollaborationClipboardIsolation>;
            return !readOnlyCommand;
        },
        command);
}

}  // namespace MMM::Logic
