#pragma once
#include "config/visual/NoteSizeConfig.h"

#include "ui/imgui/markdown/AnnotationImageCache.h"
#include "ui/interaction/EditorInteraction.h"

#include "canvas/HoverLayerSelection.h"
#include "canvas/LayoutTouchInput.h"
#include "canvas/PlanarObservationInput.h"
#include "canvas/TrackLayoutEditing.h"
#include "common/CanvasComponentLayout.h"
#include "common/ChartObjectKind.h"
#include "config/visual/CanvasComponentConfig.h"
#include "event/core/EventBus.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <entt/entity/entity.hpp>
#include <glm/glm.hpp>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MMM::Config
{
struct VisualConfig;
}

namespace MMM::Common::Render
{
struct RenderSnapshot;
struct AnnotationRenderMarker;
}  // namespace MMM::Common::Render

namespace MMM::UI
{
class UIManager;
}

namespace MMM::Canvas
{

class CanvasInteractionPresentation;

class Basic2DCanvasInteraction : public UI::Interaction::IInteractionGuard
{
public:
    Basic2DCanvasInteraction(const std::string& canvasName,
                             const std::string& cameraId);
    ~Basic2DCanvasInteraction();

    void update(UI::UIManager*                        sourceManager,
                const Common::Render::RenderSnapshot* currentSnapshot,
                float targetWidth, float targetHeight);

    /// @brief 将对比视口的可变布局及变更标记绑定到现有布置手势。
    /// @note 三个字段由同一所属画布持有，生命周期覆盖交互控制器。
    void setLocalLayout(Config::VisualConfig* visual, bool* dirty,
                        const bool* editing);

    /// @brief 读取本对比视口的缩放；普通画布继续使用应用设置。
    /// @warning 输入热路径，只读取视口本地标量。
    [[nodiscard]] std::optional<float> comparisonTimelineZoom() const;

    /// @brief 立即更新对比视口缩放，在画布收尾统一发布视觉快照。
    /// @warning 交互热路径，只写本地数值和变更标记。
    void setComparisonTimelineZoom(float zoom);

    /// @brief 发布与当前画面同一组观察矩阵和动态顶点插值偏移。
    /// @param projection 屏幕与谱面平面的双向映射，二维模式为恒等映射。
    /// @param snapshotYOffset 当前帧动态顶点相对原命中框的播放插值。
    /// @warning 每帧固定大小值复制，不读会话状态、不加锁，也不执行文件操作。
    void setInputProjection(const PlanarObservationInputProjection& projection,
                            float snapshotYOffset = 0.0F);
    /// @brief 判断画布是否持有未结束的编辑手势，防止摄像机抢走释放事件。
    /// @warning 每帧常量时间读取 UI 本地门闩，不读取逻辑线程状态。
    bool hasActivePointerGesture() const override;
    /// @brief 绘制默认关闭的拾取包围框编辑开关，模式只属于当前画布。
    /// @warning 布局页每帧调用；只在显式切换时完成旧配置手势。
    bool drawPickingBoundsLayoutControls();
    /// @brief 切换四角手柄的目标：Note 外观或逐部件拾取范围。
    /// @warning 用户切换入口；先完成旧手势，防止途中改写另一类配置。
    void setPickingBoundsEditing(bool enabled);
    /// @brief 查询临时编辑模式，启动或新建画布时保持关闭。
    [[nodiscard]] bool pickingBoundsEditing() const
    {
        return m_editPickingBounds;
    }

    /// @brief 请求本帧左键释放时丢弃画笔而不是提交物件。
    /// @details 供上层事务式教学在发现拖拽落点错误后撤销本次临时放置；
    /// 标记在下一次左键释放后无条件清除，不影响后续普通绘制。
    /// @warning UI 输入热路径：只设置一次性布尔标记。
    void cancelBrushOnNextRelease();

    /// @brief 设置后续起笔是否为只新建独立物件的教学练习。
    /// @param minimumSubNotes 非零时要求提交后的折线至少有这么多子段。
    /// @note 参数在起笔时锁存，导航切步不能改变当前画笔的提交门禁。
    /// @warning UI 每帧入口，只修改值状态，起笔时锁存到整段手势。
    void setWalkthroughPlacement(bool enabled, std::uint64_t token = 0,
                                 std::uint8_t minimumSubNotes = 0)
    {
        // 步骤切换不能让旧手势在新目标下提交；保持普通绘制不受影响。
        if ( m_leftPressStartedOnCanvas && m_standaloneBrush &&
             m_brushWalkthroughToken != token )
            m_cancelBrushOnNextRelease = true;
        m_walkthroughPlacement       = enabled;
        m_walkthroughToken           = token;
        m_walkthroughMinimumSubNotes = minimumSubNotes;
    }

    /// @brief 仅同步后台主画布的鼠标悬停位置，不启用编辑交互。
    /// @param targetWidth 画布逻辑宽度。
    /// @param targetHeight 画布逻辑高度。
    /// @warning UI 热路径：后台可见画布每帧调用；只在指针状态变化时发布一条
    /// 鼠标位置命令，禁止扩展为绘制、拾取或拖拽处理。
    void updateHoverState(float targetWidth, float targetHeight);

    /// @brief 只读检视未聚焦画布的分拍位置和物件详情，不切换活动会话。
    /// @param currentSnapshot 该画布所属谱面的不可变快照。
    /// @param targetWidth 画布逻辑宽度。
    /// @param targetHeight 画布逻辑高度。
    /// @warning 可见后台画布每帧调用，仅扫描可见命中框并按变化发布视觉命令。
    void updateReadOnlyHover(
        const Common::Render::RenderSnapshot* currentSnapshot,
        float targetWidth, float targetHeight);

    /// @brief 推进并绘制交互层的临时 UI。
    /// @warning UI 热路径：每帧最多绘制一个播放速度提示窗口。
    void updateTransientUi();

    /// @brief 处理落在当前画布上的系统文件拖放，不要求画布已获得编辑焦点。
    /// @warning 每个可见帧检查队列；文件系统访问只发生于实际收到拖放时。
    void handleDrops(UI::UIManager* sourceManager);

    /// @brief 处理当前鼠标所在主画布上的 Ctrl/Command/Alt 修饰键滚轮。
    /// @param currentSnapshot 当前渲染快照。
    /// @param allowSelectionScroll 是否允许 Ctrl 滚轮移动活动框选。
    /// @return 本帧滚轮已被修饰键命令消费时返回 true。
    /// @warning UI 输入路径：仅在滚轮事件发生时调用；可能发布逻辑命令或广播
    /// 编辑器配置更新，禁止放入无条件每帧路径。
    bool handleModifierWheel(
        const Common::Render::RenderSnapshot* currentSnapshot,
        bool                                  allowSelectionScroll = true);

private:
    /// @brief 平台策略仅由实现文件创建；公共头不包含移动手势或菜单定义。
    friend class CanvasInteractionPresentation;
    /// @brief 每画布独占的长生命周期输入策略，不在每帧分配。
    std::unique_ptr<CanvasInteractionPresentation> m_pointerPresentation;
    /// @brief 纯鼠标绘制中右键取消预览，并消费同一组按钮的剩余释放。
    /// @warning 每帧只检查本地手势和输入边沿，取消时发布一次既有结束命令。
    bool handleMouseBrushCancellation(
        const Common::Render::RenderSnapshot& snapshot, bool hovered);
    /// @brief 无 GPU 测试从真实右键候选执行选择，不直接改写悬浮状态。
    friend struct EditorInteractionSurfaceTestAccess;
    /// @brief CPU 回归只转发生产布局入口，不直接设置捕获或修改结果。
    friend struct MobileLayoutEditingTestAccess;
    /// @brief 批注菜单回归只驱动真实输入并观察缓冲，不开放业务写入口。
    friend struct MouseAnnotationMenuTestAccess;
    /// @brief 验证右键候选仍存在后选择它，并保留后续重叠命中的优先身份。
    /// @warning 仅菜单激活时扫描本帧可见命中框，不访问 ECS 或等待逻辑线程。
    bool selectHoverLayer(std::size_t                           index,
                          const Common::Render::RenderSnapshot& snapshot);
    /// @brief 绘制右键冻结的重叠候选，显示身份与实际选择共享同一列表。
    /// @warning 菜单展开时只遍历当前指针候选，不读取 ECS 或文件。
    void renderHoverLayerMenu(const Common::Render::RenderSnapshot& snapshot);
    /// @brief 绘制纯鼠标菜单的确定落点导航和选中物件属性入口。
    /// @warning 菜单展开时仅读取已有选择标志；窗口和导航仅在激活时执行。
    void renderSelectionMenuExtras(UI::UIManager* manager);
    /// @brief 当前可见画布的坐标桥，仅由 UI 线程读写，不访问可变会话数据。
    PlanarObservationInputProjection m_inputProjection;
    /// @brief 动态物件命中框需要移除的播放插值，逻辑命令仍接收显示平面坐标。
    float m_snapshotInputYOffset{ 0.0F };
    /// @brief 统一绘制活动和后台画布的只读悬浮详情，不消费编辑手势。
    /// @param currentSnapshot 所属谱面的悬浮、分拍与物件详情快照。
    /// @param mouseX 鼠标屏幕横坐标。
    /// @param mouseY 鼠标屏幕纵坐标。
    /// @param isHovered 当前画布内容区是否悬停。
    /// @param isMouseInTrackLayout 指针是否位于真实轨道区域。
    /// @param overlayBlocksCanvas 是否被音频控制等覆盖层占用。
    /// @warning UI 每帧路径仅读取快照，不访问 ECS 或改变活动谱面。
    void renderHoverInspection(
        const Common::Render::RenderSnapshot* currentSnapshot, float mouseX,
        float mouseY, bool isHovered, bool isMouseInTrackLayout,
        bool overlayBlocksCanvas);
    /// @brief 批注交互层对当前画布输入的处理结果。
    struct AnnotationGutterInteractionResult {
        /// @brief 是否阻断画布的点击、拖拽等指针交互。
        bool blocksCanvas{ false };
        /// @brief 是否允许未消费的滚轮继续传给画布。
        bool passesWheelToCanvas{ false };
        /// @brief 详情正文是否已消费本帧滚轮，避免画布重复滚动。
        bool wheelConsumed{ false };
    };

    struct PendingDrop {
        std::vector<std::string> paths;
        glm::vec2                pos;
    };

    /// @brief 上一次发送给逻辑线程的鼠标状态，用于过滤重复交互命令。
    struct LastMouseCommand {
        /// @brief 是否已经记录过一次鼠标命令。
        bool valid{ false };
        /// @brief 上一次发送的本地鼠标坐标。
        glm::vec2 pos{ 0.0f, 0.0f };
        /// @brief 上一次发送的视口宽度。
        float viewportWidth{ 0.0f };
        /// @brief 上一次发送的视口高度。
        float viewportHeight{ 0.0f };
        /// @brief 上一次发送的窗口悬浮状态。
        bool isHovering{ false };
        /// @brief 上一次发送的鼠标拖拽状态。
        bool isDragging{ false };
    };

    /// @brief 上一次发送的连续拖动编辑命令，用于过滤同一手势内的重复更新。
    struct LastContinuousEditCommand {
        /// @brief 是否已经记录过一次拖动编辑命令。
        bool valid{ false };
        /// @brief 上一次发送的本地鼠标坐标。
        glm::vec2 pos{ 0.0f, 0.0f };
        /// @brief 上一次发送时的画布视觉时间。
        double visualTime{ 0.0 };
        /// @brief 上一次发送时的可见时间范围起点。
        double visibleTimeStart{ 0.0 };
        /// @brief 上一次发送时的可见时间范围终点。
        double visibleTimeEnd{ 0.0 };
        /// @brief 上一次发送时的垂直渲染缩放。
        float renderScaleY{ 1.0f };
        /// @brief 上一次发送时的分拍吸附分母。
        int beatDivisor{ 4 };
        /// @brief 上一次发送时的主修饰键状态。
        bool primaryModifier{ false };
        /// @brief 上一次发送时的副修饰键状态。
        bool secondaryModifier{ false };
    };

    /// @brief 同步变换开始时的单轨 KPS 布局与像素边界。
    struct SynchronizedKpsTransformStart {
        /// @brief 从零开始的轨道序号。
        std::int64_t instanceIndex{ 0 };
        /// @brief 缩放开始时的布局。
        Config::CanvasComponentPlacement placement;
        /// @brief 缩放开始时的实际文字边界。
        Logic::CanvasComponentBounds bounds;
        /// @brief 该实例允许占用的布局区域。
        Logic::CanvasComponentBounds region;
    };

    /// @brief 当前快照中一个可见物件合并后的布局包围框。
    struct NoteLayoutInstance {
        /// @brief 对应的物件实体。
        entt::entity entity{ entt::null };
        /// @brief 单个可交互渲染部件的像素边界。
        Logic::CanvasComponentBounds bounds;
        /// @brief 拾取框模式保留完整领域身份，同号采样与音符不得混合。
        Logic::ChartObjectKind kind{ Logic::ChartObjectKind::PlayerNote };
        /// @brief 协议部位，避免公开头引入完整拾取渲染数据。
        std::uint8_t part{};
        /// @brief 折线细分节点下标，普通物件为负一。
        int subIndex{ -1 };
        /// @brief 稳定节点令牌，仅用于高亮当前锁定的部件。
        std::uint64_t nodeToken{};
        /// @brief 绘制时确定的尺寸配置身份，无需在 UI 线程查询谱面。
        Config::NoteSizePart sizePart{ Config::NoteSizePart::Head };
    };

    std::string m_canvasName;
    std::string m_cameraId;
    /// @brief 对比画布的布局由所属窗口持有；空指针沿用应用布局。
    Config::VisualConfig* m_localVisual{};
    /// @brief 编辑真实变更时通知窗口发布最新视觉快照。
    bool* m_localLayoutDirty{};
    /// @brief 布局工具在对比视口独立开关，不修改会话选中工具。
    const bool* m_localLayoutEditing{};
    /// @brief 获取当前窗口的视觉参数，供渲染命中与布局工具共同使用。
    /// @warning 输入热路径只借用同线程配置值。
    Config::VisualConfig&    visualConfig() const;
    std::vector<PendingDrop> m_pendingDrops;
    Event::SubscriptionID    m_dropSubId;

    /// @brief 下一次绘制工具释放是否只清理临时画笔。
    bool m_cancelBrushOnNextRelease{ false };
    /// @brief 已取消的绘制仍持有按钮，全部松开前不允许变成擦除或新画笔。
    bool m_mouseBrushCancelAwaitingRelease{ false };
    /// @brief 当前引导是否要求独立放置，下一次起笔时读取。
    bool m_walkthroughPlacement{ false };
    /// @brief 当前活动画笔锁存的独立放置策略，不随步骤确认或结束改变。
    bool m_standaloneBrush{ false };
    /// @brief 下一次教学起笔所属的步骤实例。
    std::uint64_t m_walkthroughToken{ 0 };
    /// @brief 起笔时冻结的步骤身份，不能被后续帧的导航替换。
    std::uint64_t m_brushWalkthroughToken{ 0 };
    /// @brief 下一次教学起笔要求的最终折线子段数；零表示普通物件练习。
    std::uint8_t m_walkthroughMinimumSubNotes{ 0 };
    /// @brief 起笔时锁存的子段数门槛，不受步骤切换影响。
    std::uint8_t m_brushMinimumSubNotes{ 0 };

    void handleHotkeys(const Common::Render::RenderSnapshot* currentSnapshot);
    /// @brief 处理主画布鼠标、批注栏和物件编辑交互。
    /// @param currentSnapshot 当前主画布渲染快照。
    /// @param targetWidth 画布宽度。
    /// @param targetHeight 画布高度。
    /// @warning UI 热路径：每帧执行；只允许常量级输入处理和可见物件遍历，
    /// 禁止文件系统访问、完整谱面扫描或阻塞操作。
    void handleInteractions(
        const Common::Render::RenderSnapshot* currentSnapshot,
        float targetWidth, float targetHeight);
    /// @brief 在移动工具下绘制当前悬浮物件的独立音频试听按钮。
    /// @param currentSnapshot 当前主画布渲染快照。
    /// @param canvasScreenX 画布左上角屏幕横坐标。
    /// @param canvasScreenY 画布左上角屏幕纵坐标。
    /// @param targetWidth 画布宽度。
    /// @param targetHeight 画布高度。
    /// @param pointerX 指针相对画布左侧的像素坐标。
    /// @param pointerY 指针相对画布顶部的像素坐标。
    /// @return 指针位于试听按钮或物件到按钮的过渡热区时返回 true。
    /// @warning UI 热路径：移动工具下每帧只扫描当前可见拾取盒并提交三个
    /// ImGui 按钮；音频资源查找与加载仅在点击后发生。
    bool renderObjectAudioPreviewControls(
        const Common::Render::RenderSnapshot& currentSnapshot,
        float canvasScreenX, float canvasScreenY, float targetWidth,
        float targetHeight, float pointerX, float pointerY);
    /// @brief 绘制批注标记区、悬浮详情和时间戳批注编辑弹窗。
    /// @param currentSnapshot 当前主画布渲染快照。
    /// @param canvasScreenX 画布左上角屏幕横坐标。
    /// @param canvasScreenY 画布左上角屏幕纵坐标。
    /// @param targetWidth 画布宽度。
    /// @param targetHeight 画布高度。
    /// @param pointerX 指针相对画布左侧的横坐标。
    /// @param pointerY 指针相对画布顶部的纵坐标。
    /// @param canvasHovered 指针是否位于当前画布。
    /// @return 批注交互层对指针和滚轮输入的处理结果。
    /// @warning UI 热路径：只遍历当前快照已裁剪的可见批注标记；不访问 ECS、
    /// 文件系统或完整谱面。
    AnnotationGutterInteractionResult renderAnnotationGutter(
        const Common::Render::RenderSnapshot& currentSnapshot,
        float canvasScreenX, float canvasScreenY, float targetWidth,
        float targetHeight, float pointerX, float pointerY, bool canvasHovered);
    /// @brief 绘制并处理轨道、判定线与可选画布组件的布局编辑。
    /// @param pointerX 指针相对画布左侧的像素坐标。
    /// @param pointerY 指针相对画布顶部的像素坐标。
    /// @param canvasScreenX 画布左上角屏幕横坐标。
    /// @param canvasScreenY 画布左上角屏幕纵坐标。
    /// @param targetWidth 画布宽度。
    /// @param targetHeight 画布高度。
    /// @param isHovered 指针是否悬停在当前画布。
    /// @param currentSnapshot 当前画布渲染快照。
    /// @warning UI 热路径：布局模式下每帧调用；仅允许常量级命中测试、
    /// ImGui 绘制和配置变更广播。
    void handleLayoutEditing(
        float pointerX, float pointerY, float canvasScreenX,
        float canvasScreenY, float targetWidth, float targetHeight,
        bool isHovered, const Common::Render::RenderSnapshot& currentSnapshot);
    /// @brief 从当前渲染快照的物件拾取盒重建逐物件布局包围框。
    /// @param currentSnapshot 当前画布渲染快照。
    /// @warning UI 布局热路径：每帧只遍历当前可见拾取盒，不得扫描 ECS
    /// 或完整谱面。
    void rebuildNoteLayoutInstances(
        const Common::Render::RenderSnapshot& currentSnapshot);
    /// @brief 结束布局拖动，并在发生修改时持久化一次编辑器配置。
    /// @warning 低频路径：鼠标释放或退出布局模式时调用，允许写入配置文件。
    void finishLayoutEditing();
    /// @brief 判断连续拖动编辑命令是否需要发送，并在需要时更新缓存。
    /// @param last 上一次发送的拖动编辑命令状态。
    /// @param pos 当前本地鼠标坐标。
    /// @param snapshot 当前渲染快照。
    /// @param primaryModifier 当前主修饰键状态。
    /// @param secondaryModifier 当前副修饰键状态。
    /// @return 需要发送命令时返回 true。
    /// @warning UI 热路径：拖动编辑期间每帧调用；只做常量级数值比较。
    bool shouldSendContinuousEditCommand(
        LastContinuousEditCommand& last, glm::vec2 pos,
        const Common::Render::RenderSnapshot& snapshot, bool primaryModifier,
        bool secondaryModifier);
    /// @brief 清空同一左键手势下的连续拖动编辑命令缓存。
    void resetContinuousEditCommands();

    float m_speedTooltipTimer{ 0.0f };
    float m_speedTooltipValue{ 1.0f };
    /// @brief 当前鼠标下所有悬浮候选层的签名，用于检测是否切换到其他物件集合。
    std::string m_hoverLayerSignature;
    /// @brief 当前生效的悬浮候选层索引。
    int m_hoverLayerIndex{ 0 };
    /// @brief 当前鼠标下可切换的悬浮候选层数量。
    int m_hoverLayerCount{ 0 };
    /// @brief 右键按下时的值语义候选，菜单移动不重新拾取目标。
    std::vector<HoverLayerCandidate> m_menuHoverLayers;
    /// @brief 最近明确选择的重叠部位；仅当前谱面候选中仍存在时才优先使用。
    std::optional<HoverLayerCandidate> m_preferredHoverLayer;
    /// @brief 右键目标所属谱面路径和实例共同防止跨谱面实体号复用。
    std::string m_selectionMenuBeatmapKey;
    /// @brief 路径相同但重新加载也应失效旧菜单候选。
    std::uintptr_t m_selectionMenuBeatmapInstance{ 0 };
    /// @brief 本帧拾取命中的重叠部位列表，供长按或右键打开菜单时直接锁存。
    std::vector<HoverLayerCandidate> m_currentHoverCandidates;
    /// @brief 当前悬浮物件试听按钮的跨帧锚点。
    struct AudioPreviewOverlayState {
        /// @brief 是否持有有效物件与屏幕边界。
        bool valid{ false };
        /// @brief 试听物件实体。
        entt::entity entity{ entt::null };
        /// @brief 试听物件所在 ECS 注册表。
        Logic::ChartObjectKind objectKind{ Logic::ChartObjectKind::PlayerNote };
        /// @brief 试听引用的项目音频资源 ID。
        std::string audioResourceId;
        /// @brief 只属于当前物件的 AudioManager 试听池标识。
        std::string previewPoolKey;
        /// @brief 物件自身音量倍率。
        float volume{ 1.0F };
        /// @brief 玩家 Polyline 子物件索引；负值表示物件本体或自动采样。
        std::int32_t sampleBindingSubIndex{ -1 };
        /// @brief 音量编辑弹窗是否保持打开，用于跨帧锁定当前物件。
        bool volumeEditorOpen{ false };
        /// @brief 当前锚定拾取盒左边界。
        float left{ 0.0F };
        /// @brief 当前锚定拾取盒上边界。
        float top{ 0.0F };
        /// @brief 当前锚定拾取盒右边界。
        float right{ 0.0F };
        /// @brief 当前锚定拾取盒下边界。
        float bottom{ 0.0F };
        /// @brief 当前试听控制面板左边界。
        float controlsLeft{ 0.0F };
        /// @brief 当前试听控制面板上边界。
        float controlsTop{ 0.0F };
        /// @brief 当前试听控制面板右边界。
        float controlsRight{ 0.0F };
        /// @brief 当前试听控制面板下边界。
        float controlsBottom{ 0.0F };
    };

    /// @brief 允许指针从物件移动到按钮而不使按钮消失的试听覆盖层状态。
    AudioPreviewOverlayState m_audioPreviewOverlay;
    /// @brief 批注编辑弹窗的跨帧状态。
    struct AnnotationEditorState {
        /// @brief 下一帧需要打开弹窗。
        bool requestOpen{ false };
        /// @brief 空字符串表示新建独立时间戳批注。
        std::string annotationId;
        /// @brief 编辑既有批注时显示的原批注人。
        std::string author;
        /// @brief 新建批注的时间戳，单位秒。
        double timestamp{ 0.0 };
        /// @brief Markdown 正文编辑缓冲区。
        std::array<char, ::MMM::MAX_BEATMAP_ANNOTATION_CONTENT_BYTES + 1U>
            content{};
        /// @brief 图像草稿独立于输入框的固定文本容量。
        UI::AnnotationImageDraft images;
    };

    /// @brief 纯鼠标菜单绑定当前谱面和批注 ID，不持有快照指针。
    struct AnnotationMenuState {
        std::string    m_beatmapKey;     ///< 菜单打开时的谱面路径身份。
        std::uintptr_t m_instance{};     ///< 同路径重载也必须取消旧菜单。
        std::size_t    m_markerIndex{};  ///< 当前快照中待核验的分组位置。
        std::string    m_markerId;       ///< 分组首条 ID，防止索引被新组复用。
        std::string m_selectedId;  ///< 阅读目标的稳定身份，不以条目序号代替。
        bool        m_wasOpen{};   ///< 关闭帧继续消费输入，防止释放穿透。
    };
    /// @brief 菜单跨帧只保存轻量身份，文本在点击编辑时才复制。
    AnnotationMenuState m_annotationMenu;
    /// @brief 本次画布更新借用的 UI 纹理宿主，不传给后台任务。
    UI::UIManager* m_annotationManager{ nullptr };
    /// @brief 在气泡或详情卡右键打开纯鼠标阅读与编辑入口。
    /// @warning 每帧只校验当前快照，不访问会话或文件系统。
    bool renderMouseAnnotationMenu(
        const Common::Render::RenderSnapshot&         snapshot,
        const Common::Render::AnnotationRenderMarker* hovered,
        std::size_t itemIndex, bool linkHovered);
    /// @brief 当前批注编辑弹窗状态。
    AnnotationEditorState m_annotationEditor;
    /// @brief 当前悬浮标记的首条批注 ID，用于检测标记变化。
    std::string m_annotationHoverMarkerId;
    /// @brief 当前悬浮标记中由滚轮选择的详细批注索引。
    std::size_t m_annotationHoverDetailIndex{ 0U };
    /// @brief 当前保留正文滚动位置的连线卡片批注 ID。
    std::string m_annotationDetailScrollItemId;
    /// @brief 当前连线卡片 Markdown 正文的纵向滚动偏移。
    float m_annotationDetailScrollY{ 0.0F };
    /// @brief 上一次发送给逻辑线程的鼠标状态。
    LastMouseCommand m_lastMouseCommand;
    /// @brief 上一次发送给逻辑线程的悬浮实体。
    entt::entity m_lastHoveredEntity{ entt::null };
    /// @brief 上一次悬停实体所在的独立 ECS 注册表。
    Logic::ChartObjectKind m_lastHoveredObjectKind{
        Logic::ChartObjectKind::PlayerNote
    };
    /// @brief 上一次发送给逻辑线程的悬浮部位。
    uint8_t m_lastHoveredPart{ 0 };
    /// @brief 上一次发送给逻辑线程的悬浮子索引。
    int m_lastHoveredSubIndex{ -1 };
    /// @brief 是否已经发送过悬浮状态。
    bool m_hasLastHovered{ false };
    /// @brief 左键按下时是否位于画布内。
    /// @brief 平台解释器只在可取消触摸起笔期间启用检查点，桌面默认关闭。
    bool m_pointerCancellationEnabled{ false };
    /// @brief 已确定的纯选择输入，不开始物件拖动或空白框选事务。
    /// @details 只在中立输入桥的同步调用期间生效，桌面默认关闭。
    /// @brief 轻点已排除拖动；选择只改集合，折线模式命中旧物件只选择。
    bool m_pointerTapOnly{ false };
    /// @brief 平台把手只在同步路由调用期间覆盖命中身份，不改变真实指针坐标。
    const HoverLayerCandidate* m_pointerTarget{ nullptr };
    bool                       m_leftPressStartedOnCanvas{ false };
    /// @brief 左键按下时是否位于轨道布局内。
    bool m_leftPressStartedInTrackLayout{ false };
    /// @brief 左键按下时是否命中实体。
    bool m_leftPressStartedOnEntity{ false };
    /// @brief 当前左键手势是否已经向逻辑线程发起物件拖拽。
    bool m_leftPressStartedObjectDrag{ false };
    /// @brief 当前左键手势是否已经发生拖动。
    bool m_leftPressDragged{ false };
    /// @brief 当前中键手势是否正在二维平移主画布。
    bool m_isMiddleCanvasPanning{ false };
    /// @brief 上一次中键平移输入的画布局部逻辑像素坐标。
    glm::vec2 m_lastMiddlePanMousePosition{ 0.0F, 0.0F };
    /// @brief 当前配色笔刷/橡皮拖动手势中已经处理过的实体。
    std::unordered_set<entt::entity> m_colorStrokeEntities;
    /// @brief 当前右键擦除手势是否已经向逻辑线程发送开始命令。
    bool m_rightEraseActive{ false };
    /// @brief 纯鼠标起笔粒度；为空时经典擦除仍逐帧读取物理 Shift。
    std::optional<bool> m_eraseWholePolylineMode;
    /// @brief 右键菜单打开时的可见吸附时间，菜单内移动不会改变该锚点。
    double m_selectionPasteTime{ 0.0 };
    /// @brief 右键起点的画布局部坐标，移除框选不得使用菜单项上的鼠标位置。
    glm::vec2 m_selectionMenuPoint{ 0.0F, 0.0F };
    /// @brief 上一次发送的框选拖动更新。
    LastContinuousEditCommand m_lastMarqueeUpdateCommand;
    /// @brief 上一次发送的绘制笔刷拖动更新。
    LastContinuousEditCommand m_lastBrushUpdateCommand;
    /// @brief 上一次发送的移动拖拽更新。
    LastContinuousEditCommand m_lastMoveUpdateCommand;
    /// @brief 上一次发送的擦除拖动更新。
    LastContinuousEditCommand m_lastEraseUpdateCommand;
    /// @brief 当前轨道布局拖拽部位。
    TrackLayoutDragHandle m_trackLayoutDragHandle{
        TrackLayoutDragHandle::None
    };
    /// @brief 轨道布局拖动开始时的矩形。
    Config::TrackLayout m_trackLayoutDragStart;
    /// @brief 布局触点不经过普通长按菜单，状态只属于本画布。
    LayoutTouchInput m_layoutTouch;
    /// @brief 放大命中带后保留指尖与实际边／角点的偏差，按下不跳变。
    glm::vec2 m_layoutTouchGrabOffset{};
    /// @brief 轨道布局拖动开始时的归一化指针坐标。
    glm::vec2 m_trackLayoutPointerStart{ 0.0f, 0.0f };
    /// @brief 当前独立横向拖动的辅助区域。
    AuxiliaryLayoutRegion m_auxiliaryLayoutRegion{
        AuxiliaryLayoutRegion::None
    };
    /// @brief 当前辅助区域的横向拖动句柄。
    HorizontalRegionDragHandle m_horizontalRegionDragHandle{
        HorizontalRegionDragHandle::None
    };
    /// @brief 宽度手势开始时冻结四区边界，联动不依赖逐帧回流快照。
    HorizontalLayoutBounds m_joinedLayoutDragBounds{};
    /// @brief 联动手势起始配置，移回起点时完整恢复未物化的可选锚点。
    Config::TrackLayout m_joinedLayoutDragStart;
    /// @brief 辅助区域拖动开始时的已解析归一化边界。
    HorizontalRegionBounds m_horizontalRegionDragStart;
    /// @brief 辅助区域拖动开始时的归一化横坐标。
    float m_horizontalRegionPointerStart{ 0.0F };
    /// @brief 当前快照中可见部件的独立布局包围框。
    std::vector<NoteLayoutInstance> m_noteLayoutInstances;
    /// @brief 当前正在通过包围框缩放的物件实体。
    std::optional<entt::entity> m_noteScaleDragTarget;
    /// @brief 拾取范围模式不持久化；同一次拖动期间只能调整一种部件。
    bool m_editPickingBounds{ false };
    /// @brief 两种尺寸模式共用的冻结部件身份，范围仍使用既有起点矩形。
    std::optional<NoteLayoutInstance> m_notePartDragTarget;
    /// @brief 当前物件缩放拖动的角点。
    Logic::CanvasComponentDragHandle m_noteScaleDragHandle{
        Logic::CanvasComponentDragHandle::None
    };
    /// @brief 部件缩放开始时冻结的像素边界。
    Logic::CanvasComponentBounds m_noteScaleDragStartBounds;
    /// @brief 物件缩放开始时的横纵比例。
    Logic::NoteRenderScale m_noteScaleDragStart;
    /// @brief 当前正在拖动的可选画布组件。
    std::optional<Config::CanvasComponentType> m_canvasComponentDragTarget;
    /// @brief 当前可选画布组件的移动或缩放部位。
    Logic::CanvasComponentDragHandle m_canvasComponentDragHandle{
        Logic::CanvasComponentDragHandle::None
    };
    /// @brief 组件拖动开始时的完整布局。
    Config::CanvasComponentPlacement m_canvasComponentDragStart;
    /// @brief 组件缩放开始时的像素边界。
    Logic::CanvasComponentBounds m_canvasComponentDragStartBounds;
    /// @brief 组件拖动开始时实例允许占用的像素区域。
    Logic::CanvasComponentBounds m_canvasComponentDragRegion;
    /// @brief 组件拖动开始时实例中心相对指针的像素偏移。
    glm::vec2 m_canvasComponentPointerOffset{ 0.0f, 0.0f };
    /// @brief 当前组件吸附到的纵向参考线横坐标。
    std::optional<float> m_canvasComponentSnapGuideX;
    /// @brief 当前组件吸附到的横向参考线纵坐标。
    std::optional<float> m_canvasComponentSnapGuideY;
    /// @brief 布局拖动期间复用的纵向吸附目标线缓存。
    std::vector<float> m_canvasComponentSnapTargetsX;
    /// @brief 布局拖动期间复用的横向吸附目标线缓存。
    std::vector<float> m_canvasComponentSnapTargetsY;
    /// @brief 当前拖动的组件实例序号；KPS 总计使用负一。
    std::int64_t m_canvasComponentDragInstanceIndex{ 0 };
    /// @brief 当前同步移动或缩放手势开始时的全部单轨 KPS 状态。
    std::vector<SynchronizedKpsTransformStart> m_synchronizedKpsTransformStarts;
    /// @brief 当前布局配置拖动手势是否实际修改过配置。
    bool m_layoutConfigurationChanged{ false };
};

}  // namespace MMM::Canvas
