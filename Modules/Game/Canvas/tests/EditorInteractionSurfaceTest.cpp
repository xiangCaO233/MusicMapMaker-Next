#include "canvas/Basic2DCanvasInteraction.h"
#include "canvas/PlanarObservationInput.h"
#include "common/LogicCommands.h"
#include "common/SelectionOperation.h"
#include "common/render/HoverRenderData.h"
#include "common/render/RenderSnapshot.h"
#include "config/AppConfig.h"
#include "config/EditorSettings.h"
#include "config/ShortcutConfig.h"
#include "config/VisualConfig.h"
#include "event/core/EventBus.h"
#include "event/logic/LogicCommandEvent.h"
#include "log/colorful-log.h"
#include "logic/EditorEngine.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/ecs/components/SampleComponent.h"
#include "logic/ecs/components/TimelineComponent.h"
#include "logic/ecs/system/ScrollCache.h"
#include "logic/session/ActionController.h"
#include "logic/session/ClipboardTypes.h"
#include "logic/session/InteractionController.h"
#include "logic/session/PlaybackController.h"
#include "logic/session/SelectionState.h"
#include "logic/session/context/SessionContext.h"
#include "logic/session/tool/DrawTool.h"
#include "mmm/beatmap/BeatMap.h"
#include "ui/imgui/ShortcutUtils.h"
#include "ui/interaction/EditorInteraction.h"
#include <array>
#include <cmath>
#include <imgui.h>
#include <imgui_internal.h>
#include <initializer_list>
#include <limits>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace MMM::Canvas
{
/// @brief 从真实右键采集的候选触发生产选择入口，不构造虚假的悬浮优先级。
struct EditorInteractionSurfaceTestAccess {
    /// @brief 菜单点击与测试共用身份验证和命令发布，不绕过新快照校验。
    /// @param controller 通过真实鼠标输入打开过右键菜单的控制器。
    /// @param index 对应右键落点冻结的候选位置。
    /// @param snapshot 激活时的快照，可能已删除节点或切换谱面实例。
    /// @return 命令是否真实发布，不能仅用菜单存在与否判断成功。
    /// @pre 菜单目标已由真实右键冻结，访问器不得自行填充候选。
    /// @note 激活不执行拖动，拖动身份必须由下一次真实左键另行验证。
    /// @note 测试独占事件总线观察窗口，不跨异步线程读取控制器私有状态。
    static bool choose(Basic2DCanvasInteraction& controller, std::size_t index,
                       const Common::Render::RenderSnapshot& snapshot)
    {
        return controller.selectHoverLayer(index, snapshot);
    }
};
}  // namespace MMM::Canvas

namespace
{
namespace Interaction = MMM::UI::Interaction;
/// @brief 验证显式选择集合操作、重复框选、缩框及移框后的有序重算。
/// @return 同号跨领域对象互不干扰且经典 Ctrl 语义仍成立时返回真。
/// @details 通过正式命令入口和选择索引检查结果，不直接写选中组件模拟成功。
/// 选择属于非破坏性交互，不应往谱面编辑历史写入新动作。
/// 固定投影只提供确定的命中位置，不替代生产几何算法。
/// 操作按输入顺序运行，不能仅测试最终框的并集。
/// 缩框检查关注按住期间的反馈，不能只在释放后修正结果。
/// 移框从重叠区域开始，验证最后创建的框拥有移除优先级。
/// 同号 Note 与 Sample 刻意共存，防止跨 Registry 清错选择。
/// 点选与矩形选择混合，验证基线不会被旧框重新覆盖。
/// 末尾回到经典命令，检查 Ctrl 行为没有被新字段接管。
bool testSelectionOperations()
{
    using namespace MMM::Logic;
    SessionContext ctx;
    ctx.currentBeatmap = std::make_shared<MMM::BeatMap>();
    ctx.currentBeatmap->m_baseMapMetadata.track_count = 4;
    ctx.trackCount                                    = 4;
    ctx.bgmTrackCount                                 = 1;
    ctx.currentTool                                   = EditTool::Marquee;
    ctx.animateTime = ctx.currentTime        = 1.0;
    ctx.lastConfig.settings.professionalMode = true;
    ctx.lastConfig.settings.selectionMode =
        MMM::Config::SelectionMode::Intersection;
    ctx.lastConfig.visual.trackLayout.left  = 0.1f;
    ctx.lastConfig.visual.trackLayout.right = 0.5f;
    ctx.lastConfig.visual.judgeline_pos     = 0.5f;
    // 每轨一百像素，中心分别在 150、250、350，避免边界包含规则混入断言。
    // 元数据与运行态均为四轨，排除布局来源不一致的干扰。
    // BGM 轨提供独立采样域，不和玩家 Note 共用物件身份。
    // 一秒视野对应一秒候选，时间粗筛会同时覆盖多个不同横向位置。
    // 因此可检查未命中矩形的基线成员仍保持选中。
    ctx.cameras.emplace("Basic2DCanvas",
                        CameraInfo{ "Basic2DCanvas", 1000, 600, 0 });
    auto* cache = ctx.timelineRegistry.ctx().find<System::ScrollCache>();
    if ( !cache )
        cache = &ctx.timelineRegistry.ctx().emplace<System::ScrollCache>();
    cache->rebuild(
        ctx.timelineRegistry, ctx.lastConfig, ctx.currentBeatmap.get());
    std::array<entt::entity, 3> notes;
    for ( int i = 0; i < 3; ++i ) {
        notes[i] = ctx.noteRegistry.create();
        ctx.noteRegistry.emplace<NoteComponent>(
            notes[i], NoteComponent{ .m_timestamp = 1.0, .m_trackIndex = i });
        // 提供正常会话的排序缓存，候选查询不需要全量 Registry 兜底。
        // Note 分属不同轨道，窄框一次只能命中一项。
        // 不使用重叠 Note，避免重叠层策略干扰集合运算。
        ctx.sortedNoteEntities.push_back(notes[i]);
        ctx.sortedNoteMaxEndPrefix.push_back(1.0);
    }
    const auto sample = ctx.sampleRegistry.create();
    // 独立 Registry 从首个实体分配，同值 ID 也不能共用选择索引。
    // 采样触发时间与锚点一致，不额外扩大本场景的命中几何。
    ctx.sampleRegistry.emplace<SampleComponent>(
        sample, SampleComponent{ .m_timestamp = 1.0, .m_track = 4 });
    ctx.sortedSampleEntities     = { sample };
    ctx.sortedSampleMaxEndPrefix = { 1.0 };
    InteractionController controller(ctx);
    /// @brief 模拟一次完整框选，每次更新均经过生产的几何命中和集合同步。
    // 起笔冻结模式，后续命令只携带终点，与真实画布协议一致。
    // 先刷新预览再结束，覆盖连续更新与最终同步两种状态。
    const auto box =
        [&](SelectionOperation operation, float left, float right) {
            controller.handleCommand(CmdStartMarquee{
                "Basic2DCanvas", left, 400, false, operation });
            controller.handleCommand(CmdUpdateMarquee{ right, 100 });
            controller.updateMarqueeSelection();
            controller.handleCommand(CmdEndMarquee{});
            controller.updateMarqueeSelection();
        };
    /// @brief 校验音符索引中的目标身份，组件一致性由统一选择入口保证。
    const auto selected = [&](int i) {
        return ctx.selectedNoteEntities.contains(notes[i]);
    };
    // 多次框选必须保留先前结果，减选只移除命中的成员。
    // 第一笔选择 A，第二笔追加 B，不要求两个区域相邻。
    // 第三笔覆盖 A，原加选框继续存在也不能把 A 重新选入。
    box(SelectionOperation::Replace, 120, 180);
    if ( !selected(0) || selected(1) ) return false;
    box(SelectionOperation::Add, 220, 280);
    if ( !selected(0) || !selected(1) || ctx.marqueeBoxes.size() != 2 )
        return false;
    box(SelectionOperation::Subtract, 120, 180);
    if ( selected(0) || !selected(1) ) return false;
    // 后来的加选可以恢复前面减掉的 A，运算不能按类型统一分组执行。
    // 随后移除这次加选，前面的减选又应生效，B 在两次操作中始终保留。
    box(SelectionOperation::Add, 120, 180);
    if ( !selected(0) || !selected(1) ) return false;
    controller.handleCommand(CmdRemoveMarqueeAt{ "Basic2DCanvas", 150, 300 });
    controller.updateMarqueeSelection();
    if ( selected(0) || !selected(1) ) return false;
    // 强制刷新不能把减选框误当作加选框，或丢弃前面操作的顺序。
    // 最终同步等低频请求必须与普通脏刷新产生相同集合。
    controller.updateMarqueeSelection(true);
    if ( selected(0) || !selected(1) ) return false;
    // 拖动减选框先覆盖 B，再缩回起点；被临时排除的 B 必须即时恢复。
    // A 已由前一笔排除，缩框只能恢复 B，不能回退整段历史。
    // 新框归零后仍保留之前的有效框，结束不应丢弃整个序列。
    controller.handleCommand(CmdStartMarquee{
        "Basic2DCanvas", 220, 400, false, SelectionOperation::Subtract });
    controller.handleCommand(CmdUpdateMarquee{ 280, 100 });
    controller.updateMarqueeSelection();
    if ( selected(1) ) return false;
    controller.handleCommand(CmdUpdateMarquee{ 220, 400 });
    controller.updateMarqueeSelection();
    if ( !selected(1) ) return false;
    controller.handleCommand(CmdEndMarquee{});
    controller.updateMarqueeSelection();
    // 相同落点优先移除最后创建的框，移掉减选框应恢复 A。
    // 单次只移除一个框，不能同时删除重叠的原始加选框。
    // 剩余框重新求值，不依赖被移除框上一次覆盖的实体缓存。
    controller.handleCommand(CmdRemoveMarqueeAt{ "Basic2DCanvas", 150, 300 });
    controller.updateMarqueeSelection();
    if ( !selected(0) || !selected(1) || ctx.marqueeBoxes.size() != 2 )
        return false;
    controller.handleCommand(CmdRemoveMarqueeAt{ "Basic2DCanvas", 150, 300 });
    controller.updateMarqueeSelection();
    if ( selected(0) || !selected(1) ) return false;
    controller.handleCommand(CmdRemoveMarqueeAt{ "Basic2DCanvas", 250, 300 });
    if ( !ctx.marqueeBoxes.empty() || !ctx.selectedNoteEntities.empty() )
        return false;
    // 基线包含手动选择和同号 Sample，移除框时不能将其一并清除。
    // 先建立手动基线再添加矩形，与仅由框形成的集合对照。
    // 玩家轨道上的减选不能通过同号句柄错误移除采样。
    // 最后一个减选框移除后不再有几何驱动，但手动基线继续有效。
    controller.handleCommand(CmdSelectEntity{
        notes[0], true, ChartObjectKind::PlayerNote, SelectionOperation::Add });
    setChartObjectSelected(ctx, ChartObjectKind::AudioSample, sample, true);
    // 只有一个活动框时，缩回零面积会让整个准备集合为空。
    // 先检查覆盖时确实减掉 A，避免整个手势未命中却令恢复断言通过。
    // 恢复检查同时核对 Sample，防止空框分支误用清空全部选择。
    // 这里不发送释放事件，必须由连续刷新入口完成恢复。
    // 此时仍须在按住期间恢复基线，不能依赖 EndMarquee 补偿。
    controller.handleCommand(CmdStartMarquee{
        "Basic2DCanvas", 120, 400, false, SelectionOperation::Subtract });
    controller.handleCommand(CmdUpdateMarquee{ 180, 100 });
    controller.updateMarqueeSelection();
    if ( selected(0) ) return false;
    controller.handleCommand(CmdUpdateMarquee{ 120, 400 });
    controller.updateMarqueeSelection();
    if ( !selected(0) || !ctx.selectedSampleEntities.contains(sample) )
        return false;
    // 释放丢弃零面积临时框；接下来再次框选应重新捕获恢复后的选择。
    // 起笔保存的基线不能在归零时提前销毁，否则下一次恢复将丢失手动选择。
    controller.handleCommand(CmdEndMarquee{});
    box(SelectionOperation::Subtract, 120, 180);
    if ( selected(0) || !ctx.selectedSampleEntities.contains(sample) )
        return false;
    controller.handleCommand(CmdRemoveMarqueeAt{ "Basic2DCanvas", 150, 300 });
    if ( !selected(0) || !ctx.selectedSampleEntities.contains(sample) )
        return false;
    // 追加点击已选对象应幂等，减选点击未选对象也不能反向选中。
    // 手动点击结束之前的框序列，后续加选从已经解析出的实体集合重新开始。
    // 这可以防止点击移出的对象在下一次框选脏刷新时被旧矩形选回。
    // 同一命令执行两次，刻意区分显式模式与经典 Ctrl 的切换。
    // 无关的 A 与 Sample 必须保留，不能误当作替换模式清除。
    for ( int i = 0; i < 2; ++i )
        controller.handleCommand(CmdSelectEntity{ notes[2],
                                                  false,
                                                  ChartObjectKind::PlayerNote,
                                                  SelectionOperation::Add });
    if ( !selected(0) || !selected(2) ) return false;
    for ( int i = 0; i < 2; ++i )
        controller.handleCommand(
            CmdSelectEntity{ notes[2],
                             false,
                             ChartObjectKind::PlayerNote,
                             SelectionOperation::Subtract });
    if ( !selected(0) || selected(2) ) return false;
    // 显式参数缺省后仍保留经典替换与 Ctrl 追加框选，不继承减选解释。
    // 该检查通过不带新字段的聚合命令执行，覆盖原调用点的缺省初始化。
    // 不在测试里切换实体标志来模拟 Ctrl，而由现有工具实际解析追加参数。
    // 经典框仍按并集合并，显式框的运算字段不会改变原来的几何规则。
    // 首个经典框清除手动基线，第二个 Ctrl 框再追加另一项。
    // 模式标志需要复位，经典框不能继续参与显式减选序列。
    controller.handleCommand(
        CmdStartMarquee{ "Basic2DCanvas", 120, 400, false });
    controller.handleCommand(CmdUpdateMarquee{ 180, 100 });
    controller.handleCommand(CmdEndMarquee{});
    controller.updateMarqueeSelection();
    controller.handleCommand(
        CmdStartMarquee{ "Basic2DCanvas", 220, 400, true });
    controller.handleCommand(CmdUpdateMarquee{ 280, 100 });
    controller.handleCommand(CmdEndMarquee{});
    controller.updateMarqueeSelection();
    if ( !selected(0) || !selected(1) || ctx.marqueeUsesOperations )
        return false;
    // 为空的显式模式保留经典 Ctrl 点击切换；清空同时解除所有框和基线。
    // 第一次取消 A，第二次重新选入 A，验证旧切换规则仍然成立。
    // 空目标加 clearOthers 是非破坏性的清空，不得误发删除命令。
    // 最后检查基线释放，后续手势不能继承已经结束的选择序列。
    controller.handleCommand(CmdSelectEntity{ notes[0], false });
    if ( selected(0) ) return false;
    controller.handleCommand(CmdSelectEntity{ notes[0], false });
    if ( !selected(0) ) return false;
    controller.handleCommand(CmdSelectEntity{ entt::null, true });
    return ctx.selectedNoteEntities.empty() &&
           ctx.selectedSampleEntities.empty() && ctx.marqueeBoxes.empty() &&
           !ctx.marqueeUsesOperations && ctx.marqueeBaselineNotes.empty();
}
/// @brief 同一非拍线位置分别走经典起笔与显式临时免吸附，验证实际草稿落点。
/// @return 新字段改变初次落点，且经典 Ctrl 起笔仍保持旧结果时返回真。
/// @details 不启动线程；缓存建立后只调用正式 DrawTool，不直接写画笔时间。
bool testUnsnapBrushStart()
{
    using namespace MMM::Logic;
    SessionContext context;
    // 判定线为 300px，偏移 13px 得到非分拍时间，不能与吸附结果偶然相同。
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    context.currentBeatmap->m_baseMapMetadata.track_count = 4;
    context.trackCount                                    = 4;
    context.currentTime = context.animateTime       = 1.0;
    context.lastConfig.visual.trackLayout.left      = 0.1f;
    context.lastConfig.visual.trackLayout.right     = 0.5f;
    context.lastConfig.visual.judgeline_pos         = 0.5f;
    context.lastConfig.settings.objectPlacementSnap = true;
    context.cameras.emplace("Basic2DCanvas",
                            CameraInfo{ "Basic2DCanvas", 1000, 600, 0 });
    // 不使用假吸附结果；实体时间表由生产缓存读取，确保免吸附测试确实有可忽略的候选。
    // BPM 与鼠标的原始秒时间刻意不同，断言不能靠两者恰好重合通过。
    // 真正的 BPM 事件与会话缓存共同生成分拍，不把 expected 写回工具状态。
    const auto bpm = context.timelineRegistry.create();
    context.timelineRegistry.emplace<TimelineComponent>(
        bpm, 0.0, MMM::TimingEffect::BPM, 120.0);
    auto& cache = context.timelineRegistry.ctx().emplace<System::ScrollCache>();
    cache.rebuild(context.timelineRegistry,
                  context.lastConfig,
                  context.currentBeatmap.get());
    DrawTool tool;
    tool.handleStartBrush(context, { "Basic2DCanvas", 150, 287, false, true });
    const double snapped = context.brushState.time;
    const bool   active  = context.brushState.isActive;
    tool.handleEndBrush(context, { .cancel = true });
    // 取消第一笔只清理草稿，不提交物件或改变历史，也不删除用于比较的 BPM。
    // 同一个工具和视口再次起笔，唯一差异是新字段，隔离布局或配置变化。
    // 新字段只为显式方案绕过起笔吸附；经典 Ctrl 的旧语义不被重定义。
    tool.handleStartBrush(
        context, { "Basic2DCanvas", 150, 287, false, true, false, true });
    // 用缓存独立反解未吸附时间，不把待测工具计算出的时间用作期望值。
    // 活动状态断言可以发现取消或起笔失败后仅残留旧时间值的假通过。
    // 同时要求吸附值与原始值不同，保证该非拍线输入确实覆盖了两条路径。
    // 容差只容纳双精度映射舍入，不能掩盖正常的分拍量化误差。
    const double raw    = cache.getTime(cache.getAbsY(1.0) + 13.0);
    const bool   passed = active && context.brushState.isActive &&
                          std::abs(context.brushState.time - raw) < 1e-9 &&
                          std::abs(snapped - raw) > 1e-6;
    tool.handleEndBrush(context, { .cancel = true });
    // 最后一笔也按取消收尾，确保没有临时物件影响其他领域用例。
    return passed;
}
/// @brief 菜单锁存的吸附时间优先于播放头，整批粘贴保留相对时间。
/// @return 显式定位、默认定位及非法输入拒绝全部符合契约时返回真。
/// @details 只驱动正式粘贴控制器，不通过更改播放时间伪造粘贴位置。
/// 目标落点刻意不等于播放头或原始复制时间，以识别未传递锚点的回归。
/// 两个不同轨道的物件验证相对间隔，避免整批被压到同一拍。
bool testExplicitPasteAnchor()
{
    using namespace MMM::Logic;
    SessionContext context;
    // 播放头故意远离目标拍线，防止仍走默认定位却偶然通过。
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    context.trackCount     = 4;
    context.animateTime    = 10.0;
    context.lastConfig.settings.pastePosition =
        MMM::Config::PastePosition::JudgmentLine;
    // 两个相隔半秒的单键模拟同批复制，不改变其轨道排列。
    // 剪贴板保存来源绝对时间，粘贴控制器负责计算统一偏移。
    // 无拍位缓存时沿用秒间隔，不让节奏换算掩盖位置断言。
    // 本测试未执行全局 Copy，生产入口使用会话内剪贴板回退。
    context.clipboard = {
        ClipboardItem{
            .note = NoteComponent{ .m_timestamp = 2.0, .m_trackIndex = 0 } },
        ClipboardItem{
            .note = NoteComponent{ .m_timestamp = 2.5, .m_trackIndex = 1 } }
    };
    ActionController controller(context);
    // 显式时间来自菜单打开时的可见吸附线；逻辑层不再二次吸附。
    controller.handleCommand(CmdPaste{ .m_targetTime = 3.25 });
    const auto notes = context.noteRegistry.view<NoteComponent>();
    // 只接受完整两项结果，少建一个或重复创建均属于失败。
    if ( notes.size() != 2 ) return false;
    for ( auto entity : notes ) {
        const auto&  note     = notes.get<NoteComponent>(entity);
        const double expected = note.m_trackIndex == 0 ? 3.25 : 3.75;
        if ( std::abs(note.m_timestamp - expected) > 1e-9 ) return false;
    }
    // 镜像只改变轨道，不改变右键锚点和批次内部的时间间隔。
    // 先撤销普通粘贴，保证本轮对象完全由镜像命令创建。
    context.actionStack.undo(context);
    controller.handleCommand(
        CmdPaste{ .m_mirrored = true, .m_targetTime = 3.25 });
    if ( context.noteRegistry.view<NoteComponent>().size() != 2 ) return false;
    for ( auto entity : context.noteRegistry.view<NoteComponent>() ) {
        const auto& note = context.noteRegistry.get<NoteComponent>(entity);
        // 四轨镜像将第零、一轨映射为第三、二轨，不能仅比较时间验证镜像成功。
        if ( note.m_trackIndex != 3 && note.m_trackIndex != 2 ) return false;
        const double expected = note.m_trackIndex == 3 ? 3.25 : 3.75;
        if ( std::abs(note.m_timestamp - expected) > 1e-9 ) return false;
    }
    // 显式位置只作用于本次命令，不能偷偷改用户的默认粘贴偏好。
    // 撤销清除上一批结果，再用无锚点命令验证兼容入口。
    // 镜像批次也由同一动作栈整体撤销，默认粘贴不复用镜像标志。
    // 第二次应对齐十秒播放头，不能复用上一次的菜单时间。
    context.actionStack.undo(context);
    controller.handleCommand(CmdPaste{});
    for ( auto entity : context.noteRegistry.view<NoteComponent>() ) {
        const auto&  note     = context.noteRegistry.get<NoteComponent>(entity);
        const double expected = note.m_trackIndex == 0 ? 10.0 : 10.5;
        if ( std::abs(note.m_timestamp - expected) > 1e-9 ) return false;
    }
    // 无效显式锚点必须拒绝，而非回退播放头产生难以发现的误放。
    // 同时检查动作栈和实体数，拒绝不能留下可撤销副作用。
    // 负值与 NaN 分别覆盖时间范围和有限性，两者都不允许替代落点。
    const auto history = context.actionStack.getUndoStackSize();
    controller.handleCommand(CmdPaste{ .m_targetTime = -1.0 });
    controller.handleCommand(
        CmdPaste{ .m_targetTime = std::numeric_limits<double>::quiet_NaN() });
    return context.noteRegistry.view<NoteComponent>().size() == 2 &&
           context.actionStack.getUndoStackSize() == history;
}
/// @brief 用纯鼠标方案的真实延伸策略验证单键、新建折线及末段续写。
/// @return 提交后只有完整根对象且撤销恢复原折线时返回真。
/// @details 不伪造键盘，复用 DrawTool 与动作栈；固定投影只用于稳定输入坐标。
/// 调用者已经激活纯鼠标方案，并准备可读取输入的 ImGui 上下文。
/// 第一次点按验证基本类型，第二次手势生成待续写的真实折线。
/// 续写从最后一段进入，沿用现有拾取许可，不扩展内部节点的可编辑范围。
/// 撤销沿用旧工具的删除与创建两步历史，不在输入方案中改写动作栈。
bool testMouseBrushContinuation()
{
    using namespace MMM::Logic;
    SessionContext context;
    // 最小谱面与四轨视口足以驱动正式画笔，不启动音频或渲染线程。
    // 元数据轨道数与运行态一致，排除布局查询使用不同来源造成的干扰。
    // 玩家区宽四百像素，使横移一百像素对应跨一轨。
    // 判定线位于三百像素处，向上移动对应向未来时间延伸。
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    context.currentBeatmap->m_baseMapMetadata.track_count = 4;
    context.trackCount                                    = 4;
    context.currentTime = context.animateTime         = 1.0;
    context.lastConfig.visual.trackLayout.left        = 0.1f;
    context.lastConfig.visual.trackLayout.right       = 0.5f;
    context.lastConfig.visual.judgeline_pos           = 0.5f;
    context.lastConfig.settings.enablePolylineEditing = true;
    context.cameras.emplace("Basic2DCanvas",
                            CameraInfo{ "Basic2DCanvas", 1000, 600, 0 });
    auto* cache = context.timelineRegistry.ctx().find<System::ScrollCache>();
    // 缓存由会话拥有，测试只按需创建，不保留跨会话引用。
    // 空时间点集合建立线性投影，不混入变速导致的形状差异。
    if ( !cache )
        cache = &context.timelineRegistry.ctx().emplace<System::ScrollCache>();
    cache->rebuild(context.timelineRegistry,
                   context.lastConfig,
                   context.currentBeatmap.get());
    const Interaction::SurfaceScope scope(Interaction::Surface::MainCanvas);
    const bool                      extend = Interaction::extendBrush();
    DrawTool                        tool;
    // 延伸语义必须从生产方案获取，不能写死 true 绕过输入策略。
    // Start 和 Update 使用相同策略，模拟无键盘参与的持续手势。
    // 单击立即得到 NOTE 草稿，释放后只有一个单键；不等待长按判定。
    tool.handleStartBrush(context,
                          { "Basic2DCanvas", 150, 300, extend, false });
    if ( !context.brushState.isActive ||
         context.brushState.type != MMM::NoteType::NOTE )
        return false;
    tool.handleEndBrush(context, { .cameraId = "Basic2DCanvas" });
    if ( context.noteRegistry.view<NoteComponent>().size() != 1 ) return false;
    // 清除该单键再绘制 L 形轨迹，避免尾部合并干扰续写基线。
    // 原会话和动作栈继续使用，后续新建会正常覆盖已撤销的重做分支。
    // 横向位移先生成 Flick，随后纵向位移再升级为 Polyline。
    context.actionStack.undo(context);
    tool.handleStartBrush(context,
                          { "Basic2DCanvas", 150, 300, extend, false });
    tool.handleUpdateBrush(context,
                           { "Basic2DCanvas", 250, 300, extend, false });
    tool.handleUpdateBrush(context,
                           { "Basic2DCanvas", 250, 200, extend, false });
    tool.handleEndBrush(context, { .cameraId = "Basic2DCanvas" });
    // 只查找根，子投影实体不能误当作另一条独立折线。
    entt::entity original = entt::null;
    for ( auto entity : context.noteRegistry.view<NoteComponent>() ) {
        const auto& note = context.noteRegistry.get<NoteComponent>(entity);
        if ( !note.m_isSubNote && note.m_type == MMM::NoteType::POLYLINE )
            original = entity;
    }
    if ( original == entt::null ) return false;
    const auto before = context.noteRegistry.get<NoteComponent>(original);
    // 起笔会删除旧组件，必须按值保存基线，不能保留该组件的借用引用。
    // 历史深度记录在续写之前，不假定前面的撤销操作清空了整个栈。
    const auto history = context.actionStack.getUndoStackSize();
    // 模拟正式拾取给出的末段 HoldEnd；内部节点不应被当作可续写尾部。
    context.hoveredEntity   = original;
    context.hoveredSubIndex = static_cast<int>(before.m_subNotes.size()) - 1;
    context.hoveredPart =
        static_cast<uint8_t>(MMM::Common::Render::HoverPart::HoldEnd);
    context.hoveredObjectKind = ChartObjectKind::PlayerNote;
    // 同值实体 ID 也可能存在于 Sample Registry，明确对象域避免串用。
    // Start 已经携带延伸意图，才能进入旧根恢复路径，而非另起新笔。
    tool.handleStartBrush(context,
                          { "Basic2DCanvas", 250, 200, extend, false });
    // 起笔必须恢复旧段和替换身份，不能在尾部另起一条不相干的折线。
    // 新段尚未追加，后续横向移动才应延伸原折线的活动末端。
    if ( !context.brushState.replacesExistingObject ||
         context.brushState.polylineSegments.size() !=
             before.m_subNotes.size() )
        return false;
    tool.handleUpdateBrush(context,
                           { "Basic2DCanvas", 350, 200, extend, false });
    tool.handleEndBrush(context, { .cameraId = "Basic2DCanvas" });
    // 保留原 Shift 续写的历史约定：删除旧根与创建新根各占一个动作。
    // 输入方案只改变手势解释，不能悄悄合并或重排现有撤销历史。
    if ( context.actionStack.getUndoStackSize() != history + 2 ) return false;
    context.actionStack.undo(context);
    context.actionStack.undo(context);
    if ( !context.noteRegistry.valid(original) ) return false;
    const auto& restored = context.noteRegistry.get<NoteComponent>(original);
    // 撤销恢复旧根身份和完整原始段数，不能留下续写后的替代根。
    // 时间和起始轨道同样回到基线，防止末端落点覆盖折线根锚点。
    if ( restored.m_type != before.m_type ||
         restored.m_timestamp != before.m_timestamp ||
         restored.m_trackIndex != before.m_trackIndex ||
         restored.m_subNotes.size() != before.m_subNotes.size() )
        return false;
    // 右键取消沿用原 EndBrush.cancel，续写时临时移除的旧折线也必须完整恢复。
    // 原组件引用不能跨越下一次起笔保存，结束后重新按稳定实体查找。
    const auto cancelHistory = context.actionStack.getUndoStackSize();
    tool.handleStartBrush(context,
                          { "Basic2DCanvas", 250, 200, extend, false });
    tool.handleUpdateBrush(context,
                           { "Basic2DCanvas", 350, 200, extend, false });
    // 后续独立编辑留在历史中，取消不能以撤销最后一步代替精确恢复。
    ActionController independentEdit(context);
    independentEdit.handleCommand(
        CmdCreateTimelineEvent{ 2.0, MMM::TimingEffect::SCROLL, 1.25 });
    tool.handleEndBrush(context,
                        { .cameraId                      = "Basic2DCanvas",
                          .cancel                        = true,
                          .restoreReplacedObjectOnCancel = true });
    if ( !context.noteRegistry.valid(original) || context.brushState.isActive ||
         context.actionStack.getUndoStackSize() != cancelHistory + 1 )
        return false;
    const auto& cancelled = context.noteRegistry.get<NoteComponent>(original);
    return cancelled.m_type == before.m_type &&
           cancelled.m_timestamp == before.m_timestamp &&
           cancelled.m_trackIndex == before.m_trackIndex &&
           cancelled.m_subNotes.size() == before.m_subNotes.size();
}

/// @brief 纯鼠标须跨到不同吸附线，反向跨拍可显式创建零长 Hold。
/// @details 使用正式画笔、滚动缓存及动作栈，检查预览和提交结果。
/// 同时覆盖关闭折线、普通四分拍与向下取整；缩放放大同拍内的像素位移。
/// Flick 及其后续转折同样不能通过旧五像素门槛追加空持续段。
/// 额外检查指针不动、靠滚轮跨拍的路径，区分画笔延伸和时间加速意图。
/// 以默认屏蔽设置比较两种起笔策略，避免把经典桌面一并改为整拍滚动。
/// @return 同拍保留单键，正反向跨拍分别生成正时长与零时长 Hold。
bool testMouseHoldRequiresGridDrag()
{
    using namespace MMM::Logic;
    // 能力按主画布域获取，不能用测试中写死的布尔值跳过方案分发。
    // 调用方已激活纯鼠标方案，此处不改写应用保存的方案配置。
    const Interaction::SurfaceScope scope(Interaction::Surface::MainCanvas);
    // 两条状态机分别覆盖：禁用折线的固定轨长条，以及允许 Flick 的自由画笔。
    // 每条状态机再覆盖最近拍与向下取整，门槛不能偷偷改成固定秒间隔。
    for ( const bool polyline : { false, true } ) {
        for ( const bool floor : { false, true } ) {
            // 各组合独占注册表和撤销栈，上一组合的草稿不能充当新的起笔参照。
            // 不启动音频设备或线程，所有几何均由同线程领域入口推进。
            SessionContext context;
            context.currentBeatmap = std::make_shared<MMM::BeatMap>();
            // 元数据轨数与运行态一致，避免投影使用不同来源制造错误的跨轨。
            // 只配置玩家轨，测试不借辅助轨道的容差接受无效起点。
            context.currentBeatmap->m_baseMapMetadata.track_count = 4;
            context.trackCount                                    = 4;
            // 起点远离零秒，反向跨拍不会被谱面起始钳制吞掉。
            // 当前时间与动画时间相同，排除播放缓动对坐标反解的影响。
            context.currentTime = context.animateTime   = 1.0;
            context.lastConfig.visual.trackLayout.left  = .1f;
            context.lastConfig.visual.trackLayout.right = .5f;
            context.lastConfig.visual.judgeline_pos     = .5f;
            // 放大显示使同一分拍内的小时间差超过旧五像素阈值。
            // 若仍使用默认缩放，这类用例可能根本没有触发错误分支。
            context.lastConfig.visual.timelineZoom = 4;
            // 显式展示首 BPM 前的网格，零秒以前也有可命中的上一条分拍线。
            // 不能依赖用户皮肤偏好，否则负分拍用例会退回无候选路径。
            context.lastConfig.visual.drawBeatLinesBeforeFirstTiming = true;
            // 明确固定分母，不能依赖用户或平台当前恰好选择四分拍。
            // 向下取整只改变候选来源，持续段仍须相对起拍判断是否跨线。
            context.lastConfig.settings.beatDivisor           = 4;
            context.lastConfig.settings.snapFloor             = floor;
            context.lastConfig.settings.objectPlacementSnap   = true;
            context.lastConfig.settings.enablePolylineEditing = polyline;
            // 显式提供 BPM 锚点，空时间线只会走无吸附回退，不能复现同拍误触。
            context.timelineRegistry.emplace<TimelineComponent>(
                context.timelineRegistry.create(),
                0.0,
                MMM::TimingEffect::BPM,
                120.0);
            // 相机采用生产 ID，确保命令进入主画布的玩家领域分支。
            // 横移一百像素只跨一轨，不碰边界或轨道间隙。
            context.cameras.emplace(
                "Basic2DCanvas", CameraInfo{ "Basic2DCanvas", 1000, 600, 0 });
            auto& cache =
                context.timelineRegistry.ctx().emplace<System::ScrollCache>();
            // 缓存只在建夹具时准备一次，连续手势不能重建另一份观察模型。
            // 后续撤销仅改变 Note，不改变此 BPM／滚速投影。
            cache.rebuild(context.timelineRegistry,
                          context.lastConfig,
                          context.currentBeatmap.get());
            // 由生产积分投影实际时间，不能把另一套像素速度公式复制进测试。
            // 120 BPM 四分拍相邻时间为 0.125 秒，1.02 秒仍应吸在起拍。
            const auto yAt = [&](double time) {
                return static_cast<float>(
                    300 -
                    (cache.getAbsY(time) - cache.getAbsY(context.animateTime)));
            };
            // 先断言夹具真正覆盖旧像素门槛，防止未来默认滚速变化使测试变空。
            // 这不是拖动阈值的新规范，生产门槛仍来自吸附后的时间。
            if ( std::abs(yAt(1.02) - yAt(1.0)) <= 5 ) return false;
            DrawTool tool;
            // 起笔使用方案能力，更新过程中不读取或覆写逻辑层私有标志。
            // 同一个构造入口用于正常绘制、撤销后重画及临时免吸附场景。
            const auto start = [&](double anchor = 1.0) {
                // 生产命令只携带能力值，逻辑层无需认识 mouse-only 字符串。
                // 辅助表面和其他方案的默认值继续关闭，防止修复外溢。
                tool.handleStartBrush(
                    context,
                    { .cameraId    = "Basic2DCanvas",
                      .mouseX      = 150,
                      .mouseY      = yAt(anchor),
                      .isShiftDown = Interaction::extendBrush(),
                      .isCtrlDown  = false,
                      .m_requireSnappedHoldDrag =
                          Interaction::activeProfile().requiresSnappedHoldDrag(
                              Interaction::currentSurface()) });
            };
            // 所有落点复用真实缓存反投影，不能直接篡改 brushState.time。
            // 横向轨道与纵向时间分别传入，能表达先 Flick 再 Hold 的顺序。
            const auto move = [&](float x, double time, bool bypass = false) {
                tool.handleUpdateBrush(context,
                                       { "Basic2DCanvas",
                                         x,
                                         yAt(time),
                                         Interaction::extendBrush(),
                                         bypass });
            };
            // 让听觉时间和画面网格共用零点，排除固定显示偏移对下一条拍线的影响。
            // 仅声明可导航时长，保持非活动会话，不加载音频设备。
            context.lastConfig.visual.visualOffset =
                -context.lastConfig.visual.staticVisualOffset;
            context.audioTimelineTotalTime         = 4.0;
            context.lastConfig.settings.scrollSnap = true;
            // 刻意保留绘制时屏蔽加速的设置，否则旧实现也会通过整拍断言。
            context.lastConfig.settings.disableScrollAccelerationWhileDrawing =
                true;
            PlaybackController playback(context);
            // 让动画追到本次滚动终点，再用同一屏幕位置更新画笔，验证尾点跟随。
            // 不把滚动的 Shift 状态传给画笔，纯鼠标始终使用自己的延伸策略。
            const auto scrollAndUpdate = [&](float wheel, bool shift) {
                playback.handleCommand(
                    CmdScroll{ "Basic2DCanvas", wheel, shift });
                context.animateTime = context.currentTime;
                move(150, context.animateTime);
            };
            // 从尚未跨线的第一帧就要允许整拍移动，否则长条必须先手动拖动。
            start();
            scrollAndUpdate(-1.F, true);
            // 120 BPM 下从 1 秒出发，一格整拍应落在 1.5 秒。
            // 分别检查定位和草稿，避免时间轴正确但画笔仍停留在旧时间。
            if ( std::abs(context.currentTime - 1.5) > 1e-6 ||
                 context.brushState.type != MMM::NoteType::HOLD ||
                 std::abs(context.brushState.duration - .5) > 1e-6 )
                return false;
            // 在同一笔中松开 Shift，应立即恢复四分拍，不改变起点或收笔。
            scrollAndUpdate(-1.F, false);
            // 普通滚轮只追加 0.125 秒。时长从最初的 1 秒起点累加，
            // 若松开修饰键导致重新起笔，这一段就只剩下最后一个分拍。
            if ( std::abs(context.currentTime - 1.625) > 1e-6 ||
                 std::abs(context.brushState.duration - .625) > 1e-6 )
                return false;
            // 从分拍重新按下 Shift，反向偏好应让同一方向的滚轮退到整拍线。
            // 落点是 1.5 秒，不能无视当前网格直接减去一拍得到 1.125 秒。
            context.lastConfig.settings.reverseScroll = true;
            playback.handleCommand(CmdScroll{ "Basic2DCanvas", -1.F, true });
            if ( std::abs(context.currentTime - 1.5) > 1e-6 ) return false;
            context.lastConfig.settings.reverseScroll = false;
            tool.handleEndBrush(
                context, { .cameraId = "Basic2DCanvas", .cancel = true });

            // 关闭滚动吸附后仍保留 BPM 和分拍线，确保定位不会偷偷回到整拍。
            // 用非默认三倍速和小数滚轮，区分连续位移、默认倍率和整格跳转。
            auto& settings                 = context.lastConfig.settings;
            settings.scrollSnap            = false;
            settings.scrollSpeedMultiplier = 3.F;
            for ( bool snapTail : { true, false } ) {
                // 放置吸附单独决定尾点。两种情况下播放头都应停在网格之间。
                settings.objectPlacementSnap = snapTail;
                context.currentTime = context.animateTime = 1.0;
                start();
                scrollAndUpdate(-.375F, true);
                // 0.25 秒 × 3 × 0.375 = 0.28125 秒。启用放置吸附时，
                // 四分拍的就近取整和向下取整都会把尾点落到 1.25 秒。
                const double duration = snapTail ? .25 : .28125;
                if ( std::abs(context.currentTime - 1.28125) > 1e-6 ||
                     context.brushState.type != MMM::NoteType::HOLD ||
                     std::abs(context.brushState.duration - duration) > 1e-6 )
                    return false;
                // 松开 Shift 后同样的滚轮增量只移动 0.09375 秒。
                // 从真实播放头继续，不能把上一帧吸附过的尾点当作滚动原点。
                scrollAndUpdate(-.375F, false);
                if ( std::abs(context.currentTime - 1.375) > 1e-6 ||
                     std::abs(context.brushState.duration - .375) > 1e-6 )
                    return false;
                tool.handleEndBrush(
                    context, { .cameraId = "Basic2DCanvas", .cancel = true });
            }
            // 后续经典画笔与前面的整拍对照共用相同的滚动和放置吸附设置。
            settings.objectPlacementSnap = true;
            settings.scrollSnap          = true;

            // 经典起笔同样按住 Shift，但没有纯鼠标的跨分拍延伸策略。
            // 紧接上一笔检查真实清理路径，防止前一笔的加速权限泄漏。
            context.currentTime = context.animateTime = 1.0;
            tool.handleStartBrush(context,
                                  { .cameraId    = "Basic2DCanvas",
                                    .mouseX      = 150,
                                    .mouseY      = yAt(1.0),
                                    .isShiftDown = true });
            playback.handleCommand(CmdScroll{ "Basic2DCanvas", -1.F, true });
            // 如果起笔被拒绝，滚动命令将走空闲分支，无法检验经典的限制。
            // 经典默认应从 1 秒只进到下一分拍，不能跳到 1.5 秒。
            if ( !context.brushState.isActive ||
                 std::abs(context.currentTime - 1.125) > 1e-6 )
                return false;
            // 取消测试笔画，不向后续落点与撤销栈检查引入额外物件。
            tool.handleEndBrush(
                context, { .cameraId = "Basic2DCanvas", .cancel = true });
            context.currentTime = context.animateTime = 1.0;
            // 同拍内显著移动仍应保留单键，不能单凭五像素门槛生成长条。
            start();
            // 第一个落点仍吸回原拍，第二个落点恰好回到按下的位置。
            // 两者都没有跨到其他分拍线，不能被误解释成显式的反向零长 Hold。
            for ( const double time : { 1.02, 1.0 } ) {
                move(150, time);
                // 类型与时长必须同时检查：只检查时长会把故障的零长 Hold
                // 当成通过。 起点必须保持不变，不能用重新起笔掩盖形状误判。
                if ( context.brushState.type != MMM::NoteType::NOTE ||
                     context.brushState.duration != 0 ) {
                    XERROR(
                        "Mouse jitter created Hold: polyline={}, floor={}, "
                        "time={}, duration={}",
                        polyline,
                        floor,
                        time,
                        context.brushState.duration);
                    return false;
                }
            }
            // 正向相邻线提供独立预期时长，不能只断言当前值大于零。
            // 保持轨道不变，排除 Flick 转折带来的形状转换。
            move(150, 1.125);
            // 四分拍的 0.125 秒为独立已知值，不由当前草稿字段推导期望结果。
            if ( context.brushState.type != MMM::NoteType::HOLD ||
                 std::abs(context.brushState.duration - .125) > 1e-6 )
                return false;
            // 拉回起拍必须恢复单键，释放后的实际组件也不能留下零长 Hold。
            move(150, 1.02);
            // 释放使用默认提交路径，不能用 cancel 避开真正写入组件的分支。
            tool.handleEndBrush(context, { .cameraId = "Basic2DCanvas" });
            if ( context.noteRegistry.view<NoteComponent>().size() != 1 )
                return false;
            // 检查实际提交的组件，不能靠预览显示成单键掩盖保存类型仍是 Hold。
            for ( auto entity : context.noteRegistry.view<NoteComponent>() )
                if ( context.noteRegistry.get<NoteComponent>(entity).m_type !=
                     MMM::NoteType::NOTE )
                    return false;
            context.actionStack.undo(context);
            // 明确反向跨到相邻分拍、小节起点或更早时间，应生成零长 Hold。
            // 反向只决定类型，根仍固定在按下时的起点，不倒置成一条正长度长条。
            // 另从零秒起笔，覆盖负时间被几何钳制回原点的边界。
            for ( const double anchor : { 1.0, 0.0 } ) {
                context.currentTime = context.animateTime = anchor;
                // 第一组覆盖紧邻的上一条分拍线，后续落点继续越过更早的拍线。
                // 负落点位于小节起点之前，实际物件时间仍保持合法非负值。
                for ( const double offset : { -.125, -.5, -1.0, -1.5 } ) {
                    start(anchor);
                    // 同拍抖动先保持单键，再跨到上一条线，不能一律保留零长条。
                    move(150, anchor + .02);
                    if ( context.brushState.type != MMM::NoteType::NOTE )
                        return false;
                    move(150, anchor + offset);
                    // 零秒起笔时钳制后的目标和起点相等，也不能取消跨线意图。
                    // 长度按单向 Hold 几何计算，不由绝对拖动距离生成正长度。
                    if ( context.brushState.type != MMM::NoteType::HOLD ||
                         context.brushState.duration != 0 ||
                         std::abs(context.brushState.time - anchor) > 1e-6 ) {
                        XERROR(
                            "Reverse grid drag did not create zero Hold: "
                            "polyline={}, floor={}, time={}",
                            polyline,
                            floor,
                            anchor + offset);
                        return false;
                    }
                    // 检查正式释放及重做结果，不能只让预览显示出零长面条。
                    // 单段零 Hold
                    // 沿用提交时的保留规则，不被清洗降级为单键。
                    tool.handleEndBrush(context,
                                        { .cameraId = "Basic2DCanvas" });
                    // 每次只提交一个根，不能靠重叠的单键和长条实现同一外观。
                    // 重做可能重新分配实体，按几何契约验证而不锁定临时 ID。
                    // 根时间可区分零 Hold 与把反向跨度翻转为正长条的错误修复。
                    const auto hasZeroHold = [&] {
                        if ( context.noteRegistry.view<NoteComponent>()
                                 .size() != 1 )
                            return false;
                        for ( auto entity :
                              context.noteRegistry.view<NoteComponent>() ) {
                            const auto& note =
                                context.noteRegistry.get<NoteComponent>(entity);
                            if ( note.m_type != MMM::NoteType::HOLD ||
                                 note.m_duration != 0 ||
                                 std::abs(note.m_timestamp - anchor) > 1e-6 )
                                return false;
                        }
                        return true;
                    };
                    if ( !hasZeroHold() ) return false;
                    // 撤销须删除这一笔，不能额外保留一个同时间的 NOTE 替身。
                    // 下一组沿用相同动作栈，保持真实的撤销／重做分支行为。
                    context.actionStack.undo(context);
                    if ( context.noteRegistry.view<NoteComponent>().size() !=
                         0 )
                        return false;
                    context.actionStack.redo(context);
                    // 重做也须恢复 Hold 类型，不能只在首次创建时显示为零长条。
                    if ( !hasZeroHold() ) return false;
                    context.actionStack.undo(context);
                }
            }
            // 后续正向及 Flick 场景回到原视野，零秒锚点不能改变测试位置。
            context.currentTime = context.animateTime = 1.0;
            // 在同一动作栈上重画也会覆盖重做分支，不能遗留前一次临时类型。
            // 再次跨拍并立即释放，提交应保留正时长；撤销删除整个新物件。
            start();
            move(150, 1.125);
            tool.handleEndBrush(context, { .cameraId = "Basic2DCanvas" });
            if ( context.noteRegistry.view<NoteComponent>().size() != 1 )
                return false;
            // 此次立即释放，没有下一轮 Update 可以补救缺失的时长。
            for ( auto entity : context.noteRegistry.view<NoteComponent>() ) {
                const auto& note =
                    context.noteRegistry.get<NoteComponent>(entity);
                if ( note.m_type != MMM::NoteType::HOLD ||
                     std::abs(note.m_duration - .125) > 1e-6 )
                    return false;
            }
            context.actionStack.undo(context);
            if ( context.noteRegistry.view<NoteComponent>().size() != 0 )
                return false;
            // 删除完整根后再测转折，旧 Hold 的命中不能被误认为自动续写。
            if ( polyline ) {
                // 第一段横移仍在起拍内，应得到单一 Flick 而非一条伪折线。
                // 只有之后跨拍，才把真实横移与正持续段连接起来。
                start();
                move(250, 1.02);
                if ( context.brushState.type != MMM::NoteType::FLICK ||
                     !context.brushState.polylineSegments.empty() )
                    return false;
                move(250, 1.125);
                move(350, 1.125);
                // 预期前缀为 Flick、Hold、Flick，最后一段的起拍已不是整笔起拍。
                // 后续门槛若错用最初起点，同拍抖动也会误追加第四段。
                const auto segments =
                    context.brushState.polylineSegments.size();
                // 活动末段为 Flick，同拍纵移不得再追加一个零持续节点。
                move(350, 1.145);
                if ( segments != 3 ||
                     context.brushState.polylineSegments.size() != segments )
                    return false;
                move(350, 1.25);
                // 再跨一拍应直接追加完整第四段，不能先留零长段等后续移动修正。
                // 断言同时检查段数和最后时长，避免只删除所有新段来掩盖问题。
                if ( context.brushState.polylineSegments.size() != 4 ||
                     std::abs(
                         context.brushState.polylineSegments.back().duration -
                         .125) > 1e-6 )
                    return false;
                tool.handleEndBrush(
                    context, { .cameraId = "Basic2DCanvas", .cancel = true });
                // 取消草稿复用正式清理入口，不依靠销毁会话隐藏状态泄漏。
            }
            // 明确关闭吸附或临时绕过时仍可自由绘制，正时长约束继续成立。
            // 这些入口不能因为新门槛而要求一个已经被用户关闭的吸附候选。
            for ( const bool bypass : { false, true } ) {
                // false 表示永久吸附关闭；true 表示吸附开启但本轮临时绕过。
                // 两种场景都应保留原始 0.02 秒跨度，不被四分拍重新量化。
                context.lastConfig.settings.objectPlacementSnap = bypass;
                start();
                // 起点恰在一秒，临时绕过只影响新落点，不混入首点吸附的差异。
                move(150, 1.02, bypass);
                if ( context.brushState.type != MMM::NoteType::HOLD ||
                     std::abs(context.brushState.duration - .02) > 1e-6 )
                    return false;
                tool.handleEndBrush(
                    context, { .cameraId = "Basic2DCanvas", .cancel = true });
            }
        }
    }
    return true;
}
/// @brief 在真实主画布控制器中替换整段操作，而非仅调用接口替身。
class SurfaceProfile final : public Interaction::IEditorInteractionProfile
{
public:
    /// @brief 测试方案身份只存在于独立测试进程。
    /// @warning 测试身份是静态字面量，注册期间不会失效或随显示文本改变。
    std::string_view id() const override { return "surface-test"; }
    /// @brief 展示名称与注册身份无关。
    /// @warning 只返回已有字符串，不在画布帧中构造描述对象。
    std::string_view name() const override { return "Surface test"; }
    /// @brief 指针手势在释放处理完毕之前阻止全局切换。
    /// @return 新控制器是否还拥有未处理完释放事件的手势。
    /// @warning 只读 UI 本地状态，不能等待旧逻辑工具完成一轮更新。
    bool hasActiveGesture() const override { return m_dragging; }
    /// @brief 当前主按钮开始选中并保持所有权，释放后才结束事务。
    /// @param frame 由实际 Basic2DCanvasInteraction 更新提供的视图上下文。
    /// @return 主画布独占时返回 true，其他表面交还原控制器。
    /// @warning 每帧只处理边沿和常量命令，不重新加载工程或创建新方案。
    bool handleSurface(const Interaction::SurfaceFrame& frame) override
    {
        if ( frame.m_surface != Interaction::Surface::MainCanvas ) return false;
        // 生产入口必须提供真实快照和投影，而不是测试自行拼装的替代坐标。
        m_receivedProjection =
            frame.m_projection != nullptr && frame.m_snapshot != nullptr;
        if ( Interaction::mouseClicked(0) && frame.m_hovered ) {
            m_dragging = true;
            Interaction::dispatchCommand(
                MMM::Event::LogicCommandEvent(MMM::Logic::CmdSelectAll{}));
        }
        // 返回 true 后不能再执行经典状态机，否则会重复发布 hover/brush 命令。
        if ( Interaction::mouseReleased(0) ) m_dragging = false;
        return true;
    }
    /// @brief 用例检查新控制器确实获得了坐标上下文。
    bool m_receivedProjection{};
    /// @brief 仅由测试 UI 线程维护，不访问会话锁。
    bool m_dragging{};
};
/// @brief 建立实际窗口并调用生产 update；窗口命中由 ImGui 计算。
/// @param interaction 绑定唯一相机身份的生产控制器，不是接口替身。
/// @param snapshot 用例拥有的不可变快照，生命周期覆盖整个输入帧。
/// @param down 是否保持物理主按钮按住，不直接修改方案自己的手势标志。
/// @details 窗口位置与尺寸固定，避免桌面窗口管理器或 DPI 改变输入命中。
/// 输入先排队再 NewFrame，保证方案与默认控制器看到同一份平台状态。
/// 调用后结束整个 ImGui 帧，不用直接调用私有 handleInteractions 模拟结果。
bool frame(MMM::Canvas::Basic2DCanvasInteraction&     interaction,
           const MMM::Common::Render::RenderSnapshot& snapshot, bool down,
           ImVec2 pointer = { 150, 150 })
{
    auto& io = ImGui::GetIO();
    // pointer 使用屏幕坐标，默认点按与后续拖动都经生产窗口转换到局部坐标。
    // 手势推进不自行派发 Brush 命令，避免跳过控制器的起笔和释放门禁。
    // 按下原点位于内容区，排除从标题栏或其他窗口拖入的情况。
    io.AddMousePosEvent(pointer.x, pointer.y);
    io.AddMouseButtonEvent(0, down);
    ImGui::NewFrame();
    ImGui::SetNextWindowPos({ 0, 0 });
    ImGui::SetNextWindowSize({ 400, 400 });
    // 使用真实主画布的稳定 ID 前缀，让快捷键经过生产焦点门禁。
    // 可见标题不变，菜单和拾取仍复用同一固定测试窗口。
    ImGui::Begin("SurfaceTest###Canvas_Probe",
                 nullptr,
                 ImGuiWindowFlags_NoSavedSettings);
    // 焦点来自正式窗口栈，不能把测试硬编码的 focused 标志交给方案。
    // 已打开菜单时保留其焦点，强制聚焦父窗口会人为关闭标准弹出菜单。
    if ( !ImGui::IsPopupOpen(
             nullptr,
             ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) )
        ImGui::SetWindowFocus();
    interaction.update(nullptr, &snapshot, 300, 300);
    // 使用和生产画布相同的身份查询菜单，不通过私有成员强行开启。
    ImGui::PushID("Canvas_Probe");
    const bool menuOpen = ImGui::IsPopupOpen("SelectionEditMenu");
    ImGui::PopID();
    ImGui::End();
    ImGui::EndFrame();
    return menuOpen;
}
/// @brief 用真实 ImGui 鼠标帧验证逐部件拾取框拖拽和 Note 外观模式恢复。
/// @return 默认关闭、部件独立、同号采样隔离和原尺寸手柄均通过时为真。
/// @details 通过生产模式切换入口设定用户意图，不直接改私有捕获或缩放结果。
/// 指针起点来自窗口实际内容原点，不用伪造局部 hovered 标志绕过窗口路由。
/// 源快照故意保持不变，检验新范围由本地配置即时呈现，不依赖异步回流。
/// @post 恢复原视觉配置；保存输出由 CTest 的配置根隔离。
bool testVisualPickingBoundsResize()
{
    using namespace MMM;
    // 方案注册表切换后旧对象可能失效，先按值保存其稳定 ID。
    const std::string originalProfile(Interaction::activeProfile().id());
    Interaction::synchronizeProfile("classic-desktop", true);
    Interaction::synchronizeProfile("classic-desktop", true);
    // 布局模式立即读取引擎当前工具，不等待渲染快照异步回流。
    // 因而通过正式切换命令建立状态，不能只伪造 snapshot.currentTool。
    auto&      engine       = Logic::EditorEngine::instance();
    const auto originalTool = engine.getCurrentTool();
    engine.pushCommand(Logic::CmdChangeTool{ Logic::EditTool::Layout });
    auto&      app                          = Config::AppConfig::instance();
    const auto original                     = app.getVisualConfig();
    auto&      visual                       = app.getVisualConfig();
    visual.noteScaleX                       = 1.2F;
    visual.noteScaleY                       = 1.1F;
    visual.interactionHitboxScaleX          = 1.2F;
    visual.interactionHitboxScaleY          = 1.5F;
    visual.interactionHitboxComponents      = {};
    visual.interactionHitboxComponents[0].x = 1.5F;
    // 使用不同全局和部件倍率，拖动时必须只改部件，不能重写全局或外观。
    // 三个部件同号实体、不同类型，避免仅按实体合并也能通过本例。
    Common::Render::RenderSnapshot snapshot;
    snapshot.hasBeatmap = snapshot.isHoveringCanvas = true;
    snapshot.trackCount                             = 4;
    snapshot.currentTool                            = Logic::EditTool::Layout;
    snapshot.hitboxes = { { static_cast<entt::entity>(42),
                            Logic::HoverPart::Head,
                            -1,
                            80,
                            80,
                            40,
                            20 },
                          { static_cast<entt::entity>(42),
                            Logic::HoverPart::HoldBody,
                            -1,
                            170,
                            180,
                            20,
                            40 },
                          { static_cast<entt::entity>(42),
                            Logic::HoverPart::SampleAnchor,
                            -1,
                            230,
                            100,
                            20,
                            20,
                            Logic::ChartObjectKind::AudioSample } };
    snapshot.hitboxes[1].renderSizePart = Config::NoteSizePart::HoldBody;
    Canvas::Basic2DCanvasInteraction controller("VisualBounds",
                                                "Canvas_VisualBounds");
    bool passed = !controller.pickingBoundsEditing();
    // 默认关闭属于用户可见契约，不能让前一个画布的开关传到新实例。
    // 这个检查先于显式打开模式，不以测试夹具自己重置私有状态来保证。
    ImVec2 origin{};
    /// @brief 使用真实窗口内容原点发送完整鼠标帧，不访问控制器私有布局入口。
    /// @warning CPU 回归仍执行正式结束保存，环境由 CTest 隔离。
    const auto render = [&](bool down, ImVec2 point) {
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(origin.x + point.x, origin.y + point.y);
        io.AddMouseButtonEvent(0, down);
        // 按下和释放交给正式输入队列；窗口与原点由 ImGui 本帧实际布局建立。
        // 不派发内部缩放命令，也不手动填充被捕获的角点成员。
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({ 0, 0 });
        ImGui::SetNextWindowSize({ 400, 400 });
        ImGui::Begin(
            "VisualBounds###Canvas_VisualBounds",
            nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoSavedSettings);
        ImGui::SetWindowFocus();
        origin = ImGui::GetCursorScreenPos();
        // 从真实内容原点向画布传递指针，避免把标题和边距混入比例计算。
        controller.update(nullptr, &snapshot, 300, 300);
        ImGui::End();
        ImGui::EndFrame();
    };
    // 两次空闲帧建立窗口树和真实原点，首次按下不能借初始化状态命中。
    render(false, { 100, 100 });
    render(false, { 100, 100 });
    /// @brief 每次执行完整按下、移动和释放，结果从正式配置读取。
    const auto drag = [&](ImVec2 start, ImVec2 end) {
        // 空闲帧先建立悬浮，再产生实际按下边沿，避免上一笔释放状态干扰。
        // 每组都正常释放，后一个目标必须重新执行拾取与类别映射。
        render(false, start);
        render(true, start);
        render(true, end);
        render(false, end);
    };
    /// @brief 只容忍浮点往返尾差，不掩盖一像素级的手柄偏移。
    const auto equal = [](float a, float b) { return std::abs(a - b) < 1e-4F; };
    // 全局倍率不为一，若把有效矩形误当成原始矩形，会产生重复补偿。
    // 三次拖动共享同一个未更新快照，覆盖逻辑帧尚未回流的交互窗口。
    // 每笔后再检查其他类别，避免只有最后一次结果正确却污染之前的配置。
    controller.setPickingBoundsEditing(true);
    // 使用控件自身调用的模式切换入口，只表达用户选择，不设置拖动身份。
    // 后续全部倍率变化必须来自画布真实鼠标帧。
    // 头部有效框为 [64,75]..[136,105]，围绕中心双向加倍。
    // 起始抓取点与原始 Note 四角不同，能检测是否错误使用了外观框。
    drag({ 64, 75 }, { 28, 60 });
    // 期望值依据同一角点相对中心的两倍距离，不复述生产缩放 helper。
    // Note 外观作为独立哨兵，防止只换了覆盖框而仍修改 noteScale 字段。
    passed &= equal(visual.interactionHitboxComponents[0].x, 3) &&
              equal(visual.interactionHitboxComponents[0].y, 2) &&
              equal(visual.noteScaleX, 1.2F) && equal(visual.noteScaleY, 1.1F);
    // 同实体长条体保留单独的四角，不能被合并外包框取代。
    // 更改长条体时已经设置的头部倍率应完整保留。
    drag({ 192, 170 }, { 204, 140 });
    // 身体与头部同号，但类型不同，错误合并会使此角点根本无法捕获。
    // 原始快照不更新，持续缩放若逐帧累乘也会在期望倍率上暴露。
    passed &= equal(visual.interactionHitboxComponents[1].x, 2) &&
              equal(visual.interactionHitboxComponents[1].y, 2) &&
              equal(visual.interactionHitboxComponents[0].x, 3);
    // 音频注册表与音符复用实体号，仍须写回采样锚点类别。
    drag({ 228, 95 }, { 216, 80 });
    // BMS 采样仅提供只读绘制身份，不需要测试创建音频资源或真实解码器。
    // 与玩家物件共用数字 ID，领域串位会直接改错前面已经验证的类别。
    passed &= equal(visual.interactionHitboxComponents[5].x, 2) &&
              equal(visual.interactionHitboxComponents[5].y, 2) &&
              equal(visual.interactionHitboxComponents[1].x, 2) &&
              equal(visual.interactionHitboxScaleX, 1.2F) &&
              equal(visual.interactionHitboxScaleY, 1.5F);
    controller.setPickingBoundsEditing(false);
    // 退出复选模式保留所有自定义范围，并清除上一类别捕获。
    // 只剩头部作为恢复测试，排除长条合并框大小对原尺寸手柄的影响。
    snapshot.hitboxes.resize(2);
    // 取消后同一画布回到原始 Note 四角，不能继续套用已扩大的拾取框。
    // 拾取范围保留用户修改，关闭模式不等于重置范围。
    drag({ 80, 80 }, { 70, 75 });
    // 这里的起点是未放大的原始框；若错误使用捕捉框就无法命中正确角点。
    // 结果同时检查两轴，避免只恢复横向外观调整而纵向仍写拾取倍率。
    passed &= !controller.pickingBoundsEditing() &&
              equal(visual.noteScaleX, 1.8F) &&
              equal(visual.noteScaleY, 1.65F) &&
              equal(visual.interactionHitboxComponents[0].x, 3) &&
              equal(visual.interactionHitboxComponents[0].y, 2);
    // 同一实体的身体手柄改为独立视觉尺寸，不能再改 Head 或拾取倍率。
    visual.notePartScales[0] = { .8F, .7F };
    drag({ 170, 180 }, { 160, 160 });
    passed &= equal(visual.notePartScales[0].x, 1.6F) &&
              equal(visual.notePartScales[0].y, 1.4F) &&
              equal(visual.noteScaleX, 1.8F) &&
              equal(visual.noteScaleY, 1.65F) &&
              equal(visual.interactionHitboxComponents[1].x, 2);
    // 失败时输出每类实际值，区分输入归属失败与错误写入外观参数。
    // 日志必须位于恢复配置之前，否则只能看到原始偏好而无法定位手势。
    // 仅失败路径读取这些固定字段，不增加正常帧或生产交互的日志。
    // 三个部件与最终外观一起报告，跨类别污染也能保留诊断证据。
    if ( !passed )
        XERROR(
            "Visual bounds failed: head=({},{}), body=({},{}), sample=({},{}), "
            "note=({},{})",
            visual.interactionHitboxComponents[0].x,
            visual.interactionHitboxComponents[0].y,
            visual.interactionHitboxComponents[1].x,
            visual.interactionHitboxComponents[1].y,
            visual.interactionHitboxComponents[5].x,
            visual.interactionHitboxComponents[5].y,
            visual.noteScaleX,
            visual.noteScaleY);
    // 手势已正式释放，再恢复夹具配置，避免后续菜单用例继承布局偏好。
    visual = original;
    // 工具同样从正式命令入口恢复，后续右键菜单仍按原工具接收输入。
    engine.pushCommand(Logic::CmdChangeTool{ originalTool });
    // 恢复方案的代际交接与进入时一致，不能让经典方案泄漏到纯鼠标菜单。
    // 第二次同步确认交接完成，后续用例无需承担前一用例的切换保护帧。
    Interaction::synchronizeProfile(originalProfile, true);
    Interaction::synchronizeProfile(originalProfile, true);
    return passed;
}

/// @brief 验证统一选择工具按起笔命中区分物件拖动与空白框选。
/// @return 子部件身份完整转发且跨过另一类区域不切换手势时返回真。
/// @details 使用正式 ImGui 输入帧和事件总线，不直接修改控制器手势标志。
/// 这里只验收输入归属，位移、撤销与跨域转换由逻辑层测试覆盖。
/// @pre 上下文已初始化，前一用例的指针和弹窗事务已经结束。
/// @post 恢复双击参数并解除事件订阅，不写入个人配置或测试资源。
/// @note 起笔身份来自当前 hitbox，不允许复用上一个样本的部位信息。
/// @note 玩家物件和音频采样复用数字实体号，用对象领域防止身份混淆。
/// @note 离开物件后仍要求移动和结束，不能因下一帧没有 hover 就丢失事务。
/// @note 空白框选进入物件区域后仍不发布 StartDrag，避免途中抢占归属。
/// @note 快捷键竞争使用相同物理键，验证当前可配置工具优先于隐藏兼容入口。
/// @note 禁用绘制绑定后再次按键，单独验证旧入口仍可进入选择工具。
/// @note 快捷键只观察 CmdChangeTool，不要求测试进程创建真实编辑会话。
/// @note 完整保存和恢复绑定值，避免用户的原始组合键被测试覆盖。
/// @note 两次按键之间经过正式释放帧，不能用连续按住触发的重复冒充新输入。
bool testUnifiedSelectionGestureOwnership()
{
    using namespace MMM;
    // 使用应用的真实方案交接，保持默认键鼠语义和工具分派。
    Interaction::synchronizeProfile("classic-desktop", true);
    Interaction::synchronizeProfile("classic-desktop", true);
    Canvas::Basic2DCanvasInteraction controller("SurfaceTest", "Canvas_Probe");
    // 快照和控制器跨帧保留；重新创建控制器会掩盖手势归属丢失。
    // 这里只提供拾取身份，不创建 ECS 对象或模拟逻辑线程回流。
    Common::Render::RenderSnapshot snapshot;
    snapshot.hasBeatmap = snapshot.isHoveringCanvas = true;
    snapshot.trackCount                             = 4;
    snapshot.currentTool                            = Logic::EditTool::Marquee;
    // 禁用双击寻时，连续样本仍各自代表一次独立的拖动手势。
    auto&       io              = ImGui::GetIO();
    const float doubleClickTime = io.MouseDoubleClickTime;
    io.MouseDoubleClickTime     = 0.0F;
    // 起笔命令按值保留，才能在帧结束后检查部位、领域与子索引。
    // 移动和结束分开计数，只有完整的事务序列才代表可用拖动。
    int                                      deletions = 0;
    std::vector<Logic::EditTool>             switchedTools;
    std::vector<Logic::CmdStartDrag>         starts;
    std::vector<Logic::CmdSelectEntity>      clicks;
    std::optional<Logic::SelectionOperation> marqueeOperation;
    bool                                     marqueeCtrl = false;
    int   marquees = 0, updates = 0, ends = 0;
    auto& bus = Event::EventBus::instance();
    // 订阅正式事件出口，框选和拖动命令不能在同一笔中同时出现。
    // 订阅不应用命令，避免把逻辑层选择副作用混入本层命中测试。
    const auto subscription =
        bus.subscribe<Event::LogicCommandEvent>([&](const auto& event) {
            // 工具切换也观察正式出口，不能靠快照中的旧工具推断按键结果。
            if ( const auto* change =
                     std::get_if<Logic::CmdChangeTool>(&event.command) )
                switchedTools.push_back(change->tool);
            if ( const auto* start =
                     std::get_if<Logic::CmdStartDrag>(&event.command) )
                starts.push_back(*start);
            if ( const auto* click =
                     std::get_if<Logic::CmdSelectEntity>(&event.command) )
                clicks.push_back(*click);
            deletions +=
                std::holds_alternative<Logic::CmdDeleteSelected>(event.command);
            if ( const auto* marquee =
                     std::get_if<Logic::CmdStartMarquee>(&event.command) ) {
                ++marquees;
                marqueeOperation = marquee->selectionOperation;
                marqueeCtrl      = marquee->isCtrlDown;
            }
            updates +=
                std::holds_alternative<Logic::CmdUpdateDrag>(event.command);
            ends += std::holds_alternative<Logic::CmdEndDrag>(event.command);
        });
    // 聚合所有样本的失败，不能让后一个成功样本覆盖前一个失败结果。
    // 整组完成后才恢复输入环境，保证五类部件共享相同的窗口和配置。
    bool passed = true;
    // 头部、长条尾、箭头和折线节点必须保留各自命中语义。
    // 节点索引故意使用非零值，防止只转发根实体却丢失细分部件。
    const std::array parts{ Logic::HoverPart::Head,
                            Logic::HoverPart::HoldEnd,
                            Logic::HoverPart::FlickArrow,
                            Logic::HoverPart::PolylineNode,
                            Logic::HoverPart::SampleOffset };
    // 每个样本都包含按下、越过物件边界和释放，覆盖持续手势的锁存。
    // 音频偏移使用独立对象领域，验证不把同号实体误当玩家物件。
    for ( const auto part : parts ) {
        const auto kind   = part == Logic::HoverPart::SampleOffset
                                ? Logic::ChartObjectKind::AudioSample
                                : Logic::ChartObjectKind::PlayerNote;
        snapshot.hitboxes = { { .entity   = static_cast<entt::entity>(42),
                                .part     = part,
                                .subIndex = 2,
                                .x        = 0,
                                .y        = 0,
                                .w        = 180,
                                .h        = 180,
                                .kind     = kind } };
        // 上一笔已释放，空闲帧只恢复悬浮，不能制造新的起笔命令。
        // 清空计数晚于该帧，使断言仅统计当前样本自己的事务。
        frame(controller, snapshot, false);
        starts.clear();
        marquees = updates = ends = 0;
        frame(controller, snapshot, true);
        // 移到物件框外也只能继续原拖动，不能临时创建选择框。
        // 横坐标保持在玩家区，避免批注栏的独立输入门禁截获样本。
        frame(controller, snapshot, true, { 150, 250 });
        frame(controller, snapshot, false, { 150, 250 });
        // 必须有移动增量和唯一结束，按下后立即结束的伪拖动不能通过。
        // 先确认数量再访问命令，失败路径也不能越界读取并掩盖原始故障。
        bool matched =
            starts.size() == 1 && marquees == 0 && updates > 0 && ends == 1;
        if ( starts.size() == 1 )
            matched &= starts[0].entity == static_cast<entt::entity>(42) &&
                       starts[0].kind == kind &&
                       starts[0].hitPart == static_cast<int>(part) &&
                       starts[0].hitSubIndex == 2;
        // 保留失败计数以区分拾取失败、分派遗漏和过早结束。
        // 部位不匹配即使计数正确也必须报告，不能退化成仅检查工具状态。
        if ( !matched )
            XERROR(
                "Selection drag part {}: starts={}, marquees={}, updates={}, "
                "ends={}",
                static_cast<int>(part),
                starts.size(),
                marquees,
                updates,
                ends);
        passed &= matched;
    }
    // 光标停在头部原框外侧；默认只会框选，扩大头部后应锁存同一物件。
    // 使用真实输入与正式命令出口，防止只修改覆盖框显示却漏改悬浮拾取。
    snapshot.hitboxes = { { .entity = static_cast<entt::entity>(42),
                            .part   = Logic::HoverPart::Head,
                            .x      = 120,
                            .y      = 0,
                            .w      = 40,
                            .h      = 180 } };
    for ( const bool expanded : { false, true } ) {
        // 同一屏幕位置做阴性与阳性对照，只有部件范围发生变化。
        // 位移超过拖动门槛，排除没有真正起拖导致命令数量为零。
        // 每组包含完整释放，下一组必须重新经过悬浮拾取。
        // 不依赖原框内的成功样本推断边缘命中已经生效。
        snapshot.interactionHitboxComponents[0].x = expanded ? 2.5F : 1.0F;
        frame(controller, snapshot, false, { 110, 100 });
        starts.clear();
        marquees = updates = ends = 0;
        frame(controller, snapshot, true, { 110, 100 });
        frame(controller, snapshot, true, { 115, 110 });
        frame(controller, snapshot, false, { 115, 110 });
        passed &= expanded ? starts.size() == 1 && marquees == 0
                           : starts.empty() && marquees == 1;
    }
    // 测试不把自己的倍率泄漏给后续空白框选与快捷键用例。
    snapshot.interactionHitboxComponents = {};
    // 从空白起笔，随后经过物件命中区域，整笔仍由框选持有。
    // 固定 hitbox 不随指针改写，避免测试把空白条件人为保持到结束。
    // 改变命中区域后保留同一控制器，验证上一笔的部件锁存确实已清除。
    // 框选终点位于这个新区域内，因此会经过真实的物件悬浮候选。
    snapshot.hitboxes.front().x = 0;
    snapshot.hitboxes.front().y = 200;
    snapshot.hitboxes.front().w = 180;
    snapshot.hitboxes.front().h = 80;
    frame(controller, snapshot, false, { 100, 100 });
    // 此次计数从空白按下开始，不能把前面物件事务的结束误算进来。
    // 经过目标时仍不允许发布任何对象拖动更新或结束命令。
    starts.clear();
    marquees = updates = ends = 0;
    frame(controller, snapshot, true, { 100, 100 });
    frame(controller, snapshot, true, { 150, 250 });
    frame(controller, snapshot, false, { 150, 250 });
    if ( marquees != 1 || !starts.empty() || updates != 0 || ends != 0 )
        XERROR(
            "Selection blank drag: starts={}, marquees={}, updates={}, ends={}",
            starts.size(),
            marquees,
            updates,
            ends);
    passed &= marquees == 1 && starts.empty() && updates == 0 && ends == 0;
    // macOS 的 ImGui 会映射 Ctrl 和 Super，并把物理 Ctrl + 左键解释为右键。
    // 框选和点选都要模拟同一个逻辑 Ctrl，避免框选在 macOS 上走另一鼠标入口。
    const ImGuiKey selectionModifier =
        io.ConfigMacOSXBehaviors ? ImGuiMod_Super : ImGuiMod_Ctrl;
    /// @brief 通过实际画布入口发布一次框选起笔和释放。
    /// @param ctrl 是否在起笔前按下 Ctrl。
    /// @note 起笔后释放 Ctrl，验证临时加选不改变后续手势的默认模式。
    const auto dragMarquee = [&](bool ctrl) {
        io.AddKeyEvent(selectionModifier, ctrl);
        frame(controller, snapshot, false, { 100, 100 });
        marquees = 0;
        frame(controller, snapshot, true, { 100, 100 });
        io.AddKeyEvent(selectionModifier, false);
        frame(controller, snapshot, true, { 150, 250 });
        frame(controller, snapshot, false, { 150, 250 });
    };
    dragMarquee(true);
    passed &= marquees == 1 && marqueeCtrl && !marqueeOperation;
    Interaction::synchronizeProfile("mouse-only", true);
    Interaction::synchronizeProfile("mouse-only", true);
    auto&      mouseProfile      = Interaction::activeProfile();
    const auto originalOperation = mouseProfile.selectionOperation();
    mouseProfile.setSelectionOperation(Logic::SelectionOperation::Replace);
    dragMarquee(true);
    passed &= marquees == 1 && marqueeCtrl &&
              marqueeOperation == Logic::SelectionOperation::Add;
    dragMarquee(false);
    passed &= marquees == 1 && !marqueeCtrl &&
              marqueeOperation == Logic::SelectionOperation::Replace;
    mouseProfile.setSelectionOperation(Logic::SelectionOperation::Add);
    dragMarquee(false);
    passed &= marquees == 1 && !marqueeCtrl &&
              marqueeOperation == Logic::SelectionOperation::Add;
    mouseProfile.setSelectionOperation(Logic::SelectionOperation::Subtract);
    dragMarquee(true);
    passed &= marquees == 1 && marqueeCtrl &&
              marqueeOperation == Logic::SelectionOperation::Subtract;

    // 真实鼠标命令交给同一个逻辑选择入口，验证加选与切出都保留其余实体。
    // 这个子场景同时验证画布分派和逻辑层应用，其他样本仍只观察事件。
    // 创建独立注册表，确保结果集合不存在来自之前手势的被选实体。
    // 两个目标是区分「翻转一个」与「替换整组」的最小样本。
    Logic::SessionContext selection;
    selection.currentTool = Logic::EditTool::Marquee;
    Logic::InteractionController selectionController(selection);
    // 拾取框中的 ID 必须在逻辑注册表内有效，否则命令被忽略时无法检验切换。
    const auto first  = selection.noteRegistry.create();
    const auto second = selection.noteRegistry.create();
    selection.noteRegistry.emplace<Logic::NoteComponent>(first);
    selection.noteRegistry.emplace<Logic::NoteComponent>(second);
    snapshot.hitboxes.front().y = 0;
    snapshot.hitboxes.front().h = 180;
    mouseProfile.setSelectionOperation(Logic::SelectionOperation::Replace);
    /// @brief 通过正式画布事件点击一个目标并应用唯一的选择命令。
    /// @param entity 已注册到当前隔离会话中的目标。
    /// @param ctrl 是否在点击前持有加减选修饰键。
    /// @return 目标与命令语义均匹配且转交逻辑层时返回真。
    /// @details 先用释放帧更新命中与修饰键，再推进按下和松开。
    /// 同一控制器保留鼠标历史，第二次点击可走到 ImGui 双击分类。
    /// 命令计数在正式按下前清空，使断言只检查当前输入序列。
    const auto clickNote = [&](entt::entity entity, bool ctrl) {
        // 保留命中框的几何位置，只替换实体 ID，使后面的快速点击真正处于
        // 双击位置容差内。若改变坐标，错误的双击跳转分支可能永远无法触发。
        snapshot.hitboxes.front().entity = entity;
        // 与框选共用平台映射，修饰键仍通过实际事件队列进入画布。
        io.AddKeyEvent(selectionModifier, ctrl);
        frame(controller, snapshot, false, { 110, 100 });
        clicks.clear();
        starts.clear();
        frame(controller, snapshot, true, { 110, 100 });
        frame(controller, snapshot, false, { 110, 100 });
        // 控件既要发出选择，也要停止建立对象拖动事务。
        // 未指定显式集合模式且保留其他对象，才会在逻辑层走单对象切换。
        if ( clicks.size() != 1 || clicks.front().entity != entity ||
             (ctrl && (clicks.front().clearOthers ||
                       clicks.front().selectionOperation || !starts.empty())) )
            return false;
        // 仅应用已验收的命令；失败时不通过手写的测试用集合更新模拟结果。
        selectionController.handleCommand(clicks.front());
        return true;
    };
    // 以普通点击建立原始选区。每次操作后读取真实 ECS 选区，
    // 排除事件参数正确而逻辑层应用结果错误的情况。
    passed &= clickNote(first, false) &&
              selection.selectedNoteEntities.contains(first);
    // 快速连点同一位置必须仍能选入、切出，不能让双击定位吞掉第二次。
    // 双击阈值只对此样本放开，前面的拖动和后面的普通点选都要验证各自入口。
    // 两次 Ctrl 点击使用同一修饰键，验证移出物件无需切换显式减选模式。
    io.MouseDoubleClickTime = 0.3F;
    passed &= clickNote(second, true) &&
              selection.selectedNoteEntities.contains(first) &&
              selection.selectedNoteEntities.contains(second);
    passed &= clickNote(second, true) &&
              selection.selectedNoteEntities.contains(first) &&
              !selection.selectedNoteEntities.contains(second);
    io.MouseDoubleClickTime = 0.0F;
    // 普通点击应替换为唯一目标，并核对 Ctrl 尝试没有写回永久工具状态。
    passed &=
        clickNote(second, false) &&
        !selection.selectedNoteEntities.contains(first) &&
        selection.selectedNoteEntities.contains(second) &&
        mouseProfile.selectionOperation() == Logic::SelectionOperation::Replace;
    frame(controller, snapshot, false);
    // 切回经典方案前恢复先前的显式模式，后续用例可能重新启用纯鼠标。
    // 确保最后释放帧先推进，不让测试的鼠标状态进入后续键盘绑定场景。
    if ( originalOperation )
        mouseProfile.setSelectionOperation(*originalOperation);
    Interaction::synchronizeProfile("classic-desktop", true);
    Interaction::synchronizeProfile("classic-desktop", true);
    // 旧抓取的 1 键仍可进入选择，但不能遮蔽用户将绘制重绑为 1 的意图。
    // 只修改内存配置，离开本用例前恢复完整绑定，避免污染后续菜单测试。
    auto& shortcuts =
        Config::AppConfig::instance().getEditorSettings().shortcutConfig;
    // 配置作用域与画布实例不同。保存测试入口时的对象快照后，
    // 可在同一次运行内独立验证加载迁移、格式化和快捷键分派。
    const auto originalShortcuts = shortcuts;
    // 先加载完整旧默认配置；真实提示和物理键分派都必须使用迁移后的 1／2。
    // 只改构造默认而未迁移磁盘值的实现，不能通过这一条正式加载链路。
    // 配置借用当前测试对象；后面的兼容场景结束时统一还原原绑定。
    // JSON 往返只发生在测试内，不读取或保存运行中应用的个人配置。
    auto oldShortcuts        = originalShortcuts;
    oldShortcuts.toolMarquee = { true, "2", false, false, false, false };
    oldShortcuts.toolDraw    = { true, "3", false, false, false, false };
    shortcuts = nlohmann::json(oldShortcuts).get<Config::ShortcutConfig>();
    const auto& settings = Config::AppConfig::instance().getEditorSettings();
    // 工具栏提示沿用同一个公开绑定和格式化入口，避免显示新键却执行旧键。
    // 当前经典方案不重映射工具键，结果直接代表迁移后的有效绑定。
    // 旧抓取键同样为 1，正式分派仍须只产生一次选择命令。
    passed &=
        UI::ShortcutUtils::formatShortcut(UI::ShortcutUtils::getToolShortcut(
            settings, Logic::EditTool::Marquee)) == "1";
    passed &=
        UI::ShortcutUtils::formatShortcut(UI::ShortcutUtils::getToolShortcut(
            settings, Logic::EditTool::Draw)) == "2";
    for ( const auto& [key, tool] :
          std::array{ std::pair{ ImGuiKey_1, Logic::EditTool::Marquee },
                      std::pair{ ImGuiKey_2, Logic::EditTool::Draw } } ) {
        // 按键前后都经过释放帧，并检查一次输入只产生一次正式工具切换。
        // 不直接调用命令分派，避免遗漏焦点、兼容键或活动方案的竞争。
        switchedTools.clear();
        io.AddKeyEvent(key, true);
        frame(controller, snapshot, false);
        io.AddKeyEvent(key, false);
        frame(controller, snapshot, false);
        passed &= switchedTools.size() == 1 && switchedTools.front() == tool;
    }
    // 重绑定对照把已迁移的默认键与用户主动设置分开，后续两条断言
    // 只改变绘制绑定是否启用，确保回退行为由冲突与否决定。
    // 本场景模拟旧配置，显式把选择绑定到 2，避免新默认 1 抢先命中。
    shortcuts.toolMarquee = { true, "2", false, false, false, false };
    shortcuts.toolMove    = { true, "1", false, false, false, false };
    shortcuts.toolDraw    = shortcuts.toolMove;
    // 显式释放后再按下，确保两轮都是真实边沿，而不是平台按键重复。
    // 当前控制器和窗口不重建，验证和物件拖动共用的正式快捷键入口。
    frame(controller, snapshot, false);
    switchedTools.clear();
    io.AddKeyEvent(ImGuiKey_1, true);
    frame(controller, snapshot, false);
    io.AddKeyEvent(ImGuiKey_1, false);
    frame(controller, snapshot, false);
    passed &= switchedTools.size() == 1 &&
              switchedTools.front() == Logic::EditTool::Draw;
    // 没有其他工具占用旧键时，保留向统一选择工具的兼容回退。
    // 禁用绘制绑定只影响第二轮，不能用直接调用分派函数伪造测试结果。
    shortcuts.toolDraw.enabled = false;
    switchedTools.clear();
    io.AddKeyEvent(ImGuiKey_1, true);
    frame(controller, snapshot, false);
    io.AddKeyEvent(ImGuiKey_1, false);
    frame(controller, snapshot, false);
    passed &= switchedTools.size() == 1 &&
              switchedTools.front() == Logic::EditTool::Marquee;
    // 完成工具兼容分支后才引入编辑绑定，便于区分工具之间的优先级冲突
    // 和工具对普通命令的错误拦截。
    // 编辑动作也能占用旧键；隐藏入口不能在删除命令之前抢先切换工具。
    // 删除只观察事件，不应用到实际谱面，避免测试改变用户数据。
    shortcuts.deleteSelected = shortcuts.toolMove;
    switchedTools.clear();
    deletions = 0;
    // 第三轮仍经同一焦点窗口与真实物理边沿，不直接调用快捷键 helper。
    // 单次删除和零次切换必须同时满足，不能接受同一按键双重分派。
    io.AddKeyEvent(ImGuiKey_1, true);
    frame(controller, snapshot, false);
    io.AddKeyEvent(ImGuiKey_1, false);
    frame(controller, snapshot, false);
    passed &= switchedTools.empty() && deletions == 1;
    shortcuts = originalShortcuts;
    // 恢复完整配置对象，旧版迁移可能同时影响未单独断言的默认字段。
    // 事件订阅最后解除，该用例的测试回调不应观察右键菜单的后续命令。
    // 清理晚于最后一次释放，确保结束命令也被事件订阅验收。
    bus.unsubscribe<Event::LogicCommandEvent>(subscription);
    // 双击配置和方案都恢复，后续菜单测试使用其原本的交互入口。
    // 最后一帧已经释放按钮，方案交接不依靠强行清空私有状态。
    io.MouseDoubleClickTime = doubleClickTime;
    Interaction::synchronizeProfile("mouse-only", true);
    Interaction::synchronizeProfile("mouse-only", true);
    return passed;
}
/// @brief 用实际右键菜单验证导航锁存、视觉偏移及先定位后播放的顺序。
/// @return 菜单点击只产生预期导航命令且经典方案不出现入口时返回真。
/// @details 所有点击经过正式 update，不直接调用私有扩展菜单函数。
/// 弹窗打开后故意改变快照时间，避免只验证静止场景下的偶然一致。
/// 非有限落点应无副作用退出，不能以播放头或零点代替指定位置。
/// @pre ImGui 上下文已建立，前一个用例的菜单和指针事务已经结束。
/// @post 临时视觉配置、方案和事件订阅在返回前恢复。
/// @note 固定窗口使用真实 ImGui 弹窗尺寸，允许自动避让屏幕边缘。
/// @note 不创建音频或 GPU 设备，只观察发往逻辑层的语义命令。
/// @note 计数区分定位、开启播放和开始编辑，避免仅按事件总数判断。
/// @note 临时偏移仅修改内存，退出时恢复，不写入个人配置文件。
bool testMenuNavigation()
{
    using namespace MMM;
    auto&      visual         = Config::AppConfig::instance().getVisualConfig();
    const auto originalOffset = visual.visualOffset;
    visual.visualOffset       = 0.125F;
    const double                     offset = visual.getEffectiveVisualOffset();
    Canvas::Basic2DCanvasInteraction controller("SurfaceTest", "Canvas_Probe");
    Common::Render::RenderSnapshot   snapshot;
    snapshot.hasBeatmap        = true;
    snapshot.isHoveringCanvas  = true;
    snapshot.currentTool       = Logic::EditTool::Marquee;
    snapshot.trackCount        = 4;
    snapshot.beatmapPathKey    = "navigation.mmm";
    snapshot.beatmapInstanceId = 1;
    snapshot.isSnapped         = true;
    snapshot.currentTime       = 1.0;
    std::vector<double> seeks;
    std::string         order;
    int                 edits = 0;
    auto&               bus   = Event::EventBus::instance();
    const auto          subscription =
        bus.subscribe<Event::LogicCommandEvent>([&](const auto& event) {
            // 捕获生产队列中的实际时间与事件顺序，不能只看按钮视觉反馈。
            // 订阅不应用命令，后续快照变化只由用例显式提供。
            // 小写 p 只表示显式开启，错误的暂停会写为 x 而非同一计数。
            // 普通 hover 更新不算编辑，起笔类命令才表示关闭点击发生穿透。
            if ( const auto* command =
                     std::get_if<Logic::CmdSeek>(&event.command) ) {
                seeks.push_back(command->time);
                order += 's';
            }
            if ( const auto* command =
                     std::get_if<Logic::CmdSetPlayState>(&event.command) )
                order += command->isPlaying ? 'p' : 'x';
            edits +=
                std::holds_alternative<Logic::CmdStartMarquee>(event.command) ||
                std::holds_alternative<Logic::CmdStartBrush>(event.command);
        });
    // 无 hitbox 保证没有重叠子菜单，行号只表示真实可见项的顺序。
    // 控制器独立于前一个用例的候选和实例，不借用其私有菜单状态。
    // 没有选中物件时属性子菜单仍占一行，但不能改变导航项的顺序。
    // 每轮新开菜单，下一轮目标必须重新锁存，不能复用上一次锚点。
    // 起点由真实右键边沿记录，测试不直接赋值控制器的目标时间。
    // 右键释放之后才取弹窗几何，避免用首次出现的临时尺寸计算坐标。
    auto clickNavigation = [&](double anchor, bool play) {
        snapshot.snappedTime = anchor;
        snapshot.hoveredTime = anchor;
        frame(controller, snapshot, false);
        ImGui::GetIO().AddMouseButtonEvent(1, true);
        const bool opened = frame(controller, snapshot, false);
        ImGui::GetIO().AddMouseButtonEvent(1, false);
        frame(controller, snapshot, false);
        auto& stack = ImGui::GetCurrentContext()->OpenPopupStack;
        if ( !opened || stack.empty() || !stack.back().Window ) return false;
        const auto* popup = stack.back().Window;
        // 前 14 项后有四条分隔线；弹窗会避让边缘，不硬编码屏幕位置。
        // 使用当前字体行高，保持菜单边距与项目真实交互一致。
        // 行号计数包含三种选择模式，分隔线只累加像素高度而不是行数。
        // 读取窗口几何仅限测试，生产菜单不依赖 ImGui 内部窗口结构。
        const int    row   = play ? 15 : 14;
        const auto&  style = ImGui::GetStyle();
        const ImVec2 target{ popup->Pos.x + popup->Size.x * 0.5F,
                             popup->DC.CursorStartPos.y +
                                 row * ImGui::GetTextLineHeightWithSpacing() +
                                 4 * (1.0F + style.ItemSpacing.y) +
                                 ImGui::GetTextLineHeight() * 0.5F };
        // 指针移到菜单且快照更新到别处后，仍必须使用右键起点。
        // 鼠标按下与释放分两帧送入，不能绕过标准菜单的激活时机。
        // 两个时间字段都改变，能够发现吸附与连续时间被任意重读的错误。
        // 关闭后还推进一个空闲帧，确保下一次右键属于独立事务。
        snapshot.snappedTime = 12.0;
        snapshot.hoveredTime = 13.0;
        frame(controller, snapshot, true, target);
        frame(controller, snapshot, false, target);
        const bool closed = ImGui::GetCurrentContext()->OpenPopupStack.empty();
        frame(controller, snapshot, false);
        return closed;
    };
    bool passed = clickNavigation(3.25, false);
    passed &= seeks.size() == 1 && order == "s";
    passed &= clickNavigation(4.5, true);
    passed &= seeks.size() == 2 && order == "ssp";
    if ( seeks.size() == 2 ) {
        // 偏移包含平台固定分量，不只减去用户配置的可变部分。
        // 用户偏移设为非零，使完全遗漏换算的实现无法偶然通过。
        // 先验证条目数量再索引，错误行或重复命令以断言失败结束。
        passed &= std::abs(seeks[0] - (3.25 - offset)) < 1e-9;
        passed &= std::abs(seeks[1] - (4.5 - offset)) < 1e-9;
    }
    snapshot.isSnapped = false;
    passed &= clickNavigation(2.75, false);
    passed &=
        seeks.size() == 3 && std::abs(seeks.back() - (2.75 - offset)) < 1e-9;
    // 菜单关闭的左键点击不得穿透为画布框选或绘制。
    // 连续时间场景关闭吸附标记，旧的 snappedTime 不应重新参与导航。
    // 非有限落点仍真实点击播放项，不能只测试一个未被激活的禁用按钮。
    // 非法输入既不能 Seek，也不能单独在旧播放头开启播放。
    passed &= edits == 0;
    passed &= clickNavigation(std::numeric_limits<double>::quiet_NaN(), true);
    passed &= seeks.size() == 3 && order == "ssps";
    // 经典右键仍采用原工具行为，不出现本轮新增的导航菜单。
    // 走正式方案切换边界，不直接替换策略或修改物理修饰键。
    // 所有按钮都已释放，不能把活动手势阻止切换误认为经典菜单行为。
    // 退出前恢复纯鼠标方案和视觉配置，监听解除先于局部状态析构。
    Interaction::synchronizeProfile("classic-desktop", true);
    Interaction::synchronizeProfile("classic-desktop", true);
    ImGui::GetIO().AddMouseButtonEvent(1, true);
    passed &= !frame(controller, snapshot, false);
    ImGui::GetIO().AddMouseButtonEvent(1, false);
    frame(controller, snapshot, false);
    Interaction::synchronizeProfile("mouse-only", true);
    Interaction::synchronizeProfile("mouse-only", true);
    bus.unsubscribe<Event::LogicCommandEvent>(subscription);
    visual.visualOffset = originalOffset;
    return passed;
}
/// @brief 通过真实鼠标边沿验证擦除粒度锁存及绘制取消不会变成删除。
/// @return 新旧方案的命令、释放顺序及下一笔恢复全部正确时返回真。
/// @details 用例只观察命令，不伪造私有按下状态或逻辑快照回流。
/// 纯鼠标整条/子段语义必须独立于 Shift，经典擦除仍允许中途松开 Shift。
/// @note 取消后的下一笔必须正常提交，不能通过永久屏蔽指针让测试表面通过。
/// @pre 上一场景已经关闭菜单，左右中键均已释放。
/// @post 恢复纯鼠标局部擦除默认值，解除本用例的局部事件监听。
bool testMouseEraseAndCancel()
{
    using namespace MMM;
    Canvas::Basic2DCanvasInteraction controller("SurfaceTest", "Canvas_Probe");
    Common::Render::RenderSnapshot   snapshot;
    // 独立控制器只绑定快照，不加载用户谱面或建立音频设备。
    // 空命中框排除拾取差异，本轮只检查输入语义与命令载荷。
    // 固定四轨与窗口几何，使移动超过正式拖动阈值。
    snapshot.hasBeatmap = snapshot.isHoveringCanvas = true;
    snapshot.currentTool                            = Logic::EditTool::Draw;
    snapshot.trackCount                             = 4;
    // 起笔、连续更新和取消标志分别记录，不能只确认首帧正确。
    // 普通结束与取消结束属于不同结果，数量相同也不能混淆。
    // 捕获命令不在此执行，物件恢复由续写用例独立验证。
    std::vector<bool> starts, updates, ends;
    int               brushes = 0, eraseEnds = 0;
    auto&             bus = Event::EventBus::instance();
    const auto        subscription =
        // 观察正式事件出口，不把私有布尔赋值视为业务成功。
        // 悬浮与坐标更新不算擦除，只有编辑命令进入计数。
        // 监听引用局部数组，返回之前必须先解除订阅。
        bus.subscribe<Event::LogicCommandEvent>([&](const auto& event) {
            if ( const auto* c =
                     std::get_if<Logic::CmdStartErase>(&event.command) )
                starts.push_back(c->isShiftDown);
            if ( const auto* c =
                     std::get_if<Logic::CmdUpdateErase>(&event.command) )
                updates.push_back(c->isShiftDown);
            if ( const auto* c =
                     std::get_if<Logic::CmdEndBrush>(&event.command) )
                ends.push_back(c->cancel);
            brushes +=
                std::holds_alternative<Logic::CmdStartBrush>(event.command);
            eraseEnds +=
                std::holds_alternative<Logic::CmdEndErase>(event.command);
        });
    auto& io      = ImGui::GetIO();
    bool  passed  = true;
    auto& profile = Interaction::activeProfile();
    // 首笔没有 Shift，整条粒度只能来自纯鼠标设置。
    // 方案对象由注册表持有，切换活动方案不会使该观察引用悬空。
    // 设置只改变内存意图，不保存软件偏好。
    profile.setEraseWholePolyline(true);
    frame(controller, snapshot, false);
    io.AddMouseButtonEvent(1, true);
    frame(controller, snapshot, false);
    // 即使应用模式在手势中变化，本笔仍按起笔的整条粒度更新。
    // 右键仍保持按下，此时改变设置只应影响下一笔。
    // 连续更新必须沿用起笔的粒度，不能重读全局值。
    // 下一笔再以局部模式起笔，验证锁存也会正常更新。
    profile.setEraseWholePolyline(false);
    frame(controller, snapshot, false, { 200, 170 });
    passed &= starts.size() == 1 && starts.back() && !updates.empty() &&
              updates.back();
    io.AddMouseButtonEvent(1, false);
    frame(controller, snapshot, false);
    // 真实 Shift 用于验证显式局部模式不会被物理键覆盖。
    // 纯鼠标编辑不需要该键，这是与经典方案隔离的回归场景。
    // 之后切回经典时保持按键，验证旧语义仍能读取它。
    io.AddKeyEvent(ImGuiMod_Shift, true);
    io.AddMouseButtonEvent(1, true);
    frame(controller, snapshot, false);
    frame(controller, snapshot, false, { 220, 180 });
    // 下一笔才采用局部粒度，真实 Shift 不能覆盖纯鼠标明确的选择。
    passed &= starts.size() == 2 && !starts.back() && !updates.back();
    io.AddMouseButtonEvent(1, false);
    frame(controller, snapshot, false);
    // 仅在按钮全部释放后切换，遵守生产方案安全边界。
    // 连续两个安全帧采用与设置页相同的交接协议。
    // 经典配置为空，擦除更新必须重新读取真实 Shift。
    Interaction::synchronizeProfile("classic-desktop", true);
    Interaction::synchronizeProfile("classic-desktop", true);
    io.AddMouseButtonEvent(1, true);
    frame(controller, snapshot, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    frame(controller, snapshot, false, { 240, 190 });
    passed &= starts.size() == 3 && starts.back() && !updates.back();
    io.AddMouseButtonEvent(1, false);
    frame(controller, snapshot, false);
    // 三笔擦除都应正常结束，不能因方案切换吞掉释放。
    // 这个明确基线将与后面的取消阶段隔离。
    // 取消阶段不应额外产生任何擦除起笔。
    passed &= eraseEnds == 3;
    Interaction::synchronizeProfile("mouse-only", true);
    Interaction::synchronizeProfile("mouse-only", true);
    // 两种释放顺序都不能将取消用的右键转成擦除，或让剩余左键重开画笔。
    // 两种松开次序都复用同一个控制器，不靠重建清空状态。
    // 只改变释放顺序，坐标与工具保持一致。
    // 取消立即发布结束，后续释放只能清理输入归属。
    for ( const bool rightFirst : { true, false } ) {
        const int  beforeBrush = brushes;
        const auto beforeEnd   = ends.size();
        frame(controller, snapshot, true);
        frame(controller, snapshot, true, { 200, 190 });
        io.AddMouseButtonEvent(1, true);
        frame(controller, snapshot, true);
        passed &= ends.size() == beforeEnd + 1 && ends.back();
        passed &= controller.hasActivePointerGesture();
        // 中间帧只松开其中一键，另一键仍属于取消事务。
        // 不能在这一帧放开方案切换或重开绘制。
        // 最后一键松开后，下一笔才可以取得输入。
        if ( rightFirst ) io.AddMouseButtonEvent(1, false);
        frame(controller, snapshot, rightFirst);
        passed &= controller.hasActivePointerGesture();
        io.AddMouseButtonEvent(1, false);
        frame(controller, snapshot, false);
        // 完整释放必须清掉门闩，避免永久阻止编辑器交互。
        // 结束数量不能增加，取消也不能再次变成普通提交。
        // 擦除数量维持原基线，证明右键没有被下层重复消费。
        passed &= !controller.hasActivePointerGesture();
        passed &= brushes == beforeBrush + 1 && ends.size() == beforeEnd + 1 &&
                  starts.size() == 3;
    }
    // 同时按下不应创建临时画笔；完全松开后普通单击仍可正常提交。
    // 同时按下尚无临时对象，不应凭空创建或结束画笔。
    // 接着单独点击，证明正常下一笔仍可恢复。
    const auto before      = ends.size();
    const int  beforeBrush = brushes;
    io.AddMouseButtonEvent(1, true);
    frame(controller, snapshot, true);
    io.AddMouseButtonEvent(1, false);
    frame(controller, snapshot, false);
    passed &= brushes == beforeBrush && ends.size() == before;
    frame(controller, snapshot, true);
    frame(controller, snapshot, false);
    passed &=
        brushes == beforeBrush + 1 && ends.size() == before + 1 && !ends.back();
    passed &= starts.size() == 3;
    // 只移除本用例监听，不重置其他生产订阅者。
    // 此时全部按钮已释放，不向后续场景遗留手势。
    bus.unsubscribe<Event::LogicCommandEvent>(subscription);
    return passed;
}
}  // namespace

/// @brief 确认新方案独占生产画布、释放收尾和经典操作恢复的完整链路。
/// @details 用例不创建 Vulkan 设备，字体图集只保留 CPU 数据。
/// 默认配置目录由 CTest 隔离，测试不会改变用户的编辑方案。
/// 第一次窗口帧只建立真实悬浮归属，第二帧才执行按下边沿。
/// 只有正式事件总线收到 CmdSelectAll 才算新方案的选择操作已经发布。
/// 同一帧不得再收到默认 CmdSetMousePosition，证明接管范围覆盖整段操作。
/// 新手势仍活跃时，即使调用者报告安全帧也不能立即切换方案。
/// 释放由生产更新送入当前方案，测试不直接清空其内部标志。
/// 连续安全帧后再切回默认方案，避免跳过手势交接协议。
/// 切回后的真实鼠标命令证明经典控制器恢复，而不是永久关闭编辑。
/// 画布在 ImGui 上下文之前析构，确保观察登记和订阅安全释放。
/// 所有测试输出限于构建树，不写入源码资源或实际谱面。
int main()
{
    ImGui::CreateContext();
    auto& io                        = ImGui::GetIO();
    io.IniFilename                  = nullptr;
    io.DisplaySize                  = { 800, 600 };
    io.DeltaTime                    = 1.0f / 60;
    io.ConfigInputTrickleEventQueue = false;
    unsigned char* pixels{};
    int            width{}, height{};
    // 图集由 ImGui 拥有，不上传设备，也不由用例释放内部像素指针。
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    auto  profile  = std::make_unique<SurfaceProfile>();
    auto* observer = profile.get();
    Interaction::registerProfile(std::move(profile));
    // 激活也走正式安全帧协议，不直接改注册表的活动指针。
    Interaction::synchronizeProfile("surface-test", true);
    Interaction::synchronizeProfile("surface-test", true);
    bool ok = true;
    {
        MMM::Canvas::Basic2DCanvasInteraction interaction("SurfaceTest",
                                                          "Canvas_Probe");
        MMM::Canvas::PlanarObservationInputProjection projection;
        interaction.setInputProjection(projection);
        MMM::Common::Render::RenderSnapshot snapshot;
        // 空工程会被生产入口拒绝，测试必须经过实际有谱面分支。
        snapshot.hasBeatmap = true;
        // 四键布局只提供足够的经典拾取上下文，不添加真实谱面实体。
        snapshot.trackCount       = 4;
        snapshot.isHoveringCanvas = true;
        // 观察正式事件出口，不能把私有状态变化当作命令已执行。
        int        selected = 0, hovered = 0;
        auto&      bus          = MMM::Event::EventBus::instance();
        const auto subscription = bus.subscribe<MMM::Event::LogicCommandEvent>(
            [&](const auto& event) {
                if ( std::holds_alternative<MMM::Logic::CmdSelectAll>(
                         event.command) )
                    ++selected;
                if ( std::holds_alternative<MMM::Logic::CmdSetMousePosition>(
                         event.command) )
                    ++hovered;
            });
        // 第一帧建立真实窗口命中，第二帧才开始方案自己的选择手势。
        frame(interaction, snapshot, false);
        // 按下只允许方案自己发布一次业务命令，经典鼠标跟踪应被抑制。
        frame(interaction, snapshot, true);
        ok &= observer->m_receivedProjection && observer->m_dragging &&
              selected == 1 && hovered == 0;
        // 即使调用者误报物理输入空闲，方案自己的事务 guard 也必须阻止切出。
        ok &= !Interaction::synchronizeProfile("classic-desktop", true);
        // 仍由当前方案接收释放，不能直接修改其私有拖拽状态促成切换。
        frame(interaction, snapshot, false);
        ok &= !observer->m_dragging;
        Interaction::synchronizeProfile("classic-desktop", true);
        ok &= Interaction::synchronizeProfile("classic-desktop", true);
        // 切回经典方案后原控制器重新发送鼠标状态，不能永久停留在被接管状态。
        frame(interaction, snapshot, false);
        ok &= hovered > 0 && selected == 1;
        // 在同一生产控制器中切入纯鼠标方案，不直接调用方案方法伪造结果。
        // Draw 工具不需要按键修饰；事件出口仍沿用既有画笔事务。
        Interaction::synchronizeProfile("mouse-only", true);
        Interaction::synchronizeProfile("mouse-only", true);
        snapshot.currentTool = MMM::Logic::EditTool::Draw;
        // 门禁仍要求有效谱面和停止播放，测试不能依靠绕过编辑许可起笔。
        snapshot.hasBeatmap = true;
        // 常速开关关闭时，真实 Shift 仍须进入画布发布的加速滚动命令。
        // 检查最终事件而非只查询方案布尔值，避免输入路由漏传修复后的状态。
        // 显式关掉持久开关，确保本次加速确实来自键盘，而非前一个测试残留。
        Interaction::activeProfile().setAcceleratedScrolling(false);
        bool       shiftScroll = false;
        const auto scrollSubscription =
            bus.subscribe<MMM::Event::LogicCommandEvent>(
                [&](const auto& event) {
                    if ( const auto* scroll =
                             std::get_if<MMM::Logic::CmdScroll>(
                                 &event.command) )
                        shiftScroll |= scroll->isShiftDown;
                });
        io.AddKeyEvent(ImGuiMod_Shift, true);
        // 同帧滚轮与修饰键一起解析，覆盖实际用户按住 Shift 滚动的输入形态。
        io.AddMouseWheelEvent(0, 1);
        frame(interaction, snapshot, false);
        io.AddKeyEvent(ImGuiMod_Shift, false);
        frame(interaction, snapshot, false);
        ok &= shiftScroll;
        // 空闲加速不能证明按住左键时画布也接收滚轮，分开验证两种状态。
        // 在画笔已经起笔、指针静止的帧按下 Shift，避免鼠标移动掩盖路由错误。
        // 此处只验证物理输入经画布发出的意图，实际步长由上面的会话测试核对。
        shiftScroll = false;
        frame(interaction, snapshot, true);
        snapshot.brush.isActive = true;
        io.AddKeyEvent(ImGuiMod_Shift, true);
        io.AddMouseWheelEvent(0, -1);
        frame(interaction, snapshot, true);
        io.AddKeyEvent(ImGuiMod_Shift, false);
        frame(interaction, snapshot, false);
        // 测试画布未绑定运行中的会话，需同步收笔后的快照供下一次点击使用。
        snapshot.brush.isActive = false;
        bus.unsubscribe<MMM::Event::LogicCommandEvent>(scrollSubscription);
        // 解除观察后再核对结果，避免下一组绘制手势污染滚轮断言。
        ok &= shiftScroll;
        int  starts = 0, updates = 0, ends = 0;
        bool extended      = true;
        bool bypassPayload = true;
        // 记录所有画笔事件而非最后一次事件，起笔错误不能被后续更新掩盖。
        // 计数限定本次订阅生命周期，前面的方案接管测试不计入。
        const auto brushSubscription =
            bus.subscribe<MMM::Event::LogicCommandEvent>(
                [&](const auto& event) {
                    // 起笔与更新都必须携带相同延伸语义，释放只提交一次。
                    if ( const auto* start =
                             std::get_if<MMM::Logic::CmdStartBrush>(
                                 &event.command) ) {
                        ++starts;
                        extended &= start->isShiftDown;
                        // 除了延伸意图，还要验证门槛实际随正式起笔命令发布。
                        // 单测直接给 DrawTool 正确标志，不能替代这里的 UI
                        // 路由检查。
                        extended &= start->m_requireSnappedHoldDrag;
                        bypassPayload &=
                            start->isCtrlDown && start->bypassSnapAtStart;
                    }
                    if ( const auto* update =
                             std::get_if<MMM::Logic::CmdUpdateBrush>(
                                 &event.command) ) {
                        ++updates;
                        extended &= update->isShiftDown;
                        bypassPayload &= update->isCtrlDown;
                    }
                    if ( std::holds_alternative<MMM::Logic::CmdEndBrush>(
                             event.command) )
                        ++ends;
                });
        // 用真实鼠标绘制验证临时状态进入起笔和连续命令，不伪造物理 Ctrl。
        // 起笔拥有独立字段，避免改变经典 Ctrl 初始落点的既有解释。
        Interaction::activeProfile().setBypassSnapping(true);
        // 无移动点按只有起笔与结束，不能为了纯鼠标绘制凭空生成持续段。
        // 原工具从 NOTE 类型开始，形状变化必须由后续移动命令驱动。
        // 释放不附带额外更新时，单击自然提交单键而不是零长持续段。
        frame(interaction, snapshot, false);
        frame(interaction, snapshot, true);
        frame(interaction, snapshot, false);
        ok &= starts == 1 && updates == 0 && ends == 1 && extended;
        // 持续拖动必须逐帧发布更新，不等待长按计时器或松开才反馈。
        // 两个不同落点覆盖超出拖动阈值后的连续采样，不只检查首次位移。
        // 释放位于最后落点，仍须走既有 EndBrush 事务收尾。
        // 物理 Shift 始终未注入，断言可以发现误改 ImGuiIO 的实现。
        // 快照中的活动画笔模拟逻辑线程已处理 Start，不改变物理 Shift。
        frame(interaction, snapshot, true);
        snapshot.brush.isActive = true;
        frame(interaction, snapshot, true, { 180, 200 });
        frame(interaction, snapshot, true, { 220, 250 });
        frame(interaction, snapshot, false, { 220, 250 });
        ok &= starts == 2 && updates >= 2 && ends == 2 && extended &&
              !io.KeyShift && !io.KeyCtrl && bypassPayload;
        // 下一段领域测试按原网格继续执行，不能继承本用例的免吸附开关。
        // 策略仅保存 UI 线程状态，清理不需要等待后台会话处理配置命令。
        Interaction::activeProfile().setBypassSnapping(false);
        // 仅移除本次观察者，后续经典模式检查继续使用相同主窗口。
        bus.unsubscribe<MMM::Event::LogicCommandEvent>(brushSubscription);
        // 画布命令正确后继续验证领域结果，避免只证明 Shift 字段被改写。
        const bool continuation = testMouseBrushContinuation();
        if ( !continuation )
            XERROR("Mouse brush continuation/cancel restore failed");
        ok &= continuation;
        const bool holdDrag = testMouseHoldRequiresGridDrag();
        if ( !holdDrag ) XERROR("Pure mouse Hold grid threshold regression");
        ok &= holdDrag;
        const bool unsnap = testUnsnapBrushStart();
        if ( !unsnap ) XERROR("Raw brush start or classic start regression");
        ok &= unsnap;
        ok &= testExplicitPasteAnchor();
        if ( !testSelectionOperations() ) {
            XERROR("Selection operation geometry or baseline regression");
            ok = false;
        }
        // 选中工具右键必须打开菜单，Draw 工具的擦除逻辑不能被同时触发。
        // 前面的绘制事务已释放，清理模拟快照后再切换工具。
        // 使用真实按钮事件，不调用 OpenPopup 跳过方案和工具门禁。
        snapshot.brush.isActive = false;
        snapshot.currentTool    = MMM::Logic::EditTool::Marquee;
        frame(interaction, snapshot, false);
        int        edits = 0;
        const auto menuSubscription =
            bus.subscribe<MMM::Event::LogicCommandEvent>(
                [&](const auto& event) {
                    // 菜单拥有输入期间，按下不应建立框选或擦除事务。
                    if ( std::holds_alternative<MMM::Logic::CmdStartErase>(
                             event.command) ||
                         std::holds_alternative<MMM::Logic::CmdStartMarquee>(
                             event.command) )
                        ++edits;
                });
        io.AddMouseButtonEvent(1, true);
        const bool opened = frame(interaction, snapshot, false);
        // 分开报告开启失败与输入泄漏，区分身份查询和焦点生命周期回归。
        if ( !opened ) XERROR("Selection menu did not open");
        ok &= opened;
        io.AddMouseButtonEvent(1, false);
        frame(interaction, snapshot, false);
        const int hoverBeforeMenu = hovered;
        // 未产生编辑也可能改变粘贴目标，所以悬浮更新同样视为失败。
        // 开菜单首帧允许发布落点，后续才要求悬浮命令停止。
        // 粘贴应使用右键位置，而不是上一帧残留的落点。
        // 指针在菜单内移动不能改变粘贴落点或当前选择。
        frame(interaction, snapshot, false, { 180, 170 });
        if ( hovered != hoverBeforeMenu || edits != 0 )
            XERROR("Selection menu leaked hover/edits: {} -> {}, edits {}",
                   hoverBeforeMenu,
                   hovered,
                   edits);
        ok &= hovered == hoverBeforeMenu && edits == 0;
        // 点击外部只关闭菜单，本次按下不得穿透到选中工具。
        // 外部位置仍在窗口内，可以发现仅依赖窗口悬浮造成的穿透。
        // 保持完整按下和释放，不通过销毁上下文掩盖悬挂手势。
        // 本场景不创建管理器，系统剪贴板访问不属于窗口命中测试。
        frame(interaction, snapshot, true, { 50, 250 });
        frame(interaction, snapshot, false, { 50, 250 });
        if ( edits != 0 ) XERROR("Selection menu close leaked {} edits", edits);
        ok &= edits == 0;
        bus.unsubscribe<MMM::Event::LogicCommandEvent>(menuSubscription);
        // 三个候选包含同号采样与折线的不同部位，必须保留完整复合身份。
        // 相同矩形确保命中顺序取决于真实图层规则，而不是测试坐标误差。
        // 节点与头部同属一个音符实体，采样则故意复用相同实体整数。
        // 这个组合能够同时检出只按 entity 去重和丢弃 subIndex 的回归。
        // 三个候选严格按快照顺序插入，预期列表使用画布原有的逆序拾取。
        // 不加载真实资源，避免图形设备或纹理状态影响身份验证结论。
        // 后续仅删除其中一个部位，不通过清空整个快照简化陈旧条目场景。
        // 测试使用新实体号，避免前面的菜单穿透计数掺入本轮选择断言。
        snapshot.hitboxes = { { static_cast<entt::entity>(70),
                                MMM::Common::Render::HoverPart::Head,
                                -1,
                                100,
                                100,
                                100,
                                100 },
                              { static_cast<entt::entity>(70),
                                MMM::Common::Render::HoverPart::PolylineNode,
                                2,
                                100,
                                100,
                                100,
                                100 },
                              { static_cast<entt::entity>(70),
                                MMM::Common::Render::HoverPart::SampleAnchor,
                                -1,
                                100,
                                100,
                                100,
                                100,
                                MMM::Logic::ChartObjectKind::AudioSample } };
        frame(interaction, snapshot, false);
        io.AddMouseButtonEvent(1, true);
        ok &= frame(interaction, snapshot, false);
        // 观察发布结果，而不是仅检查私有优先项是否被赋值。
        // 后续真实左键需要把同一完整身份写入拖动起笔载荷。
        int                         chosen      = 0;
        bool                        nodeDragged = false;
        MMM::Logic::ChartObjectKind chosenKind{};
        const auto                  layerSubscription = bus.subscribe<
            MMM::Event::LogicCommandEvent>([&](const auto& event) {
            if ( const auto* command = std::get_if<MMM::Logic::CmdSelectEntity>(
                     &event.command) ) {
                ++chosen;
                chosenKind = command->kind;
            }
            if ( const auto* command =
                     std::get_if<MMM::Logic::CmdStartDrag>(&event.command) )
                nodeDragged =
                    command->entity == static_cast<entt::entity>(70) &&
                    command->kind == MMM::Logic::ChartObjectKind::PlayerNote &&
                    command->hitPart ==
                        static_cast<std::uint8_t>(
                            MMM::Common::Render::HoverPart::PolylineNode) &&
                    command->hitSubIndex == 2;
        });
        // 列表按渲染逆序，第二项为折线节点；菜单选择必须真的发布选择命令。
        // 直接调用的仅是菜单项激活辅助函数，候选采集与下一次拖动均为真实输入。
        // 若生产代码只更新菜单勾选而没有改变拾取优先级，后续断言会失败。
        ok &= MMM::Canvas::EditorInteractionSurfaceTestAccess::choose(
            interaction, 1, snapshot);
        ok &= chosen == 1 &&
              chosenKind == MMM::Logic::ChartObjectKind::PlayerNote;
        io.AddMouseButtonEvent(1, false);
        frame(interaction, snapshot, false);
        frame(interaction, snapshot, true, { 50, 250 });
        frame(interaction, snapshot, false, { 50, 250 });
        // 返回重叠区域后仍应抓到刚选的节点，不能自动退回最上面的采样。
        // 关闭菜单的点击不属于拖动；释放后另起一笔才允许编辑。
        // 中间空闲帧使 hover 正常刷新，不依赖打开菜单前的缓存命中。
        frame(interaction, snapshot, false);
        frame(interaction, snapshot, true);
        frame(interaction, snapshot, false);
        ok &= nodeDragged;
        // 同号跨 Registry 候选独立选择，不能只按实体整数查找和去重。
        // AudioSample 是独立领域，发给 PlayerNote 注册表会修改错误对象。
        // 两次菜单激活不需要靠重新创建控制器清理状态。
        ok &= MMM::Canvas::EditorInteractionSurfaceTestAccess::choose(
            interaction, 0, snapshot);
        ok &= chosenKind == MMM::Logic::ChartObjectKind::AudioSample;
        const int beforeStale = chosen;
        // 节点在菜单停留时被其他编辑移除；陈旧条目必须没有命令副作用。
        // 只删除节点 hitbox，保留同实体头部，避免整实体检查误判为安全。
        snapshot.hitboxes.erase(snapshot.hitboxes.begin() + 1);
        ok &= !MMM::Canvas::EditorInteractionSurfaceTestAccess::choose(
            interaction, 1, snapshot);
        // 同路径重新载入也会复用实体号，实例代数必须阻止旧菜单操作新谱面。
        // 文件路径保持不变，使测试明确覆盖代数检查而非仅路径比较。
        // 计数保持不变证明失效选择不会静默发送到当前活动会话。
        ++snapshot.beatmapInstanceId;
        ok &= !MMM::Canvas::EditorInteractionSurfaceTestAccess::choose(
            interaction, 0, snapshot);
        ok &= chosen == beforeStale;
        bus.unsubscribe<MMM::Event::LogicCommandEvent>(layerSubscription);
        // 弹窗已完成一次外部点击关闭，后续画布帧应重新获得正常输入权。
        // 只撤销本用例的监听，不影响注册表或其他订阅者。
        bus.unsubscribe<MMM::Event::LogicCommandEvent>(subscription);
    }
    // 控制器已先析构并解除 guard，此时才释放底层 ImGui 输入快照。
    if ( !testUnifiedSelectionGestureOwnership() ) {
        XERROR("Unified selection gesture ownership failed");
        ok = false;
    }
    ok &= testVisualPickingBoundsResize();
    // 分别报告后续用例，避免模式恢复失败被汇总日志掩盖。
    // 每个测试仍执行完整输入序列，不因前一项失败而短路。
    if ( !testMenuNavigation() ) {
        XERROR("Menu navigation failed");
        ok = false;
    }
    if ( !testMouseEraseAndCancel() ) {
        XERROR("Mouse erase and cancel failed");
        ok = false;
    }
    ImGui::DestroyContext();
    if ( !ok )
        XERROR(
            "EditorInteractionSurfaceTest: surface ownership or release "
            "handoff failed");
    return ok ? 0 : 1;
}
