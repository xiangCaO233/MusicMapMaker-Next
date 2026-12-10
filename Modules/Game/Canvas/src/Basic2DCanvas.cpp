#include "canvas/Basic2DCanvas.h"
#include "Basic2DCanvas_Private.h"
#include "ui/interaction/EditorInteraction.h"
/// @file Basic2DCanvas.cpp
/// @brief 实现主谱面画布窗口、会话生命周期和协作视野覆盖层。
///
/// 本文件负责 ImGui 窗口与 EditorEngine 会话之间的编排，
/// 具体鼠标工具行为位于 Basic2DCanvasInteraction，
/// Vulkan 资源重载与命令录制位于 Basic2DCanvas_Rendering.cpp。
/// 主线程只消费并行阶段准备好的不可变 RenderSnapshot，
/// 不在窗口更新中直接遍历逻辑 ECS 或等待逻辑线程。
///
/// 多谱面窗口通过 cameraId 绑定到稳定会话，
/// 可见标题可以随谱名、脏状态和协作状态变化，
/// 但 ### 后的内部窗口 ID 始终使用稳定 canvasName。
/// 最后一个会话关闭时会重置为 Logo 占位页而不是销毁窗口，
/// 以维持编辑器中心停靠结构和欢迎页返回入口。
///
/// 创作教程的临时目标也由本视图负责，原因是目标必须同时依赖：
/// - 当前谱面的真实玩家轨道投影；
/// - 当前相机经过中键横移后的水平偏移；
/// - BPM Timing 与当前分拍数构成的吸附网格；
/// - Scroll、Jump 和 HS 共同决定的时间到屏幕坐标映射；
/// - ImGui 本帧鼠标边沿与逻辑线程上一代画笔快照。
/// 目标只存在于教学 UI，不写入谱面模型，也不进入离屏 Vulkan 顶点。
/// 合法手势仍沿用正常 CmdStartBrush/UpdateBrush/EndBrush 命令链，
/// 失败手势则在结束命令上携带取消标记，由逻辑线程原子丢弃临时画笔。
/// 这种分工避免 UI 直接创建 Note，也避免用普通 Undo 误伤更早的编辑历史。
// 画布直接编辑相机与显示选项，由实现显式依赖完整配置。
#include "canvas/AnnotationTargetHint.h"
#include "canvas/Basic2DCanvasInteraction.h"
#include "canvas/CameraLayoutEditor.h"
#include "canvas/CanvasTabTitle.h"
#include "canvas/CollaborationPeerColor.h"
#include "canvas/CollaborationViewportProjection.h"
#include "canvas/ComposeHoldTarget.h"
#include "canvas/ComposeLessonHintGeometry.h"
#include "canvas/ComposeTargetEligibility.h"
#include "canvas/PlanarObservationCamera.h"
#include "common/ComparisonCanvas.h"
#include "common/LogicCommands.h"
#include "common/render/CanvasCameraMath.h"
#include "common/render/RenderSnapshotBuffer.h"
#include "common/render/TextureID.h"
#include "config/AppConfig.h"
#include "config/EditorSettings.h"
#include "config/VisualConfig.h"
#include "config/skin/SkinConfig.h"
#include "config/skin/translation/TranslationFormat.h"
#include "event/canvas/interactive/ResizeEvent.h"
#include "event/core/EventBus.h"
#include "event/logic/LogicCommandEvent.h"
#include "graphic/imguivk/VKTexture.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "log/colorful-log.h"
#include "logic/EditorEngine.h"
#include "logic/SessionTypes.h"
#include "logic/ecs/system/render/SkinTextureScale.h"
#include "logic/session/CanvasCamera.h"
#include "network/collaboration/CollaborationPlaybackSync.h"
#include "network/collaboration/CollaborationRoom.h"
#include "ui/Icons.h"
#include "ui/UIManager.h"
#include "ui/imgui/CanvasTabManager.h"
#include "ui/imgui/MainDockSpaceUI.h"
#include "ui/imgui/manager/ToolbarView.h"
#include "ui/layout/LayoutContext.h"
#include "ui/utils/UIThemeUtils.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/walkthrough/ComposeLessonCatalog.h"
#include "ui/walkthrough/WalkthroughSpotlight.h"
#include "ui/walkthrough/WelcomeView.h"
#include "ui/workspace/IWorkspacePresentation.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fmt/format.h>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace MMM::Canvas
{
namespace
{
/// @brief 上报真实谱面编辑器的 Dock 标签，并在标签切到前台后完成点击目标。
/// @param manager 提供全局演练高亮状态机。
/// @param window 当前谱面编辑器 ImGui 窗口。
/// @param isBeatmap 当前窗口是否对应真实谱面而非 Logo 占位。
/// @warning UI 热路径：每帧最多遍历当前 Dock 节点的少量标签。
void reportBeatmapTabWalkthroughTarget(UI::UIManager* manager,
                                       ImGuiWindow* window, bool isBeatmap)
{
    // 标签锚点协议：
    // - Logo 会话永远不能满足“已打开谱面”的教学前提；
    // - 浮动窗口没有 Dock 标签，因此等待用户先恢复可点击的标签结构；
    // - 目标矩形必须从 TabBar 的滚动后坐标计算，不能借用窗口标题栏；
    // - 只有鼠标实际点击标签正文时才完成，标签当前可见不等同于用户选择；
    // - 同一语义 ID 可由多张谱面上报，Spotlight 合并为共同可选高亮范围。
    if ( !manager || !isBeatmap || !window || !window->DockNode ||
         !window->DockNode->TabBar ) {
        return;
    }
    auto* tabBar = window->DockNode->TabBar;
    for ( const auto& tab : tabBar->Tabs ) {
        if ( tab.Window != window && tab.ID != window->TabId ) continue;
        const bool central = (tab.Flags & (ImGuiTabItemFlags_Leading |
                                           ImGuiTabItemFlags_Trailing)) == 0;
        // 中央标签会被 TabBar 横向滚动，Leading/Trailing 固定项则不应用滚动量。
        const float x =
            tabBar->BarRect.Min.x +
            (central ? std::trunc(tab.Offset - tabBar->ScrollingAnim)
                     : tab.Offset);
        const float height = GImGui->FontSize + tabBar->FramePadding.y * 2.0F;
        // 两端裁剪防止滚动到栏外的标签产生跨越其它 Dock 区域的高亮孔洞。
        const ImVec2 minimum{ std::max(x, tabBar->BarRect.Min.x),
                              tabBar->BarRect.Min.y };
        const ImVec2 maximum{ std::min(x + tab.Width, tabBar->BarRect.Max.x),
                              std::min(tabBar->BarRect.Min.y + height,
                                       tabBar->BarRect.Max.y) };
        manager->walkthroughSpotlight().reportTarget(
            "editor.beatmap-tab", minimum, maximum, window->Viewport);
        const ImVec2 mouse = ImGui::GetMousePos();
        // 关闭按钮占据标签最右侧一个字高；点击该区只关闭，不视为选择谱面。
        // 这里读取按下边沿而非当前选中状态，确保用户作出一次明确选择。
        // 后台谱面同样执行 Begin 并上报矩形，因此无需预先固定活动会话。
        // 点击范围排除关闭区，避免关闭某张谱面时误推进介绍步骤。
        const float closeLeft =
            maximum.x - tabBar->FramePadding.x - GImGui->FontSize;
        const bool inCloseButton = window->HasCloseButton &&
                                   mouse.x >= closeLeft &&
                                   mouse.y >= minimum.y && mouse.y < maximum.y;
        const bool clicked =
            UI::Interaction::mouseClicked(ImGuiMouseButton_Left) &&
            mouse.x >= minimum.x && mouse.x < maximum.x &&
            mouse.y >= minimum.y && mouse.y < maximum.y && !inCloseButton;
        if ( clicked )
            manager->walkthroughSpotlight().completeTarget(
                "editor.beatmap-tab");
        return;
    }
}

/// @brief 上报主画布各语义区域，并按完整可见性完成横向拖动目标。
/// @param manager 提供演练高亮状态机。
/// @param snapshot 当前真实谱面的渲染快照。
/// @param canvasPosition 画布内容左上角屏幕坐标。
/// @param canvasSize 画布内容逻辑尺寸。
/// @details 阶段三与阶段四使用不同语义 ID，但共用同一份实际轨道投影。
/// 这样阶段三曾经完成的介绍不会跳过阶段四重新要求的主轨道复位动作。
/// 拖动步骤突出整个画布，介绍步骤只突出目标区域；两者不能交换矩形，
/// 否则用户可能在玩家区仍有一部分离屏时提前通过完整可见性检查。
/// 编辑器个性化目标沿用该画布的屏幕原点和当前 RenderSnapshot。
/// 重复组件只取首个可见实例，避免拍号和时间文字形成全屏长框。
/// 用户可自由选择布局位置，目标仅供指引，拖动数值不自动完成。
/// 不可见的可选组件退回画布范围，步骤文字解释如何在面板启用。
/// 草稿或 BGM 区关闭时同样退回画布，保留引导确认按钮。
/// 主轨道和辅助区的宽度来自独立投影，不能用左右镜像推测。
/// Note 尺寸步骤仅在活动时查询可见拾取盒，平时不增加扫描成本。
/// 目标上报前裁剪到当前画布，不照亮旁边的时间线和预览。
/// @warning UI 热路径：只执行一次轨道投影和固定数量的矩形裁剪。
void reportCanvasWalkthroughTargets(
    UI::UIManager* manager, const Common::Render::RenderSnapshot& snapshot,
    const ImVec2& canvasPosition, const ImVec2& canvasSize)
{
    // 区域教学必须复用实际渲染使用的快照字段：
    // - trackCount 决定玩家区和默认辅助轨宽；
    // - canvasHorizontalOffsetX 是中键横移后的唯一完成判定来源；
    // - professionalMode 通过 draftLanesEnabled 决定草稿区是否真实存在；
    // - bmsEditingEnabled 决定 BGM 区是否能够显示和接收编辑；
    // - 运行时追加轨也属于用户需要完整看到的可操作区域。
    // 这里不读取逻辑会话或输入手势，避免 UI 线程与逻辑线程产生第二套状态。
    if ( !manager || !snapshot.hasBeatmap || canvasSize.x <= 1.0F ||
         canvasSize.y <= 1.0F ) {
        return;
    }
    const auto& visual = Config::AppConfig::instance().getVisualConfig();
    const auto& layout = visual.trackLayoutForKeyCount(snapshot.trackCount);
    const auto  projection =
        Logic::calculateCanvasLaneProjection(canvasSize.x,
                                             snapshot.trackCount,
                                             snapshot.bgmTrackCount,
                                             layout,
                                             snapshot.canvasHorizontalOffsetX,
                                             true,
                                             snapshot.bmsEditingEnabled,
                                             snapshot.draftLanesEnabled,
                                             snapshot.draftTrackCount,
                                             true);
    if ( !projection.valid ) return;

    auto& spotlight = manager->walkthroughSpotlight();
    // 介绍步骤允许目标部分位于屏幕外，但高亮只能覆盖本帧实际可见交集。
    // 这与拖动步骤的“完整可见”判定刻意不同：前者负责解释，后者负责验收。
    const auto reportRegion =
        [&](std::string_view id, float left, float right) {
            const float clippedLeft  = std::clamp(left, 0.0F, canvasSize.x);
            const float clippedRight = std::clamp(right, 0.0F, canvasSize.x);
            // 完全离屏或退化区域保持等待，不能绘制宽度为零的遮罩孔洞。
            if ( clippedRight <= clippedLeft ) return;
            spotlight.reportTarget(
                id,
                { canvasPosition.x + clippedLeft, canvasPosition.y },
                { canvasPosition.x + clippedRight,
                  canvasPosition.y + canvasSize.y },
                ImGui::GetWindowViewport());
        };
    const auto fullyVisible = [&](float left, float right) {
        // 半像素容差吸收投影与 ImGui 逻辑像素换算误差，不放宽一整条轨道。
        constexpr float EPSILON = 0.5F;
        return right > left && left >= -EPSILON &&
               right <= canvasSize.x + EPSILON;
    };

    // 拖动画布阶段突出整个交互面，具体区域完整进入视口后由业务状态完成。
    // 三个目标可以每帧同时上报；Spotlight 只会接纳当前步骤声明的那个 ID。
    // 因而此处无需查询当前步骤，也不会让某一区域完成状态误推进下一步。
    spotlight.reportTarget(
        "editor.canvas.pan-draft",
        canvasPosition,
        { canvasPosition.x + canvasSize.x, canvasPosition.y + canvasSize.y },
        ImGui::GetWindowViewport());
    spotlight.reportTarget(
        "editor.canvas.pan-annotation",
        canvasPosition,
        { canvasPosition.x + canvasSize.x, canvasPosition.y + canvasSize.y },
        ImGui::GetWindowViewport());
    spotlight.reportTarget(
        "editor.canvas.pan-bgm",
        canvasPosition,
        { canvasPosition.x + canvasSize.x, canvasPosition.y + canvasSize.y },
        ImGui::GetWindowViewport());
    spotlight.reportTarget(
        "compose.canvas.pan-player",
        canvasPosition,
        { canvasPosition.x + canvasSize.x, canvasPosition.y + canvasSize.y },
        ImGui::GetWindowViewport());
    // 创作段落需要同时看到主轨道和草稿参照；播放自动推进，编辑留在画布内。
    const ImVec2 canvasEnd{ canvasPosition.x + canvasSize.x,
                            canvasPosition.y + canvasSize.y };
    spotlight.reportTarget("compose.lesson.playback",
                           canvasPosition,
                           canvasEnd,
                           ImGui::GetWindowViewport());
    spotlight.reportTarget("compose.lesson.practice",
                           canvasPosition,
                           canvasEnd,
                           ImGui::GetWindowViewport());
    if ( projection.draftLaneCount > 0 &&
         fullyVisible(projection.draftLeftX, projection.draftRightX) ) {
        // 关闭专业模式时计数为零，路线继续等待并由提示说明如何开启。
        spotlight.completeTarget("editor.canvas.pan-draft");
    }
    if ( fullyVisible(projection.annotationLeftX,
                      projection.annotationRightX) ) {
        // 批注区不依赖 BGM 开关，按自身完整边界单独验收横移阶段。
        // 左右边界都进入画布才算完成，不能只凭批注中心或局部露出推进。
        // 该区域始终存在，因此不使用轨道数量作为额外启用条件。
        // 独立目标保证批注完成后仍需继续横移并单独验收 BGM 区。
        spotlight.completeTarget("editor.canvas.pan-annotation");
    }
    if ( projection.bgmLaneCount > 0 &&
         fullyVisible(projection.bgmLeftX, projection.bgmRightX) ) {
        // BMS 关闭或没有可访问轨道时不能把空区间误判成已完整显示。
        spotlight.completeTarget("editor.canvas.pan-bgm");
    }
    if ( fullyVisible(projection.player.leftX, projection.player.rightX) ) {
        // 创作阶段重新验收玩家区，不复用阶段三已经完成过的进度状态。
        spotlight.completeTarget("compose.canvas.pan-player");
    }

    // 玩家区始终是主介绍锚点，辅助区域则只在对应功能实际启用时上报。
    // 区域上报顺序不代表路线顺序，JSON 步骤才是唯一编排来源。
    // Spotlight 按语义 ID 过滤无关矩形，未进入本主题时这些调用保持无操作。
    // 所有矩形共享画布纵向范围，使说明不会误导为只作用于某个时间片段。
    // player 使用实际布局边界，不能假定画布中央或固定四轨宽度。
    reportRegion("editor.canvas.player",
                 projection.player.leftX,
                 projection.player.rightX);
    reportRegion("compose.canvas.player",
                 projection.player.leftX,
                 projection.player.rightX);
    if ( projection.draftLaneCount > 0 )
        // 草稿区按自身右锚点和独立轨宽计算，不能从玩家区简单向左镜像。
        reportRegion("editor.canvas.draft",
                     projection.draftLeftX,
                     projection.draftRightX);
    reportRegion("editor.canvas.annotation",
                 projection.annotationLeftX,
                 projection.annotationRightX);
    // 批注沟槽不依赖 BGM 轨数，保持为独立步骤以免被 BGM 大区域吞没。
    // 它可能在 BGM 被关闭时仍然存在，因此不放进 BGM 条件分支。
    if ( projection.bgmLaneCount > 0 )
        // BGM 采用自身单轨宽度，持久轨和运行时追加轨共同组成介绍范围。
        reportRegion(
            "editor.canvas.bgm", projection.bgmLeftX, projection.bgmRightX);

    // 个性化路线使用本帧渲染快照和相同轨道投影，避免高亮追逐旧布局。
    // 每个设置步骤都由用户自行确认；拖动到任意合法位置不会自动跳过。
    // 布局工具会持续改变轨道宽度，目标每帧重读几何而不缓存旧位置。
    // 一个矩形只服务一个语义 ID，Spotlight 会拒绝当前步骤之外的目标。
    const auto reportBox = [&](std::string_view id,
                               float            left,
                               float            top,
                               float            right,
                               float            bottom) {
        const float clippedLeft   = std::clamp(left, 0.0F, canvasSize.x);
        const float clippedTop    = std::clamp(top, 0.0F, canvasSize.y);
        const float clippedRight  = std::clamp(right, 0.0F, canvasSize.x);
        const float clippedBottom = std::clamp(bottom, 0.0F, canvasSize.y);
        // 四边独立裁剪，组件可以部分进入视野但不能向邻窗开孔。
        // 退化交集不送给 Spotlight，避免零面积边框误导可拖拽范围。
        if ( clippedRight <= clippedLeft || clippedBottom <= clippedTop )
            return;
        spotlight.reportTarget(
            id,
            { canvasPosition.x + clippedLeft, canvasPosition.y + clippedTop },
            { canvasPosition.x + clippedRight,
              canvasPosition.y + clippedBottom },
            ImGui::GetWindowViewport());
    };
    if ( spotlight.awaitingTarget("personalization.editor.canvas-range") )
        // 总览阶段展示完整内容区，后续阶段再缩到组件或轨道边界。
        reportBox("personalization.editor.canvas-range",
                  0.0F,
                  0.0F,
                  canvasSize.x,
                  canvasSize.y);

    // 文本和频谱实例已有逻辑线程计算的内容及允许区域，选择首个可见实例。
    // 拍号与分拍时间可能重复很多次，不能把全部实例合并成贯穿画布的长框。
    // 类型与目标显式配对，新增枚举成员时不会静默指向别的组件。
    // 数组次序不影响路线次序；路线只由 JSON 中的前置关系决定。
    constexpr std::array componentTargets{
        std::pair{ Config::CanvasComponentType::JudgmentLineTime,
                   "personalization.editor.component.judgment-time" },
        std::pair{ Config::CanvasComponentType::BeatNumber,
                   "personalization.editor.component.beat-number" },
        std::pair{ Config::CanvasComponentType::BeatLineTime,
                   "personalization.editor.component.beat-line-time" },
        std::pair{ Config::CanvasComponentType::Kps,
                   "personalization.editor.component.kps" },
        std::pair{ Config::CanvasComponentType::BackgroundSpectrum,
                   "personalization.editor.component.spectrum" },
    };
    for ( const auto& [type, target] : componentTargets ) {
        // 当前路线一次只等一个组件；其余类型直接跳过且不扫描快照。
        if ( !spotlight.awaitingTarget(target) ) continue;
        for ( const auto& instance : snapshot.canvasComponentInstances ) {
            if ( instance.type != type ||
                 !visual.canvasComponentsForKeyCount(snapshot.trackCount)
                      .placement(instance.type)
                      .visible )
                continue;
            // 只使用可见交集；完全离屏的重复拍号不能抢占当前高亮。
            // 当前 placement 可见性会过滤上一代快照未消失的组件实例。
            const float left  = std::clamp(instance.left, 0.0F, canvasSize.x);
            const float top   = std::clamp(instance.top, 0.0F, canvasSize.y);
            const float right = std::clamp(instance.right, 0.0F, canvasSize.x);
            const float bottom =
                std::clamp(instance.bottom, 0.0F, canvasSize.y);
            if ( right <= left || bottom <= top ) continue;
            // 内容几何用于定位目标，拖动时原有布局遮罩展示允许区域。
            reportBox(target, left, top, right, bottom);
            break;
        }
        // 没有可见实例时由布局面板的对应显隐控件提供精确备用锚点。
        // 不用整张画布冒充可调整物件，也不擅自开启用户隐藏的组件。
        break;
    }

    const float trackTop    = layout.top * canvasSize.y;
    const float trackBottom = layout.bottom * canvasSize.y;
    // 上下范围来自当前 Key 数，不沿用上一张谱面的轨道配置。
    // 相机只影响横向投影，纵向画布边界仍来自本地归一化比例。
    const float judgmentY =
        visual.judgmentLinePositionForKeyCount(snapshot.trackCount) *
        canvasSize.y;
    // 判定线只框住可拖动横线，主轨道及辅助区则沿用各自独立投影边界。
    // 八像素容差让细线也形成可辨识的教学亮区。
    // 横向边界限制在玩家区，避免把相邻草稿和 BGM 轨误标为判定线。
    // 位置取当前 Key 数专属设置，换谱后的亮区跟随新谱面变化。
    reportBox("personalization.editor.judgment-line",
              projection.player.leftX,
              judgmentY - 8.0F,
              projection.player.rightX,
              judgmentY + 8.0F);
    reportBox("personalization.editor.player-lanes",
              projection.player.leftX,
              trackTop,
              projection.player.rightX,
              trackBottom);
    // 专业模式关闭时保留说明入口；打开后下一帧采用真实草稿边界。
    // 草稿组宽度由其独立单轨宽度和当前草稿轨数共同决定。
    // 与玩家区只共享纵向范围，不共享横向位置或宽度配置。
    reportBox(
        "personalization.editor.draft-lanes",
        projection.draftLaneCount > 0 ? projection.draftLeftX : 0.0F,
        trackTop,
        projection.draftLaneCount > 0 ? projection.draftRightX : canvasSize.x,
        trackBottom);
    // BMS 未启用时不能伪造 BGM 宽度，亮区退回可交互画布。
    // BGM 组使用自身的右侧锚点与单轨宽度，不从草稿区镜像获得。
    // 用户分别调整两区后，两组高亮只随自己的配置变化。
    reportBox("personalization.editor.bgm-lanes",
              projection.bgmLaneCount > 0 ? projection.bgmLeftX : 0.0F,
              trackTop,
              projection.bgmLaneCount > 0 ? projection.bgmRightX : canvasSize.x,
              trackBottom);

    if ( spotlight.awaitingTarget("personalization.editor.note-size") ) {
        bool found = false;
        // 只在当前教学步骤扫描可见拾取盒，避免普通播放每帧遍历音符。
        // 布局工具的 Note 角点与普通拾取共用快照，不查询 ECS 注册表。
        for ( const auto& hitbox : snapshot.hitboxes ) {
            // 草稿音符和背景样本不代表玩家 Note 的全局缩放操作。
            if ( hitbox.kind != Logic::ChartObjectKind::PlayerNote ) continue;
            const float left = std::clamp(hitbox.x, 0.0F, canvasSize.x);
            const float top  = std::clamp(hitbox.y, 0.0F, canvasSize.y);
            const float right =
                std::clamp(hitbox.x + hitbox.w, 0.0F, canvasSize.x);
            const float bottom =
                std::clamp(hitbox.y + hitbox.h, 0.0F, canvasSize.y);
            if ( right <= left || bottom <= top ) continue;
            // 首个玩家 Note 足以演示角点，不合并其它物件造成大亮区。
            reportBox(
                "personalization.editor.note-size", left, top, right, bottom);
            found = true;
            break;
        }
        // 当前视野没有 Note 时突出主轨道，提示可改用布局面板的宽高滑块。
        // 这条回退不制造谱面物件，也不要求滚到特定时间。
        // 因而即使空白谱面也可以读完这一项并自行确认。
        if ( !found )
            reportBox("personalization.editor.note-size",
                      projection.player.leftX,
                      trackTop,
                      projection.player.rightX,
                      trackBottom);
    }
}

/// @brief 判断鼠标是否悬停在当前 ImGui 窗口的内容区域内。
/// @return 鼠标位于当前窗口内容区域时返回 true。
/// @details 窗口级 hover 包含标题栏、标签和装饰区域，
/// 因而还需用当前内容起点与可用尺寸进行一次矩形命中。
/// AllowWhenBlockedByActiveItem 允许滚轮在其它控件保持 active 时
/// 仍切换到鼠标所在谱面，但鼠标按钮按下状态由调用方另行排除。
/// @warning UI 热路径：主画布每帧更新时调用，只读取当前 ImGui
/// 窗口几何与鼠标位置。
bool isMouseHoveringCurrentWindowContent()
{
    // 先利用 ImGui 的窗口层级和遮挡判断，避免仅凭几何坐标把
    // 被其它浮窗覆盖的后台画布误认为鼠标目标。
    if ( !ImGui::IsWindowHovered(
             ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) ) {
        return false;
    }

    const ImVec2 mousePos    = ImGui::GetMousePos();
    const ImVec2 contentPos  = ImGui::GetCursorScreenPos();
    const ImVec2 contentSize = ImGui::GetContentRegionAvail();
    // 折叠、刚创建或过窄的窗口没有可靠内容矩形，直接拒绝命中。
    if ( contentSize.x <= 0.0f || contentSize.y <= 0.0f ) {
        return false;
    }

    // 使用闭区间覆盖内容边缘，滚轮恰好位于纹理边界时仍归属画布。
    return mousePos.x >= contentPos.x &&
           mousePos.x <= contentPos.x + contentSize.x &&
           mousePos.y >= contentPos.y &&
           mousePos.y <= contentPos.y + contentSize.y;
}

/// @brief 判断当前主画布内容区是否正在接收滚轮操作。
/// @return 未按住鼠标键且滚轮发生在当前窗口内容区时返回 true。
/// @details 鼠标按钮按下期间的滚轮可能属于拖动工具修饰，
/// 不应用于跨谱面切换活动会话；0.01 阈值过滤触控板残余抖动。
/// @warning UI 热路径：主画布每帧更新时调用；只读取 ImGui 输入状态和窗口几何。
bool isWheelOverCurrentWindowContent()
{
    const auto& io = ImGui::GetIO();
    return std::abs(UI::Interaction::mouseWheel()) > 0.01f &&
           !ImGui::IsAnyMouseDown() && isMouseHoveringCurrentWindowContent();
}

/// @brief 基于会话 ID 产生统一的标签文字色，混合主题文字色以保留可读性。
/// @warning UI 热路径：使用固定色表，不为配色分配或持久化状态。
ImVec4 comparisonTabTextColor(std::string_view owner)
{
    // 原始 ID 作为组键，比较后缀与标签顺序都不参与取色。
    // 因此拖动标签、改谱名或关闭某个对比窗口不会改变其余标签颜色。
    constexpr ImVec4 accents[] = {
        { 0.20F, 0.68F, 1.00F, 1.0F }, { 0.27F, 0.87F, 0.53F, 1.0F },
        { 1.00F, 0.63F, 0.17F, 1.0F }, { 0.76F, 0.52F, 0.98F, 1.0F },
        { 0.16F, 0.82F, 0.82F, 1.0F }, { 1.00F, 0.44F, 0.56F, 1.0F }
    };
    const auto index =
        ImHashStr(owner.data(), owner.size()) % std::size(accents);
    return ImLerp(
        ImGui::GetStyleColorVec4(ImGuiCol_Text), accents[index], 0.58F);
}

/// @brief 判断当前主画布 ImGui 窗口本帧是否真实可见。
/// @return 窗口内容区域可见且不是隐藏 Dock Tab 时返回 true。
/// @details WasActive、Hidden、Collapsed 与 SkipItems 覆盖普通窗口退化状态，
/// DockTabIsVisible 进一步排除同一停靠节点中被其它标签遮住的画布。
/// 最终尺寸检查避免为尚未完成布局的零面积窗口准备离屏快照。
/// @warning UI 热路径：主画布每帧更新时调用；只读取当前 ImGuiWindow 状态。
bool isCurrentCanvasWindowVisible()
{
    // GetCurrentWindow 只在 LayoutContext 已经 Begin 当前画布后调用；
    // 空指针保护仍用于应对窗口创建被上层提前跳过的帧。
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if ( !window || !window->WasActive || window->Hidden || window->Collapsed ||
         window->SkipItems ) {
        return false;
    }
    if ( window->DockIsActive && !window->DockTabIsVisible ) {
        // 停靠节点仍 active 不代表当前标签可见，后台标签必须停止
        // 离屏录制和完整交互，避免多谱面时浪费渲染工作。
        return false;
    }

    const ImVec2 contentSize = ImGui::GetContentRegionAvail();
    return contentSize.x > 1.0f && contentSize.y > 1.0f;
}

/// @brief 从渲染快照估算指定视觉时间对应的绝对 Y。
/// @param snapshot 当前主画布快照。
/// @param time 远端视口边界的视觉时间。
/// @return 与当前滚动分段一致的绝对 Y。
/// @details scrollSegments 按时间递增，upper_bound 找到目标后的首段；
/// 实际使用前一段作为当前速度区间，并从该段锚点线性外推。
/// 调用方保证列表非空，早于第一段的时间使用第一段向前外推，
/// 晚于末段的时间则自然使用末段向后外推。
/// @warning UI 热路径：每个远端用户最多调用两次，只执行一次二分查找。
double collaborationAbsYAtTime(const Common::Render::RenderSnapshot& snapshot,
                               double                                time)
{
    // 比较器采用 value < segment.time，与按时间升序的段表匹配；
    // 不能改成 lower_bound，否则恰好落在段起点时会选到前一速度段。
    const auto it = std::upper_bound(
        snapshot.scrollSegments.begin(),
        snapshot.scrollSegments.end(),
        time,
        [](double value, const Common::Render::ScrollSegment& segment) {
            return value < segment.time;
        });
    const auto& segment = it == snapshot.scrollSegments.begin()
                              ? snapshot.scrollSegments.front()
                              : *std::prev(it);
    // absY 是分段起点累计距离，局部时间差乘当前速度得到连续绝对坐标。
    return segment.absY + (time - segment.time) * segment.speed;
}

/// @brief 将协作视觉时间投影到当前主画布本地 Y 坐标。
/// @param snapshot 当前主画布快照。
/// @param time 待投影视觉时间。
/// @param canvasHeight 当前画布高度。
/// @return 以主画布左上角为原点的 Y 坐标。
/// @details 判定线是当前视觉时间的投影锚点。
/// 有滚动分段时，以目标与当前绝对 Y 差乘 renderScaleY 后向上投影；
/// 无滚动分段时回退到可见时间范围的线性投影 helper。
/// 非有限或近零 renderScaleY 回退为 1，避免协作覆盖层产生 NaN。
/// @warning UI 热路径：只执行常量数值计算和两次滚动分段二分查找。
float collaborationTimeToCanvasY(const Common::Render::RenderSnapshot& snapshot,
                                 double time, float canvasHeight)
{
    const auto& visual = Config::AppConfig::instance().getVisualConfig();
    // VisualConfig 同时定义判定线位置与轨道布局，两者必须取自同一
    // 配置快照，远端时间矩形才会与本地谱面轨道准确重合。
    // 轨道数至少按一轨查询配置，避免空快照访问不存在的零轨布局。
    const float judgmentLineY =
        canvasHeight * visual.judgmentLinePositionForKeyCount(
                           std::max(snapshot.trackCount, 1));
    if ( snapshot.scrollSegments.empty() ) {
        // 老快照或尚未建立 SV 分段时仍可使用可见时间上下界绘制
        // 协作视野；optional 失败则把标记收敛到判定线。
        return projectCollaborationViewportTime(time,
                                                snapshot.currentTime,
                                                snapshot.visibleTimeStart,
                                                snapshot.visibleTimeEnd,
                                                judgmentLineY,
                                                canvasHeight)
            .value_or(judgmentLineY);
    }
    const double currentAbsY =
        collaborationAbsYAtTime(snapshot, snapshot.currentTime);
    const double targetAbsY = collaborationAbsYAtTime(snapshot, time);
    // renderScaleY 属于快照同一代际；退化值只影响覆盖层显示，
    // 不应阻止主画布本身继续渲染。
    const double scale = std::isfinite(snapshot.renderScaleY) &&
                                 std::abs(snapshot.renderScaleY) > 1e-6F
                             ? static_cast<double>(snapshot.renderScaleY)
                             : 1.0;
    return judgmentLineY -
           static_cast<float>((targetAbsY - currentAbsY) * scale);
}

/// @brief 对教程随机种子执行一次无分配混合。
/// @param value 当前种子。
/// @return 可继续取模选择轨道或候选点的混合值。
/// @details 种子只决定一次教程会话的视觉练习路径，不参与谱面随机性。
/// 混合函数无全局引擎、无锁且不分配；进入步骤时加入帧号，使重复演练通常
/// 得到不同路线，同一轮则把结果保存在成员中，防止目标逐帧跳动。
std::uint64_t mixWalkthroughSeed(std::uint64_t value)
{
    value ^= value >> 30U;
    value *= 0xBF58476D1CE4E5B9ULL;
    value ^= value >> 27U;
    value *= 0x94D049BB133111EBULL;
    return value ^ (value >> 31U);
}

/// @brief 判断屏幕点是否位于闭区间矩形内。
/// @param point 屏幕坐标点。
/// @param minimum 矩形左上角。
/// @param maximum 矩形右下角。
/// @return 点位于矩形内时返回 true。
bool walkthroughPointInRect(const ImVec2& point, const ImVec2& minimum,
                            const ImVec2& maximum)
{
    return point.x >= minimum.x && point.x <= maximum.x &&
           point.y >= minimum.y && point.y <= maximum.y;
}

/// @brief 在目标框中心绘制不拦截输入的灯泡提示符。
/// @param drawList 当前画布窗口绘制列表。
/// @param center 图标中心。
/// @param radius 灯泡主体半径。
/// @param color 提示颜色。
/// @details 使用基础图元而非字体字形，保证自定义皮肤没有灯泡图标时仍可见。
/// 图元只进入当前窗口 DrawList，不创建 ImGui Item，因此不会抢走画布点击。
/// @warning UI 热路径：放置教学步骤每帧提交固定数量线段和圆形。
void drawWalkthroughLightBulb(ImDrawList* drawList, const ImVec2& center,
                              float radius, ImU32 color)
{
    if ( !drawList || radius <= 1.0F ) return;
    const ImVec2 bulbCenter{ center.x, center.y - radius * 0.22F };
    drawList->AddCircle(bulbCenter, radius * 0.58F, color, 20, 2.5F);
    drawList->AddLine({ center.x - radius * 0.34F, center.y + radius * 0.28F },
                      { center.x + radius * 0.34F, center.y + radius * 0.28F },
                      color,
                      2.5F);
    drawList->AddLine({ center.x - radius * 0.25F, center.y + radius * 0.48F },
                      { center.x + radius * 0.25F, center.y + radius * 0.48F },
                      color,
                      2.5F);
    // 六条短射线强化灯泡语义，不依赖皮肤字体是否包含对应图标字形。
    for ( int index = 0; index < 6; ++index ) {
        const float angle =
            -IM_PI + (static_cast<float>(index) + 0.5F) * IM_PI / 3.0F;
        const ImVec2 direction{ std::cos(angle), std::sin(angle) };
        const ImVec2 from{ bulbCenter.x + direction.x * radius * 0.78F,
                           bulbCenter.y + direction.y * radius * 0.78F };
        const ImVec2 to{ bulbCenter.x + direction.x * radius,
                         bulbCenter.y + direction.y * radius };
        drawList->AddLine(from, to, color, 2.0F);
    }
}

}  // namespace

/// @brief 工具面板打开状态及对比画布专用的布局配置。
/// @details 配置与界面草稿仅由 UI 线程访问，逻辑通过独立的只读视口快照读取。
/// 工具状态的生命周期与视口一致，藏在后台标签时仍可保留。
/// 首次进入时继承主编辑器布局；随后主设置改变不重置这份快照。
/// 逻辑每次完整发布以新指针替换旧版本，渲染与编辑共同借用同一版布局。
/// 与窗口相关的面板尺寸和颜色编辑状态留在 UI 中，不随快照传输。
/// 键数变化只切换有效布局，不改写其他键数的轨道和组件覆盖。
/// 视口关闭后释放可变副本；共享谱面会话由原标签的关闭流程管理。
/// 不能把配置成员引用保存到派发命令：关闭标签可早于逻辑消费。
/// 某个对比页正在拖动布局时，其他标签仍可按原来的规则重绘谱面。
/// 字体、音频和谱面元数据仍由原编辑环境提供，局部设置只覆盖布局及对应输入。
struct Basic2DCanvas::ComparisonLayout {
    Config::EditorConfig m_config;  ///< 当前视口可变布局和拖动约束。
    UI::ToolbarView::LayoutPanelState m_panel;  ///< 本视口布局表单交互状态。
    std::string m_popupName;                    ///< 由视口 ID 固定的面板身份。
    int         m_publishedKeyCount{ -1 };      ///< 已发布快照展开的键数。
    bool m_publishedPlanarLayoutMode{ false };  ///< 已发布的平面布局编辑状态。
    bool m_open{ false };                       ///< 布局模式及弹层同时启用。
    bool m_dirty{ true };  ///< 有布局变更等待同步到逻辑线程。
};

/// @brief 创建绑定到逻辑会话的二维主画布。
/// @param name UI 注册 ID，主窗口与每个对比窗口使用不同值。
/// @param w 初始离屏目标宽度，未布局前只用于建立缓冲。
/// @param h 初始离屏目标高度，布局后由 Resize 事件更新。
/// @param syncBuffer 当前视口独有的快照缓冲，逻辑端可按同一相机 ID 找到它。
/// @param cameraId 逻辑相机 ID，空值沿用窗口注册名。
/// @param comparisonIndex 对比标签序号，为零时走原始谱面窗口的生命周期。
/// @details 构造阶段创建独立交互控制器和背景视频播放器，
/// 但 Vulkan 纹理及 pipeline 仍由渲染器初始化路径延后建立。
/// 交互控制器只保存 cameraId，不取得 Canvas 所有权。
Basic2DCanvas::Basic2DCanvas(
    const std::string& name, uint32_t w, uint32_t h,
    std::shared_ptr<Common::Render::RenderSnapshotBuffer> syncBuffer,
    const std::string& cameraId, std::uint64_t comparisonIndex)
    : IUIView(name)
    , IRenderableView(name)
    , m_canvasName(name)
    , m_cameraId(cameraId.empty() ? name : cameraId)
    , m_comparisonIndex(comparisonIndex)
    , m_syncBuffer(std::move(syncBuffer))
{
    // 初始尺寸用于首个 RenderContext；后续尺寸变化通过事件同步给相机。
    m_targetWidth  = w;
    m_targetHeight = h;
    if ( m_comparisonIndex != 0 ) {
        m_comparisonLayout = std::make_unique<ComparisonLayout>();
        m_comparisonLayout->m_config =
            Config::AppConfig::instance().getEditorConfig();
        // 初始化时继承主画布的当前比例，旧配置中的异常值回退到正常范围。
        auto& zoom = m_comparisonLayout->m_config.visual.timelineZoom;
        zoom       = std::isfinite(zoom) ? std::clamp(zoom, 0.1f, 10.0f) : 1.0f;
        m_comparisonLayout->m_popupName =
            "##LayoutComponentsPopup/" + m_cameraId;
        // 初始布局从当前普通编辑器取得一份副本，随后不受其它视图覆盖。
        m_comparisonSettings.linearMapping =
            !m_comparisonLayout->m_config.visual.enableLinearScrollMapping;
    }

    m_interaction =
        std::make_unique<Basic2DCanvasInteraction>(m_canvasName, m_cameraId);
    if ( m_comparisonLayout )
        m_interaction->setLocalLayout(&m_comparisonLayout->m_config.visual,
                                      &m_comparisonLayout->m_dirty,
                                      &m_comparisonLayout->m_open);
    m_background  = std::make_unique<BackgroundPresentation>();
    m_walkthrough = std::make_unique<WalkthroughRecognizer>();
}

/// @brief 销毁主画布拥有的交互控制器和背景视频播放器。
/// @details unique_ptr 成员按声明逆序自动释放；GPU 资源清理由基类和
/// 渲染器生命周期负责，因此析构体无需显式等待设备空闲。
Basic2DCanvas::~Basic2DCanvas() {}

/// @brief 在玩家轨道绘制教学目标的批注式框与错误物件定向删除按钮。
/// @details 画布与欢迎页共用 UIManager，但目标数据仍由教学页负责；
/// 这里借用当前页的只读反馈，退出或切步后不会留下孤立的目标缓存。
/// 反馈只在逻辑线程完成正式物件查询后替换，画布本身不访问 ECS。
///
/// @par 目标与错误的含义
/// 草稿参考未被一对一几何匹配时呈现普通批注强调框，提示用户下一步放置点。
/// 实际正式物件未匹配任何草稿时呈现同形状红框，不要求它必须多于参考数量；
/// 类型、轨道、时间或折线路径不一致也都属于未匹配。
/// 因此目标框与错误框可以同时出现，分别指向应有与已有的位置。
///
/// @par 坐标与裁剪
/// 目标使用当前相机的玩家轨道投影，避免横向平移后仍留在旧位置。
/// 时间通过与协作视野相同的 Scroll 分段转换到当前视觉帧。
/// 纹理宽高来自快照而非固定常数，随 Note 尺寸设置同步变化。
/// Hold 身体覆盖起止时间，Flick 连接覆盖起止轨道；折线再绘制各子段。
/// 批注框绘制器统一裁剪在画布内，Dock 中相邻的时间线和预览不受覆盖。
///
/// @par 撤销按钮
/// 按钮停靠在错误框一侧；右侧放不下时移到左侧，再限定在画布范围。
/// 它只用于删除教学之前的普通放置段落，帮助纠正多余的误放物件。
/// 移动、尾部调整和删除段要求用户亲自执行手势，因此不创建按钮。
/// 删除段以后的进阶练习也不恢复按钮，即使碰到新的普通放置目标。
/// 按钮点击只传递目标根实体、谱面实例和捕获时几何，不发送普通 CmdUndo。
/// 逻辑线程再次核验这些字段，物件已移动或切谱时请求无操作。
/// 红框边按钮在 ImGui 层消费鼠标，本帧画笔不能把点击解释为新 Note。
/// 按钮产生的删除仍进入正常编辑历史，用户可以通过常规撤销恢复。
/// @warning UI 热路径：反馈数组仅在物件修订后重建，此处只读取当前可见命中框。
bool Basic2DCanvas::updateComposeLessonHints(
    UI::UIManager*                        sourceManager,
    const Common::Render::RenderSnapshot& snapshot,
    const ImVec2& canvasScreenPosition, const ImVec2& canvasSize)
{
    // Spotlight 负责步骤真值；无练习时不查询欢迎视图和配置单例。
    // 活动页也可能在关闭欢迎标签时销毁，不能缓存其对象指针。
    if ( !sourceManager ||
         !sourceManager->walkthroughSpotlight().awaitingTarget(
             "compose.lesson.practice") )
        return false;
    const auto* welcome  = sourceManager->getView<UI::WelcomeView>("Welcome");
    const auto* feedback = welcome ? welcome->composeLessonFeedback() : nullptr;
    // 同一路线可能有多张示例谱面标签；只有启动步骤时记录的那张
    // BeatMap 实例可承接教学标记，路径相同也不能跨实例套用。
    if ( !feedback || !feedback->lesson || !snapshot.hasBeatmap ||
         feedback->beatmapInstanceId != snapshot.beatmapInstanceId ||
         snapshot.trackCount <= 0 )
        return false;

    // 画布宽度、用户自定义轨道布局和相机平移共同决定真实轨中心。
    // 只拿一份投影，避免每颗 Note 重算布局造成逐帧额外开销。
    const auto& layout =
        Config::AppConfig::instance().getVisualConfig().trackLayoutForKeyCount(
            snapshot.trackCount);
    const auto projection =
        Logic::calculateCanvasLaneProjection(canvasSize.x,
                                             snapshot.trackCount,
                                             snapshot.bgmTrackCount,
                                             layout,
                                             snapshot.canvasHorizontalOffsetX,
                                             true,
                                             snapshot.bmsEditingEnabled,
                                             snapshot.draftLanesEnabled,
                                             snapshot.draftTrackCount,
                                             true);
    // 尚未完成离屏绘制时纹理尺寸可能为零，此帧没有可靠定位依据。
    // 等下一代快照自然重试，不使用硬编码宽高猜测操作点。
    if ( !projection.valid || snapshot.playerNoteWidth <= 0.0F ||
         snapshot.playerNoteHeight <= 0.0F )
        return false;

    // 缺少的参考物件按与主画布 Note 相同的轨道中心、时间映射和纹理尺寸
    // 投影；提示轮廓里的淡色 Note 让目标类型和精确落点一眼可辨。
    // 玩家轨中心仍取统一布局投影，不能按窗口宽度平均分布；自定义
    // 草稿/BGM 区占比和中键平移都会改变当前玩家区的真实起点。
    // 时间投影也使用现有协作可视映射，避免框与 Vulkan Note 漂移。
    const float laneWidth = projection.player.singleTrackWidth;
    const auto  trackX    = [&](int track) {
        return projection.player.leftX +
               (static_cast<float>(track) + 0.5F) * laneWidth;
    };
    const auto timeY = [&](double time) {
        return collaborationTimeToCanvasY(snapshot, time, canvasSize.y);
    };
    const float halfWidth  = snapshot.playerNoteWidth * 0.5F + 5.0F;
    const float halfHeight = snapshot.playerNoteHeight * 0.5F + 5.0F;
    // 教学目标仍是一张真实谱面的观察层，而不是另一个临时 Note 实体。
    // 若直接复制 Note 到会话，会进入保存、拾取和判定等正常逻辑。
    // 因此只借用画布已经上传的皮肤图集，目标本身保持无持久状态。
    // 此处的尺寸与 NoteRenderSystem 使用同一份 RenderSnapshot。
    // 用户在教学中调整轨宽时，下一帧会按新投影重新计算目标尺寸。
    // 图集 TextureID 也与渲染器一致，不按皮肤文件路径猜测类型。
    using Common::Render::TextureID;
    using Logic::NoteColorSlot;
    const auto& uvMap = snapshot.uvMap;
    const auto  base  = uvMap.find(static_cast<std::uint32_t>(TextureID::Note));
    // 图集重载期间可以暂时没有 Note；此时仍绘制目标框，下一帧再恢复贴图。
    // 图集对象持有当前 Vulkan 纹理，不能把上一代 ImTextureID 缓存在教程里。
    // 皮肤热重载可能换掉描述符，逐帧取当前句柄才能跟随切换。
    // 此查询只命中已构建资源，不在 UI 热路径读取皮肤文件。
    // 图集不可用时只省略内部预览，不影响教学目标和错误提示的交互。
    const ImTextureID atlasTexture = m_textureAtlas && base != uvMap.end()
                                         ? m_textureAtlas->getImTextureID()
                                         : ImTextureID{};
    const TextureID   headTexture =
        uvMap.contains(static_cast<std::uint32_t>(TextureID::HoldHead))
              ? TextureID::HoldHead
              : TextureID::Note;
    // 头部可选是皮肤协议的一部分，普通 Note 是旧皮肤的兼容回退。
    // 必须在求尺寸之前确定最终纹理，否则头部与真实物件宽高不同。
    // Hold、Flick 和 Polyline 均共享这个选择；Tap 始终使用 Note。
    const auto& visual = Config::AppConfig::instance().getVisualConfig();
    auto&       skin   = Config::SkinManager::instance();
    std::array<ImU32, Logic::NOTE_COLOR_SLOT_COUNT> ghostTint{};
    // 与真实 Note 使用同一配色槽；约四分之一透明度比普通画笔的
    // 二分之一透明度更淡，皮肤自身带透明度时也按相同比例衰减。
    // 颜色是皮肤纹理的乘色，而非统一的蓝白占位色。
    // 若用户启用了配色方案覆盖，应使用覆盖后的玩家轨颜色。
    // 草稿区参考物件的配色仍由草稿渲染器自己负责。
    // 这些颜色只影响教学预览，不修改实际 Note 的颜色字段。
    static const std::array<std::string, Logic::NOTE_COLOR_SLOT_COUNT>
        COLOR_KEYS{ "note_tap", "note_head",        "note_hold",
                    "note_end", "note_flick_arrow", "note_node" };
    // 槽位顺序跟 NoteColorSlot 一致，不与 TextureID 的顺序混用。
    // 颜色键静态保存，避免当前段落每帧为每个键重新分配字符串。
    // 皮肤允许单独配置长条头尾，老皮肤则从 Hold 色回退。
    // 显式设置的全透明头尾色仍然有效，不能按 alpha 为零推断缺键。
    // 此处只处理玩家轨默认色，物件自身颜色覆盖留给真实谱面渲染。
    for ( std::size_t slot = 0; slot < ghostTint.size(); ++slot ) {
        const auto& key = COLOR_KEYS[slot];
        const auto& fallbackKey =
            (slot == static_cast<std::size_t>(NoteColorSlot::Head) ||
             slot == static_cast<std::size_t>(NoteColorSlot::End)) &&
                    !skin.getData().colors.contains(key)
                ? COLOR_KEYS[static_cast<std::size_t>(NoteColorSlot::Hold)]
                : key;
        const auto color = skin.getColor(fallbackKey);
        const auto rgba =
            visual.overrideNoteColors
                ? visual.noteColors[slot]
                : std::array<float, 4>{ color.r, color.g, color.b, color.a };
        // 图集本身仍保留贴图内部渐变、透明边缘及箭头方向。
        // 只衰减最终顶点 alpha，避免把有透明洞的图形变成实心框。
        // 配色方案 alpha 与教学 alpha 相乘，使用户的皮肤透明度有效。
        ghostTint[slot] = ImGui::ColorConvertFloat4ToU32(
            { rgba[0], rgba[1], rgba[2], rgba[3] * 0.24F });
    }
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    /// @brief 按原始 Note 的图集 UV 比例取得皮肤部件大小。
    /// @param texture 已加载到当前画布图集中的皮肤部件 ID。
    /// @return 未找到部件时保留基础 Note 尺寸，绘制入口再跳过缺纹理。
    /// @note 图集 UV 的宽高比例对应部件原始像素宽高比例。
    /// @note Note 基准由逻辑快照提供，不从窗口像素重新反推 noteScale。
    /// @warning UI 热路径：只查询两次已发布的 UV，不读取纹理文件。
    const auto partSize = [&](TextureID texture) {
        glm::vec2  size{ snapshot.playerNoteWidth, snapshot.playerNoteHeight };
        const auto part = uvMap.find(static_cast<std::uint32_t>(texture));
        if ( base != uvMap.end() && part != uvMap.end() &&
             base->second.z > 0.0F && base->second.w > 0.0F ) {
            // 真实渲染器也以 Note 的图集比例换算头部、尾部和节点。
            // 横纵比例分别计算，宽图箭头不能被错误压成普通 Note。
            size *= glm::vec2(part->second.z / base->second.z,
                              part->second.w / base->second.w);
        }
        return size;
    };
    /// @brief 用真实图集子纹理绘制淡色目标贴片，填充模式与编辑器一致。
    /// @param texture 皮肤部件纹理；缺图集记录时此帧跳过。
    /// @param slot 与真实部件对应的配色槽位。
    /// @param x 玩家轨道中心的画布局部横坐标。
    /// @param y 谱面时间投影后的画布局部纵坐标。
    /// @param width 来自 Note 基准或连接体真实轨差的宽度。
    /// @param height 来自 Note 基准或持续时间投影的高度。
    /// @param isBody 主体只按伸缩方向使用纹理倍率，不套用端点填充模式。
    /// @note 普通 Note 和节点经填充策略调整后仍围绕原中心放置。
    /// @note 此处仅改变视觉，不扩大教学命中范围和物件验收容差。
    /// @warning UI 热路径：一次绘制只追加一个 ImGui 图元，不创建资源。
    const auto drawPart = [&](TextureID     texture,
                              NoteColorSlot slot,
                              float         x,
                              float         y,
                              float         width,
                              float         height,
                              bool          isBody = false) {
        if ( atlasTexture == ImTextureID{} || width <= 0.0F || height <= 0.0F )
            return;
        // 若某个皮肤缺少可选部件，批注目标仍在，但不画错误的替代矩形。
        // 根纹理若缺失已由上方判断，局部纹理缺失仅影响该局部贴片。
        const auto uv = uvMap.find(static_cast<std::uint32_t>(texture));
        if ( uv == uvMap.end() || uv->second.z <= 0.0F || uv->second.w <= 0.0F )
            return;
        // 固定贴片双轴缩放；横向主体只改变厚度，竖向主体只改变宽度。
        // 身体的时间长度和两轨跨度由谱面数据决定，不属于皮肤倍率。
        // 这与 Batcher::pushUVQuad 对两类主体的特殊缩放分支一致。
        const float scale = Logic::System::skinTextureScale(texture);
        width *= texture == TextureID::HoldBodyHorizontal ? 1.0F : scale;
        height *= texture == TextureID::HoldBodyVertical ? 1.0F : scale;
        float u0 = uv->second.x;
        float v0 = uv->second.y;
        float u1 = u0 + uv->second.z;
        float v1 = v0 + uv->second.w;
        // 主体沿时间或轨差拉伸，端点则遵循 Note 填充策略。
        // AspectFit 缩小一条绘制轴，保留贴图全部 UV 与透明边缘。
        // AspectFill 保持物件目标框，改为中心裁取所需的纹理区域。
        // Center 对仅传宽高比的 Note 与 Stretch 几何相同。
        // 宽高始终正值，因此比例换算无需另设退化图元路径。
        if ( !isBody &&
             visual.noteFillMode != Config::BackgroundFillMode::Stretch ) {
            const float textureAspect = uv->second.z / uv->second.w;
            const float viewAspect    = width / height;
            if ( visual.noteFillMode ==
                 Config::BackgroundFillMode::AspectFit ) {
                if ( textureAspect > viewAspect )
                    height = width / textureAspect;
                else
                    width = height * textureAspect;
            } else if ( visual.noteFillMode ==
                        Config::BackgroundFillMode::AspectFill ) {
                if ( textureAspect > viewAspect ) {
                    const float shown = viewAspect / textureAspect;
                    u0 += uv->second.z * (1.0F - shown) * 0.5F;
                    u1 = u0 + uv->second.z * shown;
                } else {
                    const float shown = textureAspect / viewAspect;
                    v0 += uv->second.w * (1.0F - shown) * 0.5F;
                    v1 = v0 + uv->second.w * shown;
                }
            }
        }
        // 半像素内缩沿用 Vulkan 自由四边形采样规则，避免图集串色。
        // 连接体需做这一步，因为绘制器的自由四边形也会内缩采样。
        // 固定贴片使用 pushFilledQuad 的完整 UV，不在这里缩进边缘。
        if ( isBody ) {
            constexpr float HALF_TEXEL = 0.5F / 2048.0F;
            u0 += HALF_TEXEL;
            v0 += HALF_TEXEL;
            u1 -= HALF_TEXEL;
            v1 -= HALF_TEXEL;
        }
        drawList->AddImage(atlasTexture,
                           { canvasScreenPosition.x + x - width * 0.5F,
                             canvasScreenPosition.y + y - height * 0.5F },
                           { canvasScreenPosition.x + x + width * 0.5F,
                             canvasScreenPosition.y + y + height * 0.5F },
                           { u0, v0 },
                           { u1, v1 },
                           ghostTint[static_cast<std::size_t>(slot)]);
        // DrawList 的图片坐标是左上到右下；中心由同一轨道和时间投影提供。
        // Vulkan Note 使用底边坐标，转换后两者仍落在同一个中心点。
    };
    /// @brief 沿两个时间端点绘制长条皮肤纹理，并保留纹理的起止方向。
    /// @param x 轨道中心，使用主体纹理的独立横向倍率。
    /// @param startY 起始时间的画布局部坐标。
    /// @param endY 结束时间的画布局部坐标，允许处于起点下方。
    /// @note 反向 Scroll 时两端次序会倒转，普通 AddImage 矩形会把纹理翻面。
    /// @note 与真实 Note 的 pushFreeQuad 相同，起点采样主体 UV 的下沿。
    /// @note 起止位置都来自时间投影，不用持续秒数直接换算像素。
    /// @note 图集暂不可用时只缺席一帧，外层批注框仍说明目标范围。
    /// @warning UI 热路径：只向当前 DrawList 追加固定四个顶点。
    const auto drawVerticalBody = [&](float x, float startY, float endY) {
        const auto uv =
            uvMap.find(static_cast<std::uint32_t>(TextureID::HoldBodyVertical));
        if ( atlasTexture == ImTextureID{} || uv == uvMap.end() ||
             std::abs(endY - startY) <= 0.0001F )
            return;
        // 零长主体不提交退化四边形，但头尾仍由普通贴片绘制。
        // 负向滚动允许 endY 大于 startY，不能直接对两端排序。
        // 主体仅横向缩放：Y 跨度表示谱面时间，不能乘皮肤纹理倍率。
        // 宽度按主体与 Note 的 UV 比例计算，与实际渲染器共享基准尺寸。
        const float halfBody =
            partSize(TextureID::HoldBodyVertical).x *
            Logic::System::skinTextureScale(TextureID::HoldBodyVertical) * 0.5F;
        // 自由四边形沿用图集半像素内缩，尤其短连接体不能采到邻近贴片。
        constexpr float HALF_TEXEL = 0.5F / 2048.0F;
        const float     u0         = uv->second.x + HALF_TEXEL;
        const float     v0         = uv->second.y + HALF_TEXEL;
        const float     u1         = uv->second.x + uv->second.z - HALF_TEXEL;
        const float     v1         = uv->second.y + uv->second.w - HALF_TEXEL;
        // ImGui 四角参数按传入次序与 UV 逐一配对。
        // 起点两角采样下沿，终点两角采样上沿，保持皮肤渐变方向。
        // 若按屏幕上下排序，反向 Scroll 时会把长条纹理倒过来。
        drawList->AddImageQuad(
            atlasTexture,
            { canvasScreenPosition.x + x - halfBody,
              canvasScreenPosition.y + startY },
            { canvasScreenPosition.x + x + halfBody,
              canvasScreenPosition.y + startY },
            { canvasScreenPosition.x + x + halfBody,
              canvasScreenPosition.y + endY },
            { canvasScreenPosition.x + x - halfBody,
              canvasScreenPosition.y + endY },
            { u0, v1 },
            { u1, v1 },
            { u1, v0 },
            { u0, v0 },
            ghostTint[static_cast<std::size_t>(NoteColorSlot::Hold)]);
    };
    /// @brief 根据真实 Note 分段纹理绘制普通教学目标。
    /// @param type 与普通渲染器相同的 Note 结构类型。
    /// @param track 主轨道头部零基编号。
    /// @param time 物件起点秒数。
    /// @param duration 仅 Hold 使用的持续时间。
    /// @param dtrack 仅 Flick 使用的有向轨差。
    /// @note 部件次序依照真实渲染器：先身体，再头部与末端装饰。
    /// @note 引导轮廓在此函数外最后绘制，保持轮廓位于淡色纹理上层。
    /// @warning UI 热路径：固定数量的图集贴片，仅操作当前可见目标。
    const auto drawGhost = [&](::MMM::NoteType type,
                               int             track,
                               double          time,
                               double          duration,
                               int             dtrack) {
        if ( track < 0 || track >= snapshot.trackCount ) return;
        const float x = trackX(track);
        const float y = timeY(time);
        drawList->PushClipRect(canvasScreenPosition,
                               { canvasScreenPosition.x + canvasSize.x,
                                 canvasScreenPosition.y + canvasSize.y },
                               true);
        // ImGui 的裁剪只限制屏幕绘制，不改变下面的本地谱面坐标。
        // Flick 箭头越过当前轨道时也不能覆盖相邻 Dock 窗口。
        if ( type == ::MMM::NoteType::HOLD ) {
            // Hold 尾部是独立贴片，不把身体最末像素拉伸成尾线。
            // 三段使用各自皮肤比例和配色，与主画布保持同一结构。
            if ( duration > 0.0 ) {
                drawVerticalBody(x, y, timeY(time + duration));
            }
            const auto head = partSize(headTexture);
            const auto end  = partSize(TextureID::HoldEnd);
            drawPart(headTexture, NoteColorSlot::Head, x, y, head.x, head.y);
            drawPart(TextureID::HoldEnd,
                     NoteColorSlot::End,
                     x,
                     timeY(time + duration),
                     end.x,
                     end.y);
        } else if ( type == ::MMM::NoteType::FLICK ) {
            // 横段宽度只由两轨中心的距离决定，皮肤倍率只影响厚度。
            // 有向轨差决定左右箭头资源，不翻转同一张贴图。
            if ( dtrack != 0 ) {
                const int endTrack =
                    std::clamp(track + dtrack, 0, snapshot.trackCount - 1);
                const float endX = trackX(endTrack);
                drawPart(TextureID::HoldBodyHorizontal,
                         NoteColorSlot::Hold,
                         (x + endX) * 0.5F,
                         y,
                         std::abs(endX - x),
                         partSize(TextureID::HoldBodyHorizontal).y,
                         true);
                const auto head = partSize(headTexture);
                drawPart(
                    headTexture, NoteColorSlot::Head, x, y, head.x, head.y);
                const auto arrow     = dtrack < 0 ? TextureID::FlickArrowLeft
                                                  : TextureID::FlickArrowRight;
                const auto arrowSize = partSize(arrow);
                // 箭头使用到达轨中心，起始轨只提供横向主体起点。
                // 不同轨宽区域的箭头也需与目的轨居中对齐。
                drawPart(arrow,
                         NoteColorSlot::FlickArrow,
                         endX,
                         y,
                         arrowSize.x,
                         arrowSize.y);
            } else {
                // 零轨差仍显示起始头部，不生成退化箭头。
                const auto head = partSize(headTexture);
                drawPart(
                    headTexture, NoteColorSlot::Head, x, y, head.x, head.y);
            }
        } else {
            // 普通单键直接采样 Note，不继承 HoldHead 的颜色或尺寸。
            drawPart(TextureID::Note,
                     NoteColorSlot::Tap,
                     x,
                     y,
                     snapshot.playerNoteWidth,
                     snapshot.playerNoteHeight);
        }
        drawList->PopClipRect();
        // 匹配与删除仍由已有逻辑完成，绘制层不更新反馈状态。
    };
    /// @brief 为单个非折线目标绘制完整范围、淡色 Note 与批注框。
    /// @param type 单键、长条或滑键类型。
    /// @param track 目标头部所在玩家轨。
    /// @param time 目标起始时间。
    /// @param duration 长条的持续时间。
    /// @param dtrack 滑键的目标轨道差。
    /// @details 外框覆盖实际物件加五像素留白；内部预览只画实际尺寸。
    /// 缺失目标离屏时直接返回，滚动回该段后下一帧自动重新投影。
    /// @warning UI 热路径：只处理当前段落尚未匹配的参考物件。
    const auto drawExpected = [&](::MMM::NoteType type,
                                  int             track,
                                  double          time,
                                  double          duration,
                                  int             dtrack) {
        if ( track < 0 || track >= snapshot.trackCount ) return;
        // Flick 的方向可能指向轨道域外；边框只能落在可编辑玩家域。
        // 有效谱面目标通常已在域内，裁剪只是容错而非验收规则。
        const int endTrack =
            std::clamp(track + dtrack, 0, snapshot.trackCount - 1);
        const float x    = trackX(track);
        const float endX = trackX(endTrack);
        // 当前时间不一定在正中；用同一 Scroll/Jump/HS 映射投影
        // 起止点后再合并范围，正反滚速都不会令矩形上下颠倒。
        const float y    = timeY(time);
        const float endY = timeY(time + std::max(0.0, duration));
        // 五像素留白与普通批注提示一致；视觉尺寸从真实 Note 快照取值。
        // 对长条和滑键只扩张外包范围，不改变编辑器的真实命中区域。
        AnnotationTargetHintBounds bounds{
            std::min(x, endX) - halfWidth,
            std::min(y, endY) - halfHeight,
            std::max(x, endX) + halfWidth,
            std::max(y, endY) + halfHeight,
        };
        // 当前段落可能比视口高很多，离屏目标不进入 ImGui 绘制列表。
        // 屏幕滚动后逐帧重投影，自然出现对应的目标框。
        if ( bounds.right < 0.0F || bounds.left > canvasSize.x ||
             bounds.bottom < 0.0F || bounds.top > canvasSize.y )
            return;
        drawGhost(type, track, time, duration, dtrack);
        renderAnnotationTargetHint(
            bounds, canvasScreenPosition, canvasSize.x, canvasSize.y);
    };
    // 目标顺序沿用资源包中的草稿顺序，不对 UI 帧做排序或格式转换。
    // 同位置重叠目标由匹配标记逐个消费，未完成数量仍准确。
    for ( std::size_t index = 0; index < feedback->lesson->m_reference.size();
          ++index ) {
        if ( index < feedback->expectedMatched.size() &&
             feedback->expectedMatched[index] )
            continue;
        const auto& note = feedback->lesson->m_reference[index];
        if ( note.type != ::MMM::NoteType::POLYLINE || note.subNotes.empty() ) {
            // 空子段的异常折线仍按根节点给一个落点，不让教程静默失焦。
            // 普通物件保持原有独立提示框，避免同拍多个单键被错误合并。
            drawExpected(note.type,
                         note.track,
                         note.timestamp,
                         note.duration,
                         note.dtrack);
            continue;
        }
        // 折线由有序子段构成：节点之间、Hold 身体及 Flick 末端共用
        // 一条路径，只在路径外围绘制一次完整轮廓，不再逐段叠加矩形。
        std::vector<ComposeLessonHintPoint> path;
        path.reserve(note.subNotes.size() * 2);
        // 根折线的位置不是所有拐角的替代品；真实可操作节点在 subNotes。
        // Hold 追加尾端，Flick 追加横移端，这些都是轮廓必须包住的部位。
        // 不对节点排序，保留谱面里的连接顺序才能显示真实运动路径。
        for ( const auto& sub : note.subNotes ) {
            if ( sub.track < 0 || sub.track >= snapshot.trackCount ) continue;
            path.push_back({ trackX(sub.track), timeY(sub.timestamp) });
            if ( sub.type == ::MMM::NoteType::HOLD && sub.duration > 0.0 )
                path.push_back(
                    { trackX(sub.track), timeY(sub.timestamp + sub.duration) });
            if ( sub.type == ::MMM::NoteType::FLICK && sub.dtrack != 0 )
                // 越界方向同普通目标一样收敛到玩家区，保持前景层安全。
                path.push_back(
                    { trackX(std::clamp(
                          sub.track + sub.dtrack, 0, snapshot.trackCount - 1)),
                      timeY(sub.timestamp) });
        }
        const auto polygon =
            buildComposeLessonHintPolygon(path, halfWidth, halfHeight);
        // 密集折返的框不能由逐节点矩形叠加，否则内部会留下许多黑边。
        // 几何 helper 返回这些范围的单个外环，批注绘制器只描一次边。
        // 轮廓不参与命中或教学验收，实际 Note 仍由原有逻辑独立检查。
        // 生成失败时宁可跳过本帧提示，也不提交不闭合的多边形顶点。
        if ( polygon.empty() ) continue;
        // 离屏目标不进入绘制列表；可见时将局部坐标一次转换给批注绘制器。
        const auto [left, right] = std::minmax_element(
            polygon.begin(), polygon.end(), [](const auto& a, const auto& b) {
                return a.x < b.x;
            });
        const auto [top, bottom] = std::minmax_element(
            polygon.begin(), polygon.end(), [](const auto& a, const auto& b) {
                return a.y < b.y;
            });
        if ( right->x < 0.0F || left->x > canvasSize.x || bottom->y < 0.0F ||
             top->y > canvasSize.y )
            continue;
        // 可见性仅按当前投影外包范围决定；不可缓存上次的屏幕矩形。
        // 用户滚动到同一段落的下一帧，轮廓会跟随时间轴重新出现。
        // 折线只绘制一个首头、后续节点和末端装饰；不能把每段当作
        // 独立 Hold/Flick，否则会多出不存在的头部与箭头。
        // 先绘主体和连接，让首尾贴片保持在连接纹理的上方。
        // 子段顺序沿用谱面数组，不因负滚速重新按屏幕 Y 排序。
        // Jump 可能让两个时间点在屏幕上重合，拓扑关系仍不变。
        drawList->PushClipRect(canvasScreenPosition,
                               { canvasScreenPosition.x + canvasSize.x,
                                 canvasScreenPosition.y + canvasSize.y },
                               true);
        for ( std::size_t subIndex = 0; subIndex < note.subNotes.size();
              ++subIndex ) {
            const auto& sub = note.subNotes[subIndex];
            if ( sub.track < 0 || sub.track >= snapshot.trackCount ) continue;
            const float x = trackX(sub.track);
            const float y = timeY(sub.timestamp);
            if ( sub.type == ::MMM::NoteType::HOLD && sub.duration > 0.0 ) {
                // 长条子段只覆盖自身持续区间，不延伸到下一节点。
                drawVerticalBody(x, y, timeY(sub.timestamp + sub.duration));
            } else if ( sub.type == ::MMM::NoteType::FLICK &&
                        sub.dtrack != 0 ) {
                // 折线横段复用独立滑键的身体纹理和到达轨定位。
                // 折线内部的箭头只在最终装饰阶段绘制一次。
                const float endX = trackX(std::clamp(
                    sub.track + sub.dtrack, 0, snapshot.trackCount - 1));
                drawPart(TextureID::HoldBodyHorizontal,
                         NoteColorSlot::Hold,
                         (x + endX) * 0.5F,
                         y,
                         std::abs(endX - x),
                         partSize(TextureID::HoldBodyHorizontal).y,
                         true);
            }
            if ( subIndex + 1 >= note.subNotes.size() ) continue;
            const auto& next = note.subNotes[subIndex + 1];
            if ( next.track < 0 || next.track >= snapshot.trackCount ||
                 (sub.type == ::MMM::NoteType::FLICK &&
                  next.type == ::MMM::NoteType::HOLD &&
                  std::abs(sub.timestamp - next.timestamp) <= 1e-7) )
                continue;
            // 同刻 Flick 到 Hold 是横段自己的到达节点。
            // 下一虚拟竖段重新采样 HS，不能画一条额外跨屏连接。
            // 两个虚拟载体间使用真实竖向主体纹理连成一个梯形。
            // 轨差先落到终点轨，再从当前子段结束时间连至下一头部。
            const auto uv = uvMap.find(
                static_cast<std::uint32_t>(TextureID::HoldBodyVertical));
            if ( atlasTexture == ImTextureID{} || uv == uvMap.end() ||
                 uv->second.z <= 0.0F || uv->second.w <= 0.0F )
                continue;
            const int endTrack =
                sub.type == ::MMM::NoteType::FLICK
                    ? std::clamp(
                          sub.track + sub.dtrack, 0, snapshot.trackCount - 1)
                    : sub.track;
            // Flick 的下一连接从横滑到达轨发出，而非起始轨。
            // Hold 的下一连接从其结束时刻出发，避免重复自身主体。
            const float startX = trackX(endTrack);
            const float endX   = trackX(next.track);
            const float startY =
                timeY(sub.timestamp +
                      (sub.type == ::MMM::NoteType::HOLD ? sub.duration : 0.0));
            const float endY = timeY(next.timestamp);
            const float halfBody =
                partSize(TextureID::HoldBodyVertical).x *
                Logic::System::skinTextureScale(TextureID::HoldBodyVertical) *
                0.5F;
            // 两端围绕自己的轨中心，斜段形成等宽带而非外接矩形。
            // 主体横向倍率只改变带宽，不能改变到下一节点的时间跨度。
            constexpr float HALF_TEXEL = 0.5F / 2048.0F;
            const float     u0         = uv->second.x + HALF_TEXEL;
            const float     v0         = uv->second.y + HALF_TEXEL;
            const float     u1 = uv->second.x + uv->second.z - HALF_TEXEL;
            const float     v1 = uv->second.y + uv->second.w - HALF_TEXEL;
            // 四角维持真实渲染器的起点下沿、终点上沿采样关系。
            // 同一份纹理同时支持竖直连接和斜向连接，不额外发明形状。
            // 直接按四角 UV 映射可保留皮肤沿连接方向绘制的细节。
            drawList->AddImageQuad(
                atlasTexture,
                { canvasScreenPosition.x + startX - halfBody,
                  canvasScreenPosition.y + startY },
                { canvasScreenPosition.x + startX + halfBody,
                  canvasScreenPosition.y + startY },
                { canvasScreenPosition.x + endX + halfBody,
                  canvasScreenPosition.y + endY },
                { canvasScreenPosition.x + endX - halfBody,
                  canvasScreenPosition.y + endY },
                { u0, v1 },
                { u1, v1 },
                { u1, v0 },
                { u0, v0 },
                ghostTint[static_cast<std::size_t>(NoteColorSlot::Hold)]);
        }
        // 后续子段使用节点纹理；第一子段才绘制 Hold 头部。
        // 节点从第二个子物件开始；每段都画头会出现多余的方块。
        // Node 尺寸可与普通 Note 差很大，必须单独取图集比例。
        const auto nodeSize = partSize(TextureID::Node);
        for ( std::size_t subIndex = 1; subIndex < note.subNotes.size();
              ++subIndex ) {
            const auto& sub = note.subNotes[subIndex];
            if ( sub.track < 0 || sub.track >= snapshot.trackCount ) continue;
            drawPart(TextureID::Node,
                     NoteColorSlot::Node,
                     trackX(sub.track),
                     timeY(sub.timestamp),
                     nodeSize.x,
                     nodeSize.y);
        }
        const auto& first = note.subNotes.front();
        // 首部作为整条折线的视觉起点，只绘制一次。
        if ( first.track >= 0 && first.track < snapshot.trackCount ) {
            const auto headSize = partSize(headTexture);
            drawPart(headTexture,
                     NoteColorSlot::Head,
                     trackX(first.track),
                     timeY(first.timestamp),
                     headSize.x,
                     headSize.y);
        }
        const auto& last = note.subNotes.back();
        // 末端装饰仅取最后子段，中间 Hold 不画尾线。
        // 最终 Flick 的箭头才表示整条折线的离开方向。
        // 最后一段的类型决定装饰种类，与前面经过哪些节点无关。
        if ( last.track >= 0 && last.track < snapshot.trackCount ) {
            if ( last.type == ::MMM::NoteType::HOLD ) {
                const auto endSize = partSize(TextureID::HoldEnd);
                drawPart(TextureID::HoldEnd,
                         NoteColorSlot::End,
                         trackX(last.track),
                         timeY(last.timestamp + last.duration),
                         endSize.x,
                         endSize.y);
            } else if ( last.type == ::MMM::NoteType::FLICK ) {
                const auto arrow = last.dtrack < 0 ? TextureID::FlickArrowLeft
                                                   : TextureID::FlickArrowRight;
                const auto arrowSize = partSize(arrow);
                drawPart(
                    arrow,
                    NoteColorSlot::FlickArrow,
                    trackX(std::clamp(
                        last.track + last.dtrack, 0, snapshot.trackCount - 1)),
                    timeY(last.timestamp),
                    arrowSize.x,
                    arrowSize.y);
            }
        }
        drawList->PopClipRect();
        // 贴图可能位于提示外环边缘；外环仍最后绘制以保持可读性。
        // 内部主体、头部先画，外环最后画；这样提示仍维持批注框的
        // 黑色粗描边与皮肤强调色，而不是被预览 Note 遮住。
        std::vector<ImVec2> vertices;
        vertices.reserve(polygon.size());
        for ( const auto& point : polygon )
            vertices.emplace_back(point.x, point.y);
        renderAnnotationTargetPolygonHint(
            vertices, canvasScreenPosition, canvasSize.x, canvasSize.y);
    }

    // 进阶段落复用基础编辑练习的蓝色箭头：从现有路径的当前末端
    // 指向草稿路径的下一处端点。轮廓仍展示完整目标，箭头只提示一步。
    // 反馈与当前谱面修订不一致时不投影旧端点，等待逻辑线程重新比较。
    // 端点坐标由比较器预先算好，渲染线程仅调用统一的轨道与时间投影。
    // 这样窗口缩放、轨宽变化和时间轴滚动都能立即更新箭头位置。
    // 路径可能横移到最外侧；越出玩家轨道的数据不应画进 BGM 区。
    // 旧快照在修订切换时可能仍可见一帧，因此需检查修订代数。
    // 参考已匹配时不绘制箭头，即使上一次反馈数组仍有占位项。
    if ( feedback->composeNoteRevision == snapshot.composeNoteRevision ) {
        for ( std::size_t index = 0;
              index < feedback->pathArrowForExpected.size();
              ++index ) {
            if ( index < feedback->expectedMatched.size() &&
                 feedback->expectedMatched[index] )
                continue;
            const auto& arrow = feedback->pathArrowForExpected[index];
            if ( !arrow || arrow->sourceTrack < 0 ||
                 arrow->sourceTrack >= snapshot.trackCount ||
                 arrow->destinationTrack < 0 ||
                 arrow->destinationTrack >= snapshot.trackCount )
                continue;
            renderAnnotationTargetTransferHint(
                { trackX(arrow->sourceTrack), timeY(arrow->sourceTime) },
                { trackX(arrow->destinationTrack),
                  timeY(arrow->destinationTime) },
                canvasScreenPosition,
                canvasSize.x,
                canvasSize.y);
        }
    }

    // 错误物件用快照里真实的可见包围盒，和普通批注悬浮框保持一致。
    // 可修正物件额外取得参考下标，蓝色落点从同一草稿目标投影而来。
    // 配对只在修订后做一次，不在此处遍历全部目标寻找最近 Note。
    // 按钮只携带已核对的根实体；逻辑线程还会检查谱面实例和几何。
    bool buttonHovered = false;
    // 绝对定位按钮不能影响画布窗口随后创建的正常控件位置。
    // 因此退出叠层时必须恢复进入前的 ImGui 布局光标。
    const ImVec2 savedCursor = ImGui::GetCursorScreenPos();
    for ( std::size_t index = 0; index < feedback->actual.size(); ++index ) {
        if ( index < feedback->actualMatched.size() &&
             feedback->actualMatched[index] )
            continue;
        // 折线删除练习逐次指出一个可右键节点，避免整段多余物件同时亮红。
        const bool deletionLesson =
            feedback->lesson->m_title == "折线删除子物件教学";
        // 比较器只给一个未完成对象分配删除目标，其余物件保持原样可交互。
        // 红框仅描述本次右键位置，不承担遮罩或输入拦截职责。
        if ( deletionLesson &&
             static_cast<int>(index) != feedback->deletionTargetActualIndex )
            continue;
        // 已与参考折线起点配对的路径仍待编辑，但蓝色目标已经足够指引。
        // 此条件只影响错误绘制，不改变目标轮廓、箭头或完成判定。
        if ( index < feedback->suppressErrorForActual.size() &&
             feedback->suppressErrorForActual[index] )
            continue;
        const auto& note = feedback->actual[index];
        // 新编辑已经进入快照而反馈尚未重查时，旧红框不能继续提供删除入口。
        if ( feedback->composeNoteRevision != snapshot.composeNoteRevision )
            continue;
        if ( note.entity == entt::null ) continue;
        // 放置和删除仍标整件；尾部编辑只框住真正需要拖动的部位，
        // 避免将长条身体或滑键头部误示为拖动起点。
        // 根实体不变，只有部位过滤不同，后续逻辑仍用同一身份核验。
        Common::Render::AnnotationRenderItem target;
        target.targetKind   = ::MMM::BeatmapAnnotationTargetKind::PLAYER_OBJECT;
        target.targetEntity = note.entity;
        if ( deletionLesson && feedback->deletionTargetSubIndex >= 0 )
            target.targetSubIndex = feedback->deletionTargetSubIndex;
        const int  repairIndex = index < feedback->repairTargetForActual.size()
                                     ? feedback->repairTargetForActual[index]
                                     : -1;
        const bool paired =
            repairIndex >= 0 && static_cast<std::size_t>(repairIndex) <
                                    feedback->lesson->m_reference.size();
        // 参考下标由低频比较产生；快照与反馈代数一致时才允许投影。
        // 目标不存在时保留普通红框，让用户知道仍有未完成的实际物件。
        std::optional<Common::Render::HoverPart> repairPart;
        if ( paired && feedback->repairKind ==
                           UI::Walkthrough::ComposeLessonRepairKind::FlickTail )
            repairPart = Common::Render::HoverPart::FlickArrow;
        else if ( paired &&
                  feedback->repairKind ==
                      UI::Walkthrough::ComposeLessonRepairKind::HoldTail )
            repairPart = Common::Render::HoverPart::HoldEnd;
        else if ( deletionLesson && feedback->deletionTargetSubIndex >= 0 )
            repairPart = Common::Render::HoverPart::PolylineNode;
        // 只接受尾部真实命中框；尾部离屏时不退回头部或身体的中心。
        // 否则蓝线会从不可能拖动的部位起笔，误导用户操作。
        auto bounds = findAnnotationTargetHintBounds(
            target, snapshot.hitboxes, 5.0F, 32.0F, repairPart);
        // 部位可能刚好滚出视口；此时不改标别的部位，避免错误指引。
        // 错误物件已经滚出视口时保持反馈状态，但不在窗口边缘伪造位置。
        // 回到该时间点后快照重新生成命中框，红框会再次出现。
        if ( !bounds ) continue;
        if ( paired ) {
            const auto& expected =
                feedback->lesson
                    ->m_reference[static_cast<std::size_t>(repairIndex)];
            ImVec2 source{ trackX(note.track), timeY(note.timestamp) };
            ImVec2 destination{ trackX(expected.track),
                                timeY(expected.timestamp) };
            // 整件移动以头部时间和轨道为目标，不把长条中点当落点。
            // 尾部调整则把参考端点替换进同一套画布投影坐标。
            if ( feedback->repairKind ==
                 UI::Walkthrough::ComposeLessonRepairKind::FlickTail ) {
                source = { (bounds->left + bounds->right) * 0.5F,
                           (bounds->top + bounds->bottom) * 0.5F };
                destination.x =
                    trackX(std::clamp(expected.track + expected.dtrack,
                                      0,
                                      snapshot.trackCount - 1));
                // Flick 的方向和终轨由箭头决定，起始头部保持原位。
                // 越界资源沿用参考贴图的终轨裁剪，点位不能与贴图分离。
            } else if ( feedback->repairKind ==
                        UI::Walkthrough::ComposeLessonRepairKind::HoldTail ) {
                source        = { (bounds->left + bounds->right) * 0.5F,
                                  (bounds->top + bounds->bottom) * 0.5F };
                destination.y = timeY(expected.timestamp + expected.duration);
                // Hold 尾端由根时间加持续时间定义，滚速映射由 timeY 处理。
            }
            renderAnnotationTargetTransferHint(source,
                                               destination,
                                               canvasScreenPosition,
                                               canvasSize.x,
                                               canvasSize.y);
        }
        renderAnnotationTargetHint(*bounds,
                                   canvasScreenPosition,
                                   canvasSize.x,
                                   canvasSize.y,
                                   AnnotationTargetHintStyle::Error);
        // 移动、调整和右键删除都是练习动作；按钮会代替用户完成操作。
        // 仅删除教学之前的普通放置段落保留纠正多余物件的撤销入口。
        // 后续教程即使未匹配目标，也不产生覆盖右键手势的按钮命中区。
        if ( !feedback->showUndoButton ) continue;
        constexpr const char* LABEL      = "撤销此物件";
        const ImVec2          buttonSize = ImGui::CalcTextSize(LABEL);
        const float           width =
            buttonSize.x + ImGui::GetStyle().FramePadding.x * 2.0F;
        const float height =
            buttonSize.y + ImGui::GetStyle().FramePadding.y * 2.0F;
        // 小窗口无法完整容纳按钮时仅保留红框，不创建被裁掉的点击区。
        // 用户放大窗口或调整停靠尺寸后可直接操作同一物件。
        if ( canvasSize.x < width || canvasSize.y < height ) continue;
        const float desiredX = bounds->right + 7.0F + width <= canvasSize.x
                                   ? bounds->right + 7.0F
                                   : bounds->left - width - 7.0F;
        // 先尝试框右边，再尝试左边；极窄画布仍由 clamp 保持可点击。
        // 按钮的坐标以同一画布内容矩形为界，不跨入批注或预览 Dock。
        const float buttonX = std::clamp(desiredX, 0.0F, canvasSize.x - width);
        const float buttonY =
            std::clamp(bounds->top, 0.0F, canvasSize.y - height);
        ImGui::SetCursorScreenPos({ canvasScreenPosition.x + buttonX,
                                    canvasScreenPosition.y + buttonY });
        // 实体可能重叠，但本次查询索引唯一，确保多个按钮 ID 不碰撞。
        // 下一次物件修订重建反馈后 ID 变化不影响谱面实体身份。
        ImGui::PushID(static_cast<int>(index));
        const bool clicked = UI::FeedbackSmallButton(LABEL);
        buttonHovered |= ImGui::IsItemHovered() || ImGui::IsItemActive();
        ImGui::PopID();
        // 删除命令的安全性不能只依赖 UI 快照：逻辑队列执行时还会复核
        // 实例、实体存活、根物件结构以及段落范围。
        if ( clicked )
            UI::Interaction::dispatchCommand(
                Event::LogicCommandEvent(Logic::CmdRemoveComposeLessonNote{
                    .entity              = note.entity,
                    .beatmapInstanceId   = snapshot.beatmapInstanceId,
                    .composeNoteRevision = feedback->composeNoteRevision,
                    .timestamp           = note.timestamp,
                    .track               = note.track,
                    .type                = note.type,
                }));
    }
    ImGui::SetCursorScreenPos(savedCursor);
    return buttonHovered;
}

/// @brief 绘制单键、滑键与异轨长条的路径，并验证完整拖拽放置手势。
/// @param sourceManager 提供当前演练步骤和完成入口。
/// @param snapshot 当前玩家轨布局、分拍与画笔快照。
/// @param canvasScreenPosition 画布内容左上角屏幕坐标。
/// @param canvasSize 画布逻辑像素尺寸。
/// @details 整个步骤维持以下状态机：
///
/// 1. 仅当 Spotlight 正等待单键、滑键或长条放置时生成目标；
/// 2. 直接读取逻辑渲染器本帧实际提交的玩家区分拍线；
/// 3. 丢弃无法完整容纳真实普通 Note 渲染矩形的候选；
/// 4. 单键使用跨轨跨拍路径，滑键使用同拍异轨路径，长条使用同轨异拍路径；
/// 5. 用成员保存选择，直到步骤结束或用户切换到另一张谱面；
/// 6. 每帧重算屏幕矩形，使相机或窗口变化后仍跟随相同谱面时间；
/// 7. 蓝色框表示必须按下的位置，黄色灯泡框表示必须松开的位置；
/// 8. 左键在画布内按下即建立一次尝试，直接点击目标也会被记录为失败；
/// 9. 成功要求正确起点、真实拖动、逻辑画笔激活、正确修饰键及正确终点；
/// 10. 失败时要求交互控制器把同帧 EndBrush 改为 cancel，不产生历史节点。
///
/// UI 状态只验证教学手势，不替代 DrawTool 的领域校验、吸附和 Note 创建。
/// brushObserved 来自逻辑快照，确保被主音轨绑定等规则拒绝的起笔不能假完成。
/// 完成通知发生在正常 EndBrush 之前；命令仍按 Start、Update、End 顺序提交，
/// 因此最终 Note 使用释放帧的正常画笔更新，而不是由教程直接构造。
///
/// @par 坐标约束
/// 成员目标保存玩家轨号和渲染器公布的分拍时间，不保存窗口像素。每帧从
/// playerBeatLines 取回同一条真实拍线的中心 Y，并使用 playerNoteWidth 与
/// playerNoteHeight 构造和普通 Note 完全相同的外接矩形。UI 播放补间位移也
/// 同步加到中心 Y，避免逻辑快照发布后画面继续滚动而提示框停在旧位置。
/// X 只使用统一玩家轨投影，不会把草稿轨、批注沟槽或 BGM 轨误算为玩家轨。
/// 拍线集合只包含渲染器最终通过以下检查的普通玩家区网格：
/// - BPM 段与可见 Scroll 区间确实相交；
/// - 当前常显或近光标模式使该线拥有非零透明度；
/// - 该中心坐标没有被更早的拍线占用同一像素行；
/// - 中心落在玩家轨道纵向裁剪范围内。
/// 教程再以完整 Note 高度收窄候选，保证框不会越过轨道上下边缘。
/// 起点和终点保存精确谱面时间，以便快照滚动时查回新的屏幕 Y；
/// 如果某条线暂时离开实际绘制集合，保留已选时间和轨道并隐藏提示；
/// 鼠标返回或视野恢复后继续显示原目标，不能重新随机生成另一条路线。
///
/// @par 输入约束
/// 教程只观察左键边沿，不主动捕获鼠标。真正的画笔输入继续由交互控制器
/// 处理，所以画布外释放、播放状态、对象 Hover 与连续命令去重规则都保持一致。
/// 一次尝试从画布内任意位置按下即锁存；起点不正确也必须等到释放后取消，
/// 防止错误按下已经激活的临时画笔残留到下一次尝试。
///
/// @par 失败恢复
/// 失败不发送普通 CmdUndo，因为起笔可能被逻辑规则拒绝而从未创建动作，
/// 此时 Undo 会错误撤销用户在教程前完成的编辑。cancel EndBrush 只清理当前
/// BrushState，既移除预览，也不会创建新动作或改变既有撤销栈。
///
/// @par 单键到长条的状态交接
/// 单键成功释放时复制逻辑画笔的实际轨号和时间，后续步骤只借用这个值。
/// 参考带有谱面实例身份，切换标签后不能把另一张谱面的拍位当作当前参考。
/// 步骤间 Spotlight 可能短暂进入等待态，因此参考与临时拖动目标分开保存。
/// 下一轮单键开始时清除参考，显式跳过单键也不会沿用上轮练习的旧物件。
/// 长条的两个端点位于同一条玩家轨，该轨必须不同于参考单键所在轨道。
/// 时间优先从参考同拍向后延伸；后方不可见时才取附近前驱到参考同拍。
/// 两个分支都按时间递增排列，从而遵守 DrawTool 的非负持续时间规则。
///
/// @par 长条手势验收
/// 经典 Shift 必须覆盖整次左键手势；纯鼠标按方案延伸语义验收，Ctrl 始终不允许。
/// 任一采样帧违反修饰键规则都会锁存失败，稍后恢复按键也不会清除失败。
/// 指针横向必须始终在目标轨内，避免折线模式下跨轨再返回留下子段。
/// 释放帧既检查鼠标在终点框内，也检查最新逻辑画笔的类型、头尾时间与轨号。
/// 只有真实 HOLD 且持续时间大于零时才允许把本轮练习标为完成。
/// 目标因滚动、缩放或临时显隐而失效时，已开始的手势必须在释放时取消。
/// 目标缺失不能跳过取消清理，否则错误放置仍可能进入用户的谱面历史。
///
/// @par 不具备练习条件时的行为
/// 缺少参考单键、单轨谱面或原拍位不在视野中时，仅展示恢复条件提示。
/// 用户可以返回原拍位、重新演练，或显式确认跳过当前步骤。
/// 此时不能选择任意其他可见拍位来替代“刚才单键附近”的要求。
/// 目标缓存失效后仍使用原单键参考选择，不会累计时间偏移而逐轮远离它。
///
/// @par 滑键与长条的隔离
/// Flick 位于单键附近另一条真实拍线上，首尾时间相同而轨道不同。
/// 两端保持真实 Note 尺寸；连接箭头只表达横移方向，不创建斜向时间路径。
/// 开始 Flick 时必须丢弃单键路径，转入 Hold 时同样必须丢弃横向路径。
/// Flick 成功不覆盖原单键参考，后续 Hold 仍满足原来的附近异轨约束。
/// 释放时验证真实画笔为 Flick、零持续时间且轨差与指定路径完全一致。
/// 纵向拖动形成的 Hold 或 Polyline 不能因鼠标回到目标框就被验收。
/// 与其他练习共用独立起笔和取消命令，不续接、不合并已有音符。
/// 折线编辑关闭时不偷偷修改配置；提示用户开启后才提供可执行路径。
///
/// @par 删除练习的身份约束
/// 每个成功的创建步骤保存步骤标记，而不是用轨道和拍位猜测被删对象。
/// 逻辑线程仅回传对应标记创建的实体及其存活状态。
/// 本视图既不访问逻辑注册表，也不根据右键输入边沿推断删除成功。
/// 用户右键其他物件、移动相机或临时隐藏 Note 均不能使目标消失。
/// 删除步骤只在相同谱面实例中核对，切换标签不能误认相同数值的实体。
/// 未到达快照的创建命令会保持等待，不把“尚未看见”当作已删除。
/// Hold 必须优先清理；剩余物件按 Note、Flick 顺序逐个提示。
/// 第二阶段仍检查所有有标记的练习物件，避免上一阶段跳过后漏清理。
/// 已完成删除只影响引导进度，物件本身仍由普通编辑命令删除。
/// 可见包围盒用于定位，真实完成条件是逻辑快照中的实体存活状态。
/// 目标移出视口时只突出画布以提示导航，不会据此修改删除状态。
/// 快照中固定四个槽位的核对成本与谱面 Note 总量无关。
/// 折线目标使用五条真实可见拍线生成七个有序检查点。
/// 七点路线包含三段 Hold、两段 Flick；最后两点延长末段 Hold。
/// 路线仅在进入步骤或谱面身份变化后重选，不在每帧排序或重建全谱索引。
/// 当前帧只投影七个目标并核对一个固定身份槽位。
/// 鼠标经过顺序和最终 ECS 子段数分别在 UI 与逻辑线程验证。
/// Flick 与 Hold 的相邻练习也需避开同轨相交的可见物件。
/// @param spotlight 提供练习步骤与本帧提示覆盖层。
/// @param interaction 可为空，只在需要设置画笔模式或取消释放时借用。
/// @param cameraId 只复制到延迟编辑通知，避免回调依赖旧画布。
/// @param appliedYOffset 当前快照与屏幕投影之间的动态差值。
/// @warning UI 热路径：非目标步骤仅做状态判断；目标随机化只在进入步骤时执行。
void Basic2DCanvas::WalkthroughRecognizer::updateComposeWalkthrough(
    UI::Walkthrough::Spotlight& spotlight,
    Basic2DCanvasInteraction* interaction, const std::string& cameraId,
    float appliedYOffset, const Common::Render::RenderSnapshot& snapshot,
    const ImVec2& canvasScreenPosition, const ImVec2& canvasSize)
{
    const bool placingHold =
        spotlight.awaitingTarget("compose.canvas.place-hold");
    const bool placingNote =
        spotlight.awaitingTarget("compose.canvas.place-note");
    const bool placingFlick =
        spotlight.awaitingTarget("compose.canvas.place-flick");
    const bool placingPolyline =
        spotlight.awaitingTarget("compose.canvas.place-polyline");
    const bool deletingHold =
        spotlight.awaitingTarget("compose.canvas.delete-hold");
    const bool deletingRemaining =
        spotlight.awaitingTarget("compose.canvas.delete-remaining");
    if ( placingNote && m_walkthroughNoteStepToken != spotlight.stepToken() ) {
        // 重练必须从空的身份集开始，不能把上次的删除状态当作本轮成果。
        m_walkthroughNoteStepToken             = spotlight.stepToken();
        m_walkthroughPracticeTokens            = {};
        m_walkthroughPracticeBeatmapInstanceId = snapshot.beatmapInstanceId;
        m_walkthroughPlacedFlick.reset();
        // 新一轮的旧长条可能已经撤销，不能让它继续约束折线选轨。
        m_walkthroughPlacedHold.reset();
    }
    if ( deletingHold || deletingRemaining ) {
        // 删除练习沿用绘制工具现有的右键擦除命令链；这里只观察结果，
        // 不直接向谱面写入 Delete Action，也不吞掉普通鼠标事件。
        // 折线删除属于复合对象操作，必须等待根身份失活再推进路线。
        // 如果用户只删去其中一段，根实体依然有效，当前目标继续等待。
        const std::string_view deletionTarget =
            deletingHold ? "compose.canvas.delete-hold"
                         : "compose.canvas.delete-remaining";
        // 固定次序先 Hold，再折线、Note 与 Flick；第二步也核对被跳过的 Hold，
        // 不能因为点击过“知道了”就带着练习物件完成整条路线。
        constexpr std::array<std::size_t, 4> deletionOrder{ 1U, 3U, 0U, 2U };
        // 顺序只决定提示焦点；实际完成检查遍历所有登记过的练习身份。
        // 被跳过的创建步骤没有令牌，也就没有可追踪的练习物件。
        std::optional<entt::entity> nextEntity;
        bool                        awaitingSnapshot = false;
        if ( snapshot.beatmapInstanceId ==
             m_walkthroughPracticeBeatmapInstanceId ) {
            for ( const auto index : deletionOrder ) {
                if ( deletingHold && index != 1U ) break;
                const auto token = m_walkthroughPracticeTokens[index];
                if ( token == 0 ) continue;
                const auto& state = snapshot.walkthroughPracticeNotes[index];
                if ( state.token != token ) {
                    // 创建和快照跨线程；新步骤不能用尚未发布的旧状态判完成。
                    // 折线父实体可能比 UI 步骤晚一帧出现，继续等待权威槽位。
                    awaitingSnapshot = true;
                    continue;
                }
                if ( state.alive && !nextEntity ) nextEntity = state.entity;
            }
        }
        if ( snapshot.hasBeatmap &&
             snapshot.beatmapInstanceId ==
                 m_walkthroughPracticeBeatmapInstanceId &&
             !nextEntity && !awaitingSnapshot ) {
            // 只有逻辑线程快照确认目标身份已消失，才允许推进；普通右键或
            // 临时移出可见范围都不能代替实际删除。
            if ( spotlight.reviewing() )
                // 回看已删除步骤时停在原位供用户阅读，再明确确认继续。
                spotlight.reportReviewedActionSatisfied();
            else
                spotlight.completeTarget(deletionTarget, true);
        } else if ( nextEntity ) {
            // 命中框来自实际渲染物件；不可见时保留整画布提示，允许用户滚动寻找。
            // 一个 Hold 可以具有头部和身体多个命中框，同目标的报告由
            // Spotlight 合并；删除仍交给真正的对象拾取逻辑。
            // 折线根物件也可能有多个子段命中框，焦点与身份统一指向根。
            // 仅靠屏幕可见盒不能决定物件是否已经被删除。
            bool reported = false;
            for ( const auto& box : snapshot.hitboxes ) {
                if ( box.entity != *nextEntity ||
                     box.kind != Logic::ChartObjectKind::PlayerNote )
                    continue;
                const ImVec2 minimum{ canvasScreenPosition.x + box.x,
                                      canvasScreenPosition.y + box.y };
                const ImVec2 maximum{ minimum.x + box.w, minimum.y + box.h };
                spotlight.reportTarget(deletionTarget,
                                       minimum,
                                       maximum,
                                       ImGui::GetWindowViewport());
                reported = true;
            }
            if ( !reported )
                // 滚出视口的根物件仍处于待删状态，整画布提示用户导航。
                spotlight.reportTarget(
                    deletionTarget,
                    canvasScreenPosition,
                    { canvasScreenPosition.x + canvasSize.x,
                      canvasScreenPosition.y + canvasSize.y },
                    ImGui::GetWindowViewport(),
                    false);
        }
    }
    // 已创建物件上的编辑引导先读取正式快照；被处理的步骤不再生成绘制目标。
    // 这样局部拖动与 Shift 续接不会落入下面的独立画笔路径。
    if ( updateComposeEditWalkthrough(spotlight,
                                      interaction,
                                      snapshot,
                                      canvasScreenPosition,
                                      canvasSize) )
        return;
    if ( placingPolyline ) {
        // 折线没有预设的唯一终点，用户可以在主轨道自由折返。
        // 这一步改为完整七点路线；五个有效子物件来自纵横交替。
        // 验收与画笔提交处于不同线程，不在鼠标释放的 UI 帧读取 ECS。
        // 其它放置步骤继续使用下方的具体拍位与轨道目标。
        // 路线从快照里的可见拍线生成，不能在 UI 层虚构分拍坐标。
        // 检查点 6、7 处于同一轨，第五段 Hold 因持续移动而不再是零长度。
        // 多出的第七个检查点只延长第五段，不要求生成第六个子物件。
        // 逻辑线程仍决定最终规范化结果，画布不直接写入谱面。
        constexpr std::string_view targetId = "compose.canvas.place-polyline";
        constexpr std::uint8_t     minimumSubNotes = 5;
        const auto                 token           = spotlight.stepToken();
        // 单键步骤通常先建立谱面身份；允许用户跳过它直接练习折线。
        // 切换到另一张谱面时，旧槽位不再代表当前编辑器的练习结果。
        // 步骤令牌保持由 Spotlight 管理，这里只重置本画布的追踪槽位。
        // 这一步不读取或修改个人配置目录，只依据当前会话快照定位谱面。
        // 已完成的其它练习属于旧谱面，不能拿来抵扣新谱面的删除步骤。
        if ( snapshot.hasBeatmap && m_walkthroughPracticeBeatmapInstanceId !=
                                        snapshot.beatmapInstanceId ) {
            m_walkthroughPracticeBeatmapInstanceId = snapshot.beatmapInstanceId;
            m_walkthroughPracticeTokens            = {};
            m_walkthroughPolylinePendingToken      = 0;
            m_walkthroughPolylineTarget.reset();
        }
        // 起笔之前公布本次门禁；Interaction 会锁存到整段手势。
        // 即使步骤在拖动途中改变，EndBrush 仍能检查原来的最低段数。
        // minimumSubNotes 只服务教学笔画，普通用户画笔的值保持零。
        // 已进行的笔画不因 UI 快照滞后而丢失所属步骤令牌。
        if ( interaction )
            interaction->setWalkthroughPlacement(true, token, minimumSubNotes);

        // 逻辑线程完成规范化和提交后才会发布根物件及子段数量；预览或松手
        // 本身均不能证明五段真实存在。
        // Pending 只表示本画布确实观察到合格的教学手势释放。
        // 令牌匹配排除上次演练，谱面身份排除切换标签后延迟到达的快照。
        // 存活检查防止用户在第一帧发布前就撤销后仍错误完成。
        // 除该槽位外不遍历音符实体，保持 UI 每帧检查为常量时间。
        // 子段数来自逻辑线程已经清洗的根组件，避免重复几何算法。
        // Route 检查发生在释放前，快照验收只负责确认实体与实际段数。
        // 已提交的短折线不会进入历史，所以状态槽位仍保留旧 token。
        // 松手帧内还没有新快照，必须等待下一代而不能自行猜测结果。
        if ( m_walkthroughPolylinePendingToken == token &&
             snapshot.beatmapInstanceId ==
                 m_walkthroughPracticeBeatmapInstanceId ) {
            const auto& state = snapshot.walkthroughPracticeNotes[3];
            if ( state.token == token && state.alive &&
                 state.subNoteCount >= minimumSubNotes ) {
                // 保存根身份供后续删除步骤查询；子段实体由根动作一起管理。
                // 回退注册必须先于完成通知，立即导航也能撤回本次创建。
                // 只跟踪这一条根实体，删除检查不需要扫描全部子音符。
                // 回退命令使用原画布 cameraId，切标签后仍定位原会话。
                m_walkthroughPracticeTokens[3] = token;
                spotlight.registerRollback(
                    targetId,
                    [command = Logic::CmdUndo{ .walkthroughToken = token,
                                               .cameraId         = cameraId }] {
                        UI::Interaction::dispatchCommand(
                            Event::LogicCommandEvent(command));
                    });
                spotlight.completeTarget(targetId, true);
                m_walkthroughPolylinePendingToken = 0;
                return;
            }
        }

        const ImVec2 canvasMaximum{ canvasScreenPosition.x + canvasSize.x,
                                    canvasScreenPosition.y + canvasSize.y };
        /// @brief 路线不可用时取消本次释放，防止视野变化提交无提示的画笔。
        /// @note 取消标志留给同帧后续 Interaction 消费，不直接发逻辑命令。
        /// @note 按住鼠标但仍未松开时保留尝试状态，等待释放边沿。
        const auto cancelInvalidRelease = [&]() {
            if ( m_walkthroughPolylineAttemptActive &&
                 UI::Interaction::mouseReleased(ImGuiMouseButton_Left) ) {
                if ( interaction ) interaction->cancelBrushOnNextRelease();
                m_walkthroughPolylineAttemptActive = false;
                m_walkthroughPolylineAttemptValid  = false;
                m_walkthroughPolylineNextWaypoint  = 0;
            }
        };
        /// @brief 缺少可见完整路径时保留整画布定位提示。
        /// @note 鼠标仍可滚动、缩放或调整编辑设置，以使目标重新出现。
        /// @note 不把不可用状态伪装成一个可点击的完成目标。
        const auto reportUnavailable = [&]() {
            spotlight.reportTarget(targetId,
                                   canvasScreenPosition,
                                   canvasMaximum,
                                   ImGui::GetWindowViewport(),
                                   false);
        };
        if ( !snapshot.hasBeatmap || canvasSize.x <= 1.0F ||
             canvasSize.y <= 1.0F || snapshot.trackCount < 2 ||
             snapshot.playerNoteWidth <= 1.0F ||
             snapshot.playerNoteHeight <= 1.0F ) {
            // 单轨无法产生任何 Flick；无真实尺寸无法画出可命中的提示框。
            // 活动画笔必须在此路径的释放边沿取消，避免错误入谱。
            reportUnavailable();
            cancelInvalidRelease();
            return;
        }

        const auto& visual = Config::AppConfig::instance().getVisualConfig();
        const auto& layout = visual.trackLayoutForKeyCount(snapshot.trackCount);
        // 横向目标与 DrawTool 使用同一玩家轨投影，包括草稿/BGM 分区偏移。
        // 不直接从窗口宽度均分轨道，否则中键平移后提示会错位。
        // 当前键数的皮肤布局决定轨道上下边界，也用于拍线可见性检查。
        // 预览画布的投影参数不同，不能直接复用缩略区的坐标。
        // 绘制和拾取必须引用同一个主画布相机水平偏移。
        const auto projection = Logic::calculateCanvasLaneProjection(
            canvasSize.x,
            snapshot.trackCount,
            snapshot.bgmTrackCount,
            layout,
            snapshot.canvasHorizontalOffsetX,
            true,
            snapshot.bmsEditingEnabled,
            snapshot.draftLanesEnabled,
            snapshot.draftTrackCount,
            true);
        if ( !projection.valid ||
             projection.player.rightX <= projection.player.leftX ) {
            // 错误布局没有合法轨宽，停止验收而不是构造零面积框。
            // 保留整画布提示，用户调整窗口后下一帧可重新生成路线。
            reportUnavailable();
            cancelInvalidRelease();
            return;
        }
        const float noteWidth   = snapshot.playerNoteWidth;
        const float noteHeight  = snapshot.playerNoteHeight;
        const float trackTop    = canvasSize.y * layout.top;
        const float trackBottom = canvasSize.y * layout.bottom;
        const float laneWidth =
            (projection.player.rightX - projection.player.leftX) /
            static_cast<float>(snapshot.trackCount);
        // Note 的纹理大小用于画框，轨道宽度用于框中心；两者不能混用。
        // 垂直范围只覆盖实际玩家区，排除窗口底部操作条与边缘裁剪。

        // 起笔前选择一次固定路线；拖动中失去任一拍线时不临时换目标。
        // 种子混合谱面实例与步骤令牌，重练可获得新路径但单次保持稳定。
        // 选择器在线性可见拍线中寻找五个足够分离的时间，不遍历 ECS。
        // 传入未应用 UI 补间的边界，与快照中拍线 y 的坐标系一致。
        // 生成只发生在进入步骤或旧路线失效之后，不在每帧执行候选扫描。
        if ( !m_walkthroughPolylineTarget &&
             !m_walkthroughPolylineAttemptActive ) {
            // 已完成的 Hold 占用整条轨道上的一段时间；优先让折线使用其它轨。
            // 只有双轨无法换轨时，选择完全处于 Hold 时间区间外的拍线。
            // 只使用本轮成功手势且谱面实例一致的目标；跳过 Hold 步骤时
            // 保持原有折线候选范围，不读取可能已过期的旧目标。
            const std::optional<ComposeHoldTarget> placedHold =
                m_walkthroughPlacedHold &&
                        m_walkthroughPlacedHold->beatmapInstanceId ==
                            snapshot.beatmapInstanceId &&
                        m_walkthroughPracticeTokens[1] != 0
                    ? std::optional<ComposeHoldTarget>(ComposeHoldTarget{
                          m_walkthroughPlacedHold->sourceTrack,
                          m_walkthroughPlacedHold->sourceTime,
                          m_walkthroughPlacedHold->destinationTime })
                    : std::nullopt;
            m_walkthroughPolylineTarget = chooseComposePolylineTarget(
                snapshot.playerBeatLines,
                snapshot.trackCount,
                noteHeight,
                trackTop - appliedYOffset,
                trackBottom - appliedYOffset,
                mixWalkthroughSeed(snapshot.beatmapInstanceId ^ token),
                placedHold);
            m_walkthroughPolylineTargetBeatmapInstanceId =
                snapshot.beatmapInstanceId;
        }
        if ( !m_walkthroughPolylineTarget ||
             m_walkthroughPolylineTargetBeatmapInstanceId !=
                 snapshot.beatmapInstanceId ) {
            // 当前视野里没有五个合法拍位时等待滚动/缩放，而非降为自由绘制。
            // 活动手势此时已经失去目标，释放时必须丢弃临时画笔。
            m_walkthroughPolylineAttemptValid = false;
            reportUnavailable();
            cancelInvalidRelease();
            return;
        }

        // 七个检查点共用五个实际拍位：最后两个同轨纵向点让第五段
        // Hold 超过 DrawTool 的零长度清理阈值。
        // 路线成员只保留时间与轨道；每帧重新读取真实拍线的当前屏幕 y。
        // 滚动、播放补间及变速效果可能让同一时间移到另一处像素位置。
        // 固定容量数组避免教学 UI 的每帧堆分配。
        // 单个拍位可以同时作为横移前后的两个检查点，屏幕 x 由轨道决定。
        std::array<std::array<ImVec2, 2>, 7> waypointRects{};
        std::array<ImVec2, 7>                centers{};
        bool                                 routeVisible = true;
        for ( std::size_t index = 0; index < waypointRects.size(); ++index ) {
            const auto& waypoint =
                m_walkthroughPolylineTarget->waypoints[index];
            // 只匹配生成路线时保存的精确时间，不重新向网格量化。
            // 多个渲染项时间相同只取第一条；横向点共享同一个 y。
            // 当前快照若不再绘制该线，就不允许沿旧像素框继续教学。
            std::optional<float> y;
            for ( const auto& line : snapshot.playerBeatLines ) {
                if ( std::abs(line.time - waypoint.time) >= 1e-7 ) continue;
                const float screenY = line.y + appliedYOffset;
                if ( isComposeTargetBeatLine(waypoint.time,
                                             screenY,
                                             noteHeight,
                                             trackTop,
                                             trackBottom) )
                    y = screenY;
                // 找到同拍线后立即停止；失去完整可见性不能换成别的拍位。
                break;
            }
            if ( !y ) {
                routeVisible = false;
                break;
            }
            const float left = canvasScreenPosition.x +
                               projection.player.leftX +
                               laneWidth * static_cast<float>(waypoint.track) +
                               (laneWidth - noteWidth) * 0.5F;
            // 实际 Note 按纹理宽度在单轨中居中，命中框也必须同样投影。
            // 统一加上窗口原点，避免停靠或 DPI 变化后框留在旧位置。
            const float top = canvasScreenPosition.y + *y - noteHeight * 0.5F;
            waypointRects[index] = {
                ImVec2{ left, top },
                ImVec2{ left + noteWidth, top + noteHeight },
            };
            centers[index] = { left + noteWidth * 0.5F,
                               top + noteHeight * 0.5F };
        }
        if ( !routeVisible ) {
            // 近光标拍线可因鼠标离开暂时缺席；保留路线身份与七点次序。
            // 暂停显示并取消未完成笔画，恢复可见后继续原来的练习。
            // 若谱面身份真的改变，上面的身份检查仍会丢弃旧路线。
            m_walkthroughPolylineAttemptValid = false;
            cancelInvalidRelease();
            return;
        }

        const float dpiScale = std::max(
            Config::AppConfig::instance().getWindowContentScale(), 1.0F);
        // Spotlight 只能提供单个外接孔洞；取所有节点包围盒的并集。
        // 连线位于节点中心之间，因此必然被该并集覆盖。
        // 留出适量边缘可见度，让箭头不紧贴暗化遮罩。
        ImVec2 targetMinimum = waypointRects[0][0];
        ImVec2 targetMaximum = waypointRects[0][1];
        for ( const auto& rect : waypointRects ) {
            targetMinimum.x = std::min(targetMinimum.x, rect[0].x);
            targetMinimum.y = std::min(targetMinimum.y, rect[0].y);
            targetMaximum.x = std::max(targetMaximum.x, rect[1].x);
            targetMaximum.y = std::max(targetMaximum.y, rect[1].y);
        }
        targetMinimum.x -= 8.0F * dpiScale;
        targetMinimum.y -= 8.0F * dpiScale;
        targetMaximum.x += 8.0F * dpiScale;
        targetMaximum.y += 8.0F * dpiScale;
        spotlight.reportTarget(targetId,
                               targetMinimum,
                               targetMaximum,
                               ImGui::GetWindowViewport(),
                               false);

        // 先画连线和箭头，再覆盖检查点，使用户能辨认每次转向的拍位。
        // 所有教学图元仅进入当前画布 ImGui 绘制列表，不进入谱面渲染数据。
        // 裁剪限制在内容区内，长路径不会盖住 Dock 标签或相邻窗口。
        // 黄色路线表达移动方向，蓝色 1 号框表达真正的起笔位置。
        // 这些覆盖层不占用鼠标输入，Interaction 仍处理普通画笔命令。
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        drawList->PushClipRect(canvasScreenPosition, canvasMaximum, true);
        const ImU32 pathColor = IM_COL32(255, 238, 72, 220);
        for ( std::size_t index = 1; index < centers.size(); ++index ) {
            // 每个相邻节点之间均绘制方向箭头，包括第五段的延长部分。
            // 画在整段的约七成位置，避免箭头尖端被节点填充完全盖住。
            // 变速导致路径方向反转时，箭头由实际屏幕向量重新计算。
            const ImVec2 from = centers[index - 1];
            const ImVec2 to   = centers[index];
            drawList->AddLine(from, to, pathColor, 3.0F * dpiScale);
            const ImVec2 vector{ to.x - from.x, to.y - from.y };
            const float  length =
                std::sqrt(vector.x * vector.x + vector.y * vector.y);
            if ( length <= 1.0F ) continue;
            // 两点异常重合时不创建退化三角形；段数验收仍由逻辑层负责。
            const ImVec2 direction{ vector.x / length, vector.y / length };
            const ImVec2 normal{ -direction.y, direction.x };
            const ImVec2 tip{ from.x + vector.x * 0.72F,
                              from.y + vector.y * 0.72F };
            const float  arrowSize = 7.0F * dpiScale;
            const ImVec2 base{ tip.x - direction.x * arrowSize,
                               tip.y - direction.y * arrowSize };
            drawList->AddTriangleFilled(
                tip,
                { base.x + normal.x * arrowSize * 0.55F,
                  base.y + normal.y * arrowSize * 0.55F },
                { base.x - normal.x * arrowSize * 0.55F,
                  base.y - normal.y * arrowSize * 0.55F },
                pathColor);
        }
        constexpr std::array<const char*, 7> labels{ "1", "2", "3", "4",
                                                     "5", "6", "7" };
        // 数字直接标示鼠标需经过的顺序，跨轨和同轨节点都可独立辨认。
        // 起点、终点颜色与单 Note/Flick/Hold 的蓝到黄约定一致。
        // 中间框采用半透明填充，保留底下已有谱面物件的可见性。
        // 最终目标落在 7 号框，6 号框只是末段持续移动中的检查点。
        for ( std::size_t index = 0; index < waypointRects.size(); ++index ) {
            const ImU32 color = index == 0 ? IM_COL32(70, 220, 255, 255)
                                : index == waypointRects.size() - 1
                                    ? IM_COL32(255, 238, 72, 255)
                                    : IM_COL32(235, 245, 255, 245);
            drawList->AddRectFilled(waypointRects[index][0],
                                    waypointRects[index][1],
                                    IM_COL32(24, 36, 50, 175),
                                    5.0F * dpiScale);
            drawList->AddRect(waypointRects[index][0],
                              waypointRects[index][1],
                              color,
                              5.0F * dpiScale,
                              0,
                              2.5F * dpiScale);
            drawList->AddText({ centers[index].x - 4.0F * dpiScale,
                                centers[index].y - 8.0F * dpiScale },
                              color,
                              labels[index]);
        }
        drawList->PopClipRect();

        // 鼠标必须依次经过 1 至 7，最后两点表示同一第五段继续延伸。
        // 路线节点只证明手势顺序；最终五段仍由逻辑层清洗后核对。
        // 有序门禁不统计帧数：用户停在任意节点不会自己推进下一检查点。
        // 检查点采用真实 Note 尺寸，不要求鼠标精确经过一条像素细线。
        const ImVec2 mouse = ImGui::GetMousePos();
        if ( UI::Interaction::mouseClicked(ImGuiMouseButton_Left) &&
             walkthroughPointInRect(
                 mouse, canvasScreenPosition, canvasMaximum) ) {
            // 画布内任何起笔都成为一次尝试，错点起笔会在释放时取消。
            // 当前方案的延伸意图与绘制工具必须在按下时有效，不能在末尾补齐。
            // 新尝试清除旧 pending，避免前一笔延迟快照完成后一笔路线。
            m_walkthroughPolylineAttemptActive = true;
            m_walkthroughPolylineAttemptValid =
                walkthroughPointInRect(
                    mouse, waypointRects[0][0], waypointRects[0][1]) &&
                snapshot.currentTool == Logic::EditTool::Draw &&
                UI::Interaction::lessonBrushModifiersMatch(true) &&
                Config::AppConfig::instance()
                    .getEditorSettings()
                    .enablePolylineEditing;
            m_walkthroughPolylineNextWaypoint =
                m_walkthroughPolylineAttemptValid ? 1U : 0U;
            m_walkthroughPolylineDragged      = false;
            m_walkthroughPolylinePendingToken = 0;
        }
        if ( m_walkthroughPolylineAttemptActive ) {
            // 经典修饰键失效会锁存失败；纯鼠标延伸不依赖真实 Shift。
            // 拖动与路径命中分别核对，直接依次点击节点不能形成一次折线。
            // 每帧最多推进一个检查点，防止相邻框重叠时跨越顺序要求。
            m_walkthroughPolylineAttemptValid &=
                UI::Interaction::lessonBrushModifiersMatch(true) &&
                Config::AppConfig::instance()
                    .getEditorSettings()
                    .enablePolylineEditing;
            m_walkthroughPolylineDragged |=
                UI::Interaction::mouseDragging(ImGuiMouseButton_Left, 1.0F);
            if ( m_walkthroughPolylineAttemptValid &&
                 m_walkthroughPolylineNextWaypoint < waypointRects.size() &&
                 walkthroughPointInRect(
                     mouse,
                     waypointRects[m_walkthroughPolylineNextWaypoint][0],
                     waypointRects[m_walkthroughPolylineNextWaypoint][1]) )
                ++m_walkthroughPolylineNextWaypoint;
        }
        if ( UI::Interaction::mouseReleased(ImGuiMouseButton_Left) &&
             m_walkthroughPolylineAttemptActive ) {
            // 松手必须仍在第七框内，之前经过它后又折返不能冒充正确终点。
            // UI 只负责路线顺序与输入状态；规范化后的真实子段另行验收。
            // 合格释放依旧走普通 EndBrush，教学层不直接创建批量动作。
            // 错误释放只取消这一笔，已有 Note、Flick、Hold 均保留。
            if ( m_walkthroughPolylineAttemptValid &&
                 m_walkthroughPolylineDragged &&
                 m_walkthroughPolylineNextWaypoint == waypointRects.size() &&
                 walkthroughPointInRect(
                     mouse, waypointRects.back()[0], waypointRects.back()[1]) &&
                 snapshot.currentTool == Logic::EditTool::Draw ) {
                // 正常结束命令提交后等待正式根物件快照，禁止提前完成。
                m_walkthroughPolylinePendingToken = token;
            } else if ( interaction ) {
                interaction->cancelBrushOnNextRelease();
            }
            m_walkthroughPolylineAttemptActive = false;
            m_walkthroughPolylineAttemptValid  = false;
            m_walkthroughPolylineDragged       = false;
            m_walkthroughPolylineNextWaypoint  = 0;
        }
        return;
    }
    // 离开折线步骤后清理输入状态，保留已登记的根身份给删除步骤使用。
    // 旧步骤的延迟快照不再能凭 Pending 令牌推进当前目标。
    m_walkthroughPolylineAttemptActive = false;
    m_walkthroughPolylineAttemptValid  = false;
    m_walkthroughPolylineDragged       = false;
    m_walkthroughPolylinePendingToken  = 0;
    m_walkthroughPolylineNextWaypoint  = 0;
    m_walkthroughPolylineTarget.reset();
    // 类型独立于是否按 Shift：Flick 与 Hold 修饰键相同，但不能共享旧路径。
    // 只在步骤转换时使目标失效，不随用户临时松开修饰键重新随机化。
    const bool requiresShift = placingHold || placingFlick;
    const auto placementKind = placingFlick  ? WalkthroughPlacementKind::Flick
                               : placingHold ? WalkthroughPlacementKind::Hold
                                             : WalkthroughPlacementKind::Note;
    if ( interaction )
        interaction->setWalkthroughPlacement(placingNote || requiresShift,
                                             spotlight.stepToken());
    const std::string_view targetId =
        placingFlick  ? "compose.canvas.place-flick"
        : placingHold ? "compose.canvas.place-hold"
                      : "compose.canvas.place-note";
    /// @brief 目标几何失效时仍消费失败释放，避免临时画笔漏提交。
    const auto cancelUnresolvedRelease = [&]() {
        if ( m_walkthroughNoteAttemptActive &&
             UI::Interaction::mouseReleased(ImGuiMouseButton_Left) ) {
            if ( interaction ) interaction->cancelBrushOnNextRelease();
            m_walkthroughNoteAttemptActive = false;
        }
    };
    // 路线页面可能在鼠标手势中途被“知道了”或结束引导关闭。此时只清理
    // 教程自己的观察状态，不发送取消命令；显式跳过代表用户接管普通绘制。
    if ( (!placingNote && !requiresShift) || !snapshot.hasBeatmap ||
         canvasSize.x <= 1.0F || canvasSize.y <= 1.0F ) {
        // 离开放置步骤后清除整段易失状态，下次重练会生成新的随机路径。
        m_walkthroughNoteDragTarget.reset();
        m_walkthroughNoteAttemptActive   = false;
        m_walkthroughNoteStartedAtSource = false;
        m_walkthroughNoteDragged         = false;
        m_walkthroughNoteBrushObserved   = false;
        m_walkthroughNoteModifierUsed    = false;
        return;
    }

    // Flick 的横移语义由折线编辑开关控制，关闭时给出前提提示而不是造假目标。
    // 用户仍可打开编辑菜单；Spotlight 不拦截高亮区域外的输入。
    if ( placingFlick && !Config::AppConfig::instance()
                              .getEditorSettings()
                              .enablePolylineEditing ) {
        // 中途关闭设置也不得提交退化成普通 Note/Hold 的本次手势。
        if ( UI::Interaction::mouseReleased(ImGuiMouseButton_Left) &&
             interaction )
            interaction->cancelBrushOnNextRelease();
        m_walkthroughNoteDragTarget.reset();
        m_walkthroughNoteAttemptActive = false;
        spotlight.reportTarget(targetId,
                               canvasScreenPosition,
                               { canvasScreenPosition.x + canvasSize.x,
                                 canvasScreenPosition.y + canvasSize.y },
                               ImGui::GetWindowViewport(),
                               false);
        return;
    }

    const auto& visual = Config::AppConfig::instance().getVisualConfig();
    const auto& layout = visual.trackLayoutForKeyCount(snapshot.trackCount);
    // 使用与 DrawTool 相同的统一分区投影，不能按窗口中央猜测玩家轨道。
    // 草稿、批注和 BGM 的启用状态都会改变辅助区域，但玩家轨边界仍由
    // player 子投影权威给出，水平偏移则来自当前相机快照。
    const auto projection =
        Logic::calculateCanvasLaneProjection(canvasSize.x,
                                             snapshot.trackCount,
                                             snapshot.bgmTrackCount,
                                             layout,
                                             snapshot.canvasHorizontalOffsetX,
                                             true,
                                             snapshot.bmsEditingEnabled,
                                             snapshot.draftLanesEnabled,
                                             snapshot.draftTrackCount,
                                             true);
    if ( !projection.valid || snapshot.trackCount <= 0 ) {
        cancelUnresolvedRelease();
        return;
    }

    // 步骤切换必须丢弃上一物件的路径，但保留单键成功落点作为后续参考。
    // 新一轮单键练习清除旧参考，不能把历史教程的落点带入这一轮。
    if ( m_walkthroughNoteDragTarget &&
         m_walkthroughNoteDragTarget->kind != placementKind ) {
        m_walkthroughNoteDragTarget.reset();
    }
    if ( placingNote && !m_walkthroughNoteDragTarget )
        m_walkthroughPlacedNote.reset();
    if ( placingFlick && !m_walkthroughNoteDragTarget )
        m_walkthroughPlacedFlick.reset();

    const float noteWidth  = snapshot.playerNoteWidth;
    const float noteHeight = snapshot.playerNoteHeight;
    if ( noteWidth <= 1.0F || noteHeight <= 1.0F ||
         snapshot.playerBeatLines.size() < 2U ) {
        cancelUnresolvedRelease();
        return;
    }

    const float trackTop    = canvasSize.y * layout.top;
    const float trackBottom = canvasSize.y * layout.bottom;
    /// @brief 查询缓存目标在本帧仍然实际绘出的分拍线中心。
    /// @param time 缓存的精确分拍时间。
    /// @return 可完整容纳普通 Note 时返回应用播放补间后的逻辑 Y。
    const auto findBeatLineY = [&](double time) -> std::optional<float> {
        // 缓存同样遵循新候选的时间门禁，微小负值不能借匹配容差命中零拍。
        if ( !isComposeTargetTime(time) ) return std::nullopt;
        for ( const auto& line : snapshot.playerBeatLines ) {
            if ( std::abs(line.time - time) >= 1e-7 ) continue;
            const float y = line.y + appliedYOffset;
            // 教程框必须完整落在玩家轨纵向边界内；中心可见但 Note 被裁掉的
            // 拍线不能作为练习目标，否则实际物件与提示框都只显示一部分。
            if ( !isComposeTargetBeatLine(
                     line.time, y, noteHeight, trackTop, trackBottom) ) {
                return std::nullopt;
            }
            return y;
        }
        return std::nullopt;
    };

    // 相机滚动、播放或近光标拍线模式都可能让已选拍线暂时离开当前集合。
    // 保留已选时间和轨道，隐藏不可见框；重新上报后仍是同一个目标。
    // 物件类型变化和谱面切换分别由路径种类与谱面实例身份清除旧目标。
    if ( m_walkthroughNoteDragTarget &&
         m_walkthroughNoteDragTarget->beatmapInstanceId ==
             snapshot.beatmapInstanceId &&
         (!findBeatLineY(m_walkthroughNoteDragTarget->sourceTime) ||
          !findBeatLineY(m_walkthroughNoteDragTarget->destinationTime)) ) {
        // 手势中途失去目标后，本次尝试失效，不能继承旧的起点资格。
        // 释放仍走取消入口，保留上一颗单键及此前有效编辑。
        m_walkthroughNoteStartedAtSource = false;
        cancelUnresolvedRelease();
        return;
    }

    // Shift 练习共用原单键附近的真实拍线，长条沿时间方向、滑键沿轨道方向。
    // Flick 使用附近另一拍，避免起点或终点与原单键重合掩盖操作路径。
    if ( requiresShift && (!m_walkthroughNoteDragTarget ||
                           m_walkthroughNoteDragTarget->beatmapInstanceId !=
                               snapshot.beatmapInstanceId) ) {
        if ( !m_walkthroughPlacedNote ||
             m_walkthroughPlacedNote->beatmapInstanceId !=
                 snapshot.beatmapInstanceId ) {
            // 用户显式跳过单键或切换谱面时没有可靠参考，不能假装已完成单键。
            // 保留“知道了”出口，正文说明返回单键步骤后再做完整练习。
            spotlight.reportTarget(targetId,
                                   canvasScreenPosition,
                                   { canvasScreenPosition.x + canvasSize.x,
                                     canvasScreenPosition.y + canvasSize.y },
                                   ImGui::GetWindowViewport(),
                                   false);
            return;
        }
        // 优先换到 Flick 连接体之外；无空轨时走其时间相反侧。
        // 先前的 Flick 手势在步骤切换后不再是当前拖拽目标，因此单独缓存。
        // 缓存按谱面实例核对，切换标签后不能把旧 Flick 当作障碍。
        // 多轨谱面可在原拍位另选空轨，其余情形依赖相反侧可见拍线。
        // 没有安全拍线时保持无目标，要求用户移动视野再尝试。
        // 不修改 Flick 本身，也不通过 Undo 隐藏错误重叠。
        const bool avoidFlick = placingHold && m_walkthroughPlacedFlick &&
                                m_walkthroughPlacedFlick->beatmapInstanceId ==
                                    snapshot.beatmapInstanceId;
        const std::optional<double> excludedFlickTime =
            avoidFlick
                ? std::optional<double>(m_walkthroughPlacedFlick->sourceTime)
                : std::nullopt;
        const std::optional<int> excludedFlickStartTrack =
            avoidFlick
                ? std::optional<int>(m_walkthroughPlacedFlick->sourceTrack)
                : std::nullopt;
        // 终点轨道与起点轨道共同界定 Flick 连接体的完整横向覆盖范围。
        // 省略终点会把两者之间的轨道误认成可放置 Hold 的空轨。
        const std::optional<int> excludedFlickDestinationTrack =
            avoidFlick
                ? std::optional<int>(m_walkthroughPlacedFlick->destinationTrack)
                : std::nullopt;
        const auto hold = chooseComposeHoldTarget(
            snapshot.playerBeatLines,
            m_walkthroughPlacedNote->destinationTime,
            m_walkthroughPlacedNote->destinationTrack,
            snapshot.trackCount,
            noteHeight,
            trackTop - appliedYOffset,
            trackBottom - appliedYOffset,
            mixWalkthroughSeed(snapshot.beatmapInstanceId),
            excludedFlickTime,
            excludedFlickStartTrack,
            excludedFlickDestinationTrack);
        if ( !hold ) {
            // 没有异轨或原拍位不在视野中时仅保留提示，让用户可移动视野或跳过。
            spotlight.reportTarget(targetId,
                                   canvasScreenPosition,
                                   { canvasScreenPosition.x + canvasSize.x,
                                     canvasScreenPosition.y + canvasSize.y },
                                   ImGui::GetWindowViewport(),
                                   false);
            return;
        }
        m_walkthroughNoteDragTarget = WalkthroughNoteDragTarget{
            .beatmapInstanceId = snapshot.beatmapInstanceId,
            .sourceTrack       = hold->track,
            .destinationTrack  = hold->track,
            .sourceTime        = hold->startTime,
            .destinationTime   = hold->endTime,
            .kind              = placementKind,
        };
        if ( placingFlick ) {
            // 复用已验证可见的附近拍位，但横向首尾必须严格处于同一秒时间。
            // 起轨不同于原单键轨，终轨回到原单键轨；拍位不同，不覆盖该单键。
            const double flickTime =
                std::abs(hold->startTime -
                         m_walkthroughPlacedNote->destinationTime) < 1e-7
                    ? hold->endTime
                    : hold->startTime;
            m_walkthroughNoteDragTarget->sourceTime      = flickTime;
            m_walkthroughNoteDragTarget->destinationTime = flickTime;
            m_walkthroughNoteDragTarget->destinationTrack =
                m_walkthroughPlacedNote->destinationTrack;
        }
    }

    // 每次进入该步骤只生成一次随机路线。候选来自渲染器已完成 BPM、首拍偏移、
    // Scroll/SV、自动显隐和像素行去重后的最终结果，不再在 UI 层近似量化。
    if ( !m_walkthroughNoteDragTarget ||
         m_walkthroughNoteDragTarget->beatmapInstanceId !=
             snapshot.beatmapInstanceId ) {
        struct Candidate {
            double time{ 0.0 };
            float  y{ 0.0F };
        };
        std::array<Candidate, 64> candidates{};
        std::size_t               candidateCount = 0;
        // 固定容量覆盖常规视野而不让 UI 每次进入步骤分配候选容器。
        // 渲染器已经按像素行去重，遍历顺序中的每项均代表不同可见位置。
        for ( const auto& line : snapshot.playerBeatLines ) {
            if ( candidateCount >= candidates.size() ) break;
            const float y = line.y + appliedYOffset;
            // 负时间拍线可见不代表可绘制；起点和终点必须从同一合法集合选取。
            // 不钳制到零，确保首拍偏移和当前分拍位置保持原样。
            if ( isComposeTargetBeatLine(
                     line.time, y, noteHeight, trackTop, trackBottom) ) {
                candidates[candidateCount++] = { line.time, y };
            }
        }
        // 少于两个合法分拍无法满足“其他位置”的练习约束。保持等待比退化成
        // 同点点击更安全；用户改变缩放或播放位置后下一帧会重新尝试生成。
        if ( candidateCount < 2 ) return;

        // 谱面实例身份隔离不同标签；帧号只在首次生成时采样，成员缓存保证
        // 同一轮路线稳定。固定常量只作为混合盐，不承载任何谱面业务值。
        std::uint64_t seed = mixWalkthroughSeed(
            static_cast<std::uint64_t>(snapshot.beatmapInstanceId) ^
            (static_cast<std::uint64_t>(ImGui::GetFrameCount()) << 32U) ^
            0x434F4D504F53454FULL);
        const std::size_t destinationIndex = seed % candidateCount;
        seed                               = mixWalkthroughSeed(seed);
        std::size_t sourceIndex =
            (destinationIndex + 1U + seed % (candidateCount - 1U)) %
            candidateCount;
        // 起终点至少错开两个 Note 高度，路径才明确表达拖动而非近距离抖动。
        // 从随机起点循环寻找，保持候选随机性同时只选择真实拍线。
        const float minimumPathHeight = noteHeight * 2.0F;
        std::size_t inspected         = 0U;
        while ( inspected < candidateCount - 1U &&
                std::abs(candidates[sourceIndex].y -
                         candidates[destinationIndex].y) < minimumPathHeight ) {
            sourceIndex = (sourceIndex + 1U) % candidateCount;
            if ( sourceIndex == destinationIndex )
                sourceIndex = (sourceIndex + 1U) % candidateCount;
            ++inspected;
        }
        if ( std::abs(candidates[sourceIndex].y -
                      candidates[destinationIndex].y) < minimumPathHeight ) {
            return;
        }
        // 终点轨道覆盖当前真实轨数；起点在多轨谱面中通过非零偏移选到
        // 另一轨。单轨谱面无法满足跨轨，只保留跨分拍的完整拖拽语义。
        const int destinationTrack =
            static_cast<int>(mixWalkthroughSeed(seed) %
                             static_cast<std::uint64_t>(snapshot.trackCount));
        int sourceTrack = destinationTrack;
        if ( snapshot.trackCount > 1 ) {
            seed = mixWalkthroughSeed(seed);
            sourceTrack =
                (destinationTrack + 1 +
                 static_cast<int>(seed % static_cast<std::uint64_t>(
                                             snapshot.trackCount - 1))) %
                snapshot.trackCount;
        }
        m_walkthroughNoteDragTarget = WalkthroughNoteDragTarget{
            .beatmapInstanceId = snapshot.beatmapInstanceId,
            .sourceTrack       = sourceTrack,
            .destinationTrack  = destinationTrack,
            .sourceTime        = candidates[sourceIndex].time,
            .destinationTime   = candidates[destinationIndex].time,
        };
    }

    const auto& target = *m_walkthroughNoteDragTarget;
    // 路径保存谱面时间而非屏幕坐标。每帧回查渲染快照保证框继续贴住同一条
    // 实际分拍线；临时找不到时上面的分支会隐藏框而保留目标身份。
    const float playerWidth =
        projection.player.rightX - projection.player.leftX;
    if ( playerWidth <= 1.0F ) return;
    const float laneWidth =
        playerWidth / static_cast<float>(snapshot.trackCount);
    const auto sourceY      = findBeatLineY(target.sourceTime);
    const auto destinationY = findBeatLineY(target.destinationTime);
    if ( !sourceY || !destinationY ) return;
    // DPI 只影响装饰线宽与 Spotlight 外部留白，绝不能修改 Note 外接框尺寸。
    const float dpiScale =
        std::max(Config::AppConfig::instance().getWindowContentScale(), 1.0F);
    const auto makeRect = [&](int track, float y) {
        // 与 NoteRenderSystem::renderTap 相同：普通 Note 按实际纹理宽度在玩家
        // 单轨内居中，纵向以真实分拍线为中心，不使用教程自定义大小。
        const float trackLeft =
            projection.player.leftX + laneWidth * static_cast<float>(track);
        const float left  = trackLeft + (laneWidth - noteWidth) * 0.5F;
        const float right = left + noteWidth;
        return std::array<ImVec2, 2>{
            ImVec2{ canvasScreenPosition.x + left,
                    canvasScreenPosition.y + y - noteHeight * 0.5F },
            ImVec2{ canvasScreenPosition.x + right,
                    canvasScreenPosition.y + y + noteHeight * 0.5F },
        };
    };
    const auto sourceRect = makeRect(target.sourceTrack, *sourceY);
    const auto destinationRect =
        makeRect(target.destinationTrack, *destinationY);
    const ImVec2 sourceCenter{
        (sourceRect[0].x + sourceRect[1].x) * 0.5F,
        (sourceRect[0].y + sourceRect[1].y) * 0.5F,
    };
    const ImVec2 destinationCenter{
        (destinationRect[0].x + destinationRect[1].x) * 0.5F,
        (destinationRect[0].y + destinationRect[1].y) * 0.5F,
    };

    // Spotlight 只需要一个外接目标孔洞；两个独立框和箭头由画布绘制层明确区分。
    // 外接框还覆盖完整拖动路径，使暗化遮罩不会把中间轨迹重新盖暗。
    const ImVec2 targetMinimum{
        std::min(sourceRect[0].x, destinationRect[0].x) - 8.0F * dpiScale,
        std::min(sourceRect[0].y, destinationRect[0].y) - 8.0F * dpiScale,
    };
    const ImVec2 targetMaximum{
        std::max(sourceRect[1].x, destinationRect[1].x) + 8.0F * dpiScale,
        std::max(sourceRect[1].y, destinationRect[1].y) + 8.0F * dpiScale,
    };
    spotlight.reportTarget(targetId,
                           targetMinimum,
                           targetMaximum,
                           ImGui::GetWindowViewport(),
                           false);

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    // 教学图元必须裁剪在画布内容内。提示气泡由 Spotlight 在前景层绘制，
    // 这里不创建额外窗口，避免改变 Dock 焦点或画布 Hover 判定。
    drawList->PushClipRect(canvasScreenPosition,
                           { canvasScreenPosition.x + canvasSize.x,
                             canvasScreenPosition.y + canvasSize.y },
                           true);
    const float pulse =
        0.65F + 0.35F * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0F);
    const ImU32 sourceColor = IM_COL32(70, 220, 255, 255);
    const ImU32 destinationColor =
        IM_COL32(255, 238, 72, static_cast<int>(210.0F + 45.0F * pulse));
    // 起点使用稳定青色，目标用呼吸黄色；填充保持低透明度，让用户仍能看到
    // 下方轨道线和已有 Note，避免教程框被误认为谱面中已经存在的物件。
    drawList->AddRectFilled(sourceRect[0],
                            sourceRect[1],
                            IM_COL32(30, 150, 190, 42),
                            5.0F * dpiScale);
    drawList->AddRect(sourceRect[0],
                      sourceRect[1],
                      sourceColor,
                      5.0F * dpiScale,
                      0,
                      2.5F * dpiScale);
    drawList->AddRectFilled(destinationRect[0],
                            destinationRect[1],
                            IM_COL32(255, 238, 72, 42),
                            5.0F * dpiScale);
    drawList->AddRect(destinationRect[0],
                      destinationRect[1],
                      destinationColor,
                      5.0F * dpiScale,
                      0,
                      (2.5F + pulse) * dpiScale);
    drawList->AddLine(
        sourceCenter, destinationCenter, destinationColor, 2.5F * dpiScale);
    // 箭头只表达方向，不作为命中区。灯泡位于最终释放点正中，两个装饰均
    // 不参与 ImGui 输入，因此鼠标事件仍完整到达 Basic2DCanvasInteraction。
    const ImVec2 path{ destinationCenter.x - sourceCenter.x,
                       destinationCenter.y - sourceCenter.y };
    const float  pathLength = std::sqrt(path.x * path.x + path.y * path.y);
    if ( pathLength > 1.0F ) {
        const ImVec2 direction{ path.x / pathLength, path.y / pathLength };
        const ImVec2 normal{ -direction.y, direction.x };
        const float  arrowSize = 9.0F * dpiScale;
        const ImVec2 arrowBase{ destinationCenter.x - direction.x * arrowSize,
                                destinationCenter.y - direction.y * arrowSize };
        drawList->AddTriangleFilled(
            destinationCenter,
            { arrowBase.x + normal.x * arrowSize * 0.55F,
              arrowBase.y + normal.y * arrowSize * 0.55F },
            { arrowBase.x - normal.x * arrowSize * 0.55F,
              arrowBase.y - normal.y * arrowSize * 0.55F },
            destinationColor);
    }
    drawWalkthroughLightBulb(drawList,
                             destinationCenter,
                             std::min(noteHeight * 0.32F, noteWidth * 0.18F),
                             destinationColor);
    drawList->PopClipRect();

    const ImVec2 mouse = ImGui::GetMousePos();
    const ImVec2 canvasMaximum{ canvasScreenPosition.x + canvasSize.x,
                                canvasScreenPosition.y + canvasSize.y };
    if ( UI::Interaction::mouseClicked(ImGuiMouseButton_Left) &&
         walkthroughPointInRect(mouse, canvasScreenPosition, canvasMaximum) ) {
        // 画布内任何按下都属于一次教学尝试；只有起点框内按下才可能成功。
        // 这样直接点击目标框也会在释放时取消，不留下绕过路径创建的 Note。
        m_walkthroughNoteAttemptActive = true;
        m_walkthroughNoteStartedAtSource =
            walkthroughPointInRect(mouse, sourceRect[0], sourceRect[1]);
        m_walkthroughNoteDragged       = false;
        m_walkthroughNoteBrushObserved = false;
        m_walkthroughNoteModifierUsed =
            !UI::Interaction::lessonBrushModifiersMatch(requiresShift);
    }
    if ( m_walkthroughNoteAttemptActive ) {
        // ImGui 拖动阈值证明这不是起点内的普通点击。逻辑快照确认画笔真正
        // 通过权限、轨道领域和资源绑定门禁，防止无对象提交也推进教程。
        m_walkthroughNoteDragged |=
            UI::Interaction::mouseDragging(ImGuiMouseButton_Left, 1.0F);
        m_walkthroughNoteBrushObserved |=
            snapshot.brush.isActive && !snapshot.brush.createsAudioSample &&
            snapshot.currentTool == Logic::EditTool::Draw;
        m_walkthroughNoteModifierUsed |=
            !UI::Interaction::lessonBrushModifiersMatch(requiresShift);
        // 长条练习全程限定在选定轨道内，横移后返回也不能误当纯 Hold 成功。
        // 使用轨道边界而非 Note 纹理宽度，允许轨道内部的自然指针抖动。
        if ( placingHold ) {
            const float laneLeft =
                canvasScreenPosition.x + projection.player.leftX +
                laneWidth * static_cast<float>(target.sourceTrack);
            m_walkthroughNoteStartedAtSource &=
                mouse.x >= laneLeft && mouse.x < laneLeft + laneWidth;
        }
    }
    if ( UI::Interaction::mouseReleased(ImGuiMouseButton_Left) &&
         m_walkthroughNoteAttemptActive ) {
        // 松开位置只证明鼠标到达目标，不能替代逻辑线程已经生成的物件类型。
        // Flick 必须零时长、非零且方向正确的轨差，Hold 必须正时长。
        // Flick 的空子段约束拒绝已经升级为折线、又拖回原拍位的手势。
        // 时间容差仅吸收浮点表示误差，不允许从目标拍位漂到附近其他拍线。
        // 错误修饰键由前面的整段手势锁存判定，不能在释放时补按来绕过。
        // 不额外写入最终物件，验收后的同帧 EndBrush 仍由原有逻辑负责。
        const bool brushMatches =
            placingFlick
                ? (snapshot.brush.type == ::MMM::NoteType::FLICK &&
                   snapshot.brush.track == target.sourceTrack &&
                   snapshot.brush.dtrack ==
                       target.destinationTrack - target.sourceTrack &&
                   snapshot.brush.dtrack != 0 &&
                   std::abs(snapshot.brush.time - target.sourceTime) < 1e-6 &&
                   std::abs(snapshot.brush.duration) < 1e-6 &&
                   snapshot.brush.polylineSegments.empty())
                : (!placingHold ||
                   (snapshot.brush.type == ::MMM::NoteType::HOLD &&
                    snapshot.brush.track == target.sourceTrack &&
                    std::abs(snapshot.brush.time - target.sourceTime) < 1e-6 &&
                    std::abs(snapshot.brush.time + snapshot.brush.duration -
                             target.destinationTime) < 1e-6 &&
                    snapshot.brush.duration > 0.0));
        const bool success =
            m_walkthroughNoteStartedAtSource && m_walkthroughNoteDragged &&
            m_walkthroughNoteBrushObserved && !m_walkthroughNoteModifierUsed &&
            brushMatches && snapshot.currentTool == Logic::EditTool::Draw &&
            walkthroughPointInRect(
                mouse, destinationRect[0], destinationRect[1]);
        if ( success ) {
            // 这里只完成教学目标；同帧后续 Interaction 仍发送普通 EndBrush，
            // 由 DrawTool 创建最终 Note 并生成正常可撤销历史。
            if ( placingNote ) {
                // EndBrush 使用最后一次逻辑更新的实际时间与轨道，后续长条
                // 必须围绕这颗单键而不是释放指针的近似位置生成。
                m_walkthroughPlacedNote                  = target;
                m_walkthroughPlacedNote->destinationTime = snapshot.brush.time;
                m_walkthroughPlacedNote->destinationTrack =
                    snapshot.brush.track;
            }
            if ( placingFlick ) m_walkthroughPlacedFlick = target;
            // 成功目标与同帧 EndBrush 的受验收画笔一致，保存供下一步避让。
            if ( placingHold ) m_walkthroughPlacedHold = target;
            m_walkthroughPracticeTokens[placingNote   ? 0U
                                        : placingHold ? 1U
                                                      : 2U] =
                spotlight.stepToken();
            // 回调只保存命令值，不借用画布寿命；切换标签后仍路由到原画布。
            // 登记先于完成，保证下一帧衔接或立即返回都能找到这一笔的身份。
            spotlight.registerRollback(
                targetId,
                [command =
                     Logic::CmdUndo{ .walkthroughToken = spotlight.stepToken(),
                                     .cameraId         = cameraId }] {
                    UI::Interaction::dispatchCommand(
                        Event::LogicCommandEvent(command));
                });
            // 回退后的重新绘制是新手势，可以完成步骤，不受回看防跳步限制。
            spotlight.completeTarget(targetId, true);
        } else if ( interaction ) {
            // Interaction 随后发布 cancel=true 的结束命令，原子丢弃失败预览。
            // 请求必须在本帧 Interaction::update 之前设置，释放分支消费后立即
            // 复位；因此它不可能泄漏到用户下一次正常画笔手势。
            interaction->cancelBrushOnNextRelease();
        }
        m_walkthroughNoteAttemptActive   = false;
        m_walkthroughNoteStartedAtSource = false;
        m_walkthroughNoteDragged         = false;
        m_walkthroughNoteBrushObserved   = false;
        m_walkthroughNoteModifierUsed    = false;
    }
}

/// @brief 更新画布 ImGui 窗口和交互状态。
/// @param sourceManager UI 管理器观察指针，用于欢迎页和协作房间访问。
/// @details 每帧依次处理关闭请求、会话标签状态、协作生命周期、
/// 稳定停靠与聚焦、可见性、离屏表面提交、活动画布交互及保存确认。
/// 多谱面后台标签只保留拖放、悬浮和瞬态 UI 收尾，
/// 不得发送完整编辑工具命令；滚轮位于后台内容区时会先切换活动会话。
/// 关闭最后一个真实会话会将其重置为 Logo 占位页，
/// 从而保留编辑器中心窗口并允许欢迎页继续取得焦点。
/// @warning 热路径：主渲染线程每帧执行；背景纹理同步必须保持在路径变化分支内，
/// 后台画布只同步悬停指针；滚轮发生时切换一次 Session 焦点，再交由活动画布
/// 处理完整滚轮语义。
/// @details 主画布整个调用栈共享输入表面，嵌套相机布局作用域退出后自动恢复。
/// 本作用域只决定操作解释，不改变平台事件投递、离屏纹理或逻辑命令目标。
/// 多画布各自保留当前投影与控制器，应用级方案选择不合并它们的手势状态。
/// 输入方案只在 UI 线程生效，快照准备和 Vulkan 命令录制仍不读取可变方案。
/// 原始窗口与对比窗口都向同一谱面会话提交工具命令。相机 ID 留在命令
/// 中，使逻辑层按实际视口的滚动映射解释像素，而非按当前主标签换算。
/// 只有原始窗口应处理脏谱面的保存确认和最后一张谱面的占位恢复。
/// @warning 每帧读取 UI 和快照状态；窗口可见性、相机配置仅在变化边沿同步。
void Basic2DCanvas::update(UI::UIManager* sourceManager)
{
    // UI 分流仍归类为主画布，快捷键和音频操作兼容旧的会话绑定。
    // 具体坐标由视口 ID 选择，不能另建谱面或复制编辑历史。
    const UI::Interaction::SurfaceScope interactionScope(
        UI::Interaction::Surface::MainCanvas);
    auto&      engine     = Logic::EditorEngine::instance();
    const bool comparison = m_comparisonIndex != 0;
    const bool chinese =
        Config::AppConfig::instance().getEditorSettings().language == "zh_cn";
    const auto owner = Common::canvasSessionCameraId(m_cameraId);
    auto*      tabs =
        sourceManager->getView<UI::CanvasTabManager>("CanvasTabManager");
    // 原始标签和对比标签都查询谱面的同一所有者。只有分组已存在时，
    // 双窗口发生抢焦点的可能才成立；旧工作区继续保留原有焦点语义。
    // 这里不查询任何会话可变配置，标签关系由 UI 线程的轻量索引提供。
    const bool hasComparison = tabs && tabs->hasComparison(owner);
    // 布局状态只在进入/退出边沿创建和释放；退出恢复保存的实际相机投影。
    // 全局工具退出时所有画布都会释放各自的辅助编辑状态。
    // 保持原始相机配置，真正的最终视角由随后的录制阶段应用。
    const bool layoutEditing =
        (comparison ? m_comparisonLayout->m_open
                    : engine.getCurrentTool() == Logic::EditTool::Layout) &&
        m_currentSnapshot && m_currentSnapshot->hasBeatmap;
    // 两种编辑器分别进入工具；共享会话的全局工具切换不会销毁对比页状态。
    // 布局的相机辅助控件跟随布局模式生灭，视觉值本身一直保留到关闭标签。
    if ( layoutEditing && !m_layoutEditor )
        // 状态对象只在工具进入边沿分配，不在连续拖动帧重复创建。
        m_layoutEditor = std::make_unique<CameraLayoutEditor>();
    if ( !layoutEditing && m_layoutEditor ) {
        m_layoutEditor.reset();
        // 仅工具切换的低频路径保存配置，拖动过程不会执行文件 IO。
        if ( !comparison ) Config::AppConfig::instance().save();
    }
    /// @brief 在调用方持有的一代会话快照中解析窗口的稳定归属。
    /// @return 借用快照中的条目，使用期间不得释放快照句柄。
    /// @warning 每帧使用；查找过程不重新获取快照或会话锁。
    const auto findSessionEntry =
        [&owner](const Logic::PublishedSessionUiSnapshot& snapshot)
        -> const Logic::SessionUiSnapshotEntry* {
        for ( const auto& entry : snapshot.entries ) {
            // 标签可被关闭和重排，索引只能在同一代元数据内解释。
            if ( entry.cameraId == owner ) return &entry;
        }
        return nullptr;
    };

    // 关闭请求先经过脏谱面确认。未保存内容存在时恢复窗口 open 状态，
    // 由后面的模态框决定保存、丢弃或取消，不能立即销毁会话。
    if ( !comparison && !m_isOpen ) {
        if ( !m_closeConfirmed && m_currentSnapshot &&
             m_currentSnapshot->isDirty ) {
            m_isOpen          = true;
            m_showSaveConfirm = true;
        } else if ( shouldKeepOpenForLastSessionReset() ) {
            // 最后一个真实会话不从 Dock 中移除，而是原位变成 Logo
            // 占位页；这维持启动布局并为欢迎页保留编辑器标签顺序。
            const auto closingSnapshot = engine.getSessionUiSnapshot();
            if ( const auto* closingEntry =
                     findSessionEntry(*closingSnapshot) ) {
                engine.resetSessionToLogoPlaceholder(
                    closingEntry->index, TR("canvas.welcome").data());
            }
            m_isOpen         = true;
            m_closeConfirmed = false;
        }
    }

    // 普通帧只获取一次快照；索引与 Logo 标志都从同一条目读取。
    // 关闭转占位会同步发布新元数据，所以渲染句柄在该分支完成后再获取。
    const auto  frameSession      = engine.getSessionUiSnapshot();
    const auto* frameEntry        = findSessionEntry(*frameSession);
    const auto  myIndex           = frameEntry ? frameEntry->index : -1;
    const bool  isLogoPlaceholder = frameEntry && frameEntry->isLogoPlaceholder;
    // Logo 占位页没有可关闭谱面的语义，隐藏标题栏关闭控件。
    const bool showClose = frameEntry && !isLogoPlaceholder;

    auto* collaborationRoom =
        sourceManager ? sourceManager->getCollaborationRoom() : nullptr;
    // Connecting、Hosting、Connected 等非 Idle 状态都属于同一次房间
    // 生命周期，避免短暂离线时把协作标签错误转换为普通本地谱面。
    const bool roomLifecycleActive =
        collaborationRoom &&
        collaborationRoom->state() !=
            Network::Collaboration::CollaborationRoomState::Idle;
    m_isCollaborationCanvas = resolveCollaborationCanvasState(
        m_isCollaborationCanvas,
        isLogoPlaceholder,
        m_wasLogoPlaceholder,
        roomLifecycleActive,
        m_wasCollaborationRoomLifecycleActive,
        myIndex == engine.getActiveSessionIndex());
    // 保存上一帧占位与房间状态，使纯状态 helper 能识别新建协作会话、
    // 断线以及占位页被真实项目替换的边界。
    m_wasLogoPlaceholder                  = isLogoPlaceholder;
    m_wasCollaborationRoomLifecycleActive = roomLifecycleActive;

    std::string_view collaborationStatusLabel;
    if ( m_isCollaborationCanvas ) {
        // Hosting 与 Connected 才显示在线；连接中断但会话仍保留时
        // 显示离线标签，而不是移除协作身份提示。
        const auto state =
            collaborationRoom
                ? collaborationRoom->state()
                : Network::Collaboration::CollaborationRoomState::Idle;
        const bool online =
            state == Network::Collaboration::CollaborationRoomState::Hosting ||
            state == Network::Collaboration::CollaborationRoomState::Connected;
        collaborationStatusLabel = TR(online ? "canvas.collaboration.online"
                                             : "canvas.collaboration.offline")
                                       .data();
    }

    // 会话结构重置先于新渲染快照发布，占位身份必须立即压过旧谱名。
    // 不等待逻辑线程生成下一份画面，也不能让旧 dirty 标志留在标签上。
    const bool titleHasBeatmap = !isLogoPlaceholder && m_currentSnapshot &&
                                 m_currentSnapshot->hasBeatmap;
    std::string title = makeCanvasTabTitle(
        TR("canvas.editor").data(),
        titleHasBeatmap,
        m_currentSnapshot ? m_currentSnapshot->beatmapName : std::string_view{},
        m_currentSnapshot && m_currentSnapshot->isDirty,
        collaborationStatusLabel);
    // 本地化短语兼容升级前的资源包，窗口内部身份始终取稳定相机 ID。
    // 同一个谱面可以同时拥有普通、线性和透视视图，保留不同窗口标题。
    if ( comparison ) {
        // 编号放在前面，即使窄停靠节点裁去谱名后半段仍可区分窗口。
        // ImGui 的稳定后缀仍由相机 ID 提供，不以可译文本查找工作区。
        title = fmt::format(
            "{} · {}",
            fmt::format(
                fmt::runtime(MMM::Translation::getActiveTranslator()
                                 .translate(MMM::Hash::hashString(
                                                "canvas.comparison.title"),
                                            chinese ? "对比 {}" : "Compare {}")
                                 .view()),
                m_comparisonIndex),
            title);
    }
    // 标题 helper 统一组合编辑器名、谱名、脏标志与协作状态；
    // 无快照或 Logo 占位页时不会泄漏上一谱面的可见标题。

    // 仅显式请求回到中心时设置 dockId；正常帧让 imgui.ini 保留用户
    // 调整后的停靠位置，避免每帧强制拖回默认中心。
    ImGuiID dockId =
        m_shouldDockToCenter ? UI::MainDockSpaceUI::getCenterDockId() : 0;
    std::string windowName = fmt::format("{}###{}", title, m_canvasName);
    // ### 左侧只负责展示，右侧稳定 ID 负责 Dock 与窗口状态；
    // 谱名变化、保存脏标志变化都不会创建新的 ImGui 窗口。
    const auto* welcome = sourceManager->getView<UI::WelcomeView>("Welcome");
    const bool  keepWelcomeFocus =
        isLogoPlaceholder && welcome && welcome->isOpen();
    if ( m_shouldFocusNextFrame ) {
        // 欢迎页打开时占位编辑器不能抢走启动焦点；其它显式聚焦请求
        // 在 Begin 之前提交给 ImGui，确保停靠标签被切到前台。
        if ( !keepWelcomeFocus ) {
            ImGui::SetNextWindowFocus();
        }
        m_shouldFocusNextFrame = false;
    }
    // 对比是工作区中的临时观察窗口，重启后不会凭旧 ini 再建一份会话。
    // 仍允许 ImGui 在本次运行期间保存当前窗口所在的停靠节点内存状态。
    const auto windowFlags = comparison ? ImGuiWindowFlags_NoSavedSettings
                             : keepWelcomeFocus
                                 ? ImGuiWindowFlags_NoFocusOnAppearing
                                 : ImGuiWindowFlags_None;
    // ImGui 将 Begin 时的文字样式存入停靠标签。内容区仍使用皮肤原色。
    // 同一谱面的颜色是对比标签的分组标识；不把局部颜色传给相邻停靠窗。
    // 只有窗口 Begin 读取分组颜色，进入内容后恢复皮肤前景色。
    if ( hasComparison )
        ImGui::PushStyleColor(ImGuiCol_Text, comparisonTabTextColor(owner));
    UI::LayoutContext lctx(*this,
                           windowName,
                           true,
                           windowFlags,
                           showClose ? &m_isOpen : nullptr,
                           dockId,
                           ImGuiCond_Always);
    if ( hasComparison ) ImGui::PopStyleColor();
    if ( tabs && titleHasBeatmap &&
         sourceManager->workspacePresentation().usesDesktopLayout() ) {
        // 使用原生 TabBar 已裁剪的悬停 ID，不把相邻标签或画布空白视为入口。
        // 在内容可见性判断之前绘制，以便后台谱面的标签也能打开自己的菜单。
        // 菜单随该窗口的 ID 栈建立，选择时把谱面所有者交给下一帧的窗口管理器。
        const auto* window = ImGui::GetCurrentWindow();
        if ( window->TabId && GImGui->HoveredId == window->TabId &&
             ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
             !ImGui::IsPopupOpen(
                 nullptr,
                 ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) )
            UI::FeedbackOpenPopup("##BeatmapTabMenu");
        // 菜单选项必须交回标签管理器，真正的新窗口只能在下一轮创建。
        // 因而不会在遍历可见窗口时修改视图容器或重新建立 GPU 资源。
        if ( ImGui::BeginPopup("##BeatmapTabMenu") ) {
            if ( UI::FeedbackMenuItem(
                     MMM::Translation::getActiveTranslator()
                         .translate(
                             MMM::Hash::hashString("canvas.comparison.open"),
                             chinese ? "新建对比视图" : "New comparison view")
                         .data()) )
                tabs->requestComparisonCanvas(owner);
            ImGui::EndPopup();
        }
    }
    if ( !comparison ) {
        reportBeatmapTabWalkthroughTarget(
            sourceManager, ImGui::GetCurrentWindow(), !isLogoPlaceholder);
    }
    // 标签目标先于内容可见性计算提交，使后台谱面也能提供可点击入口。
    // 内容区域目标则只在标签真正可见并拥有有效 RenderContext 时上报。
    // ImGuiCond_Always 只应用显式非零 dockId；普通帧传入零时保留
    // imgui.ini 中的用户布局，不覆盖其手动拖动结果。
    m_lastDockId = ImGui::IsWindowDocked() ? ImGui::GetWindowDockID() : 0;
    if ( m_shouldDockToCenter && ImGui::IsWindowDocked() ) {
        // ImGui 已确认本帧进入停靠节点后再消费请求；若窗口仍浮动，
        // 标志保留到后续帧继续尝试。
        m_shouldDockToCenter = false;
    }

    m_isCanvasVisible = isCurrentCanvasWindowVisible();
    // 停靠标签隐藏时不能保留此前焦点，下次真正显示才能检测到新的边沿。
    if ( !m_isCanvasVisible ) m_hadSessionFocus = false;
    // 可见性同步到会话调度器，使逻辑线程只准备当前可见 Canvas 的
    // 完整渲染数据，同时后台标签仍保留自身对象与轻量状态。
    if ( !comparison ) {
        // 原始标签在后台时，仍需给其它 Dock 节点的可见对比生产快照。
        // 只原始窗口发布聚合后的可见性，防止隐藏的对比覆盖其状态。
        engine.setSessionCanvasVisible(
            m_cameraId,
            m_isCanvasVisible || (hasComparison && tabs->hasVisibleComparison(
                                                       *sourceManager, owner)));
    }

    // 关闭属于对比窗口自身，既不发出保存确认，也不重置原始谱面。
    // 原始会话关闭时由标签管理器统一回收所属的全部对比。
    // 已关标签不得再注册逻辑相机，即使停靠系统本帧仍留有窗口标识。
    // 新视口用不同序号创建，迟到的按钮与 Resize 事件不会命中后来者。
    if ( comparison && !m_isOpen ) return;

    if ( m_isCanvasVisible ) {
        // 只有真实可见标签创建 RenderContext；其 RAII 生命周期负责
        // 检查目标尺寸并在离开作用域前完成离屏表面布局。
        const float dpiScale =
            Config::AppConfig::instance().getWindowContentScale();
        const bool mobile =
            !sourceManager->workspacePresentation().usesDesktopLayout();
        // 只在横向为本地工具留白，画布高度直接使用与主窗口相同的内容区。
        // 小屏上的操作区按触控密度分配，空间不足时优先保留画布交互宽度。
        // 这也是独立纹理和拾取使用的净宽，不能把按钮区面积算进轨道宽。
        const float railWidth =
            comparison ? std::floor((mobile ? 52.0F : 36.0F) * dpiScale) : 0.0F;
        RenderContext rctx(this,
                           m_canvasName.c_str(),
                           m_targetWidth,
                           m_targetHeight,
                           nullptr,
                           railWidth,
                           48.0F * dpiScale);

        // 焦点边沿发布切换意图；稳定焦点帧无需访问跨线程邮箱。
        const bool hasFocus =
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        if ( hasFocus && !m_hadSessionFocus && myIndex != -1 ) {
            engine.requestActiveCanvas(owner);
        }
        m_hadSessionFocus = hasFocus;

        if ( m_currentSnapshot ) {
            // 背景资源只在路径或媒体类型变化时同步；纹理加载与视频
            // 打开包含文件系统操作，绝不能无条件进入每帧路径。
            const BackgroundPresentation::UploadContext upload{
                m_physicalDevice, m_logicalDevice, m_cmdPool, m_queue
            };
            if ( !m_background->matches(*m_currentSnapshot) ) {
                m_background->updateBackgroundTexture(*m_currentSnapshot,
                                                      upload);
            }
            if ( m_currentSnapshot->backgroundIsVideo ) {
                // 视频帧更新只在快照确认当前背景为视频时执行，静态图
                // 不轮询播放器，也不会意外保留旧视频的时间推进。
                m_background->updateBackgroundVideoFrame(*m_currentSnapshot,
                                                         upload);
            }
        }

        // 先提交离屏纹理，后续交互控制器创建的 ImGui 命中区域才会
        // 位于画面之上；同时保存屏幕坐标供协作覆盖层对齐。
        const ImVec2 canvasScreenPosition = ImGui::GetCursorScreenPos();
        const ImVec2 canvasSize           = rctx.getRenderSize();
        rctx.renderSurface();
        // 纹理展示区域定义真实输入边界，窗口标题和其它停靠内容不属于该区域。
        // 观察矩阵处理逻辑像素；不能把 framebuffer 的 DPI 尺寸带入鼠标映射。
        // 动态插值另行传递，因为它只移动谱面顶点，没有更新原始命中框。
        // 输入映射与待录制的轨道投影共用矩阵；背景仍使用自己的屏幕投影。
        // 每帧只构造一次平面逆矩阵，后续拾取和拖动都复用固定大小缓存。
        auto& cameraVisual = canvasVisualConfig();
        // 相机拖动和精确输入共用变更检测，逻辑厚度补偿必须与 UI 投影同源。
        // 只发布固定大小观察参数，不能在交互中等待会话更新或广播完整配置。
        const bool previousPoseEnabled = cameraVisual.canvasCameraPoseEnabled;
        // 固定大小参数用于识别实际编辑，无变化帧不构造预设 JSON 或排队写盘。
        const auto previousPosition  = cameraVisual.canvasCameraPosition;
        const auto previousRotation  = cameraVisual.canvasCameraRotation;
        const auto previousLength    = cameraVisual.canvasCameraLength;
        const auto previousMotion    = cameraVisual.canvasMotionCompensation;
        const auto previousThickness = cameraVisual.canvasThicknessCompensation;
        const bool hasCameraScene =
            m_currentSnapshot && m_currentSnapshot->hasBeatmap;
        // 模式切换先于本帧投影；相机预览借用同一离屏纹理，不创建第二套 GPU
        // 资源。
        const bool layoutInputConsumed =
            m_layoutEditor &&
            m_layoutEditor->update(
                m_cameraId,
                canvasScreenPosition,
                canvasSize,
                (ImTextureID)(VkDescriptorSet)getDescriptorSet(),
                cameraVisual);
        if ( previousPoseEnabled != cameraVisual.canvasCameraPoseEnabled ||
             previousPosition != cameraVisual.canvasCameraPosition ||
             previousRotation != cameraVisual.canvasCameraRotation ||
             previousLength != cameraVisual.canvasCameraLength ||
             previousMotion != cameraVisual.canvasMotionCompensation ||
             previousThickness != cameraVisual.canvasThicknessCompensation ) {
            // 摄像机手势与数值输入共用即时方案捕获，磁盘写入不会等待在 UI。
            if ( comparison ) {
                m_comparisonLayout->m_dirty = true;
            } else {
                Config::AppConfig::instance().saveLayoutChanges();
                // 姿态也影响每个音符的补偿倍率，不能仅在长度或强度变化时同步。
                // 通过配置修订让下一逻辑轮次采用当前视角，不取得会话长锁。
                engine.updateCanvasCameraConfig(cameraVisual);
            }
        }
        // 编辑布局元素时用平面投影解释句柄；进入相机工具则由其接管输入。
        // 离开工具后恢复配置指定的投影，透视拾取必须和渲染矩阵同步。
        const bool cameraViewEnabled =
            hasCameraScene && !layoutEditing &&
            (cameraVisual.canvasCameraPoseEnabled ||
             planarObservationEnabled(
                 cameraVisual.debugCanvasCameraAngleDegrees,
                 cameraVisual.debugCanvasCameraYawDegrees,
                 cameraVisual.debugCanvasCameraDistance));
        // 元素模式保持正视输入；相机模式独占输入，不把操纵轴误当谱面物件。
        m_interaction->setInputProjection(
            makePlanarObservationInputProjection(getCanvasProjectionMatrix(),
                                                 canvasSize.x,
                                                 canvasSize.y,
                                                 cameraViewEnabled),
            m_lastAppliedYOffset);
        if ( !comparison && m_currentSnapshot && !cameraViewEnabled )
            // 教学屏幕提示未投影，仅在二维视图沿用旧的目标定位。
            reportCanvasWalkthroughTargets(sourceManager,
                                           *m_currentSnapshot,
                                           canvasScreenPosition,
                                           canvasSize);

        // 3D 对比的透视不影响主窗口的教学提示，注册目标仍使用原始视图。
        // 主画布和对比同时停靠可见时，只有指针选定的视口解释当次编辑动作。
        // 内容区滚轮会请求活动会话切换，并可在切换提交前更新目标位置。
        const bool focused =
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        const bool isActiveCanvas =
            engine.getActiveCameraId() == owner && (!hasComparison || focused);
        // 同一会话的多个窗口不能同时提交编辑。首次在另一内容区按下或滚动
        // 时切换到该窗口，工具继续使用收到输入的视口坐标。
        // 只允许在纹理区域触发编辑焦点切换，避免复选框点击落入绘制工具。
        // 三维窗口随后再通过自己的输入逆矩阵求轨道平面坐标。
        const auto mouse = ImGui::GetIO().MousePos;
        const bool pointerOnSurface =
            isMouseHoveringCurrentWindowContent() &&
            mouse.x >= canvasScreenPosition.x &&
            mouse.y >= canvasScreenPosition.y &&
            mouse.x < canvasScreenPosition.x + canvasSize.x &&
            mouse.y < canvasScreenPosition.y + canvasSize.y;
        // 已聚焦的谱面是采样的唯一来源，不按打开窗口的数量计时。
        // 布局工具拥有指针时，它修改的是画面配置而非当前谱面。
        // 采样关闭时不用查询原生窗口，避免给普通会话增加平台调用。
        if ( focused && isActiveCanvas && !layoutEditing &&
             !layoutInputConsumed && !isLogoPlaceholder && m_currentSnapshot &&
             sourceManager->isEditorActivityTracking() ) {
            // ImGui 窗口焦点可能在应用后台仍被保留，有平台窗口时复核原生焦点。
            auto*      viewport = ImGui::GetWindowViewport();
            const auto nativeFocus =
                ImGui::GetPlatformIO().Platform_GetWindowFocus;
            if ( !ImGui::GetIO().AppFocusLost &&
                 (!viewport || !nativeFocus ||
                  !viewport->PlatformWindowCreated || nativeFocus(viewport)) ) {
                // 被动播放不生成输入心跳。键盘提交的物件编辑由逻辑快照修订补充。
                const bool input =
                    !m_currentSnapshot->isPlaying && pointerOnSurface &&
                    (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                     ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
                     isWheelOverCurrentWindowContent());
                // 上报身份只供本机识别切谱，从不进入网络协议。
                // 使用本帧已有的不可变快照，不读取可变会话或争用逻辑锁。
                // 焦点丢失过后需要新基线，旧修订不作为首次活动。
                sourceManager->observeEditorActivity(
                    m_currentSnapshot->beatmapInstanceId,
                    m_currentSnapshot->composeNoteRevision,
                    input);
            }
        }
        if ( !isActiveCanvas && myIndex != -1 && pointerOnSurface &&
             (isWheelOverCurrentWindowContent() ||
              (hasComparison &&
               (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
                ImGui::IsMouseClicked(ImGuiMouseButton_Middle)))) ) {
            ImGui::SetWindowFocus();
            engine.requestActiveCanvas(owner);
            m_shouldFocusNextFrame = true;
            // 音频尚未就绪时也保留首次滚轮；只发送定向导航，不启动编辑手势。
            // 此处分支只匹配未活动窗口；当前活动窗口的滚轮仍由正常交互路径消费。
            // 修饰键优先于普通导航，并与布局手势共享同一消费边界。
            const float wheel = UI::Interaction::mouseWheel();
            if ( !layoutInputConsumed && std::abs(wheel) > 0.01F &&
                 !m_interaction->handleModifierWheel(m_currentSnapshot,
                                                     false) ) {
                UI::Interaction::dispatchCommand(Event::LogicCommandEvent(
                    Logic::CmdScroll{ m_cameraId,
                                      -wheel,
                                      UI::Interaction::acceleratedScroll() }));
            }
        }

        if ( layoutInputConsumed ) {
            // 编辑面板及三维手势完全独占输入，预览不发送物件、时间或联机命令。
            m_interaction->updateTransientUi();
        } else if ( isActiveCanvas ) {
            // 活动画布先发布并绘制协作视野，再运行编辑交互；后者可在
            // 同一 ImGui 层建立命中区域，而覆盖层始终使用本帧快照。
            // 相机只改变投影，不能中断视野发布、跟随和远端覆盖层更新。
            updateCollaborationViewports(
                sourceManager, canvasScreenPosition, canvasSize);
            bool lessonButtonHovered = false;
            if ( !comparison && m_currentSnapshot && !cameraViewEnabled ) {
                // 教学命中装饰同样依赖二维像素，透视模式跳过装饰而保留普通编辑。
                // 教程先判定本帧释放是否合法，以便交互控制器随后选择提交或
                // 取消 CmdEndBrush；目标装饰不创建 ImGui Item，不拦截画布输入。
                if ( sourceManager ) {
                    m_walkthrough->updateComposeWalkthrough(
                        sourceManager->walkthroughSpotlight(),
                        m_interaction.get(),
                        m_cameraId,
                        m_preparedSnapshot.appliedYOffset,
                        *m_currentSnapshot,
                        canvasScreenPosition,
                        canvasSize);
                }
                lessonButtonHovered =
                    updateComposeLessonHints(sourceManager,
                                             *m_currentSnapshot,
                                             canvasScreenPosition,
                                             canvasSize);
            }
            if ( lessonButtonHovered ) {
                // 红框旁的按钮已消费鼠标，不能让同帧画笔再次放置物件。
                m_interaction->updateHoverState(m_logicalWidth,
                                                m_logicalHeight);
                m_interaction->updateTransientUi();
            } else {
                m_interaction->update(sourceManager,
                                      m_currentSnapshot,
                                      m_logicalWidth,
                                      m_logicalHeight);
            }
        } else {
            // 后台画布仍接受文件拖入，并清理悬浮/瞬态 UI，保证鼠标
            // 离开旧标签后不会残留高亮；编辑工具命令则完全跳过。
            m_interaction->handleDrops(sourceManager);
            m_interaction->updateReadOnlyHover(
                m_currentSnapshot, m_logicalWidth, m_logicalHeight);
            m_interaction->updateTransientUi();
        }
        // 整个竖栏处在画布几何边界外，按钮按下不会开始画笔或框选。
        // 浮层锚点使用这帧的实际宽高，停靠尺寸变化时不使用旧坐标。
        const float reserved = rctx.getReservedRightWidth();
        if ( comparison && reserved > 4.0F * dpiScale ) {
            drawComparisonToolbar(*sourceManager,
                                  { canvasScreenPosition.x + canvasSize.x,
                                    canvasScreenPosition.y },
                                  { reserved, canvasSize.y });
        }
    }

    // 窗口切换或选项变更才跨线程同步。隐藏标签仍保留选项和摄像机，
    // 逻辑侧据 visible 跳过不可见的快照准备，避免后台标签消耗 GPU。
    // 隐藏态是逻辑生成快照的门闩。大小、配置和显隐的首次发布要建立同一个相机。
    // 已登记的相机随后由 Resize 协议处理几何；改变工具设置不重置横向位置。
    const bool visibilityChanged =
        m_comparisonSettings.visible != m_isCanvasVisible;
    m_comparisonSettings.visible = m_isCanvasVisible;
    // 从未显示的标签先不注册零尺寸相机，避免空快照进入纹理和拾取流程。
    // 已经登记的窗口改变显隐时仍发最终状态，让逻辑停止或恢复对应输出。
    if ( comparison && (m_isCanvasVisible || m_comparisonSettingsPublished) ) {
        auto&     layout   = *m_comparisonLayout;
        const int keyCount = layoutKeyCount();
        // 模式边沿也需要替换快照，即使用户只从相机页切回元素页。
        // 正交编辑只改变当前几何投影，快照不能覆盖对比页保存的自由姿态。
        const bool planarLayoutMode =
            layoutEditing && !m_layoutEditor->cameraMode();
        const bool layoutChanged =
            layout.m_dirty || layout.m_publishedKeyCount != keyCount ||
            layout.m_publishedPlanarLayoutMode != planarLayoutMode;
        // 工具动作只在发生修改时发布，普通帧不复制配置或跨线程持有可变引用。
        if ( layoutChanged ) {
            // UI
            // 先复制并展开当前键数，再转交只读所有权，后台不借用编辑中的容器。
            // 颜色、命中尺度和轨道间距一起生效，避免快照中混入旧的局部字段。
            // 比较标记在命令入队后由会话消费，不需要 UI 等待逻辑线程。
            auto visual =
                std::make_shared<Config::VisualConfig>(layout.m_config.visual);
            visual->applyKeyCountLayout(keyCount);
            visual->enableLinearScrollMapping =
                m_comparisonSettings.linearMapping;
            // 元素编辑以二维比例操作。临时取消投影补偿，保留原相机预设供退出时恢复。
            if ( planarLayoutMode ) {
                visual->canvasCameraPoseEnabled       = false;
                visual->debugCanvasCameraAngleDegrees = 0.0F;
                visual->debugCanvasCameraYawDegrees   = 0.0F;
                visual->debugCanvasCameraDistance     = 1.0F;
            }
            m_comparisonSettings.visual = std::move(visual);
            m_comparisonSettings.disableVerticalObjectDrag =
                layout.m_config.settings.disableVerticalObjectDrag;
            layout.m_publishedKeyCount         = keyCount;
            layout.m_publishedPlanarLayoutMode = planarLayoutMode;
            layout.m_dirty                     = false;
        }
        if ( !m_comparisonSettingsPublished || visibilityChanged ||
             layoutChanged ) {
            // 初次注册使用扣除竖栏后的逻辑尺寸。目标纹理尺寸已经包含
            // framebuffer 缩放，不能用来解释屏幕坐标。首次 Resize 可能
            // 在逻辑相机注册前消费；之后的尺寸变化由普通 Resize 事件承担。
            engine.pushCommand(Logic::CmdUpdateViewport{
                .cameraId   = m_cameraId,
                .width      = m_comparisonSettingsPublished
                                  ? 0.0F
                                  : static_cast<float>(m_logicalWidth),
                .height     = m_comparisonSettingsPublished
                                  ? 0.0F
                                  : static_cast<float>(m_logicalHeight),
                .comparison = m_comparisonSettings,
            });
            m_comparisonSettingsPublished = true;
        }
    }

    // 模态框放在画布可见分支之外：用户关闭标签后内容区可能已隐藏，
    // 但脏谱面的保存决策仍必须继续呈现并完成。
    if ( m_showSaveConfirm ) {
        ::MMM::UI::FeedbackOpenPopup("Save Confirmation###SaveConfirmModal");
    }

    float dpiScale = Config::AppConfig::instance().getWindowContentScale();
    ::MMM::UI::Utils::CenteredModalPopupScope modalScope(dpiScale);
    if ( modalScope.begin("Save Confirmation###SaveConfirmModal") ) {
        // 快照可能在关闭流程中失效，标题回退为 Unknown 仅影响提示，
        // 不改变会话索引或保存目标。
        std::string mapName =
            m_currentSnapshot ? m_currentSnapshot->beatmapName : "Unknown";
        ImGui::Text("%s", TR_FMT("ui.exit.confirm_msg_fmt", mapName).c_str());
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        // 三个按钮共享统一反馈包装与 DPI 尺寸；固定顺序对应保存、
        // 明确丢弃和返回编辑，避免关闭动作存在含糊默认分支。

        if ( ::MMM::UI::FeedbackButton(TR("ui.file.save").data(),
                                       ImVec2(120 * dpiScale, 0)) ) {
            // 保存命令面向活动会话，先将当前 Canvas 对应索引设为活动，
            // 防止多谱面下保存到此前聚焦的其它标签。
            // 用户确认是低频边沿，使用当前代际重新核对保存目标。
            const auto savingSnapshot = engine.getSessionUiSnapshot();
            if ( const auto* savingEntry = findSessionEntry(*savingSnapshot) ) {
                engine.setActiveSessionIndex(savingEntry->index);
            }
            // 发布保存后记录关闭已确认；具体磁盘写入由逻辑命令处理，
            // UI 不在模态框中同步等待文件系统完成。
            UI::Interaction::dispatchCommand(
                Event::LogicCommandEvent(Logic::CmdSaveBeatmap{}));
            m_closeConfirmed  = true;
            m_isOpen          = false;
            m_showSaveConfirm = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if ( ::MMM::UI::FeedbackButton(TR("ui.exit.dont_save").data(),
                                       ImVec2(120 * dpiScale, 0)) ) {
            // 丢弃分支不发布保存命令，但仍标记关闭确认，允许会话管理器
            // 在下一阶段真正移除或重置该标签。
            m_closeConfirmed  = true;
            m_isOpen          = false;
            m_showSaveConfirm = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if ( ::MMM::UI::FeedbackButton(TR("ui.help.cancel").data(),
                                       ImVec2(120 * dpiScale, 0)) ) {
            // 取消恢复窗口并设置一次性通知标志，调用者可据此撤销
            // 正在进行的标签关闭编排，而不会把取消误当作保存失败。
            m_isOpen          = true;
            m_showSaveConfirm = false;
            m_closeCancelled  = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

/// @brief 发布本地视野并在主画布上绘制远端参与者视野。
/// @param sourceManager UI 管理器观察指针，用于取得当前协作房间。
/// @param canvasScreenPosition 画布内容左上角屏幕坐标。
/// @param canvasSize 画布内容逻辑尺寸。
/// @details 本地视野包含播放/视觉时间、轨道区域对应的可见时间范围，
/// 以及相对于当前画布宽度的水平偏移比例。
/// 跟随远端参与者时，每个新 sequence 最多发布一次 Seek 和水平 Pan，
/// 防止同一远端状态在每帧重复应用。
///
/// 与本地时间范围相交的远端视野按设置绘制填充、矩形或轨道边缘；
/// 完全离屏的远端视野绘制在上/下边缘，并提供点击跳转命中区。
/// 所有覆盖层限制在当前画布矩形内，不写入离屏渲染快照。
/// @warning UI 热路径：活动协作画布每帧调用；参与者规模受房间上限约束，
/// 不得访问文件系统、等待网络或复制房间所有权。
void Basic2DCanvas::updateCollaborationViewports(
    UI::UIManager* sourceManager, const ImVec2& canvasScreenPosition,
    const ImVec2& canvasSize)
{
    // 缺少 UI、快照、谱面或有效尺寸时无法构造时间与轨道投影；
    // 直接返回且不发布不完整的本地视野。
    if ( !sourceManager || !m_currentSnapshot ||
         !m_currentSnapshot->hasBeatmap || canvasSize.x <= 1.0F ||
         canvasSize.y <= 1.0F ) {
        return;
    }
    auto* room = sourceManager->getCollaborationRoom();
    if ( !room || !room->isActive() || room->localPeerId() == 0 ) {
        // 只停止跟随功能接管的音频，不影响从未启用此功能的本地播放。
        if ( m_playbackFollowTracker.update(
                 0,
                 nullptr,
                 false,
                 0.0,
                 0.0,
                 false,
                 Network::Collaboration::playbackSteadySeconds()) )
            UI::Interaction::dispatchCommand(
                Event::LogicCommandEvent(Logic::CmdSetPlayState{ false }));
        // 房间结束后清空跟随去重状态，下一次进入房间即使 peerId
        // 恰好复用也会从 sequence 零开始重新同步。
        m_lastFollowedPeerId           = 0;
        m_lastFollowedViewportSequence = 0;
        return;
    }

    const auto& visual = canvasVisualConfig();
    // 渲染模式是本地显示偏好，不写入 ParticipantViewport；不同用户
    // 可独立选择填充、轮廓或轨道边缘而不影响网络协议。
    const auto viewportRenderMode = Config::AppConfig::instance()
                                        .getEditorSettings()
                                        .collaborationViewportRenderMode;
    const auto& layout =
        visual.trackLayoutForKeyCount(m_currentSnapshot->trackCount);
    // 使用当前轨道数对应布局，使动态扩轨后的协作范围立即跟随
    // 新轨道外包边界，而不是沿用固定主题默认矩形。

    // 轨道投影统一考虑 BGM、BMS、草稿轨与水平偏移；协作矩形只覆盖
    // 实际内容外包边界，不把左右辅助区或布局间隙误算为远端视野。
    const auto localLaneProjection = Logic::calculateCanvasLaneProjection(
        canvasSize.x,
        m_currentSnapshot->trackCount,
        m_currentSnapshot->bgmTrackCount,
        layout,
        m_currentSnapshot->canvasHorizontalOffsetX,
        true,
        m_currentSnapshot->bmsEditingEnabled,
        m_currentSnapshot->draftLanesEnabled,
        m_currentSnapshot->draftTrackCount,
        true);
    if ( !localLaneProjection.valid ) {
        return;
    }
    // 独立辅助区可以互换顺序或留出空隙，统一取所有区域外包边界。
    const auto contentBounds = localLaneProjection.contentBounds();
    // contentBounds 会合并普通轨、BGM 区和草稿轨，避免只取主轨道
    // 时远端视野在扩展编辑模式下显得过窄。

    // 快照时间已经位于统一视觉域，先复制全画布可见范围作为回退；
    // 合法轨道布局随后会把范围收窄到实际谱面轨道区域。
    Network::Collaboration::ParticipantViewport localViewport;
    localViewport.playbackTime = m_currentSnapshot->playbackTime;
    localViewport.playing      = m_currentSnapshot->isPlaying;
    localViewport.playbackRate = m_currentSnapshot->playbackSpeed;
    // 采用逻辑快照真正采样时刻，补偿 UI 与网络限频之间的处理时间。
    localViewport.sampledAt  = m_currentSnapshot->snapshotSysTime;
    localViewport.visualTime = m_currentSnapshot->currentTime;
    // playbackTime 用于点击/跟随跳转，visualTime 用于判断远端在当前
    // 视野上方或下方；两者不能因视觉偏移而混用。
    localViewport.visibleTimeStart = m_currentSnapshot->visibleTimeStart;
    localViewport.visibleTimeEnd   = m_currentSnapshot->visibleTimeEnd;
    // 使用实际相机裁剪后的源范围，不能用快照原正视窗口冒充三维可见时间。
    // 同步仍发布时间与偏移值，不把本地相机矩阵发送给其他参与者。
    // 接收端用自己的观察矩阵绘制同一范围，允许双方使用不同视角。
    // 视野跟随和播放跟随继续通过原有序列水位去重，不改变网络协议。
    const auto sceneProjection = getCanvasProjectionMatrix();
    if ( std::isfinite(layout.top) && std::isfinite(layout.bottom) &&
         layout.top < layout.bottom ) {
        // 轨道上下边界是归一化画布坐标，转换为局部 Y 后以判定线
        // 为锚点反投影到时间；辅助区和窗口空白不计入共享视野。
        const float judgmentLineY =
            canvasSize.y * visual.judgmentLinePositionForKeyCount(
                               std::max(m_currentSnapshot->trackCount, 1));
        float trackTopY = canvasSize.y * std::clamp(layout.top, 0.0F, 1.0F);
        float trackBottomY =
            canvasSize.y * std::clamp(layout.bottom, 0.0F, 1.0F);
        if ( m_isObservationCamera ) {
            // 视锥裁剪使用局部源 Y；播放偏移已由矩阵承担，不能再加一次。
            auto localProjection = sceneProjection;
            localProjection[3] -= localProjection[1] * m_yOffset;
            const auto visible = Common::Render::canvasPlaneVisibleBounds(
                localProjection,
                { contentBounds.leftX,
                  canvasSize.y * (layout.top - visual.canvasCameraExtension()),
                  contentBounds.rightX,
                  canvasSize.y * 1.5F });
            if ( visible ) {
                trackTopY    = visible->m_top;
                trackBottomY = visible->m_bottom;
            }
        }
        // 分别反投影两条物理边界，不假设当前 SV 为正或时间与 Y
        // 保持简单线性关系；helper 在无可靠解时返回空值。
        const auto trackBottomTime = unprojectCollaborationViewportTime(
            trackBottomY,
            m_currentSnapshot->currentTime,
            m_currentSnapshot->visibleTimeStart,
            m_currentSnapshot->visibleTimeEnd,
            judgmentLineY,
            canvasSize.y);
        const auto trackTopTime = unprojectCollaborationViewportTime(
            trackTopY,
            m_currentSnapshot->currentTime,
            m_currentSnapshot->visibleTimeStart,
            m_currentSnapshot->visibleTimeEnd,
            judgmentLineY,
            canvasSize.y);
        if ( trackBottomTime && trackTopTime ) {
            // 预览方向未来向上，因此底部对应起始时间、顶部对应结束时间。
            localViewport.visibleTimeStart = *trackBottomTime;
            localViewport.visibleTimeEnd   = *trackTopTime;
        }
    }
    // 水平偏移按画布宽度归一化，远端不同窗口尺寸可恢复相同相对
    // 视野；前置尺寸检查保证此处除数严格为正。
    localViewport.horizontalOffsetRatio =
        static_cast<double>(m_currentSnapshot->canvasHorizontalOffsetX) /
        static_cast<double>(canvasSize.x);
    room->publishLocalViewport(localViewport,
                               m_currentSnapshot->isSeekScrubbing);
    // Seek 拖动状态随视野一并发布，房间可合并高频预览更新并在
    // 最终提交时及时广播稳定位置，不阻塞本地画布响应。

    const auto followedPeerId = room->followedPeerId();
    if ( followedPeerId != m_lastFollowedPeerId ) {
        // 切换跟随对象后旧 sequence 不可用于新参与者去重。
        m_lastFollowedPeerId           = followedPeerId;
        m_lastFollowedViewportSequence = 0;
    }
    const auto& viewports = room->participantViewports();
    // participantViewports 是房间维护的最新值缓存；本函数只观察，
    // 不删除过期项，生命周期清理由网络会话统一负责。
    // 跳转同时对齐播放时间与横向轨道位置；纵向位置由 Seek 后的新
    // 快照重建，不能再叠加本地 Pan Y。
    const auto jumpToViewport =
        [this, &canvasSize](
            const Network::Collaboration::ParticipantViewport& viewport,
            bool                                               seek = true) {
            if ( seek )
                UI::Interaction::dispatchCommand(Event::LogicCommandEvent(
                    Logic::CmdSeek{ viewport.playbackTime }));
            const float desiredHorizontalOffset =
                static_cast<float>(viewport.horizontalOffsetRatio *
                                   static_cast<double>(canvasSize.x));
            const float horizontalDelta =
                desiredHorizontalOffset -
                m_currentSnapshot->canvasHorizontalOffsetX;
            // 极小差值不发布 Pan，抑制不同窗口宽度反复换算产生的
            // 亚像素抖动；非有限远端输入也不得进入逻辑命令。
            if ( std::isfinite(horizontalDelta) &&
                 std::abs(horizontalDelta) > 0.05F ) {
                UI::Interaction::dispatchCommand(
                    Event::LogicCommandEvent(Logic::CmdPanCanvas{
                        .cameraId       = m_cameraId,
                        .deltaX         = horizontalDelta,
                        .deltaY         = 0.0F,
                        .viewportWidth  = canvasSize.x,
                        .viewportHeight = canvasSize.y,
                        .renderScaleY   = m_currentSnapshot->renderScaleY,
                    }));
            }
        };
    if ( followedPeerId != 0 ) {
        const auto followed = viewports.find(followedPeerId);
        // sequence 只在远端发布新视野时增长；每个值最多应用一次，
        // 避免静止参与者使本地用户无法临时滚动查看其它位置。
        if ( followed != viewports.end() &&
             followed->second.sequence != m_lastFollowedViewportSequence ) {
            const auto& viewport = followed->second;
            // 跟随音频时由下方漂移判定负责 Seek，视角更新仅同步横向位置。
            jumpToViewport(viewport, !room->followPlaybackEnabled());
            m_lastFollowedViewportSequence = viewport.sequence;
        }
    }

    // 先消费所有播放状态边界，再使用最新视口校正持续播放的漂移。
    // 边界不能被缓存覆盖：同一轮收到播放、暂停、播放仍逐个发布逻辑命令。
    // 本地音频负责两次广播之间的连续播放，不能用收到视口包的频率驱动声音。
    // 当前快照属于逻辑线程，UI 只读取并发布命令，不能原地改写 isPlaying。
    // 远端时间是未加视觉偏移的谱面时间，不能把判定线位置传给音频 Seek。
    // 暂停时原样使用远端暂停位置，不额外加网络传播时间。
    // 取消跟随会产生一次暂停动作，此后不再干预本地手动播放。
    // 切换目标按对方当前状态重新对齐，不把旧目标序号用于新目标去重。
    // 两秒过期判定只停止本功能启动的播放，避免断流后音乐一直播放。
    // 倍率变更与 Seek 先于启动命令进入同一有序逻辑队列。
    // 收到多个边界时，每个动作都保留，不能使用 changed 布尔合并它们。
    // 边界队列有固定上限，不随远端持续播放时长增长。
    // 水平跟随仍使用普通视口缓存，不为每个音频边界额外发布 Pan。
    // 模态或 UI 短暂卡顿后，校准时钟可补偿采样至当前帧的时间差。
    // 网络不对称仍会留下误差，漂移阈值用于避免微小误差造成可闻重定位。
    // 不通过 sleep 或 wait_for 对齐两端，否则会阻塞用户本地交互。
    // 音频资源加载和播放失败继续由既有 PlaybackController 返回状态处理。
    // 同一帧可能连续收到不同倍率，比较已排队倍率而非始终比较旧逻辑快照。
    // 此局部值只描述本帧动作，不修改跨线程共享配置。
    // 下一帧仍以新快照为准，底层传输失败不会被永久当作成功。
    double     queuedPlaybackRate = m_currentSnapshot->playbackSpeed;
    const auto applyFollow =
        [&](const Network::Collaboration::ParticipantViewport* viewport) {
            const double now = Network::Collaboration::playbackSteadySeconds();
            const double target =
                viewport ? room->estimateFollowPlaybackTime(*viewport) : 0.0;
            const double localTime =
                m_currentSnapshot->playbackTime +
                (m_currentSnapshot->isPlaying
                     ? std::clamp(
                           now - m_currentSnapshot->snapshotSysTime, 0.0, 0.1) *
                           m_currentSnapshot->playbackSpeed
                     : 0.0);
            const auto action =
                m_playbackFollowTracker.update(followedPeerId,
                                               viewport,
                                               room->followPlaybackEnabled(),
                                               target,
                                               localTime,
                                               m_currentSnapshot->isPlaying,
                                               now);
            if ( !action ) return;
            // 暂停先冻结传输再定位；播放先对齐倍率和位置再启动，保持边界顺序。
            if ( !action->playing )
                UI::Interaction::dispatchCommand(
                    Event::LogicCommandEvent(Logic::CmdSetPlayState{ false }));
            if ( action->seek ) {
                if ( queuedPlaybackRate != action->rate ) {
                    UI::Interaction::dispatchCommand(Event::LogicCommandEvent(
                        Logic::CmdSetPlaybackSpeed{ action->rate }));
                    queuedPlaybackRate = action->rate;
                }
                UI::Interaction::dispatchCommand(
                    Event::LogicCommandEvent(Logic::CmdSeek{ action->time }));
            }
            if ( action->playing )
                UI::Interaction::dispatchCommand(
                    Event::LogicCommandEvent(Logic::CmdSetPlayState{ true }));
        };
    while ( const auto transition = room->popFollowPlaybackTransition() ) {
        applyFollow(&*transition);
    }
    const auto followedPlayback = viewports.find(followedPeerId);
    applyFollow(followedPlayback == viewports.end()
                    ? nullptr
                    : &followedPlayback->second);

    const auto& participants = room->participants();
    const auto  localId      = room->localPeerId();
    // 本地范围先规范为 minimum/maximum，兼容未来向上导致端点顺序
    // 与数值增减方向不一致的快照表示。
    const double localMinimum =
        std::min(localViewport.visibleTimeStart, localViewport.visibleTimeEnd);
    const double localMaximum =
        std::max(localViewport.visibleTimeStart, localViewport.visibleTimeEnd);
    if ( !std::isfinite(localMinimum) || !std::isfinite(localMaximum) ) {
        return;
    }

    const auto horizontalRange = projectCollaborationViewportHorizontalRange(
        contentBounds.leftX, contentBounds.rightX, canvasSize.x);
    if ( !horizontalRange ) {
        return;
    }

    /// @brief 判断远端视口是否需要绘制上方或下方离屏提示。
    /// @return 上方提示返回 true，下方提示返回 false，不需要提示则返回空值。
    /// @details 与本地范围相交的视野由矩形分支绘制；只有完全位于
    /// 当前范围之外且 visualTime 有效的参与者才返回方向。
    const auto classifyOffscreenIndicator =
        [&viewports, &participants, localId, localMinimum, localMaximum, this](
            Network::Collaboration::PeerId peerId) -> std::optional<bool> {
        if ( peerId == localId || !participants.contains(peerId) ) {
            return std::nullopt;
        }
        const auto viewportIt = viewports.find(peerId);
        if ( viewportIt == viewports.end() ) {
            return std::nullopt;
        }
        const auto& viewport = viewportIt->second;
        // 远端范围同样规范化后再做闭区间相交测试；刚好接触边界时
        // 仍按可见矩形处理，避免箭头与矩形在边界附近闪烁切换。
        const double remoteMinimum =
            std::min(viewport.visibleTimeStart, viewport.visibleTimeEnd);
        const double remoteMaximum =
            std::max(viewport.visibleTimeStart, viewport.visibleTimeEnd);
        if ( !std::isfinite(remoteMinimum) || !std::isfinite(remoteMaximum) ||
             !std::isfinite(viewport.visualTime) ||
             (remoteMaximum >= localMinimum &&
              remoteMinimum <= localMaximum) ) {
            return std::nullopt;
        }
        return viewport.visualTime > m_currentSnapshot->currentTime;
    };

    std::array<std::size_t, 2> indicatorCounts{};
    // 预先统计上下两个方向的离屏标记数量，后续布局 helper 才能
    // 在有限水平范围内均匀安排每个箭头槽位。
    for ( const auto& [peerId, viewport] : viewports ) {
        (void)viewport;
        const auto direction = classifyOffscreenIndicator(peerId);
        if ( direction ) {
            ++indicatorCounts[*direction ? 1U : 0U];
        }
    }

    ImDrawList*  drawList = ImGui::GetWindowDrawList();
    const ImVec2 canvasMaximum{
        canvasScreenPosition.x + canvasSize.x,
        canvasScreenPosition.y + canvasSize.y,
    };
    // 覆盖层使用屏幕坐标绘制，但裁剪到画布内容矩形，不能覆盖标签、
    // 相邻 Dock 窗口或底部状态栏。
    drawList->PushClipRect(canvasScreenPosition, canvasMaximum, true);

    for ( const auto& [peerId, viewport] : viewports ) {
        // 本地视野由当前画布本身表达，不重复绘制；远端视野只有在
        // 参与者元数据仍存在时才能取得稳定姓名与颜色。
        if ( peerId == localId ) {
            continue;
        }
        const auto participant = participants.find(peerId);
        if ( participant == participants.end() ) {
            continue;
        }

        const double remoteMinimum =
            std::min(viewport.visibleTimeStart, viewport.visibleTimeEnd);
        const double remoteMaximum =
            std::max(viewport.visibleTimeStart, viewport.visibleTimeEnd);
        if ( !std::isfinite(remoteMinimum) || !std::isfinite(remoteMaximum) ) {
            // 网络缓存中的异常范围只影响该参与者覆盖层，不中断其它
            // 参与者绘制，也不传播到 ImGui 坐标计算。
            continue;
        }

        const float leftX   = horizontalRange->leftX;
        const float rightX  = horizontalRange->rightX;
        const float centerX = (leftX + rightX) * 0.5F;
        // 颜色由服务端稳定 participantId 派生，而不是临时 peerId；
        // 重连更换连接编号后仍保持用户颜色一致。
        const ImU32 color =
            collaborationPeerColor(participant->second.participantId, 255);
        const bool following = followedPeerId == peerId;

        if ( remoteMaximum >= localMinimum && remoteMinimum <= localMaximum ) {
            // 相交视野的两个时间端点分别经过当前 SV 分段投影，
            // 即使远端范围顺序颠倒也通过 min/max 形成有效矩形。
            float firstY = collaborationTimeToCanvasY(
                *m_currentSnapshot, viewport.visibleTimeStart, canvasSize.y);
            float secondY = collaborationTimeToCanvasY(
                *m_currentSnapshot, viewport.visibleTimeEnd, canvasSize.y);
            float topY    = std::min(firstY, secondY);
            float bottomY = std::max(firstY, secondY);
            if ( !m_isObservationCamera ) {
                topY    = std::clamp(topY, 1.0F, canvasSize.y - 1.0F);
                bottomY = std::clamp(bottomY, 1.0F, canvasSize.y - 1.0F);
            }
            // 极短或刚接触边界的视野仍保留至少三像素高度，确保
            // 轮廓在高倍率与相近颜色背景中可见。
            if ( bottomY - topY < 3.0F ) {
                bottomY = topY + 3.0F;
            }
            // 保留原场景范围，让最终相机视锥决定哪些部分可见。
            const auto polygon = projectCollaborationViewportPolygon(
                sceneProjection,
                { m_isObservationCamera ? contentBounds.leftX : leftX,
                  topY - m_yOffset },
                { m_isObservationCamera ? contentBounds.rightX : rightX,
                  bottomY - m_yOffset },
                { canvasSize.x, canvasSize.y });
            if ( polygon.count < 3 ) continue;
            std::array<ImVec2, 16> screenPoints{};
            ImVec2                 rectangleMinimum = canvasMaximum;
            for ( std::size_t i = 0; i < polygon.count; ++i ) {
                screenPoints[i] = {
                    canvasScreenPosition.x + polygon.points[i].x,
                    canvasScreenPosition.y + polygon.points[i].y
                };
                rectangleMinimum.x =
                    std::min(rectangleMinimum.x, screenPoints[i].x);
                rectangleMinimum.y =
                    std::min(rectangleMinimum.y, screenPoints[i].y);
            }
            // following 仅增强轮廓，不改变参与者底色，用户可以同时
            // 识别身份颜色与当前跟随目标。
            const float outlineThickness = following ? 3.0F : 2.0F;
            if ( viewportRenderMode ==
                 Config::CollaborationViewportRenderMode::Filled ) {
                // Filled 模式使用低透明度同色背景，轮廓仍在后面绘制，
                // 避免遮挡谱面物件同时保留范围整体感。
                drawList->AddConvexPolyFilled(
                    screenPoints.data(),
                    static_cast<int>(polygon.count),
                    collaborationPeerColor(participant->second.participantId,
                                           24));
            }
            if ( viewportRenderMode ==
                 Config::CollaborationViewportRenderMode::TrackEdge ) {
                // 在最终投影轮廓上选择屏幕左侧边，正视和相机视角均保留括号显示模式。
                // 裁剪可能把四边形变成更多边，不再假设左边永远对应固定顶点下标。
                // 裁剪生成的边也可作为提示边，源轨道左侧离屏时仍显示可见范围入口。
                // 端帽沿相邻边向框内延伸，不覆盖已经被视锥排除的区域。
                // 旋转相机后保持屏幕像素线宽，远端标记不会随世界尺度缩成细点。
                std::size_t edge           = 0;
                float       minimumCenterX = canvasMaximum.x * 2;
                for ( std::size_t i = 0; i < polygon.count; ++i ) {
                    const float center =
                        screenPoints[i].x +
                        screenPoints[(i + 1) % polygon.count].x;
                    if ( center < minimumCenterX ) {
                        minimumCenterX = center;
                        edge           = i;
                    }
                }
                const auto first  = screenPoints[edge];
                const auto second = screenPoints[(edge + 1) % polygon.count];
                drawList->AddLine(first, second, color, outlineThickness);
                /// @brief 从括号端点沿相邻投影边绘制不超过十二像素的端帽。
                /// @note 屏幕长度保持固定，相机拉远不会让标记缩成不可见的细点。
                const auto cap = [&](ImVec2 start, ImVec2 neighbor) {
                    const float dx     = neighbor.x - start.x;
                    const float dy     = neighbor.y - start.y;
                    const float length = std::hypot(dx, dy);
                    // 重复裁剪顶点产生零长边时不做归一化，避免除零传播到绘制列表。
                    if ( length <= 0 ) return;
                    const float scale = std::min(12.0F / length, 1.0F);
                    drawList->AddLine(
                        start,
                        { start.x + dx * scale, start.y + dy * scale },
                        color,
                        outlineThickness);
                };
                cap(first,
                    screenPoints[(edge + polygon.count - 1) % polygon.count]);
                cap(second, screenPoints[(edge + 2) % polygon.count]);
            } else {
                // Outline 与 Filled 都使用完整投影轮廓；跟随对象通过
                // 更粗线宽与普通远端用户区分。
                // 使用逐边线段兼容现有 ImGui 版本，并保持与填充相同的投影轮廓。
                for ( std::size_t i = 0; i < polygon.count; ++i )
                    drawList->AddLine(screenPoints[i],
                                      screenPoints[(i + 1) % polygon.count],
                                      color,
                                      outlineThickness);
            }

            const ImVec2 textSize =
                ImGui::CalcTextSize(participant->second.creator.c_str());
            // 姓名优先放在矩形上方；超出画布顶部时移入矩形内部，
            // X 坐标则同时约束左右边缘，保证整段文本可见。
            const float labelHeight = textSize.y + 6.0F;
            float       labelY      = rectangleMinimum.y - labelHeight;
            if ( labelY < canvasScreenPosition.y ) {
                labelY = rectangleMinimum.y + 1.0F;
            }
            const float labelX =
                std::clamp(rectangleMinimum.x,
                           canvasScreenPosition.x,
                           std::max(canvasScreenPosition.x,
                                    canvasMaximum.x - textSize.x - 10.0F));
            const ImVec2 labelMinimum{ labelX, labelY };
            const ImVec2 labelMaximum{ labelX + textSize.x + 10.0F,
                                       labelY + labelHeight };
            // 标签底色使用高不透明度参与者色，文字固定为白色；
            // 与低透明度视野填充区分，避免姓名被谱面纹理淹没。
            drawList->AddRectFilled(
                labelMinimum,
                labelMaximum,
                collaborationPeerColor(participant->second.participantId, 220),
                3.0F);
            drawList->AddText({ labelX + 5.0F, labelY + 3.0F },
                              IM_COL32(255, 255, 255, 255),
                              participant->second.creator.c_str());
            continue;
        }

        // 完全离开当前时间范围的参与者改用边缘箭头；未来位于上方，
        // 过去位于下方，与主画布时间向上滚动的视觉方向一致。
        const bool remoteAhead =
            viewport.visualTime > m_currentSnapshot->currentTime;
        const std::size_t directionIndex = remoteAhead ? 1U : 0U;
        std::size_t       indicatorSlot  = 0;
        // 以 peerId 稳定排序计算当前槽位，不额外分配或排序容器；
        // 相同参与者集合在每帧会得到一致的水平位置。
        for ( const auto& [candidatePeerId, candidateViewport] : viewports ) {
            (void)candidateViewport;
            if ( candidatePeerId >= peerId ) {
                continue;
            }
            const auto candidateDirection =
                classifyOffscreenIndicator(candidatePeerId);
            if ( candidateDirection && *candidateDirection == remoteAhead ) {
                ++indicatorSlot;
            }
        }
        const float tipY  = remoteAhead ? canvasScreenPosition.y + 7.0F
                                        : canvasMaximum.y - 7.0F;
        const float baseY = remoteAhead ? tipY + 13.0F : tipY - 13.0F;
        // 箭头尖端留出七像素边距，底边向内容区展开，确保形状不会
        // 被画布裁剪边界截断。
        const float arrowLocalX = layoutCollaborationViewportIndicatorX(
                                      leftX,
                                      rightX,
                                      canvasSize.x,
                                      indicatorSlot,
                                      indicatorCounts[directionIndex])
                                      .value_or(centerX);
        // 布局 helper 失败时回退到轨道中心；屏幕 X 再叠加画布起点，
        // 不受当前 Dock 在桌面中的绝对位置影响。
        const float arrowX = canvasScreenPosition.x + arrowLocalX;
        drawList->AddTriangleFilled({ arrowX, tipY },
                                    { arrowX - 8.0F, baseY },
                                    { arrowX + 8.0F, baseY },
                                    color);
        const ImVec2 textSize =
            ImGui::CalcTextSize(participant->second.creator.c_str());
        const float textX =
            std::clamp(arrowX - textSize.x * 0.5F,
                       canvasScreenPosition.x + 2.0F,
                       std::max(canvasScreenPosition.x + 2.0F,
                                canvasMaximum.x - textSize.x - 2.0F));
        const float textY =
            remoteAhead ? baseY + 2.0F : baseY - textSize.y - 2.0F;
        // 姓名位于箭头底边朝画布内部的一侧，不会越过窗口上下边界。
        drawList->AddText(
            { textX, textY }, color, participant->second.creator.c_str());

        // 箭头与姓名组成一个联合命中矩形，保存并恢复 ImGui 光标，
        // 以免不可见按钮改变画布后续控件布局。
        const ImVec2 savedCursorPosition = ImGui::GetCursorScreenPos();
        const ImVec2 hitMinimum{
            // 命中区合并箭头和文本并额外扩展四像素，随后钳制到画布，
            // 既便于点击又不会遮挡相邻窗口。
            std::max(canvasScreenPosition.x,
                     std::min(arrowX - 11.0F, textX - 4.0F)),
            std::max(canvasScreenPosition.y,
                     std::min({ tipY, baseY, textY }) - 4.0F),
        };
        const ImVec2 hitMaximum{
            std::min(canvasMaximum.x,
                     std::max(arrowX + 11.0F, textX + textSize.x + 4.0F)),
            std::min(canvasMaximum.y,
                     std::max({ tipY, baseY, textY + textSize.y }) + 4.0F),
        };
        if ( hitMaximum.x > hitMinimum.x && hitMaximum.y > hitMinimum.y ) {
            // participantId 参与 ImGui ID，多个远端用户使用同名按钮时
            // 仍有独立 active/hover 状态。
            ImGui::PushID(participant->second.participantId.c_str());
            ImGui::SetCursorScreenPos(hitMinimum);
            if ( ImGui::InvisibleButton("##CollaborationViewportJump",
                                        { hitMaximum.x - hitMinimum.x,
                                          hitMaximum.y - hitMinimum.y }) ) {
                // 点击边缘提示复用跟随跳转逻辑，但不会改变 followedPeerId；
                // 用户仍可临时查看该参与者而不进入持续跟随。
                jumpToViewport(viewport);
            }
            if ( ImGui::IsItemHovered() ) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            }
            ImGui::PopID();
            ImGui::SetCursorScreenPos(savedCursorPosition);
        }
    }
    // 所有 ImGui 临时命中控件均已恢复光标位置，此处只需结束覆盖层
    // 裁剪，后续保存模态框可以正常绘制到完整窗口范围。
    drawList->PopClipRect();
}

/// @brief 请求关闭当前画布标签。
/// @details 清除上一轮确认/取消结果并将窗口置为待关闭；
/// 下一次 update 根据快照脏状态决定直接关闭、重置占位页或打开确认框。
/// 调用方不应立即销毁对象，因为保存确认仍需要当前快照和会话标识。
void Basic2DCanvas::requestClose()
{
    m_closeCancelled = false;
    m_closeConfirmed = false;
    m_isOpen         = false;
}

/// @brief 读取并消费最近一次关闭取消结果。
/// @return 用户在保存确认中选择取消时返回 true，且仅返回一次。
/// @details exchange 保证上层关闭编排不会在后续帧重复处理同一次取消。
bool Basic2DCanvas::consumeCloseCancelled()
{
    return std::exchange(m_closeCancelled, false);
}

/// @brief 请求在后续更新中将画布停靠到编辑器中心节点。
/// @details 标志会一直保留到 ImGui 确认窗口已停靠，
/// 因此节点尚未建立或窗口暂时隐藏时不会丢失请求。
void Basic2DCanvas::requestDockToCenter()
{
    m_shouldDockToCenter = true;
}

/// @brief 请求下一次更新时将画布窗口聚焦到前台。
/// @details 聚焦请求在下一次 Begin 前消费；欢迎页覆盖 Logo 占位页时
/// 会有意跳过 SetNextWindowFocus，避免启动欢迎页一闪而过。
void Basic2DCanvas::requestFocus()
{
    m_shouldFocusNextFrame = true;
}

/// @brief 获取画布当前所在的 ImGui Dock 节点。
/// @return 当前窗口停靠节点 ID；未停靠时返回 0。
/// @details 返回值由最近一次可见 update 捕获，供其它窗口与当前画布
/// 协调停靠位置，不用于判断会话是否活动。
ImGuiID Basic2DCanvas::getDockId() const
{
    return m_lastDockId;
}

/// @brief 判断当前帧是否需要准备画布快照。
/// @param snapshot 当前帧 UI 快照。
/// @return 需要准备时返回 true。
/// @details 所有仍打开的标签均消费最新快照，使谱名和脏状态不依赖标签焦点。
/// 隐藏标签只拉取快照，不做几何准备、离屏绘制或交互。
/// 即使窗口已收到关闭请求，保存确认或脏快照仍需要最后一份数据，
/// 因此这些状态会暂时维持快照消费直到用户完成决策。
/// @warning UI 调度热路径：每帧调用，只读取稳定标志与当前快照状态。
bool Basic2DCanvas::needsParallelUiPrepare(
    const UI::UiFrameSnapshot& snapshot) const
{
    (void)snapshot;
    // 标签内容隐藏不等于标签元数据隐藏；生产端仍会在命令或会话变更后发布。
    // 继续消费无锁队列即可刷新标题，不能为此重新开启后台画布绘制。
    return m_syncBuffer && (m_isOpen || m_showSaveConfirm ||
                            (m_currentSnapshot && m_currentSnapshot->isDirty));
}

/// @brief 在线程池中拉取并准备画布渲染快照。
/// @param snapshot 当前帧 UI 快照。
/// @details 普通主画布以 preview=false 调用共享准备 helper，
/// 复用上一份偏移快照和已应用 Y 偏移以平滑连续滚动。
/// 准备槽位与当前绘制槽位分离，本函数不触碰 ImGui 或 Vulkan 状态。
/// @warning 并行 UI 准备路径：不得等待逻辑线程或修改会话容器。
void Basic2DCanvas::prepareUiFrameData(const UI::UiFrameSnapshot& snapshot)
{
    (void)snapshot;
    if ( !m_isCanvasVisible ) {
        // 标签标题与音频分析借用同一读取槽；由画布统一回收，避免绘制阶段
        // 被第二个消费者归还旧指针。隐藏画布不遍历新快照几何或做播放补间。
        // 先还原上一帧已应用的偏移，再归还旧槽，恢复显示时不会累积偏移。
        applyDynamicVertexYOffset(m_lastOffsetSnapshot, -m_lastAppliedYOffset);
        m_preparedSnapshot    = { m_syncBuffer->pullLatestSnapshot(),
                                  nullptr,
                                  0.0F };
        m_hasPreparedSnapshot = true;
        return;
    }
    m_preparedSnapshot = prepareCanvasSnapshot(
        m_syncBuffer.get(), m_lastOffsetSnapshot, m_lastAppliedYOffset, false);
    m_hasPreparedSnapshot = true;
}

/// @brief 将准备好的画布快照切换到主线程可见状态。
/// @details 当前快照、偏移基线与已应用 Y 偏移来自同一准备代际，
/// 必须在帧边界成组替换；空快照会同时清除偏移状态。
/// @warning UI 帧边界热路径：只交换快照引用，不进行文件或 GPU 操作。
void Basic2DCanvas::swapPreparedUiFrameData()
{
    // 调度器在无准备任务的帧也可能调用交换；保持旧快照可避免
    // 短暂遮挡或 Dock 标签切换造成不必要的内容清空。
    if ( !m_hasPreparedSnapshot ) {
        return;
    }

    // 三项准备结果作为单一逻辑状态提交，命令录制不会看到一半新、
    // 一半旧的滚动补偿数据。
    m_currentSnapshot     = m_preparedSnapshot.snapshot;
    m_lastOffsetSnapshot  = m_preparedSnapshot.offsetSnapshot;
    m_lastAppliedYOffset  = m_preparedSnapshot.appliedYOffset;
    m_hasPreparedSnapshot = false;

    if ( !m_currentSnapshot ) {
        // 没有当前快照时旧偏移不能成为下一代增量基线。
        m_lastOffsetSnapshot = nullptr;
        m_lastAppliedYOffset = 0.0f;
    }
}

/// @brief 判断主画布是否需要参与本帧 UI 更新。
/// @return 当前 Dock 标签真实可见时返回 true。
/// @warning UI 调度热路径：只读取由 update 缓存的可见性。
bool Basic2DCanvas::isDirty() const
{
    return m_isCanvasVisible;
}

/// @brief 判断是否应为当前画布录制离屏命令。
/// @return 当前 Dock 标签真实可见时返回 true。
/// @details 与 isDirty 使用同一可见性，确保后台标签既不更新交互，
/// 也不提交无用的 Vulkan 离屏渲染工作。
bool Basic2DCanvas::shouldRecordOffscreen() const
{
    return m_isCanvasVisible;
}

/// @brief 从已发布的画布现场读取布局编辑键数。
/// @return 当前玩家轨道数；欢迎页或尚未准备快照时返回零。
/// @warning UI 每帧仅访问由画布准备流程管理生命周期的快照，不取得会话锁。
/// @note 与实际布局绘制使用同一数据来源，避免显示另一会话的键数。
int Basic2DCanvas::layoutKeyCount() const
{
    // 指针只在 UI 准备阶段更换，工具栏绘制阶段不跨线程改变它。
    // hasBeatmap 区分欢迎页的默认轨道占位值与真实可编辑谱面。
    return m_currentSnapshot && m_currentSnapshot->hasBeatmap
               ? std::max(1, m_currentSnapshot->trackCount)
               : 0;
}

/// @brief 在布局工具展开页借用当前画布的拾取框编辑控制器。
/// @warning UI 每帧调用，不复制所有权或读取逻辑会话。
bool Basic2DCanvas::drawPickingBoundsLayoutControls()
{
    // 交互控制器随画布生命周期建立，工具栏不另建一份编辑模式。
    return m_interaction && m_interaction->drawPickingBoundsLayoutControls();
}

/// @brief 将相机编辑器控件嵌入调用方的布局工具窗口。
/// @warning UI 每帧借用本地编辑器；不分配资源或获取会话锁。
bool Basic2DCanvas::drawCameraLayoutControls()
{
    // 编辑器的创建销毁仍属于画布布局生命周期，工具栏不能延长其寿命。
    // 首帧尚未创建时跳过，下一帧自动显示；不在工具栏重复建立状态。
    if ( !m_layoutEditor ) return false;
    // 共用同一实例，按钮切换和三维手势不会出现两份模式状态。
    auto& app    = Config::AppConfig::instance();
    auto& visual = canvasVisualConfig();
    // 移动标量绘制于工具面板，发生在画布 update 之外。
    // 不能等下一帧再比较旧值，否则届时起点已经是修改后的值。
    // 固定五组字段按值复制，不复制布局库或谱面快照。
    const auto position  = visual.canvasCameraPosition;
    const auto rotation  = visual.canvasCameraRotation;
    const auto length    = visual.canvasCameraLength;
    const auto motion    = visual.canvasMotionCompensation;
    const auto thickness = visual.canvasThicknessCompensation;
    if ( m_comparisonLayout && !m_layoutEditor->cameraMode() ) {
        // 3D 开关与相机位置、长度和补偿共同归属于该布局副本。
        // 加载旧布局时可能只有实验相机字段，开关需先反映实际透视状态。
        // 输入与渲染使用同一个启用条件，避免旧预设看起来关闭却仍投影。
        const bool legacyPerspective = Common::Render::planarObservationEnabled(
            visual.debugCanvasCameraAngleDegrees,
            visual.debugCanvasCameraYawDegrees,
            visual.debugCanvasCameraDistance);
        bool perspective = visual.canvasCameraPoseEnabled || legacyPerspective;
        const bool chinese = app.getEditorSettings().language == "zh_cn";
        if ( UI::FeedbackCheckbox(
                 MMM::Translation::getActiveTranslator()
                     .translate(
                         MMM::Hash::hashString("canvas.comparison.perspective"),
                         chinese ? "3D 视角" : "3D view")
                     .data(),
                 &perspective) ) {
            // 保留调好的姿态供下次启用。旧预设先迁移，关闭时也不丢其视角。
            // 第一次从默认姿态启用时给出可见俯角，避免打开后仍像二维视图。
            const bool defaultPose =
                visual.canvasCameraRotation == std::array<float, 3>{} &&
                visual.canvasCameraPosition == std::array<float, 3>{ 0, 0, 1 };
            if ( legacyPerspective || (perspective && defaultPose) ) {
                if ( !legacyPerspective )
                    visual.debugCanvasCameraAngleDegrees = 35.0F;
                // 复用旧投影迁移函数，透视预览与自由相机参数页可共用同一姿态。
                // 只清除旧格式参数；真正的观察位置和旋转继续由自由相机持有。
                Common::Render::enableCanvasCameraPose(visual);
                visual.debugCanvasCameraAngleDegrees = 0.0F;
                visual.debugCanvasCameraYawDegrees   = 0.0F;
                visual.debugCanvasCameraDistance     = 1.0F;
            }
            visual.canvasCameraPoseEnabled = perspective;
            m_comparisonLayout->m_dirty    = true;
        }
    }
    m_layoutEditor->drawControls(visual);
    if ( position != visual.canvasCameraPosition ||
         rotation != visual.canvasCameraRotation ||
         length != visual.canvasCameraLength ||
         motion != visual.canvasMotionCompensation ||
         thickness != visual.canvasThicknessCompensation ) {
        // 只在真实修改边沿捕获预设，复用画布拖动相同的后台保存队列。
        // 同一套参数必须通知厚度补偿与逻辑投影，不能只改变预览矩阵。
        // 这里不等待会话更新长锁，也不做同步磁盘写入。
        if ( m_comparisonLayout ) {
            m_comparisonLayout->m_dirty = true;
        } else {
            app.saveLayoutChanges();
            Logic::EditorEngine::instance().updateCanvasCameraConfig(visual);
        }
    }
    return m_layoutEditor->cameraMode();
}

/// @brief 取得当前窗口拥有或借用的布局，供布局编辑和录制使用。
/// @details 对比布局对象由视口持有，因此交互和渲染始终访问相同地址。
/// 仅主画布访问全局 AppConfig；渲染端不能将参考继续保存到异步工作。
/// @warning UI 每帧查询，无所有权复制，不查询可变逻辑会话。
Config::VisualConfig& Basic2DCanvas::canvasVisualConfig() const
{
    return m_comparisonLayout ? m_comparisonLayout->m_config.visual
                              : Config::AppConfig::instance().getVisualConfig();
}

/// @brief 在当前停靠窗口净画布的右侧绘制局部布局与视觉映射工具。
/// @param manager 提供当前工作区模式和共用工具面板实现。
/// @param railPosition 画布右上角及竖栏可用左边界的屏幕坐标。
/// @param railSize 停靠系统同一帧为竖栏预留的逻辑尺寸。
/// @details 子窗口隔离按钮 ID 和命中范围，多对比页可同时显示工具。
/// 弹层借用已有布局工具的内容，独立窗口身份防止相邻视图覆盖颜色选择器。
/// 竖栏绘制后恢复画布游标，因而不会在对比页顶部多出一行控件。
/// 对比按钮依当前停靠宽度分配，本地开关不会改写常规工具选中状态。
/// @warning UI 热路径，仅提交有限控件和记录本地改动，配置在更新末尾发布。
/// 面板只在可见帧提交；页签切到后台不会在工作区浮出旧工具。
/// 进入布局时记录的是当前可见视口，放回同一 Dock 节点也不共享按钮状态。
/// 捕获拖动和编辑模式的释放仍由对应画布负责。
/// 工具位置随停靠内容区重新计算，屏幕坐标包含标题栏而本地画布坐标不包含。
/// 移动外壳仍处理页签菜单，布局竖栏不需要截获长按事件。
/// 颜色状态读取皮肤定义，从同一水平线开始绘制贴边工具。
/// 面板通过稳定 ID 管理下拉项，不随谱名、语言或谱面脏标记改变。
void Basic2DCanvas::drawComparisonToolbar(UI::UIManager& manager,
                                          ImVec2 railPosition, ImVec2 railSize)
{
    auto&       layout = *m_comparisonLayout;
    const float dpiScale =
        Config::AppConfig::instance().getWindowContentScale();
    const bool   mobile = !manager.workspacePresentation().usesDesktopLayout();
    const ImVec2 canvasCursor = ImGui::GetCursorScreenPos();
    // 画布和按钮从同一个内容上沿开始，工具命中区全部位于纹理右边。
    // 留出少量间隔区分内容和工具；触控按钮仍至少保持工作台的行高。
    // 竖栏不足以容纳短标签时仍显示图标，让小停靠窗口能继续切换映射。
    const float gap = std::floor(4.0F * dpiScale);
    ImGui::SetCursorScreenPos({ railPosition.x + gap, railPosition.y });
    if ( ImGui::BeginChild("##ComparisonToolbar",
                           { railSize.x - gap, railSize.y },
                           ImGuiChildFlags_None,
                           ImGuiWindowFlags_NoScrollbar) ) {
        const float size = ImGui::GetContentRegionAvail().x;
        // 短标签仅在宽度允许时出现，防止长译文盖过相邻画布。
        // 没有可用文本时仍保留工具按钮及完整触控高度。
        const bool  showLabels = mobile && size >= 36.0F * dpiScale;
        const float height = mobile ? std::max(size, 48.0F * dpiScale) : size;
        /// @brief 统一沿用主工具栏图标按钮、活动色和悬浮反馈。
        const auto button = [&](const char* icon,
                                const char* id,
                                const char* tooltip,
                                const char* shortLabel,
                                bool        active) {
            if ( active ) {
                const auto color =
                    ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive);
                ImGui::PushStyleColor(ImGuiCol_Button, color);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, color);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, color);
            } else {
                UI::Utils::UIThemeUtils::pushTransparentButtonStyles();
            }
            // 样式覆盖只在按钮提交期间有效，外层窗口的皮肤颜色不会变化。
            // 热区和音效由工具栏的常规按钮实现提供，短文本只用于触控布局。
            // 无短标签的控件让图标居中，保留同样大小的触摸命中区。
            const bool clicked = UI::ToolbarView::drawIconButton(
                icon, id, shortLabel, size, height, showLabels && *shortLabel);
            ImGui::PopStyleColor(3);
            if ( !mobile && ImGui::IsItemHovered() )
                ImGui::SetTooltip("%s", tooltip);
            return clicked;
        };

        if ( button(UI::ICON_MMM_TRACK_LAYOUT,
                    "##Layout",
                    TR("ui.toolbar.layout").data(),
                    TR("ui.toolbar.short.layout").data(),
                    layout.m_open) )
            layout.m_open = !layout.m_open;
        if ( button(UI::ICON_MMM_EYE,
                    "##Mapping",
                    TR("ui.toolbar.scroll_timing_mapping").data(),
                    TR("ui.toolbar.short.scroll_timing_mapping").data(),
                    !m_comparisonSettings.linearMapping) ) {
            // 映射模式改变会让逻辑选择另一套分段积分，但仍保持同一谱面时间。
            // 按钮立即使用本地值绘制，发布后谱面坐标一并跟进。
            m_comparisonSettings.linearMapping =
                !m_comparisonSettings.linearMapping;
            layout.m_dirty = true;
        }
        // 缩放浮层挂在本视口的工具栏 ID 下，多个对比的滑条互不复用。
        // 浮层沿用点击工具按钮时的指针位置，窄页签无需让出一行画布高度。
        // 使用普通弹层让移动端现有画布手势门闩阻止点穿。
        if ( button(UI::ICON_MMM_SEARCH,
                    "##Zoom",
                    TR("ui.settings.visual.timeline_zoom").data(),
                    "",
                    ImGui::IsPopupOpen("##ComparisonTimelineZoom")) )
            UI::FeedbackOpenPopup("##ComparisonTimelineZoom");
        if ( ImGui::BeginPopup("##ComparisonTimelineZoom") ) {
            // 每帧读本地倍率，因此键鼠或触控调整后打开面板能看到实际比例。
            // 滑块采用对数步进，低倍率范围内的差异仍可用手指控制。
            // 恢复按钮免去手动拖回精确刻度。
            // 预设和滑块共用视口交互控制器，后者统一限制倍率和设置发布标记。
            ImGui::TextUnformatted(
                TR("ui.settings.visual.timeline_zoom").data());
            ImGui::SetNextItemWidth(200.0f * dpiScale);
            float percent = layout.m_config.visual.timelineZoom * 100.0f;
            if ( UI::FeedbackSliderFloat("##ComparisonZoomSlider",
                                         &percent,
                                         10.0f,
                                         1000.0f,
                                         "%.0f%%",
                                         ImGuiSliderFlags_Logarithmic |
                                             ImGuiSliderFlags_AlwaysClamp |
                                             ImGuiSliderFlags_NoInput) )
                m_interaction->setComparisonTimelineZoom(percent / 100.0f);
            if ( UI::FeedbackButton("100%##ResetComparisonZoom",
                                    { 0.0f, mobile ? height : 0.0f }) )
                m_interaction->setComparisonTimelineZoom(1.0f);
            ImGui::EndPopup();
        }
    }
    // EndChild 先提交其命中范围，随后回到父窗口的画布位置。
    // 参数面板以独立浮层绘制，表单的内容高度不会参与与停靠窗口的分配。
    ImGui::EndChild();
    ImGui::SetCursorScreenPos(canvasCursor);
    if ( layout.m_open ) {
        auto* dock = manager.getView<UI::MainDockSpaceUI>("MainDockSpaceUI");
        // 拿不到 dock 的启动过渡不重置打开态；工具视图注册后自动呈现面板。
        // 用短期引用绑定表单，避免共享工具栏记住旧窗口或借用可变会话。
        if ( dock ) {
            UI::ToolbarView::ComparisonLayoutPanel panel{
                *this,
                layout.m_config,
                layout.m_panel,
                layout.m_popupName.c_str(),
                { railPosition.x, railPosition.y },
                { railSize.x, railSize.y },
                mobile,
                layout.m_dirty
            };
            dock->toolbarView().renderComparisonLayout(dpiScale, panel);
        }
    }
}

/// @brief 查询窗口在会话关闭规则下的有效打开状态。
/// @return 窗口必须继续存在或原始 open 标志为 true 时返回 true。
/// @details 最后会话重置与脏谱面确认都可暂时覆盖 m_isOpen=false，
/// 使上层不会在 update 完成关闭编排之前提前销毁 Canvas。
bool Basic2DCanvas::isOpen() const
{
    // 脏标记来自共享谱面。对比窗口关闭后立即允许 UI 回收，
    // 保存确认和最后窗口占位由拥有谱面的主窗口继续负责。
    if ( m_comparisonIndex != 0 ) return m_isOpen;
    if ( shouldKeepOpenForLastSessionReset() ) {
        return true;
    }
    if ( !m_isOpen && !m_closeConfirmed && m_currentSnapshot &&
         m_currentSnapshot->isDirty ) {
        // 尚未确认的脏快照必须保留窗口对象以呈现保存模态框。
        return true;
    }
    return m_isOpen;
}

/// @brief 判断关闭请求是否应转换为最后会话的 Logo 占位重置。
/// @return 当前 Canvas 是唯一真实会话且已请求关闭时返回 true。
/// @details 多会话可直接移除标签；只有最后一个会话保留编辑器骨架。
/// 已经是 Logo 占位页时返回 false，避免反复执行同一重置。
bool Basic2DCanvas::shouldKeepOpenForLastSessionReset() const
{
    if ( m_isOpen ) {
        return false;
    }

    const auto snapshot =
        Logic::EditorEngine::instance().getSessionUiSnapshot();
    if ( snapshot->entries.size() != 1 ) {
        // 规则只适用于全局唯一会话，不能仅凭当前索引位于末尾判断。
        return false;
    }

    const auto& entry = snapshot->entries.front();
    return entry.cameraId == m_cameraId && !entry.isLogoPlaceholder;
}

/// @brief 取得当前 ImGui 字体图集的垂直栅格缩放。
/// @return 有效正缩放；平台后端报告异常值时回退为 1。
/// @details 字体纹理重载只需关注 framebuffer 的 Y 缩放，
/// 与 ImGui 构建字体图集时采用的栅格密度保持一致。
float Basic2DCanvas::currentFontRasterScale()
{
    const float scale = ImGui::GetIO().DisplayFramebufferScale.y;
    return std::isfinite(scale) && scale > 0.0F ? scale : 1.0F;
}

/// @brief 将主画布离屏目标尺寸变化通知逻辑相机。
/// @param oldW 变化前物理宽度。
/// @param oldH 变化前物理高度。
/// @param w 变化后物理宽度。
/// @param h 变化后物理高度。
/// @details 事件通过 cameraId 路由，UI 不直接修改 CanvasCamera 投影。
/// @warning 低频尺寸变化路径：只发布事件，不同步等待逻辑更新。
void Basic2DCanvas::resizeCall(uint32_t oldW, uint32_t oldH, uint32_t w,
                               uint32_t h) const
{
    Event::CanvasResizeEvent e;
    e.canvasName = m_cameraId;
    e.lastSize   = { oldW, oldH };
    e.newSize    = { w, h };
    Event::EventBus::instance().publish(e);
}

/// @brief 汇总字体偏好、DPI 与缺失字形产生的资源重载请求。
/// @return 本次是否需要重载，并同时消费内部重载标志。
/// @details ASCII/CJK 字体路径或栅格缩放变化会使整个字体图集失效；
/// 逻辑快照还可按需请求当前可见标签缺失的 Unicode 码点。
/// 已有字形和已经排队的码点都会去重，避免每帧重复触发重载。
/// @warning UI 热路径：常规帧只比较设置与有限请求数组；
/// 真正的字体文件读取和图集构建由后续低频重载阶段完成。
bool Basic2DCanvas::needReload()
{
    const auto& settings = Config::AppConfig::instance().getEditorSettings();
    const auto& currentAsciiFont = settings.preferredAsciiFont;
    const auto& currentCjkFont   = settings.preferredCjkFont;
    if ( currentAsciiFont != m_loadedAsciiFontPreference ) {
        // 偏好值与上次成功加载值比较，失败重载会在下一帧继续请求。
        m_needReload = true;
    }
    if ( currentCjkFont != m_loadedCjkFontPreference ) {
        m_needReload = true;
    }
    if ( std::abs(currentFontRasterScale() - m_loadedFontRasterScale) >
         1e-3F ) {
        // 容差过滤平台后端微小浮点波动，只响应实际 DPI 迁移。
        m_needReload = true;
    }
    if ( m_currentSnapshot ) {
        // 逻辑线程只回报当前可见标签真正缺失的码点；收到新码点后才触发
        // 低频图集重建，避免每帧扫描整个项目资源表。
        for ( std::size_t index = 0U;
              index < m_currentSnapshot->requestedUnicodeGlyphCount;
              ++index ) {
            const auto codepoint =
                m_currentSnapshot->requestedUnicodeGlyphs[index];
            if ( m_unicodeFontMetrics.glyph(codepoint) ||
                 std::find(m_requestedUnicodeCodepoints.begin(),
                           m_requestedUnicodeCodepoints.end(),
                           codepoint) != m_requestedUnicodeCodepoints.end() ) {
                continue;
            }
            // 只追加尚未加载且尚未排队的码点；vector 规模受快照请求
            // 上限约束，字体重建成功后由资源路径统一更新度量。
            m_requestedUnicodeCodepoints.push_back(codepoint);
            m_needReload = true;
        }
    }
    // 消费式返回避免渲染器在同一请求上重复进入资源重建。
    return std::exchange(m_needReload, false);
}

}  // namespace MMM::Canvas
