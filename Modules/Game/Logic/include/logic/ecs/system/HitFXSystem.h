#pragma once

#include "config/EditorConfigView.h"

#include "audio/StereoGainEnvelope.h"
#include "logic/BeatmapSyncBuffer.h"
#include "logic/ecs/components/NoteComponent.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace MMM::Config
{
struct EditorConfig;
struct SfxConfig;
enum class HitEffectLayoutMode : std::uint8_t;
}  // namespace MMM::Config

namespace MMM::Logic::System
{
struct Batcher;

/// @brief 打击特效纹理最终写入快照的矩形范围。
struct HitEffectRenderBounds {
    /// @brief 左边界。
    float x{ 0.0f };
    /// @brief 底边坐标。
    float y{ 0.0f };
    /// @brief 绘制宽度。
    float width{ 0.0f };
    /// @brief 绘制高度。
    float height{ 0.0f };
};

/**
 * @brief 打击音效与视觉特效系统
 * 负责处理音符到达判定线时的音效播放和序列帧动画显示。
 */
class HitFXSystem
{
public:
    struct HitEvent {
        double          timestamp;
        ::MMM::NoteType type;
        enum class Role { None, Head, Internal, Tail } role;
        int    trackSpan;
        int    trackIndex;
        int    trackOffset{ 0 };  // 用于 Flick 等偏移物件
        double duration;
        bool   isSubNote;
        /// @brief 物件命中时触发的可选采样绑定；为空时使用内置音效。
        std::optional<::MMM::AudioSampleBinding> sampleBinding;
        /// @brief 事件是否来自当前谱面的草稿轨道区。
        bool isDraft{ false };

        bool operator<(const HitEvent& other) const
        {
            return timestamp < other.timestamp;
        }
    };

    // clang-format off
    /**
     * @brief 更新打击特效状态
     * @param animateTime 当前动画时间
     * @param events 本帧新触发的打击事件
     * @param trackCount 当前谱面轨道数量
     * @param config 编辑器配置
     */
    /// @warning 逻辑热路径：每个 Session update 执行。
    /// 只处理本帧事件和当前活跃特效，禁止文件系统访问和完整 ECS 遍历。
    // clang-format on
    void update(double animateTime, const std::vector<HitEvent>& events,
                std::int32_t trackCount, const Config::EditorConfig& config);

    /// @brief 触发音效（仅音效，带预测支持）。
    /// @param ev 待播放的物件打击事件。
    /// @param playerTrackCount 当前谱面的玩家轨道数。
    /// @param draftTrackCount 当前谱面的草稿轨道数。
    /// @param config 当前编辑器配置。
    /// @warning 逻辑预测播放热路径：每个待触发物件调用一次，只允许固定计算和
    /// 音效池调度，禁止文件访问或阻塞等待。
    void triggerAudio(const HitEvent& ev, std::int32_t playerTrackCount,
                      std::int32_t                draftTrackCount,
                      const Config::EditorConfig& config,
                      bool                        immediate = false);

    /// @brief 为触点添加独立的循环帧实例，按触发顺序叠加。
    /// @warning 触摸热路径：固定容量，不分配特效容器或加载皮肤。
    void beginTouchEffect(int contact, const HitEvent& event,
                          const Config::EditorConfig& config);

    /// @brief 触点离开判定区时移除其特效，不影响其他手指。
    /// @warning 最多扫描十项。
    void endTouchEffect(int contact);

    /// @brief 判断事件是否为严格的折线内部滑键，排除首尾和独立物件。
    /// @warning 逻辑与渲染热路径：仅检查事件原始字段，不进行类型映射或分配。
    [[nodiscard]] static bool isPolylineInternalFlick(
        const HitEvent& ev) noexcept;

    /// @brief 判断事件是否通过折线听感策略与内部滑键开关。
    /// @note 不重写节点类型或绑定，其他全局混音开关由音频侧处理。
    /// @warning 预调度热路径：在申请音效通道前检查，不触发资源操作。
    [[nodiscard]] static bool shouldScheduleHitAudio(
        const HitEvent& ev, const Config::SfxConfig& config) noexcept;

    /// @brief 计算物件中心对应的双声道增益包络。
    /// @param ev 待定位的物件打击事件。
    /// @param playerTrackCount 当前谱面的玩家轨道数。
    /// @param enabled 是否启用立体打击音效。
    /// @param draftTrackCount 当前谱面草稿轨道数；负值时兼容为玩家轨道数。
    /// @return 普通物件为固定增益，Flick
    /// 为起点到滑动终点的线性增益包络；关闭时保持原始立体声。
    /// @warning 逻辑预测播放热路径：仅执行常量时间算术，不得访问 ECS 或分配。
    [[nodiscard]] static Audio::StereoGainEnvelope stereoGainEnvelopeForEvent(
        const HitEvent& ev, std::int32_t playerTrackCount, bool enabled,
        std::int32_t draftTrackCount = -1);

    /// @brief 将事件绝对轨道换算为所属区域内的零基轨道。
    /// @param ev 待换算的正式或草稿打击事件。
    /// @param playerTrackCount 玩家轨道数量。
    /// @param draftTrackCount 草稿轨道数量；负值时兼容为玩家轨道数。
    /// @return 正式事件保留原轨道，草稿事件按草稿区宽度平移到 0 开始。
    /// @warning 逻辑与渲染热路径：只执行一次常量时间加法。
    [[nodiscard]] static std::int32_t areaTrackIndexForEvent(
        const HitEvent& ev, std::int32_t playerTrackCount,
        std::int32_t draftTrackCount = -1) noexcept;

    /// @brief 解析打击事件实际使用的音效资源标识。
    /// @param ev 待解析的打击事件。
    /// @return 自定义绑定存在时返回绑定资源，否则返回对应内置音效资源。
    /// @warning 逻辑预测播放热路径：只返回稳定字符串引用，不得分配或访问文件。
    [[nodiscard]] static const std::string& soundEffectKeyForEvent(
        const HitEvent& ev);

    /// @brief 判断打击事件是否绑定了可用的物件音效资源。
    /// @param ev 待检查的打击事件。
    /// @return 绑定存在且资源标识非空时返回 true。
    /// @warning 逻辑预测播放热路径：只读取事件内存，不得访问资源容器。
    [[nodiscard]] static bool hasBoundSoundEffect(const HitEvent& ev) noexcept;

    /// @brief 获取打击事件的物件采样音量倍率。
    /// @param ev 待解析的打击事件。
    /// @return 自定义绑定存在时返回物件音量，否则返回 1。
    /// @warning 逻辑预测播放热路径：只读取事件内存，不得访问 ECS 或分配。
    [[nodiscard]] static float sampleVolumeForEvent(const HitEvent& ev);

    /// @brief 计算固定尺寸或整轨填充打击特效的绘制范围。
    /// @param layoutMode 皮肤指定的布局方式。
    /// @param trackCount 当前谱面轨道数。
    /// @param trackIndex 物件起始轨道。
    /// @param trackOffset Flick 等物件的目标轨道偏移。
    /// @param judgmentLineY 判定线 Y 坐标。
    /// @param leftX 轨道区域左边界。
    /// @param topY 轨道可见区域上边界。
    /// @param bottomY 轨道可见区域下边界。
    /// @param singleTrackWidth 单轨宽度。
    /// @param fixedWidth 固定模式下的纹理宽度。
    /// @param fixedHeight 固定模式下的纹理高度。
    /// @return 可直接传给 Batcher 的底边坐标矩形。
    /// @warning 渲染热路径：每个活跃特效调用一次，只允许常量时间算术。
    [[nodiscard]] static HitEffectRenderBounds calculateRenderBounds(
        Config::HitEffectLayoutMode layoutMode, std::int32_t trackCount,
        std::int32_t trackIndex, std::int32_t trackOffset, float judgmentLineY,
        float leftX, float topY, float bottomY, float singleTrackWidth,
        float fixedWidth, float fixedHeight);

    /// @brief 判断非 Hold 打击特效是否达到配置的持续时间。
    /// @param elapsed 自触发起经过的时间，单位秒。
    /// @param duration 配置的持续时间，单位秒。
    /// @return 已到期或输入非法时返回 true；尚未触发时返回 false。
    /// @warning 逻辑与渲染热路径：每个活跃特效调用一次，只允许常量时间算术。
    [[nodiscard]] static bool isNonHoldEffectFinished(double elapsed,
                                                      float  duration) noexcept;

    /// @brief 计算循环播放的打击特效序列帧索引。
    /// @param elapsed 自触发起经过的时间，单位秒。
    /// @param baseFps 皮肤序列帧速率。
    /// @param frameCount 序列帧数量。
    /// @return 输入有效时返回按序列长度循环的帧索引，否则返回空值。
    /// @warning 渲染热路径：每个活跃特效调用一次，只允许常量时间算术。
    [[nodiscard]] static std::optional<std::size_t> loopingEffectFrameIndex(
        double elapsed, float baseFps, std::size_t frameCount) noexcept;

    /**
     * @brief 触发视觉特效
     */
    void triggerVisual(const HitEvent& ev, const Config::EditorConfig& config);

    /// @brief 在播放起点或跳转点补建仍覆盖当前位置的 Hold 视觉特效。
    /// @param animateTime 当前动画时间。
    /// @param events 已按触发时间升序排列的完整打击事件序列。
    /// @param config 当前编辑器配置。
    /// @return 实际补建的 Hold 与 Polyline subHold 事件数量。
    /// @warning 低频播放不连续路径：允许线性扫描 hitEvents，禁止在普通 update
    /// 热路径无条件调用。
    std::size_t restoreActiveHoldEffects(double                    animateTime,
                                         std::span<const HitEvent> events,
                                         const Config::EditorConfig& config);

    // clang-format off
    /**
     * @brief 生成打击特效的渲染指令
     * @param snapshot 目标渲染快照
     * @param animateTime 当前动画时间
     * @param config 编辑器配置
     * @param trackCount 总轨道数
     * @param judgmentLineY 判定线 Y 坐标
     * @param leftX 轨道区域左边界
     * @param topY 轨道区域上边界
     * @param bottomY 轨道区域下边界
     * @param singleTrackW 单个轨道宽度
     * @param renderDraftEffects 是否只绘制草稿区特效；否则只绘制玩家区特效
     */
    /// @warning 渲染热路径：快照生成阶段执行。
    /// 只遍历当前活跃特效表并追加几何。
    // clang-format on
    void generateSnapshot(Batcher& batcher, double animateTime,
                          const Config::EditorConfigView& config,
                          int32_t trackCount, float judgmentLineY, float leftX,
                          float topY, float bottomY, float singleTrackW,
                          bool renderDraftEffects = false);

    /**
     * @brief 清空当前所有正在播放的特效与 KPS 滚动窗口。
     * 通常在时间跳转（Seek）时调用，防止历史特效和触发统计残留。
     */
    void clearActiveEffects();

    /// @brief 取得最近一秒内每条轨道实际消费的 HitEffect 事件数量。
    /// @return 下标与轨道序号一致的只读 KPS 视图。
    /// @warning 渲染热路径读取；返回非拥有视图，不得跨越下一次 update 使用。
    [[nodiscard]] std::span<const std::uint32_t> trackKps() const
    {
        return m_trackKps;
    }

private:
    struct ActiveEffect {
        /// @brief 特效触发时间。
        double startTime{ 0.0 };
        /// @brief Hold 物件持续时间；非 Hold 的寿命由视觉配置控制。
        double holdDuration{ 0.0 };
        /// @brief 物件起始绝对轨道，草稿轨使用负值。
        int trackIndex{ 0 };
        /// @brief 特效是否来自当前谱面的草稿轨道区。
        bool isDraft{ false };
        /// @brief 物件横跨轨道数。
        int trackSpan{ 1 };
        /// @brief 用于定位 Flick 等物件打击点的轨道偏移。
        int trackOffset{ 0 };
        /// @brief 是否为 Hold 物件。
        bool isHold{ false };
        /// @brief 原始物件是否为滑键，控制多轨特效覆盖范围。
        bool isFlick{ false };
        /// @brief 是否为严格的折线内部滑键，供实时特效开关过滤。
        bool isInternalFlick{ false };
        /// @brief 皮肤视觉序列标识：note、flick 或持续长按专用的 hold。
        std::string effectKey;
    };

    // 每个轨道当前激活的特效 (用于新特效覆盖旧特效)
    std::unordered_map<int, ActiveEffect> m_trackActiveEffects;

    /// @brief 触点特效的存储项，身份不受数组压缩影响。
    struct TouchEffect {
        int          m_contact{};  ///< 触点的稳定槽号。
        ActiveEffect m_effect{};   ///< 与普通编辑特效共用绘制过程。
    };
    /// @brief 按起始时间排列的触点反馈，固定上限与触摸跟踪器相同。
    std::array<TouchEffect, 10> m_touchEffects{};
    /// @brief 定长数组内有效的前缀长度，释放触点时保持剩余顺序。
    std::size_t m_touchEffectCount{};

    /// @brief 最近一秒滚动窗口内的单个已消费打击事件。
    struct RecentHitEvent {
        /// @brief 事件谱面时间。
        double timestamp{ 0.0 };
        /// @brief 事件所属轨道。
        std::int32_t trackIndex{ 0 };
    };

    /// @brief 最近一秒内按时间排序的已消费打击事件。
    std::deque<RecentHitEvent> m_recentHitEvents;
    /// @brief 与当前轨道数量一致的逐轨 KPS 缓存。
    std::vector<std::uint32_t> m_trackKps;
    /// @brief 上一次更新 KPS 的动画时间，用于识别反向跳转。
    double m_lastKpsTime{ -1.0 };

    /// @brief 更新逐轨 KPS 的一秒滚动窗口。
    /// @param animateTime 当前动画时间。
    /// @param events 本帧实际消费的 HitEffect 事件；草稿事件不计入玩家 KPS。
    /// @param trackCount 当前谱面轨道数量。
    /// @warning 逻辑热路径：每个 Session update 执行；只处理新增和过期事件。
    void updateKps(double animateTime, const std::vector<HitEvent>& events,
                   std::int32_t trackCount);

    /// @brief 清空逐轨 KPS 滚动窗口并保留已分配容量。
    void clearKps();

    // Hold 类型的特效 (由于 Hold 可能会跨越很久，且可能同时有多个，单独追踪)
    // 实际上对于同一个轨道，Hold 也会被后面的 Note 覆盖
};

}  // namespace MMM::Logic::System
