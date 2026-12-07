#include "common/render/NotePartSizing.h"
// 折线各段读取同一视口配置，避免嵌套绘制重新取得全局配置。
#include "common/render/RenderSnapshot.h"
#include "common/render/TextureID.h"
#include "config/EditorConfigView.h"
#include "config/VisualConfig.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/ecs/system/NoteRenderSystem.h"
#include "logic/ecs/system/ScrollCache.h"
#include "logic/ecs/system/render/Batcher.h"
#include "logic/ecs/system/render/NoteLaneGeometry.h"
#include "logic/ecs/system/render/PolylineCarrierAnchor.h"
#include "logic/ecs/system/render/SkinTextureScale.h"

#include <algorithm>
#include <cmath>

namespace MMM::Logic::System
{

/// @brief 将刚登记的折线点状部件命中框移到最终贴图位置。
/// @param batcher 仍处于当前 Note 绘制阶段的批处理器。
/// @param snapshot 已追加当前部件四点与命中框的快照。
/// @pre 命中框登记紧随单个四边形，顶点与实体身份均来自同一部件。
/// @note 连接体拥有独立端点拾取，只有点贴图在此同步最终位移。
/// @warning 热路径只访问末尾四点，不遍历快照、分配或读取全局配置。
static void offsetLastPartHitbox(const Batcher&  batcher,
                                 RenderSnapshot& snapshot)
{
    // 中心模式维持原有布局框；底边模式只改变框的位置而非命中身份。
    // 实际几何已经完成 Fit 与皮肤倍率计算，不再从源图片尺寸推测半高。
    // 当前顶点和命中框归属同一线程，本函数无需跨线程同步。
    if ( batcher.m_noteTextureOffsetY == 0.0F ) return;
    // 填充和独立缩放已经完成，采用最终纵向边向量同步命中位置。
    const auto base = snapshot.vertices.size() - 4;
    const auto shift =
        ((snapshot.vertices[base].pos.y - snapshot.vertices[base + 3].pos.y) +
         (snapshot.vertices[base + 1].pos.y -
          snapshot.vertices[base + 2].pos.y)) *
        (0.5F * batcher.m_noteTextureOffsetY);
    // 只同步视觉位移，不修改节点身份、时间、轨道或既有拾取尺寸。
    snapshot.hitboxes.back().y += shift;
}

/// @brief 以普通 Note 纹理为基准，换算目标纹理的绘制尺寸。
/// @param snapshot 提供同一图集内的归一化纹理尺寸。
/// @param id 需要换算的主体或装饰纹理。
/// @param baseW 普通 Note 的当前绘制宽度。
/// @param baseH 普通 Note 的当前绘制高度。
/// @return 目标纹理相对尺寸；任一纹理缺失时保留基础尺寸。
/// @pre snapshot 有效，存在的 Note 图集条目宽高为正。
/// @note 基础尺寸已包含用户缩放；返回值不再次乘 noteScaleX/noteScaleY。
/// @note 返回值不含按纹理配置的倍率，Batcher 在填充布局完成后统一应用。
/// @note 拾取与可见性使用单独的缩放后副本，不能将该副本作为绘制实参。
/// @note 缺失纹理时返回尺寸只是布局后备，不意味着对应图集资源已补齐。
/// @note 仅换算几何尺寸，UV 内缩及纹理填充由后续批处理接口负责。
/// @warning 折线逐节点绘制热路径，只查询现有图集，不加载纹理。
static glm::vec2 getDrawSize(RenderSnapshot* snapshot, TextureID id,
                             float baseW, float baseH,
                             const Config::VisualConfig& visual)
{
    // 去掉头部尺寸并换成当前部件的独立尺寸，纹理比例仍由同一图集提供。
    // 折线载体与独立长条可以共用贴图，尺寸身份仍由当前绘制入口确定。
    // 首个节点继续使用 Head，后续节点才读取 PolylineNode。
    // 这样缩放中间节点不会连带改变首节点或末端装饰。
    // 纹理不存在时同样保留独立尺寸后备，不恢复 Head 继承。
    const auto ratio = Common::Render::notePartSizeRatio(
        visual, Common::Render::noteSizePart(id, true));
    baseW *= ratio.x;
    baseH *= ratio.y;
    auto itBase = snapshot->uvMap.find(static_cast<uint32_t>(TextureID::Note));
    if ( itBase == snapshot->uvMap.end() ) return { baseW, baseH };

    auto it = snapshot->uvMap.find(static_cast<uint32_t>(id));
    if ( it == snapshot->uvMap.end() ) return { baseW, baseH };

    // 同一图集的归一化因子相消，直接用 UV 宽高比可保留皮肤的相对尺寸。
    float wRatio = it->second.z / itBase->second.z;
    float hRatio = it->second.w / itBase->second.w;

    return { baseW * wRatio, baseH * hRatio };
}

/// @brief 读取纹理宽高比，缺失纹理时按正方形处理。
/// @param snapshot 当前快照的图集信息。
/// @param id 目标纹理身份。
/// @return UV 宽度除以高度的比例。
/// @pre 已存在条目的高度非零，资源有效性不在此逐帧校验。
/// @note 返回的是纹理比例而非几何比例，横纵用户缩放仍可令图元非等比。
/// @pre 当前图集为等边像素规格，UV 宽高比才能直接用作纹理像素宽高比。
/// @warning 绘制热路径只做图集查找与比例计算。
static float getTexAspect(RenderSnapshot* snapshot, TextureID id)
{
    auto it = snapshot->uvMap.find(static_cast<uint32_t>(id));
    if ( it == snapshot->uvMap.end() ) return 1.0f;
    return it->second.z / it->second.w;
}

/// @brief 获取 Polyline 子物件主体末端时间。
/// @param sub 折线内嵌子物件，时间与持续时间均使用秒。
/// @return Hold 使用持续区间末端，其他类型停留在起点时刻。
/// @pre 时间和时长已由模型校验；本辅助函数不将负时长钳制为零。
/// @warning 热路径：Polyline 几何生成时按子物件调用；保持纯计算，不得分配。
static double getSubCarrierEndTime(const NoteComponent::SubNote& sub)
{
    if ( sub.type == ::MMM::NoteType::HOLD ) {
        return sub.timestamp + sub.duration;
    }
    return sub.timestamp;
}

/// @brief 按主体、节点、头部、装饰的叠放顺序生成一条折线。
/// @param cache 已建立的滚动映射，缺失时不输出图元。
/// @param batcher 接收本次折线图元的批处理器。
/// @param note 具有内嵌子节点的折线组件。
/// @param config 提供物件缩放及节点显示配置。
/// @param snapshot 输出几何与可选拾取框，同时提供图集和交互状态。
/// @param currentAbsY 当前画布的滚动空间锚点。
/// @param currentTime 当前可见性判断时间，单位为秒。
/// @param judgmentLineY 当前时间对应的判定线纵坐标。
/// @param leftX 未提供独立投影时的轨道区左边界。
/// @param topY 可见区域上边界。
/// @param bottomY 可见区域下边界。
/// @param singleTrackW 默认轨宽，用于基础物件尺寸和后备布局。
/// @param renderScaleY 滚动距离到画布纵坐标的缩放。
/// @param colorHead 头部乘色。
/// @param colorHoldBody 主体与连接段乘色。
/// @param colorHoldEnd 长条尾部乘色。
/// @param colorNode 中间节点乘色。
/// @param colorArrow 滑键箭头乘色。
/// @param entity 折线根实体身份，用于擦除反馈和拾取结果。
/// @param generateHitboxes 是否同步写入拾取框。
/// @param glowPart 高亮目标部位，None 表示普通绘制。
/// @param glowSubIndex 高亮节点索引；-1 仅放开主体和中间节点，不匹配头尾装饰。
/// @param laneProjection 可选的独立轨道区域投影，借用期间必须有效。
/// @pre batcher 与 snapshot
/// 指向同一批快照输出，不能混用两个快照的图集与命中框。
/// @note 本函数不清空输出，调用方可在同一快照中继续追加其他物件。
/// @note 高亮筛选与拾取开关独立，额外高亮遍应由调用方关闭拾取以免重复登记。
/// @note 颜色按五类部位传入，不在此重新解析物件元数据覆盖色。
/// @pre currentAbsY 与 cache 属于同一滚动状态，不能把未动画缩放的位置混入。
/// @pre 子节点顺序已由编辑模型维护，此处不按时间排序或修复节点拓扑。
/// @note 子节点地址只在本次调用内借用，不存入输出快照或批处理命令。
/// @pre 几何参数均为同一画布的局部像素坐标，不应加入窗口屏幕偏移。
/// @note 各阶段可以各自提前返回；一个部位被剔除不会取消其余阶段。
/// @note 这里没有单独的最终 flush，剩余批次由外层快照生成流程收尾。
/// @warning 快照生成热路径，不允许在逐节点绘制中引入资源加载或阻塞等待。
void NoteRenderSystem::renderPolyline(
    const ScrollCache* cache, Batcher& batcher, const NoteComponent& note,
    const Config::EditorConfigView& config, RenderSnapshot* snapshot,
    double currentAbsY, double currentTime, float judgmentLineY, float leftX,
    float topY, float bottomY, float singleTrackW, float renderScaleY,
    glm::vec4 colorHead, glm::vec4 colorHoldBody, glm::vec4 colorHoldEnd,
    glm::vec4 colorNode, glm::vec4 colorArrow, entt::entity entity,
    bool generateHitboxes, HoverPart glowPart, int glowSubIndex,
    const CanvasLaneProjection* laneProjection)
{
    if ( !cache ) return;
    // 模拟策略与物件元数据分离：不能为了预览改写时间、HS 或子节点序列。
    // 使用当前画布时间可让主画布和缩略预览各自维持正确的驻留位置。
    const bool simulate = config.visual.simulateAutoplay &&
                          snapshot->isPlaying && !note.m_isDraft;
    // 完成后同时去掉头、身体、节点和装饰，负 Scroll 不能恢复已判定部分。
    // 空折线没有可判定区间；暂停时不应用此门禁。
    // 结束判断在四个绘制阶段之前，防止只隐藏身体而遗留头尾装饰。
    // 单点消隐子选项不影响这里，折线生命周期始终由总开关控制。
    if ( simulate && !note.m_subNotes.empty() &&
         currentTime >= getSubCarrierEndTime(note.m_subNotes.back()) )
        return;

    // 先获得普通 Note 的基础大小，各节点再按所在区域与皮肤纹理比例换算。
    float noteW = singleTrackW * config.visual.noteScaleX;
    // 高度以单轨宽度和普通纹理比例为基准，不随 noteScaleX 二次伸缩。
    float noteH = (singleTrackW / getTexAspect(snapshot, TextureID::Note)) *
                  config.visual.canvasNoteScaleY();

    // 主体先画，后续节点覆盖连接处，避免粗线压住头部和节点纹理。
    drawPolylineBody(batcher,
                     note,
                     cache,
                     snapshot,
                     judgmentLineY,
                     leftX,
                     singleTrackW,
                     renderScaleY,
                     currentAbsY,
                     currentTime,
                     topY,
                     bottomY,
                     noteW,
                     noteH,
                     colorHoldBody,
                     entity,
                     generateHitboxes,
                     glowPart,
                     glowSubIndex,
                     laneProjection,
                     simulate,
                     config);

    // 中间节点使用专用 Node 纹理，与普通头部的皮肤尺寸可以不同。
    drawPolylineNodes(batcher,
                      note,
                      cache,
                      snapshot,
                      judgmentLineY,
                      leftX,
                      singleTrackW,
                      renderScaleY,
                      currentAbsY,
                      currentTime,
                      topY,
                      bottomY,
                      noteW,
                      noteH,
                      colorNode,
                      config,
                      entity,
                      generateHitboxes,
                      glowPart,
                      glowSubIndex,
                      laneProjection);

    // 首节点最后覆盖连接起点；重合时保留可辨识的 Note 头部外观。
    drawPolylineHead(batcher,
                     note,
                     cache,
                     snapshot,
                     judgmentLineY,
                     leftX,
                     singleTrackW,
                     renderScaleY,
                     currentAbsY,
                     currentTime,
                     topY,
                     bottomY,
                     noteW,
                     noteH,
                     colorHead,
                     config,
                     entity,
                     generateHitboxes,
                     glowPart,
                     glowSubIndex,
                     laneProjection);

    // 尾部装饰最后提交，滑键箭头和长条结束线不被主体覆盖。
    drawPolylineDecoration(batcher,
                           note,
                           cache,
                           snapshot,
                           judgmentLineY,
                           leftX,
                           singleTrackW,
                           renderScaleY,
                           currentAbsY,
                           currentTime,
                           topY,
                           bottomY,
                           noteW,
                           noteH,
                           colorHoldEnd,
                           colorArrow,
                           config,
                           entity,
                           generateHitboxes,
                           glowPart,
                           glowSubIndex,
                           laneProjection);
}

/// @brief 绘制子物件自身主体及相邻子物件之间的连接四边形。
/// @param simulateJudgment 播放时裁掉已判定区间，活动连接从判定线接出。
/// @param config 当前快照的填充方式及贴图位置，不读取全局可变配置。
/// @param batcher 图元输出器，保留调用方的裁剪状态。
/// @param note 折线组件，空节点列表不生成主体。
/// @param cache 时间到滚动距离的只读映射。
/// @param snapshot 提供图集、擦除状态并接收拾取框。
/// @param judgmentLineY 画布时间原点的纵坐标。
/// @param leftX 默认轨道区左边界。
/// @param singleTrackW 默认轨道宽度。
/// @param renderScaleY 滚动空间到画布空间的倍率，调用方应保证非零。
/// @param currentAbsY 当前滚动锚点。
/// @param currentTime 载体可见性判断的时间。
/// @param topY 可见范围上边界。
/// @param bottomY 可见范围下边界。
/// @param noteW 普通 Note 基础宽度。
/// @param noteH 普通 Note 基础高度。
/// @param colorHold 主体默认乘色，擦除预览可局部替换。
/// @param entity 根实体，用于将子段拾取归属于同一折线。
/// @param generateHitboxes 是否生成主体命中框。
/// @param glowPart 只有普通绘制或 HoldBody 高亮会输出主体。
/// @param glowSubIndex 限制高亮子段，-1 允许全部。
/// @param laneProjection 独立轨道区投影，未提供时使用默认轨道布局。
/// @pre cache 和 snapshot 有效，横向主体纹理存在时普通 Note
/// 参考纹理也必须存在。
/// @note 可见性筛选决定是否提交整个子段，不等同于把每个顶点裁到视口边界。
/// @note 本体和其后过渡段共享当前节点的高亮筛选索引，不能按绘制命令序号解释。
/// @note 过渡段输出一块连接四边形，不在这里按中途时间线事件拆成多个段。
/// @pre 子节点数量及轨道端点加法应在整数索引范围内，渲染不承担溢出恢复。
/// @note 拾取的子索引描述模型位置，不能因某段离屏而压缩重新编号。
/// @warning 逐折线快照热路径，复用滚动和图集缓存，不扫描其他实体。
void NoteRenderSystem::drawPolylineBody(
    Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
    RenderSnapshot* snapshot, float judgmentLineY, float leftX,
    float singleTrackW, float renderScaleY, double currentAbsY,
    double currentTime, float topY, float bottomY, float noteW, float noteH,
    glm::vec4 colorHold, entt::entity entity, bool generateHitboxes,
    HoverPart glowPart, int glowSubIndex,
    const CanvasLaneProjection* laneProjection, bool simulateJudgment,
    const Config::EditorConfigView& config)
{
    if ( note.m_subNotes.empty() ) return;
    // 非主体部位的高亮调用不生成连接几何，避免背景主体参与节点光晕叠加。
    if ( glowPart != HoverPart::None && glowPart != HoverPart::HoldBody )
        return;

    // 根头部在自动播放时也会移动到活动载体，因此驻留起点沿用同一贴图。
    // 资源身份只在本函数入口取一次，后续节点不重复查询缺省头部。
    // 旧皮肤没有 HoldHead 时回退 Note，连接点与头部绘制遵循同一规则。
    const auto rootHeadTexture =
        snapshot->uvMap.contains(static_cast<uint32_t>(TextureID::HoldHead))
            ? TextureID::HoldHead
            : TextureID::Note;
    /// @brief 计算连接点最终视觉中心，兼容不同轨道尺寸、倍率和填充留白。
    /// @warning 每个可见端点仅做常量尺寸换算，不改动节点时间或读取资源。
    // 连接端点依照所连接贴片的最终中心计算，独立尺寸不会造成接缝。
    // 中间节点和箭头仍遵循原头部定位规则，不借此改变谱面时刻。
    // 中心或底边定位只决定接点位置，不把接点高度当成 Body 尺寸。
    // Body 的两轴尺寸随后独立换算，纵段和横段各取有效横截面。
    // 高亮遍复用同一函数，不能让普通图元与发光轮廓大小不一致。
    const auto centerShift = [&](TextureID               texture,
                                 const NoteLaneGeometry& lane) {
        // 中间节点与箭头共用参考头部中心，不能按各自较小的高度单独移位。
        // 保留各部件自己的外观尺寸，同刻横段才能继续保持水平。
        if ( texture == TextureID::Node ||
             texture == TextureID::FlickArrowLeft ||
             texture == TextureID::FlickArrowRight )
            texture = rootHeadTexture;
        const auto size =
            getDrawSize(
                snapshot, texture, lane.noteW, lane.noteH, config.visual) *
            skinTextureScale(texture);
        return noteTextureCenterShiftY(texture,
                                       size.x,
                                       size.y,
                                       getTexAspect(snapshot, texture),
                                       config.visual.noteFillMode,
                                       config.visual.noteTexturePosition);
    };

    for ( size_t i = 0; i < note.m_subNotes.size(); ++i ) {
        // 部位高亮只生成目标子段，避免一处悬浮令整条折线主体重复叠亮。
        if ( glowPart != HoverPart::None && glowSubIndex != -1 &&
             glowSubIndex != static_cast<int>(i) ) {
            continue;
        }

        const auto& sub = note.m_subNotes[i];

        // 子节点时间是绝对谱面时间，不需要再次加上折线根组件的 timestamp。
        // Jump 兼容只替换查询累计位移的端点，HS 继续使用原始载体的时刻。
        const double subAnchor         = polylineCarrierAnchor(note, i);
        double       displayDeltaStart = cache->getDisplayDelta(
            polylineProjectionTime(note, *cache, sub.timestamp),
            currentAbsY,
            subAnchor);
        // 时间端点与 HS 锚点分开传递，长条末端仍继承头部的载体缩放。
        const double subEndTime       = getSubCarrierEndTime(sub);
        const double subEndAnchorTime = subAnchor;
        double       displayDeltaEnd  = cache->getDisplayDelta(
            polylineProjectionTime(note, *cache, subEndTime),
            currentAbsY,
            subEndAnchorTime);

        // 可见性函数接收滚动距离，先将画布上下界反解到相同单位。
        double maxDelta =
            (judgmentLineY - topY) / static_cast<double>(renderScaleY);
        double minDelta =
            (judgmentLineY - bottomY) / static_cast<double>(renderScaleY);
        const auto startLane = resolveNoteLaneGeometry(
            sub.trackIndex, laneProjection, leftX, singleTrackW, noteW, noteH);
        // 滑键横向延伸改变后续连接的出发轨道，普通节点与 Hold 留在原轨。
        const std::int32_t subEndTrack = sub.type == ::MMM::NoteType::FLICK
                                             ? sub.trackIndex + sub.dtrack
                                             : sub.trackIndex;
        const auto         endLane     = resolveNoteLaneGeometry(
            subEndTrack, laneProjection, leftX, singleTrackW, noteW, noteH);
        // 未判定首点使用根头部，其余静态节点采用 Node，不能复用首点高度。
        // 中间 Hold 的尾部是连接体的虚拟接点，沿用 Node 中心与过渡段衔接。
        // 最终 Hold 则连接独立 HoldEnd，使最后一个可见尾贴图不会露出底部短线。
        const auto startTexture = i == 0 ? rootHeadTexture : TextureID::Node;
        auto       endTexture =
            sub.type == ::MMM::NoteType::HOLD
                ? (i + 1 == note.m_subNotes.size() ? TextureID::HoldEnd
                                                   : TextureID::Node)
                : startTexture;
        if ( sub.type == ::MMM::NoteType::FLICK ) {
            // 换位后的草稿轨编号与 X 方向相反，必须根据实际端点选纹理。
            endTexture = endLane.centerX() < startLane.centerX()
                             ? TextureID::FlickArrowLeft
                             : TextureID::FlickArrowRight;
            // 同刻接入的 Hold 节点是横滑实际可见终点，两种 Body
            // 必须共用它的中心。
            if ( i + 1 < note.m_subNotes.size() ) {
                const auto& next = note.m_subNotes[i + 1];
                if ( next.type == ::MMM::NoteType::HOLD &&
                     std::abs(next.timestamp - sub.timestamp) <= 1e-7 &&
                     next.trackIndex == subEndTrack )
                    endTexture = TextureID::Node;
            }
        }

        // 将较高端点的纹理高度换回滚动单位，为临近视口边缘的载体留出余量。
        // 横向主体独立倍率会增加厚度；竖向主体的倍率不改变时间跨度。
        const float bodyHeight =
            getDrawSize(snapshot,
                        TextureID::HoldBodyHorizontal,
                        startLane.noteW,
                        startLane.noteH,
                        config.visual)
                .y *
            skinTextureScale(TextureID::HoldBodyHorizontal);
        // 底边定位会整体上移端点，门禁余量必须包含移动后仍露在视口内的主体。
        // 中心模式位移为零，继续沿用原有基础高度和横向 Body 厚度余量。
        const double padDelta =
            std::max({ startLane.noteH,
                       endLane.noteH,
                       bodyHeight,
                       2.0F * std::abs(centerShift(startTexture, startLane)),
                       2.0F * std::abs(centerShift(endTexture, endLane)) }) /
            static_cast<double>(renderScaleY);

        // 只有正在判定的载体需要绕过原始端点剔除：其新起点固定在判定线。
        // 尚未开始的远处载体仍保留原有门禁，避免巨大 Jump 跨屏生成主体。
        // 竖段本体和到下一节点的连接属于不同时间区间，共用外层可见性入口。
        // 延伸到下一节点的时间上界，保证本体已结束时仍可绘制活动斜段。
        const double activeEnd =
            i + 1 < note.m_subNotes.size()
                ? std::max(subEndTime, note.m_subNotes[i + 1].timestamp)
                : subEndTime;
        const bool active = simulateJudgment && currentTime >= sub.timestamp &&
                            currentTime < activeEnd;
        if ( !active &&
             !NoteRenderSystem::isCarrierVisible(sub.timestamp,
                                                 subEndTime,
                                                 currentTime,
                                                 displayDeltaStart,
                                                 displayDeltaEnd,
                                                 maxDelta + padDelta,
                                                 minDelta - padDelta) ) {
            continue;
        }

        float subStartY = judgmentLineY -
                          static_cast<float>(displayDeltaStart) * renderScaleY;

        // 自身主体与过渡连接分别生成：普通节点无本体，但仍可连接下一节点。
        if ( sub.type == ::MMM::NoteType::FLICK && sub.dtrack != 0 &&
             (!simulateJudgment || currentTime < sub.timestamp) ) {
            auto itBodyH = snapshot->uvMap.find(
                static_cast<uint32_t>(TextureID::HoldBodyHorizontal));
            if ( itBodyH != snapshot->uvMap.end() ) {
                // 横向主体的厚度沿用起始轨尺寸，长度则由两端真实中心距离决定。
                const float drawH =
                    startLane.noteH *
                    Common::Render::notePartSizeRatio(
                        config.visual, Config::NoteSizePart::PolylineBody)
                        .y *
                    (itBodyH->second.w /
                     snapshot->uvMap.at(uint32_t(TextureID::Note)).w);
                // 连接体跨越两个真实轨道中心，独立区域间隙也属于连接范围。
                const float drawW =
                    std::abs(endLane.centerX() - startLane.centerX());
                // 向左滑动也使用正宽度矩形，方向信息交给末端箭头表示。
                const float bodyX =
                    std::min(startLane.centerX(), endLane.centerX());

                glm::vec4 finalBodyColor = colorHold;
                // 擦除反馈降低原透明度并改红，只影响命中的节点或整条折线。
                if ( snapshot->erasingEntities.count(entity) &&
                     (snapshot->erasingSubIndex == static_cast<int>(i) ||
                      snapshot->erasingSubIndex == -1) ) {
                    finalBodyColor = { 1.0f, 0.2f, 0.2f, colorHold.a * 0.5f };
                }

                // 横段共享起点视觉中心，终轨贴图高度不能改变横段方向。
                // Fit 留白不属于连接对象，必须取图像中心而非外层布局框中心。
                const float headY =
                    subStartY + centerShift(startTexture, startLane);
                const float endY   = headY;
                const float leftY  = sub.dtrack < 0 ? endY : headY;
                const float rightY = sub.dtrack < 0 ? headY : endY;
                const float bodyH  = std::max(drawH, 1.5F);
                // 最小厚度在皮肤倍率之前应用，与原 pushQuad 的限制一致。
                batcher.setTexture(TextureID::HoldBodyHorizontal);
                // 四角以可见连接点为中心，仅由 Batcher
                // 缩放厚度，不再整体底边偏移。
                batcher.pushFreeQuad({ bodyX, leftY + bodyH * 0.5F },
                                     { bodyX + drawW, rightY + bodyH * 0.5F },
                                     { bodyX + drawW, rightY - bodyH * 0.5F },
                                     { bodyX, leftY - bodyH * 0.5F },
                                     finalBodyColor);

                if ( generateHitboxes && entity != entt::null ) {
                    // 同一根实体和子索引保留编辑身份，AABB
                    // 同步两端高度及最终厚度。
                    // 横段两端高度相同，拾取高度仅包含最终主体厚度。
                    // 子索引继续指向横段本体，补偿不改变拖动与撤销的对象。
                    // 原始时轨坐标继续由组件保存，不以视觉 AABB 反写节点位置。
                    const float hitH =
                        bodyH * skinTextureScale(TextureID::HoldBodyHorizontal);
                    snapshot->hitboxes.push_back(
                        { entity,
                          HoverPart::HoldBody,
                          static_cast<int>(i),
                          bodyX,
                          std::min(leftY, rightY) - hitH * 0.5F,
                          drawW,
                          std::abs(leftY - rightY) + hitH });
                    // 直接发布生成几何的部件身份，UI 只消费值快照。
                    // 不让画布为识别折线身体再访问逻辑线程的 ECS。
                    snapshot->hitboxes.back().renderSizePart =
                        Config::NoteSizePart::PolylineBody;
                }
            }
        } else if ( sub.type == ::MMM::NoteType::HOLD && sub.duration > 0 &&
                    (!simulateJudgment || currentTime < subEndTime) ) {
            // 零时长 Hold 不输出竖直主体，仍可由节点和装饰阶段表现端点。
            const glm::vec2 bodySize = getDrawSize(snapshot,
                                                   TextureID::HoldBodyVertical,
                                                   startLane.noteW,
                                                   startLane.noteH,
                                                   config.visual);
            // 长条主体宽度来自纹理相对比例，不以整条轨道宽度直接填满。
            const float bodyX =
                startLane.leftX + (startLane.width - bodySize.x) * 0.5F;

            glm::vec4 finalBodyColor = colorHold;
            if ( snapshot->erasingEntities.count(entity) &&
                 (snapshot->erasingSubIndex == static_cast<int>(i) ||
                  snapshot->erasingSubIndex == -1) ) {
                finalBodyColor = { 1.0f, 0.2f, 0.2f, colorHold.a * 0.5f };
            }

            batcher.setTexture(TextureID::HoldBodyVertical);
            // 本体的两个横向边缘共享宽度，纵向端点由各自的显示距离决定。
            float sy = judgmentLineY -
                       static_cast<float>(displayDeltaStart) * renderScaleY;
            float ey = judgmentLineY -
                       static_cast<float>(displayDeltaEnd) * renderScaleY;
            // 按住当前竖段后，起点固定在判定线，尾部越线时压缩为零长度。
            // 钳制只发生在当前已判定的载体，未来载体仍保留反向几何。
            // 不把终点距离取绝对值，否则负 Scroll 会被错误翻转成向前延长。
            if ( simulateJudgment && currentTime >= sub.timestamp ) {
                sy = judgmentLineY;
                ey = std::min(ey, judgmentLineY);
            }
            // 暂停时接入本节点中心；活动时跟随移动的根头部，而非隐藏的 Node。
            // 头尾各自填充之后再偏移，连接体宽度和原始投影顺序均不参与补偿。
            // 本体尾部使用与下一过渡段相同的资源身份，避免同一接点上下错开。
            const bool holding =
                simulateJudgment && currentTime >= sub.timestamp;
            sy += centerShift(holding ? rootHeadTexture : startTexture,
                              startLane);
            ey += centerShift(endTexture, endLane);
            // 补偿后再检查活动段终点，防止不同半高造成判定线下方的反向短段。
            if ( holding ) ey = std::min(ey, sy);
            // 自由四边形保留首尾投影顺序，不假定时间增加时 Y 一定减小。
            batcher.pushFreeQuad({ bodyX, sy },
                                 { bodyX + bodySize.x, sy },
                                 { bodyX + bodySize.x, ey },
                                 { bodyX, ey },
                                 finalBodyColor);

            if ( generateHitboxes && entity != entt::null ) {
                // 投影上下顺序可能反转，命中框统一使用较小 Y 与非负高度。
                // 拾取包络跟随补偿后的显示端点，不以显示坐标反写持续时间。
                float       hitY = std::min(sy, ey);
                float       hitH = std::abs(sy - ey);
                const float hitW =
                    bodySize.x * skinTextureScale(TextureID::HoldBodyVertical);
                // 命中范围与 Batcher 的横截面缩放一致，不延长持有区间。
                snapshot->hitboxes.push_back(
                    { entity,
                      HoverPart::HoldBody,
                      static_cast<int>(i),
                      startLane.centerX() - hitW * 0.5F,
                      hitY,
                      hitW,
                      hitH });
                snapshot->hitboxes.back().renderSizePart =
                    Config::NoteSizePart::PolylineBody;
            }
        }

        // 过渡 Body (连接当前子物件末尾到下一个子物件开头)
        if ( i + 1 < note.m_subNotes.size() ) {
            // 只连接相邻数组项，不跳过中间节点寻找另一个可见节点。
            // 锚点按虚拟对象归属决定，不能简单用下一节点的发生时间。
            const auto& next = note.m_subNotes[i + 1];
            // 已到达下一节点的连接体不再显示，但下一载体仍在下一轮处理。
            if ( simulateJudgment && currentTime >= next.timestamp ) continue;
            // 同时刻的新竖段是另一虚拟载体，HS 跳变不能被画成跨屏连接线。
            // rmslideEXF 将竖段末尾横线绘制在前一虚拟对象内；
            // 下一对象重新采样 HS，因此两者在空间上不一定相接。
            // 这里保留时间拓扑供编辑使用，但不为视觉间隙补造主体。
            // 只跳过连接阶段，下一轮仍正常绘制下一载体自身。
            // 相同 HS 时两端重合，这条零长度连接原本也不提供可见面积。
            if ( sub.type == ::MMM::NoteType::FLICK &&
                 next.type == ::MMM::NoteType::HOLD &&
                 std::abs(sub.timestamp - next.timestamp) <= 1e-7 )
                continue;
            const double    nextAnchor = polylineCarrierAnchor(note, i + 1);
            const auto      nextLane = resolveNoteLaneGeometry(next.trackIndex,
                                                               laneProjection,
                                                               leftX,
                                                               singleTrackW,
                                                               noteW,
                                                               noteH);
            const glm::vec2 curBodySize =
                getDrawSize(snapshot,
                            TextureID::HoldBodyVertical,
                            endLane.noteW,
                            endLane.noteH,
                            config.visual);
            const glm::vec2 nextBodySize =
                getDrawSize(snapshot,
                            TextureID::HoldBodyVertical,
                            nextLane.noteW,
                            nextLane.noteH,
                            config.visual);
            // 两端分别按所在区域计算宽度，跨独立轨宽区域时允许形成梯形连接。
            const float curBodyX =
                endLane.leftX + (endLane.width - curBodySize.x) * 0.5F;
            const float nextBodyX =
                nextLane.leftX + (nextLane.width - nextBodySize.x) * 0.5F;

            glm::vec4 finalTransColor = colorHold;
            // 当前与下一端不插值两种乘色，整个连接段统一使用主体色。
            // 过渡段可由起段主体或到达节点擦除；首段身体只标红首条连接。
            if ( snapshot->erasingEntities.count(entity) &&
                 (snapshot->erasingSubIndex == static_cast<int>(i) ||
                  snapshot->erasingSubIndex == static_cast<int>(i + 1) ||
                  snapshot->erasingSubIndex == -1) ) {
                finalTransColor = { 1.0f, 0.2f, 0.2f, colorHold.a * 0.5f };
            }

            batcher.setTexture(TextureID::HoldBodyVertical);

            // 同一时间的相邻节点仍保留连接请求，不在这里按时长删除拓扑边。
            // 过渡从载体结束处接出：Hold 要跳过自身持续区间，Flick
            // 已完成横向位移。
            const double tStart = subEndTime;
            const double tEnd   = next.timestamp;

            float sy = judgmentLineY -
                       static_cast<float>(displayDeltaEnd) * renderScaleY;
            float ey =
                judgmentLineY - static_cast<float>(cache->getDisplayDelta(
                                    polylineProjectionTime(note, *cache, tEnd),
                                    currentAbsY,
                                    nextAnchor)) *
                                    renderScaleY;

            float x1 = curBodyX;
            float x2 = nextBodyX;

            // 活动斜段沿时间插值横向位置；仅固定纵向判定线，不修改 HS 锚点。
            // 起点宽度同步插值，独立轨道布局下也能与剩余梯形连续相接。
            // 时间截断独立于滚动积分；Jump 和停卷轴不改变横向判定进度。
            // 未开始的连接仍使用原始端点，保留编辑器已有变速投影语义。
            float startWidth = curBodySize.x;
            if ( simulateJudgment && currentTime >= tStart && tEnd > tStart ) {
                const float progress = static_cast<float>(
                    (currentTime - tStart) / (tEnd - tStart));
                x1         = std::lerp(x1, x2, progress);
                startWidth = std::lerp(startWidth, nextBodySize.x, progress);
                sy         = judgmentLineY;
                ey         = std::min(ey, judgmentLineY);
            }
            // 过渡连接与本体共用当前尾接点，下一节点则按 Node 的实际中心接入。
            // 活动过渡的起点改为驻留根头部，轨宽随横向时间插值保持连续。
            // 只修改局部轨道尺寸副本，不改已发布的独立轨道投影。
            // 静态段按自身末点贴图取偏移，不能把动画驻留头的高度用于未来节点。
            const bool activeTransition =
                simulateJudgment && currentTime >= tStart && tEnd > tStart;
            if ( activeTransition ) {
                const float progress = static_cast<float>(
                    (currentTime - tStart) / (tEnd - tStart));
                auto activeLane = endLane;
                activeLane.noteW =
                    std::lerp(endLane.noteW, nextLane.noteW, progress);
                activeLane.noteH =
                    std::lerp(endLane.noteH, nextLane.noteH, progress);
                sy += centerShift(rootHeadTexture, activeLane);
            } else {
                // Flick 尾接点与自身横段共用起点参考中心，其他尾部按各自尺寸。
                sy += sub.type == ::MMM::NoteType::FLICK
                          ? centerShift(startTexture, startLane)
                          : centerShift(endTexture, endLane);
            }
            ey += centerShift(TextureID::Node, nextLane);
            if ( activeTransition ) ey = std::min(ey, sy);
            // 两端各用自己的宽度和横坐标，不能退化成覆盖整段包围盒的矩形。
            batcher.pushFreeQuad({ x1, sy },
                                 { x1 + startWidth, sy },
                                 { x2 + nextBodySize.x, ey },
                                 { x2, ey },
                                 finalTransColor);

            if ( generateHitboxes && entity != entt::null ) {
                // 拾取采用连接段轴对齐包围盒，不将斜四边形直接作为命中形状。
                // 因而盒内空白区域也可能命中，精确多边形拾取不由本函数提供。
                const float bodyScale =
                    skinTextureScale(TextureID::HoldBodyVertical);
                // 每个端点的轨宽可以不同，因此必须先求两端半宽再求并集。
                // 斜段两端宽度分别围绕各自中心伸缩，不能缩放整段 AABB
                // 的横向跨度。
                const float currentHalfWidth = curBodySize.x * bodyScale * 0.5F;
                const float nextHalfWidth = nextBodySize.x * bodyScale * 0.5F;
                const float xmin =
                    std::min(endLane.centerX() - currentHalfWidth,
                             nextLane.centerX() - nextHalfWidth);
                // 右界要比较各端点加自身宽度，不能用左界差加某一端宽度代替。
                const float xmax =
                    std::max(endLane.centerX() + currentHalfWidth,
                             nextLane.centerX() + nextHalfWidth);
                float ymin = std::min(sy, ey);
                float ymax = std::max(sy, ey);
                snapshot->hitboxes.push_back({ entity,
                                               HoverPart::HoldBody,
                                               static_cast<int>(i),
                                               xmin,
                                               ymin,
                                               xmax - xmin,
                                               ymax - ymin });
                snapshot->hitboxes.back().renderSizePart =
                    Config::NoteSizePart::PolylineBody;
            }
        }
    }
}

/// @brief 绘制除首节点之外的折线节点及可选拾取框。
/// @param batcher 节点几何输出器。
/// @param note 内嵌节点所属的折线组件。
/// @param cache 节点时间的滚动映射，调用方保证有效。
/// @param snapshot 图集、擦除状态与拾取结果所在快照。
/// @param judgmentLineY 当前时间的纵向画布锚点。
/// @param leftX 后备轨道布局左边界。
/// @param singleTrackW 后备轨道宽度。
/// @param renderScaleY 滚动距离的显示倍率，需非零。
/// @param currentAbsY 当前画布的滚动空间锚点。
/// @param currentTime 节点可见性判断时间。
/// @param topY 可见区域上边界。
/// @param bottomY 可见区域下边界。
/// @param noteW 普通 Note 参考宽度。
/// @param noteH 普通 Note 参考高度。
/// @param colorNode 节点默认乘色。
/// @param config 节点纹理的填充模式设置。
/// @param entity 拾取与擦除反馈所属根实体。
/// @param generateHitboxes 是否输出节点命中框。
/// @param glowPart 只接受普通绘制或 PolylineNode 高亮。
/// @param glowSubIndex 高亮节点索引，-1 表示不限中间节点。
/// @param laneProjection 可选独立轨道投影，保持节点与所在区域尺寸一致。
/// @note 首节点由头部阶段单独使用 Note 纹理绘制，不在这里重复提交。
/// @note 中间节点的类型不改变 Node 纹理选择，持续区间由主体阶段负责。
/// @note 仅一个子节点的折线不进入本阶段，由头部及可选尾部阶段处理。
/// @note 节点的可见性独立判断，主体不可见并不直接阻止该节点阶段执行。
/// @pre 传入的参考尺寸与投影对象使用相同的玩家轨宽基准。
/// @warning 逐折线渲染热路径，只读取缓存与组件，不修改节点数据。
void NoteRenderSystem::drawPolylineNodes(
    Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
    RenderSnapshot* snapshot, float judgmentLineY, float leftX,
    float singleTrackW, float renderScaleY, double currentAbsY,
    double currentTime, float topY, float bottomY, float noteW, float noteH,
    glm::vec4 colorNode, const Config::EditorConfigView& config,
    entt::entity entity, bool generateHitboxes, HoverPart glowPart,
    int glowSubIndex, const CanvasLaneProjection* laneProjection)
{
    if ( note.m_subNotes.empty() ) return;
    if ( glowPart != HoverPart::None && glowPart != HoverPart::PolylineNode )
        return;

    // Node 的中心由根头部定位；关闭批处理器的自身底边位移，防止重复偏移。
    const NoteTexturePositionScope nodePositionScope(
        batcher, Config::NoteTexturePosition::Center);
    const auto rootHeadTexture =
        snapshot->uvMap.contains(static_cast<uint32_t>(TextureID::HoldHead))
            ? TextureID::HoldHead
            : TextureID::Note;

    // 首节点由单独阶段绘制；遍历索引仍保持原节点序号以对应编辑命令。
    for ( size_t i = 1; i < note.m_subNotes.size(); ++i ) {
        if ( glowPart != HoverPart::None && glowSubIndex != -1 &&
             glowSubIndex != static_cast<int>(i) ) {
            continue;
        }

        const auto& sub = note.m_subNotes[i];
        // 中间节点经过判定后由活动头部接替，防止倒退时留下重复节点。
        if ( config.visual.simulateAutoplay && snapshot->isPlaying &&
             !note.m_isDraft && currentTime >= sub.timestamp )
            continue;
        // 紧随横段的 Hold 起点圆点表示横段的另一端，不是新虚拟载体的头部。
        // 竖段主体仍用自己的 HS；这里只让横段两端装饰留在同一条水平线上。
        // 拾取框随后复用相同位置，避免可见圆点与可点击区域分离。
        // 索引仍指向原 Hold，拖动语义和撤销命令身份不随装饰投影变化。
        const auto& previous = note.m_subNotes[i - 1];
        const bool  isFlickEnd =
            sub.type == ::MMM::NoteType::HOLD &&
            previous.type == ::MMM::NoteType::FLICK &&
            std::abs(previous.timestamp - sub.timestamp) <= 1e-7;
        const double nodeAnchor =
            polylineCarrierAnchor(note, isFlickEnd ? i - 1 : i);
        double displayDeltaStart = cache->getDisplayDelta(
            polylineProjectionTime(note, *cache, sub.timestamp),
            currentAbsY,
            nodeAnchor);
        // 节点是单时刻载体，两端距离相等仍需保留纹理高度的可见性余量。
        double displayDeltaEnd = displayDeltaStart;

        double maxDelta =
            (judgmentLineY - topY) / static_cast<double>(renderScaleY);
        double minDelta =
            (judgmentLineY - bottomY) / static_cast<double>(renderScaleY);
        const auto lane = resolveNoteLaneGeometry(
            sub.trackIndex, laneProjection, leftX, singleTrackW, noteW, noteH);
        const glm::vec2 nodeSize = getDrawSize(
            snapshot, TextureID::Node, lane.noteW, lane.noteH, config.visual);
        const glm::vec2 hitSize = nodeSize * skinTextureScale(TextureID::Node);
        // 定位依据与 Body 接点一致，Fit 留白和独立头部倍率均在这里换算。
        const auto  headSize = getDrawSize(snapshot,
                                           rootHeadTexture,
                                           lane.noteW,
                                           lane.noteH,
                                           config.visual) *
                               skinTextureScale(rootHeadTexture);
        const float centerShift =
            noteTextureCenterShiftY(rootHeadTexture,
                                    headSize.x,
                                    headSize.y,
                                    getTexAspect(snapshot, rootHeadTexture),
                                    config.visual.noteFillMode,
                                    config.visual.noteTexturePosition);
        // 余量同时包含节点尺寸和参考头部位移，不能只按较小节点提前剔除。
        const double padDelta =
            std::max(lane.noteH, hitSize.y + 2.0F * std::abs(centerShift)) /
            static_cast<double>(renderScaleY);

        // 剔除先读取最终节点高度，放大后仍覆盖视口边缘的贴片不能提前消失。
        if ( !NoteRenderSystem::isCarrierVisible(sub.timestamp,
                                                 sub.timestamp,
                                                 currentTime,
                                                 displayDeltaStart,
                                                 displayDeltaEnd,
                                                 maxDelta + padDelta,
                                                 minDelta - padDelta) ) {
            continue;
        }

        float subStartY = judgmentLineY -
                          static_cast<float>(displayDeltaStart) * renderScaleY +
                          centerShift;
        // Node 纹理可宽于轨道，围绕轨中心扩展而非固定左边缘。
        const float nodeX = lane.leftX + (lane.width - nodeSize.x) * 0.5F;

        // 擦除反馈是局部副本，不修改传入颜色或影响后面节点的默认乘色。
        glm::vec4 finalNodeColor = colorNode;
        if ( snapshot->erasingEntities.count(entity) &&
             (snapshot->erasingSubIndex == static_cast<int>(i) ||
              snapshot->erasingSubIndex == -1) ) {
            finalNodeColor = { 1.0f, 0.2f, 0.2f, colorNode.a * 0.5f };
        }

        batcher.setTexture(TextureID::Node);
        // 物件填充模式只交给图元生成器处理，不改变节点的节奏时间或轨号。
        batcher.pushFilledQuad(
            nodeX,
            subStartY + nodeSize.y * 0.5f,
            nodeSize.x,
            nodeSize.y,
            { getTexAspect(snapshot, TextureID::Node), 1.0f },
            config.visual.noteFillMode,
            finalNodeColor);

        // 拾取框使用节点外接矩形，不随 Fit 留白缩到实际纹理不透明区域。
        if ( generateHitboxes && entity != entt::null ) {
            // 一个可见节点对应一个框，不把其后连接体合并成同一拾取区域。
            // 缩放围绕轨道、时间中心展开；沿用原始左上角会让框单向漂移。
            snapshot->hitboxes.push_back({ entity,
                                           HoverPart::PolylineNode,
                                           static_cast<int>(i),
                                           lane.centerX() - hitSize.x * 0.5F,
                                           subStartY - hitSize.y * 0.5f,
                                           hitSize.x,
                                           hitSize.y });
            snapshot->hitboxes.back().renderSizePart =
                Config::NoteSizePart::PolylineNode;
            // 命中框已使用补偿后的中心，不再叠加 Node 自身高度偏移。
        }
    }
}

/// @brief 在第一个内嵌节点的位置绘制折线头部。
/// @param batcher 头部图元输出器。
/// @param note 折线组件，首内嵌节点才是实际头部定位来源。
/// @param cache 已建立的滚动映射。
/// @param snapshot 纹理及交互状态来源，同时接收拾取框。
/// @param judgmentLineY 当前时间对应的画布纵坐标。
/// @param leftX 默认轨道区起点。
/// @param singleTrackW 默认轨道宽度。
/// @param renderScaleY 滚动到像素空间的非零倍率。
/// @param currentAbsY 滚动空间原点。
/// @param currentTime 头部的可见性判断时间。
/// @param topY 可见区域上边界。
/// @param bottomY 可见区域下边界。
/// @param noteW 普通头部的参考宽度。
/// @param noteH 普通头部的参考高度。
/// @param colorHead 头部乘色。
/// @param config 普通 Note 纹理的填充模式。
/// @param entity 根实体标识，不为首节点另造实体。
/// @param generateHitboxes 是否生成首节点命中框。
/// @param glowPart 高亮时必须为 PolylineNode，而非普通音符的 Head。
/// @param glowSubIndex 高亮时必须明确指向首节点 0。
/// @param laneProjection 首节点轨道的可选独立投影。
/// @note 头部命中仍编码为 PolylineNode/0，交互端据此访问内嵌节点。
/// @note 无实体身份的预览仍可输出图元，但不会产生可编辑的拾取记录。
/// @note 第一个节点的类型不改变头部纹理；Hold 或 Flick 头也使用普通 Note。
/// @note 头部高亮要求明确索引 0，和中间节点允许 -1 的筛选规则不同。
/// @warning 渲染热路径通过二分定位活动节点，不分配、不修改折线组件。
void NoteRenderSystem::drawPolylineHead(
    Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
    RenderSnapshot* snapshot, float judgmentLineY, float leftX,
    float singleTrackW, float renderScaleY, double currentAbsY,
    double currentTime, float topY, float bottomY, float noteW, float noteH,
    glm::vec4 colorHead, const Config::EditorConfigView& config,
    entt::entity entity, bool generateHitboxes, HoverPart glowPart,
    int glowSubIndex, const CanvasLaneProjection* laneProjection)
{
    if ( glowPart != HoverPart::None &&
         !(glowPart == HoverPart::PolylineNode && glowSubIndex == 0) )
        return;

    if ( note.m_subNotes.empty() ) return;

    // 根组件时间可承担容器语义；绘制实际头部使用首节点自身的时间与轨道。
    const auto& firstSub = note.m_subNotes.front();

    double displayDeltaStart = cache->getDisplayDelta(
        polylineProjectionTime(note, *cache, firstSub.timestamp),
        currentAbsY,
        firstSub.timestamp);
    // 只判断头部时刻可见性；首节点为 Hold 也不让其尾部替头部保活。
    const bool holding = config.visual.simulateAutoplay &&
                         snapshot->isPlaying && !note.m_isDraft &&
                         currentTime >= firstSub.timestamp;
    // 驻留头用零显示差，不能把 currentTime 当成新的 HS 锚点重算原节点。
    // 零差也让下方空间门禁保留活动头，即使旧起点早已远离视口。
    if ( holding ) displayDeltaStart = 0.0;
    double displayDeltaEnd = displayDeltaStart;

    double maxDelta =
        (judgmentLineY - topY) / static_cast<double>(renderScaleY);
    double minDelta =
        (judgmentLineY - bottomY) / static_cast<double>(renderScaleY);
    auto lane = resolveNoteLaneGeometry(
        firstSub.trackIndex, laneProjection, leftX, singleTrackW, noteW, noteH);
    // 活动头沿折线时间拓扑移动到当前轨道；二分定位避免每帧额外全段扫描。
    // Hold 自身持续期间固定轨道，过渡段才在两个端点中心之间移动。
    if ( holding ) {
        const auto next = std::upper_bound(
            note.m_subNotes.begin(),
            note.m_subNotes.end(),
            currentTime,
            [](double time, const auto& sub) { return time < sub.timestamp; });
        // holding 已保证时间不早于首节点，因此 upper_bound 的前项始终存在。
        // 同刻横滑和竖段取最后一项，使头部落在横滑完成后的轨道。
        const auto& active = *(next - 1);
        const auto  track =
            active.trackIndex +
            (active.type == ::MMM::NoteType::FLICK ? active.dtrack : 0);
        lane = resolveNoteLaneGeometry(
            track, laneProjection, leftX, singleTrackW, noteW, noteH);
        const double start = getSubCarrierEndTime(active);
        if ( next != note.m_subNotes.end() && currentTime > start &&
             next->timestamp > start ) {
            const auto  destination = resolveNoteLaneGeometry(next->trackIndex,
                                                              laneProjection,
                                                              leftX,
                                                              singleTrackW,
                                                              noteW,
                                                              noteH);
            const float progress    = static_cast<float>(
                (currentTime - start) / (next->timestamp - start));
            // 只改变观察用几何副本，不改变节点轨号或领域投影缓存。
            // 头部中心与活动连接体起边采用同一时间比例，避免换轨时脱节。
            lane.leftX += (destination.centerX() - lane.centerX()) * progress;
        }
    }
    // 同一纹理决定可见性和命中倍率；原始尺寸仍留给 Batcher 统一缩放。
    const auto headTexture =
        snapshot->uvMap.contains(static_cast<uint32_t>(TextureID::HoldHead))
            ? TextureID::HoldHead
            : TextureID::Note;
    const glm::vec2 headSize = getDrawSize(
        snapshot, headTexture, lane.noteW, lane.noteH, config.visual);
    const glm::vec2 hitSize = headSize * skinTextureScale(headTexture);
    // 自动播放中的移动头也使用同一倍率，纹理缩放不参与沿折线的插值。
    const double padDelta =
        std::max(lane.noteH,
                 hitSize.y *
                     (1.0F + 2.0F * std::abs(noteTextureVerticalOffset(
                                        headTexture,
                                        config.visual.noteTexturePosition)))) /
        static_cast<double>(renderScaleY);

    if ( !NoteRenderSystem::isCarrierVisible(firstSub.timestamp,
                                             firstSub.timestamp,
                                             currentTime,
                                             displayDeltaStart,
                                             displayDeltaEnd,
                                             maxDelta + padDelta,
                                             minDelta - padDelta) ) {
        return;
    }

    float headY =
        judgmentLineY - static_cast<float>(displayDeltaStart) * renderScaleY;
    // 折线起点与普通长条共享可选头部纹理，旧图集仍使用 Note。
    // 尺寸与填充宽高比必须来自同一纹理，否则会使透明边距与命中框错位。
    const float headX = lane.leftX + (lane.width - headSize.x) * 0.5F;

    // 头部几何以轨中心与时间中心对齐，用户缩放不改变它对应的拍位。
    glm::vec4 finalHeadColor = colorHead;
    // 首段身体的索引 0 不删除头部；仅整条删除标记 -1 令头部染红。
    if ( snapshot->erasingEntities.count(entity) &&
         snapshot->erasingSubIndex == -1 ) {
        finalHeadColor = { 1.0f, 0.2f, 0.2f, colorHead.a * 0.5f };
    }

    batcher.setTexture(headTexture);
    // 填充模式可能留白或裁纹理，头部命中框仍按完整布局矩形登记。
    batcher.pushFilledQuad(headX,
                           headY + headSize.y * 0.5f,
                           headSize.x,
                           headSize.y,
                           { getTexAspect(snapshot, headTexture), 1.0f },
                           config.visual.noteFillMode,
                           finalHeadColor);

    if ( generateHitboxes && entity != entt::null ) {
        // 首节点的身份仍为 PolylineNode/0，尺寸变化不改变撤销或选中语义。
        snapshot->hitboxes.push_back({ entity,
                                       HoverPart::PolylineNode,
                                       0,
                                       lane.centerX() - hitSize.x * 0.5F,
                                       headY - hitSize.y * 0.5f,
                                       hitSize.x,
                                       hitSize.y });
        offsetLastPartHitbox(batcher, *snapshot);
    }
}

/// @brief 按最后一个子物件类型绘制滑键箭头或长条结束线。
/// @param batcher 装饰图元输出器。
/// @param note 提供最终子物件的折线组件。
/// @param cache 末端滚动距离及 HS 映射来源。
/// @param snapshot 图集、擦除状态及命中框输出。
/// @param judgmentLineY 当前画布判定线位置。
/// @param leftX 默认轨道区左边界。
/// @param singleTrackW 后备轨道宽度。
/// @param renderScaleY 滚动空间到画布的非零倍率。
/// @param currentAbsY 当前滚动位置锚点。
/// @param currentTime 末端可见性判断时间。
/// @param topY 可见区域上边界。
/// @param bottomY 可见区域下边界。
/// @param noteW 普通 Note 参考宽度。
/// @param noteH 普通 Note 参考高度。
/// @param colorHoldEnd 长条结束线乘色。
/// @param colorArrow 滑键箭头乘色。
/// @param config 装饰纹理填充模式。
/// @param entity 整条折线所属实体。
/// @param generateHitboxes 是否为末端装饰输出独立部位命中框。
/// @param glowPart 高亮请求的部位，必须与末端类型对应。
/// @param glowSubIndex 高亮时必须指向最后节点，不将 -1 作为全部装饰匹配。
/// @param laneProjection 用于末端真实轨道的可选投影。
/// @note 普通 Note 尾节点不追加装饰；中间节点的箭头和结束线不由本函数绘制。
/// @note 装饰的拾取框归属于根实体与末节点索引，不生成独立 ECS 实体。
/// @note 首节点为最终节点时也允许尾部装饰，头部与末端身份并不互斥。
/// @note 末端可见性筛选先于类型分支，缺少可见末端时不追加装饰命中框。
/// @note 即使主体纹理缺失，装饰阶段仍按自身纹理和可见性独立尝试绘制。
/// @note Flick 箭头跟随其起点中心，HoldEnd 继续按自身尺寸定位。
/// @note 起点为中间 Node 时仍使用该 Node 对应的参考头部高度。
/// @note 箭头自身尺寸与纵向中心独立，左右资源倍率不影响横段斜率。
/// @warning 折线渲染热路径只处理末节点，不引入资源查询之外的阻塞工作。
void NoteRenderSystem::drawPolylineDecoration(
    Batcher& batcher, const NoteComponent& note, const ScrollCache* cache,
    RenderSnapshot* snapshot, float judgmentLineY, float leftX,
    float singleTrackW, float renderScaleY, double currentAbsY,
    double currentTime, float topY, float bottomY, float noteW, float noteH,
    glm::vec4 colorHoldEnd, glm::vec4 colorArrow,
    const Config::EditorConfigView& config, entt::entity entity,
    bool generateHitboxes, HoverPart glowPart, int glowSubIndex,
    const CanvasLaneProjection* laneProjection)
{
    if ( note.m_subNotes.empty() ) return;

    int lastIdx = static_cast<int>(note.m_subNotes.size() - 1);
    // 装饰仅属于最终节点，先筛选索引再按类型决定使用哪种末端图元。
    const auto& last = note.m_subNotes.back();
    // 普通遍不限制部位，高亮遍必须同时命中末节点索引与可接受的装饰部位。
    bool isLastGlow =
        (glowPart == HoverPart::None) ||
        (glowPart == HoverPart::FlickArrow && glowSubIndex == lastIdx) ||
        (glowPart == HoverPart::HoldEnd && glowSubIndex == lastIdx);

    if ( !isLastGlow ) return;

    // 先按末端本身进行剔除，主体仍在视口内并不意味着离屏装饰也要提交。
    double targetTime = getSubCarrierEndTime(last);
    // 长条末端取结束时间但沿用头部 HS 锚点，滑键则仍位于起点时间。
    double targetAnchorTime =
        polylineCarrierAnchor(note, note.m_subNotes.size() - 1);
    double displayDelta =
        cache->getDisplayDelta(polylineProjectionTime(note, *cache, targetTime),
                               currentAbsY,
                               targetAnchorTime);
    if ( config.visual.simulateAutoplay && snapshot->isPlaying &&
         !note.m_isDraft && currentTime >= note.m_subNotes.front().timestamp )
        displayDelta = std::max(0.0, displayDelta);
    double maxDelta =
        (judgmentLineY - topY) / static_cast<double>(renderScaleY);
    double minDelta =
        (judgmentLineY - bottomY) / static_cast<double>(renderScaleY);
    const std::int32_t decorationTrack = last.type == ::MMM::NoteType::FLICK
                                             ? last.trackIndex + last.dtrack
                                             : last.trackIndex;
    // 箭头放在滑键到达轨，不以滑键起始轨的独立区域宽度计算末端尺寸。
    const auto lane = resolveNoteLaneGeometry(
        decorationTrack, laneProjection, leftX, singleTrackW, noteW, noteH);
    auto decorationTexture = TextureID::HoldEnd;
    // 箭头中心沿用末横段起点的参考头部，落点轨宽只决定箭头大小。
    // 与主体入口选择相同纹理和起始域，跨域轨宽差也不能引入斜率。
    float flickCenterShift = 0.0F;
    if ( last.type == ::MMM::NoteType::FLICK ) {
        const auto referenceTexture =
            snapshot->uvMap.contains(static_cast<uint32_t>(TextureID::HoldHead))
                ? TextureID::HoldHead
                : TextureID::Note;
        const auto startLane = resolveNoteLaneGeometry(
            last.trackIndex, laneProjection, leftX, singleTrackW, noteW, noteH);
        // 装饰与横段共享端点投影，换位时光效也跟随实际箭头方向。
        decorationTexture        = lane.centerX() < startLane.centerX()
                                       ? TextureID::FlickArrowLeft
                                       : TextureID::FlickArrowRight;
        const auto referenceSize = getDrawSize(snapshot,
                                               referenceTexture,
                                               startLane.noteW,
                                               startLane.noteH,
                                               config.visual) *
                                   skinTextureScale(referenceTexture);
        flickCenterShift =
            noteTextureCenterShiftY(referenceTexture,
                                    referenceSize.x,
                                    referenceSize.y,
                                    getTexAspect(snapshot, referenceTexture),
                                    config.visual.noteFillMode,
                                    config.visual.noteTexturePosition);
    }
    const glm::vec2 decorationSize = getDrawSize(
        snapshot, decorationTexture, lane.noteW, lane.noteH, config.visual);
    const glm::vec2 hitSize =
        decorationSize * skinTextureScale(decorationTexture);
    // 箭头与较大头部之间的尺寸差仅影响外观包络，不影响节点时间。
    // 起点所在域用于参考中心，终点所在域用于箭头宽高，不能交换两者。
    // 该偏移随后同时用于装饰顶点和命中框，避免显示与编辑的中心不同。
    // 未开始的装饰仍从原滚动锚点投影，不将贴图补偿写入载体 HS。
    // 皮肤和 Fill 模式均来自同一快照配置，暂停调整后无需缓存旧偏移。
    // 装饰保持自身大小，剔除余量还需包含跟随头部中心产生的位移。
    // 长条尾部继续按自己的底边规则定位，不套用横滑箭头的参考中心。
    const float decorationShift =
        last.type == ::MMM::NoteType::FLICK
            ? flickCenterShift
            : noteTextureCenterShiftY(decorationTexture,
                                      hitSize.x,
                                      hitSize.y,
                                      getTexAspect(snapshot, decorationTexture),
                                      config.visual.noteFillMode,
                                      config.visual.noteTexturePosition);
    const double padDelta =
        std::max(lane.noteH, hitSize.y + 2.0F * std::abs(decorationShift)) /
        static_cast<double>(renderScaleY);

    if ( !NoteRenderSystem::isCarrierVisible(targetTime,
                                             targetTime,
                                             currentTime,
                                             displayDelta,
                                             displayDelta,
                                             maxDelta + padDelta,
                                             minDelta - padDelta) ) {
        return;
    }

    float lStartY = judgmentLineY -
                    static_cast<float>(cache->getDisplayDelta(
                        polylineProjectionTime(note, *cache, last.timestamp),
                        currentAbsY,
                        targetAnchorTime)) *
                        renderScaleY;

    if ( last.type == ::MMM::NoteType::FLICK ) {
        if ( glowPart == HoverPart::None ||
             glowPart == HoverPart::FlickArrow ) {
            // 方向由带符号轨差决定，零轨差保留既有右箭头选择。
            TextureID       arrowId   = decorationTexture;
            const glm::vec2 arrowSize = decorationSize;
            // 左右箭头可能有不同皮肤尺寸，各自以落点轨道中心对齐。
            const float arrowX = lane.leftX + (lane.width - arrowSize.x) * 0.5F;

            glm::vec4 finalArrowColor = colorArrow;
            // 装饰保留调用方透明度，只在擦除反馈中额外衰减，不重算全局 alpha。
            if ( snapshot->erasingEntities.count(entity) &&
                 (snapshot->erasingSubIndex == lastIdx ||
                  snapshot->erasingSubIndex == -1) ) {
                finalArrowColor = { 1.0f, 0.2f, 0.2f, colorArrow.a * 0.5f };
            }

            // 显式应用横段中心后关闭自身锚点偏移，保留箭头实际尺寸。
            const NoteTexturePositionScope arrowPosition(
                batcher, Config::NoteTexturePosition::Center);
            batcher.setTexture(arrowId);
            // 选择左右纹理而非翻转顶点顺序，保留皮肤分别提供两种箭头的能力。
            batcher.pushFilledQuad(
                arrowX,
                lStartY + flickCenterShift + arrowSize.y * 0.5f,
                arrowSize.x,
                arrowSize.y,
                { getTexAspect(snapshot, arrowId), 1.0f },
                config.visual.noteFillMode,
                finalArrowColor);

            if ( generateHitboxes && entity != entt::null ) {
                // 箭头命中在落点轨道，仍通过末节点索引编辑原滑键的轨差。
                // 缩放不移动落点，拖动仍从同一轨差和拍位开始。
                snapshot->hitboxes.push_back(
                    { entity,
                      HoverPart::FlickArrow,
                      lastIdx,
                      lane.centerX() - hitSize.x * 0.5F,
                      lStartY + flickCenterShift - hitSize.y * 0.5f,
                      hitSize.x,
                      hitSize.y });
                snapshot->hitboxes.back().renderSizePart =
                    Config::NoteSizePart::FlickTail;
                // 命中框已使用横段中心，不再叠加箭头自己的底边偏移。
            }
        }
    } else if ( last.type == ::MMM::NoteType::HOLD ) {
        if ( glowPart == HoverPart::None || glowPart == HoverPart::HoldEnd ) {
            // 即使时长为零也允许绘制结束线，此处不复用正时长主体的筛选条件。
            float subEndY =
                judgmentLineY - static_cast<float>(displayDelta) * renderScaleY;
            const glm::vec2 endSize = decorationSize;
            // 结束线使用独立纹理比例，不强制沿用竖直主体宽度。
            const float endX = lane.leftX + (lane.width - endSize.x) * 0.5F;

            glm::vec4 finalEndColor = colorHoldEnd;
            // 尾部反馈允许由整条擦除或末节点擦除触发，不读取中间节点的独立状态。
            if ( snapshot->erasingEntities.count(entity) &&
                 (snapshot->erasingSubIndex == lastIdx ||
                  snapshot->erasingSubIndex == -1) ) {
                finalEndColor = { 1.0f, 0.2f, 0.2f, colorHoldEnd.a * 0.5f };
            }

            batcher.setTexture(TextureID::HoldEnd);
            // 尾线是以结束时刻居中的独立贴片，不沿持续区间拉伸整张纹理。
            batcher.pushFilledQuad(
                endX,
                subEndY + endSize.y * 0.5f,
                endSize.x,
                endSize.y,
                { getTexAspect(snapshot, TextureID::HoldEnd), 1.0f },
                config.visual.noteFillMode,
                finalEndColor);

            if ( generateHitboxes && entity != entt::null ) {
                // 使用 HoldEnd 而非主体部位，让尾部持续时间编辑能识别这个区域。
                snapshot->hitboxes.push_back(
                    { entity,
                      HoverPart::HoldEnd,
                      lastIdx,
                      lane.centerX() - hitSize.x * 0.5F,
                      subEndY - hitSize.y * 0.5f,
                      hitSize.x,
                      hitSize.y });
                snapshot->hitboxes.back().renderSizePart =
                    Config::NoteSizePart::HoldTail;
                offsetLastPartHitbox(batcher, *snapshot);
            }
        }
    }
}

}  // namespace MMM::Logic::System
