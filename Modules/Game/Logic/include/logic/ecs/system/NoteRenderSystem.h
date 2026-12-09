#pragma once

#include "config/EditorConfigView.h"

#include "common/render/RenderSnapshot.h"

#include "logic/BeatmapSyncBuffer.h"
#include "logic/ecs/components/NoteComponent.h"
#include <algorithm>
#include <cstdint>
#include <entt/entt.hpp>
#include <glm/vec4.hpp>
#include <string>
#include <vector>

namespace MMM::Logic
{
struct CanvasLaneProjection;
struct ChartViewportState;
struct TimelineComponent;
}  // namespace MMM::Logic

namespace MMM::Logic::System
{

struct Batcher;
struct ScrollCache;

/**
 * @brief 音符渲染快照生成系统
 *
 * 将 ECS 逻辑坐标转换并剔除到视口快照 (RenderSnapshot) 中供 UI 线程渲染。
 */
class NoteRenderSystem
{
public:
    /**
     * @brief 生成快照
     *
     * @param registry 音符注册表
     * @param sampleRegistry 自动采样注册表
     * @param sortedSampleEntities 已按覆盖区间起点排序的自动采样实体
     * @param sortedSampleMaxEndPrefix 自动采样覆盖区间终点前缀最大值
     * @param timelineRegistry 时间线注册表 (用于坐标积分映射)
     * @param snapshot 目标渲染快照缓冲区
     * @param cameraId 视口 ID
     * @param currentTime 当前播放时间
     * @param viewportWidth 视口总宽度
     * @param viewportHeight 视口总高度
     * @param judgmentLineY 判定线位置 (视口空间)
     * @param trackCount 玩家轨道数量
     * @param bgmTrackCount 持久化 BGM 轨道数量
     * @param draftTrackCount 持久化草稿轨道数量
     * @param config 编辑器配置
     * @param mainViewportHeight 主画布视口高度 (用于预览区缩放对齐)
     * @param hitFXSystem 打击特效系统 (可选)
     * @param previewAreaRatio 触控期间的预览范围；零表示沿用持久配置。
     * @param chartViewport 原始主画布可选的查询投影，其他相机不提供。
     * @param viewportCache 用于覆盖这份快照的时间位置映射。
     * @warning
     * 热路径：逻辑线程为每个活动视口生成渲染快照时执行；禁止文件系统访问、完整
     * entt 遍历、完整排序、try/catch 和 shared_ptr 所有权复制。
     */
    static void generateSnapshot(
        entt::registry& registry, entt::registry& sampleRegistry,
        const std::vector<entt::entity>&             sortedSampleEntities,
        const std::vector<double>&                   sortedSampleMaxEndPrefix,
        const entt::registry&                        timelineRegistry,
        const std::vector<const TimelineComponent*>& bpmEvents,
        RenderSnapshot* snapshot, const std::string& cameraId,
        double currentTime, float viewportWidth, float viewportHeight,
        float judgmentLineY, int32_t trackCount, int32_t bgmTrackCount,
        int32_t draftTrackCount, const Config::EditorConfigView& config,
        float              mainViewportHeight = 1000.0f,
        class HitFXSystem* hitFXSystem = nullptr, float previewAreaRatio = 0.0f,
        const ScrollCache*  viewportCache = nullptr,
        ChartViewportState* chartViewport = nullptr);

    /// @brief 为导出的单列生成普通轨道、分拍线和正式物件绘制命令。
    /// @param registry 导出私有注册表；包含选中时间范围的正式物件。
    /// @param entities 本列相交的物件；跨列的长条由调用方重复传入。
    /// @param cache 导出专用的线性时间映射。
    /// @param bpmEvents 按时间排序的 BPM 事件，供正式分拍线渲染器消费。
    /// @param snapshot 已设置导出皮肤图集 UV 的目标批次。
    /// @param config 保留物件尺寸、填充和分拍的正式编辑器配置。
    /// @param begin 列底部的时间，以秒计。
    /// @param width 正式轨道总宽。
    /// @param height 本列实际时长对应的像素高度。
    /// @param trackCount 正式轨道数。
    /// @param pixelsPerSecond 导出时每秒的像素高度。
    /// @param showBeatLines 是否在轨道和物件之间绘制横向分拍线。
    /// @warning 用户明确导出时才调用，不得在常规渲染路径追加此批次。
    static void generateLongScreenshotColumn(
        entt::registry& registry, const std::vector<entt::entity>& entities,
        const ScrollCache&                           cache,
        const std::vector<const TimelineComponent*>& bpmEvents,
        RenderSnapshot& snapshot, const Config::EditorConfigView& config,
        double begin, float width, float height, int trackCount,
        float pixelsPerSecond, bool showBeatLines);

private:
    // --- 内部逻辑拆分方法 ---

    /// @warning 热路径：Timeline
    /// 视口快照生成时执行；只允许使用已缓存的时间线数据。
    static void generateTimelineSnapshot(
        RenderSnapshot*                              snapshot,
        const std::vector<const TimelineComponent*>& bpmEvents,
        Batcher& batcher, double currentTime, float viewportWidth,
        float viewportHeight, float judgmentLineY,
        const Config::EditorConfigView& config, const ScrollCache* cache);

    /// @warning 热路径：Preview
    /// 视口每次快照生成时执行；禁止进行资源加载或阻塞等待。
    static void generatePreviewSnapshot(
        RenderSnapshot* snapshot, Batcher& batcher, double currentTime,
        float viewportWidth, float viewportHeight, float judgmentLineY,
        int32_t trackCount, const Config::EditorConfigView& config,
        float mainViewportHeight, float previewAreaRatio, float& leftX,
        float& rightX, float& topY, float& bottomY, float& trackAreaW,
        float& singleTrackW, float& renderScaleY);

    /// @warning 热路径：主画布每次快照生成时执行；禁止文件系统访问和完整
    /// registry 排序。
    static void generateMainCanvasSnapshot(
        entt::registry& registry, const entt::registry& timelineRegistry,
        RenderSnapshot* snapshot, Batcher& batcher, double currentTime,
        float viewportWidth, float viewportHeight, float judgmentLineY,
        int32_t trackCount, const Config::EditorConfigView& config,
        int32_t bgmTrackCount, int32_t draftTrackCount,
        const ScrollCache* cache, float& leftX, float& rightX, float& topY,
        float& bottomY, float& trackAreaW, float& singleTrackW,
        float renderScaleY);

    /// @warning 热路径：每次画布快照生成基础轨道布局时执行；仅允许
    /// O(trackCount) 绘制。
    static void renderTrackLayout(Batcher& batcher, float viewportWidth,
                                  float viewportHeight, float judgmentLineY,
                                  int32_t                         trackCount,
                                  const Config::EditorConfigView& config,
                                  const entt::registry& timelineRegistry,
                                  double currentTime, const ScrollCache* cache,
                                  float& leftX, float& rightX, float& topY,
                                  float& bottomY, float& trackAreaW,
                                  float& singleTrackW, float renderScaleY);

    /// @param color 轨道纹理叠加色。
    /// @warning 热路径：轨道布局生成时执行；循环次数必须受 trackCount
    /// 和可见高度限制。
    static void drawTrackBackground(Batcher& batcher, int32_t trackCount,
                                    float leftX, float topY, float bottomY,
                                    float     singleTrackW,
                                    glm::vec4 color = {
                                        1.0F, 1.0F, 1.0F, 1.0F });

    /// @param color 判定区纹理或回退线条的叠加色。
    /// @warning 热路径：轨道布局生成时执行；禁止读取磁盘或访问全量 ECS。
    static void drawJudgmentArea(Batcher& batcher, int32_t trackCount,
                                 float leftX, float judgmentLineY,
                                 float singleTrackW, float trackAreaW,
                                 const Config::EditorConfigView& config,
                                 glm::vec4 color = { 1.0F, 1.0F, 1.0F, 1.0F });

    /// @param allowHoverSubdivisionPreview
    /// 是否允许绘制主画布玩家轨道的悬浮检视或编辑手势分拍预览。
    /// @param collectPlayerBeatLines 是否把实际绘制的普通拍线写入玩家区快照。
    /// @warning 热路径：可见拍线每次动态快照生成时执行；BPM
    /// 列表必须由调用方提供缓存，禁止此处完整遍历或排序 timeline registry；临时
    /// 分拍预览的单拍切分数必须限制在 128 以内，常用分拍并集只能读取固定的
    /// 1/2 至 1/24 位掩码。
    /// @param viewportWidth
    /// 实际逻辑视口宽度，三维线宽换算不能使用某个分区宽度。
    /// @param isMainCanvas 仅主画布应用三维屏幕线宽保护，缩略预览保持二维。
    static void drawBeatLines(
        Batcher& batcher, float viewportWidth, float viewportHeight,
        float judgmentLineY, const Config::EditorConfigView& config,
        const std::vector<const TimelineComponent*>& bpmEvents,
        double currentTime, const ScrollCache* cache, float leftX, float topY,
        float bottomY, float trackAreaW, float renderScaleY,
        bool revealNearCursor, float opacityScale,
        bool allowHoverSubdivisionPreview, bool collectPlayerBeatLines,
        bool isMainCanvas);

    /// @warning 热路径：Preview timing 线每次动态快照生成时执行；只遍历
    /// ScrollCache 已缓存段。
    static void drawTimingLines(Batcher& batcher, float viewportHeight,
                                float                           judgmentLineY,
                                const Config::EditorConfigView& config,
                                double currentTime, const ScrollCache* cache,
                                float leftX, float topY, float bottomY,
                                float trackAreaW, float renderScaleY);

    /// @warning 热路径：每次非 Timeline
    /// 快照生成时执行；必须使用已缓存的可见实体范围，禁止完整 entt 遍历。
    static void renderNotes(entt::registry& registry, RenderSnapshot* snapshot,
                            const std::string& cameraId, double currentTime,
                            float judgmentLineY, int32_t trackCount,
                            const Config::EditorConfigView& config,
                            Batcher& batcher, float leftX, float clipLeftX,
                            float clipRightX, float rightX, float topY,
                            float bottomY, float singleTrackW,
                            float                       renderScaleY,
                            const CanvasLaneProjection* laneProjection);

    /// @warning
    /// 热路径：音符渲染前每次执行；只读取快照和缓存，不得触发资源生命周期变更。
    struct NoteRenderContext {
        float     noteW;
        float     noteH;
        float     baseAspect;
        glm::vec4 colorTap;
        glm::vec4 colorHead;
        glm::vec4 colorHold;
        glm::vec4 colorEnd;
        glm::vec4 colorNode;
        glm::vec4 colorArrow;
        /// @brief 草稿 Tap 默认颜色；物件自定义颜色仍有更高优先级。
        glm::vec4 colorDraftTap;
        /// @brief 草稿 Hold 头部默认颜色。
        glm::vec4 colorDraftHead;
        /// @brief 草稿 Hold 主体默认颜色。
        glm::vec4 colorDraftHold;
        /// @brief 草稿 Hold 尾部默认颜色。
        glm::vec4 colorDraftEnd;
        /// @brief 草稿 Polyline 节点默认颜色。
        glm::vec4 colorDraftNode;
        /// @brief 草稿 Flick 箭头默认颜色。
        glm::vec4          colorDraftArrow;
        const ScrollCache* cache;
        double             currentAbsY;
        double             currentTime;
    };

    /// @warning
    /// 热路径：每次音符层渲染前执行；禁止文件系统访问和共享指针所有权复制。
    static NoteRenderContext prepareNoteRenderContext(
        entt::registry& registry, RenderSnapshot* snapshot, double currentTime,
        float singleTrackW, const Config::EditorConfigView& config);

    /// @warning 热路径：主画布拾取盒生成时执行；输入必须是已剔除实体列表。
    static void generateNoteHitboxes(
        entt::registry& registry, RenderSnapshot* snapshot,
        const NoteRenderContext&         ctx,
        const std::vector<entt::entity>& noteEntities, float judgmentLineY,
        float leftX, float topY, float bottomY, float singleTrackW,
        float renderScaleY, const Config::EditorConfigView& config,
        const CanvasLaneProjection* laneProjection);

    /// @warning
    /// 热路径：音符基础层每次快照生成时执行；依赖预排序输入，禁止每帧完整排序。
    static void renderNoteBaseLayer(
        entt::registry& registry, RenderSnapshot* snapshot,
        const NoteRenderContext& ctx, const Config::EditorConfigView& config,
        const std::vector<entt::entity>& noteEntities, Batcher& batcher,
        float currentTime, float judgmentLineY, float leftX, float rightX,
        float topY, float bottomY, float singleTrackW, float renderScaleY,
        int32_t trackCount, bool generateHitboxes, bool showBoundSampleLabels,
        const CanvasLaneProjection* laneProjection);

    /// @warning
    /// 热路径：悬浮发光层每次快照生成时执行；只扫描当前可见实体列表，禁止完整
    /// entt view 遍历。
    static void renderNoteGlowLayer(
        entt::registry& registry, RenderSnapshot* snapshot,
        const NoteRenderContext& ctx, const Config::EditorConfigView& config,
        const std::vector<entt::entity>& noteEntities, float currentTime,
        float judgmentLineY, float leftX, float clipLeftX, float rightX,
        float topY, float bottomY, float singleTrackW, float renderScaleY,
        const CanvasLaneProjection* laneProjection);

    /// @brief 生成并绘制当前快照中的重叠物件顶层遮罩。
    /// @warning
    /// 热路径：每次音符快照生成时执行；只允许处理已剔除的可见实体集合，不得全量遍历
    /// ECS 或访问文件系统。
    static void renderOverlapMasks(
        entt::registry& registry, RenderSnapshot* snapshot,
        const NoteRenderContext& ctx, const Config::EditorConfigView& config,
        const std::vector<entt::entity>& noteEntities, float judgmentLineY,
        float leftX, float clipLeftX, float clipRightX, float topY,
        float bottomY, float singleTrackW, float renderScaleY,
        const CanvasLaneProjection* laneProjection);

    /// @warning 热路径：单个 Tap 几何生成时执行；不得分配 GPU
    /// 资源或访问文件系统。
    static void renderTap(Batcher& batcher, const NoteComponent& note,
                          const Config::EditorConfigView& config, float x,
                          float y, float w, float h, float aspect,
                          glm::vec4 color);

    /// @param currentTime 当前画布时间，用于无状态推导模拟判定进度。
    /// @param topY 轨道裁剪区上边界。
    /// @param bottomY 轨道裁剪区下边界。
    /// @param playerHolding 游玩触点成功占有头点，头部固定到判定线。
    /// @param playerMissed 使用纯色几何，避免皮肤彩色像素影响灰色判定。
    /// @warning 热路径：单个 Hold
    /// 几何生成时执行；循环范围必须由可见时间段限制。
    static void renderHold(Batcher& batcher, const NoteComponent& note,
                           const Config::EditorConfigView& config,
                           RenderSnapshot* snapshot, float x, float w, float h,
                           float singleTrackW, glm::vec4 headColor,
                           glm::vec4 bodyColor, glm::vec4 endColor,
                           const ScrollCache* cache, double currentAbsY,
                           double currentTime, float judgmentLineY,
                           float renderScaleY, float topY, float bottomY,
                           HoverPart glowPart      = HoverPart::None,
                           bool      playerHolding = false,
                           bool      playerMissed  = false);

    /// @brief 按根节点与终点各自轨道几何绘制 Flick。
    /// @param batcher 目标批处理器。
    /// @param note Flick 逻辑数据。
    /// @param config 当前编辑器配置。
    /// @param snapshot 当前渲染快照。
    /// @param x 根节点绘制左边界。
    /// @param y 根节点中心纵坐标。
    /// @param w 根节点基础宽度。
    /// @param h 根节点基础高度。
    /// @param endpointCenterX 终点轨道中心横坐标。
    /// @param endpointW 按终点轨宽缩放的基础宽度。
    /// @param endpointH 按终点轨宽缩放的基础高度。
    /// @param headColor 根节点颜色。
    /// @param bodyColor 横向连接体颜色。
    /// @param arrowColor 终点箭头颜色。
    /// @param glowPart 发光层仅绘制的部件。
    /// @warning 热路径：单个 Flick 几何生成时执行；不得触发排序或全量 ECS
    /// 查询。
    static void renderFlick(Batcher& batcher, const NoteComponent& note,
                            const Config::EditorConfigView& config,
                            RenderSnapshot* snapshot, float x, float y, float w,
                            float h, float endpointCenterX, float endpointW,
                            float endpointH, glm::vec4 headColor,
                            glm::vec4 bodyColor, glm::vec4 arrowColor,
                            HoverPart glowPart = HoverPart::None);

    /// @warning 热路径：单个 Polyline
    /// 几何生成时执行；子节点循环必须只处理当前可见载体范围。
    static void renderPolyline(
        const ScrollCache* cache, Batcher& batcher, const NoteComponent& note,
        const Config::EditorConfigView& config, RenderSnapshot* snapshot,
        double currentAbsY, double currentTime, float judgmentLineY,
        float leftX, float topY, float bottomY, float singleTrackW,
        float renderScaleY, glm::vec4 colorHead, glm::vec4 colorHoldBody,
        glm::vec4 colorHoldEnd, glm::vec4 colorNode, glm::vec4 colorArrow,
        entt::entity entity = entt::null, bool generateHitboxes = false,
        HoverPart glowPart = HoverPart::None, int glowSubIndex = -1,
        const CanvasLaneProjection* laneProjection = nullptr);

    /// @brief 绘制当前快照中的音符拾取包围盒，辅助排查悬浮命中区域。
    /// @warning 热路径：仅在 debugDrawHitboxes
    /// 开启时执行；默认渲染路径不得调用。
    static void debugRenderHitboxes(Batcher& batcher, RenderSnapshot* snapshot);

    /// @brief 生成折线主体，并按当前贴图位置补偿横向连接点。
    /// @param config 同一快照的布局配置，供点贴图填充和视觉中心换算使用。
    /// @warning 热路径：Polyline body 几何生成时执行；禁止动态资源加载或完整
    /// registry 遍历。
    static void drawPolylineBody(
        Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
        RenderSnapshot* snapshot, float judgmentLineY, float leftX,
        float singleTrackW, float renderScaleY, double currentAbsY,
        double currentTime, float topY, float bottomY, float noteW, float noteH,
        glm::vec4 colorHold, entt::entity entity, bool generateHitboxes,
        HoverPart glowPart, int glowSubIndex,
        const CanvasLaneProjection* laneProjection, bool simulateJudgment,
        const Config::EditorConfigView& config);

    /// @warning 热路径：Polyline 可见性判断内联执行；保持纯计算且不可引入分配。
    static bool isCarrierVisible(double startOffset, double endOffset,
                                 double currentTime, double displayDeltaStart,
                                 double displayDeltaEnd, double maxDelta,
                                 double minDelta)
    {
        bool timeInRange = (startOffset <= currentTime + 0.1) &&
                           (endOffset >= currentTime - 0.1);
        // HS 为负或区间内存在反向滚动时，时间首尾不再等于空间上下界。
        // 使用无方向区间相交，不能丢掉首端离屏但尾端仍可见的载体。
        const double lowDelta  = std::min(displayDeltaStart, displayDeltaEnd);
        const double highDelta = std::max(displayDeltaStart, displayDeltaEnd);
        bool spatialInRange = (lowDelta <= maxDelta) && (highDelta >= minDelta);
        return timeInRange || spatialInRange;
    }

    /// @warning 热路径：Polyline 节点几何生成时执行；只处理可见范围内节点。
    static void drawPolylineNodes(
        Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
        RenderSnapshot* snapshot, float judgmentLineY, float leftX,
        float singleTrackW, float renderScaleY, double currentAbsY,
        double currentTime, float topY, float bottomY, float noteW, float noteH,
        glm::vec4 colorNode, const Config::EditorConfigView& config,
        entt::entity entity, bool generateHitboxes, HoverPart glowPart,
        int glowSubIndex, const CanvasLaneProjection* laneProjection);

    /// @warning 热路径：Polyline 头部几何生成时执行；不得触发 ECS 全量查询。
    static void drawPolylineHead(
        Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
        RenderSnapshot* snapshot, float judgmentLineY, float leftX,
        float singleTrackW, float renderScaleY, double currentAbsY,
        double currentTime, float topY, float bottomY, float noteW, float noteH,
        glm::vec4 colorHead, const Config::EditorConfigView& config,
        entt::entity entity, bool generateHitboxes, HoverPart glowPart,
        int glowSubIndex, const CanvasLaneProjection* laneProjection);

    /// @warning 热路径：Polyline 装饰几何生成时执行；不得触发排序或磁盘读取。
    static void drawPolylineDecoration(
        Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
        RenderSnapshot* snapshot, float judgmentLineY, float leftX,
        float singleTrackW, float renderScaleY, double currentAbsY,
        double currentTime, float topY, float bottomY, float noteW, float noteH,
        glm::vec4 colorHoldEnd, glm::vec4 colorArrow,
        const Config::EditorConfigView& config, entt::entity entity,
        bool generateHitboxes, HoverPart glowPart, int glowSubIndex,
        const CanvasLaneProjection* laneProjection);

    /// @warning 热路径：框选区域几何生成时执行；只处理当前快照中的框选列表。
    static void renderMarqueeBox(Batcher& batcher,
                                 const RenderSnapshot::MarqueeBoxSnapshot& box,
                                 float judgmentLineY, float leftX,
                                 float singleTrackW, float renderScaleY,
                                 const ScrollCache* cache, double renderTime,
                                 float viewportWidth, float viewportHeight);

    /// @param topY 与正式物件共用的源平面上界，允许三维扩展产生负坐标。
    /// @param bottomY 同一画布的源平面下界，不能从判定线位置反推。
    /// @warning 热路径：绘制工具预览时执行；不得提交逻辑命令或访问文件系统。
    static void renderBrushPreview(RenderSnapshot*                 snapshot,
                                   const NoteRenderContext&        ctx,
                                   const Config::EditorConfigView& config,
                                   Batcher& batcher, float judgmentLineY,
                                   float leftX, float singleTrackW,
                                   float renderScaleY, float topY,
                                   float                       bottomY,
                                   const CanvasLaneProjection* laneProjection);
};

}  // namespace MMM::Logic::System
