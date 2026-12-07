#pragma once

#include "common/render/ScrollRenderData.h"
#include "common/render/TimingInterpolationRenderData.h"
#include <cstddef>
#include <cstdint>
#include <entt/entt.hpp>
#include <utility>
#include <vector>

namespace MMM::Config
{
struct EditorConfig;
}

namespace MMM
{
class BeatMap;
}

namespace MMM::Logic
{
struct TimelineComponent;
}

namespace MMM::Logic::System
{

/// @brief 预计算滚动积分段兼容别名。
using ScrollSegment = Common::Render::ScrollSegment;

/// @brief 指定时间所在滚动段的节奏状态。
struct ScrollTimingState {
    /// @brief 当前生效 BPM；无可用分段时为 0。
    double bpm{ 0.0 };

    /// @brief 当前生效 SV；无可用分段时为 1。
    double sv{ 1.0 };
};

inline constexpr std::uint32_t SCROLL_EFFECT_BPM =
    Common::Render::SCROLL_EFFECT_BPM;
inline constexpr std::uint32_t SCROLL_EFFECT_SCROLL =
    Common::Render::SCROLL_EFFECT_SCROLL;
inline constexpr std::uint32_t SCROLL_EFFECT_JUMP =
    Common::Render::SCROLL_EFFECT_JUMP;
inline constexpr std::uint32_t SCROLL_EFFECT_HS =
    Common::Render::SCROLL_EFFECT_HS;

/// @brief 暂停标记位，不参与滚动速度积分。
inline constexpr std::uint32_t SCROLL_EFFECT_STOP =
    Common::Render::SCROLL_EFFECT_STOP;

/**
 * @brief 全局流速映射缓存类
 *
 * 存储在时间线 registry 的 context 中。通过监听时间线组件的增删改事件
 * 将 isDirty 设为 true，从而实现“修改时 O(T) 重建，查询时 O(log T)”的极速性能。
 */
class ScrollCache
{
public:
    ScrollCache() = default;

    /// @brief 根据时间线注册表重建缓存表
    /// @param timelineRegistry 时间线注册表。
    /// @param config 当前编辑器配置。
    /// @param beatmap 当前 Session 绑定的谱面；为空时使用保守默认值。
    /// @warning 逻辑热路径低频分支：会完整遍历/排序时间线，只能在 isDirty
    /// 时执行，禁止每 update 无条件调用。
    void rebuild(const entt::registry&       timelineRegistry,
                 const Config::EditorConfig& config, MMM::BeatMap* beatmap);

    /// @brief 设置渲染用动画时间线缩放比例。
    /// @param scale 当前动画缩放相对缓存目标缩放的比例。
    /// @warning 逻辑/渲染热路径：每个 Session update 执行；只做常量级赋值。
    void setAnimatedZoomScale(double scale);

    /// @brief 借用同一会话的分段积分，仅保留本视口的绝对缩放。
    /// @pre 来源为会话持有的积分缓存，投影实例不参与重建。
    /// @warning 逐视口同步路径，只更新观察指针和倍率。
    void setProjection(const ScrollCache& source, double zoom);

    /// @brief 返回未缩放坐标的所属缓存，供同一映射的物件索引复用。
    /// @warning 热路径只读取观察指针，不转移缓存所有权。
    const ScrollCache& integralSource() const
    {
        return m_projectionSource ? *m_projectionSource : *this;
    }

    /// @brief 获取当前渲染用动画时间线缩放比例。
    /// @return 当前动画缩放相对缓存目标缩放的比例。
    /// @warning 热路径：渲染剔除和快照生成时读取；只返回缓存值。
    double getAnimatedZoomScale() const { return m_animatedZoomScale; }
    /// @brief 返回实际积分缓存采用的基础倍率，可能暂时不同于新配置目标。
    /// @warning 热路径只读标量；用于直接操纵期间复用积分而不重建时间线。
    double getBaseZoom() const { return integralSource().m_lastZoom; }

    /// @brief 获取给定时间戳对应的绝对 Y 坐标。
    double getAbsY(double t) const;

    /// @brief 获取未应用动画缩放的原始分段积分位置。
    /// @param t 查询时间，允许落在首段之前。
    /// @return 与 getAbsY 使用相同分段的原始 AbsY。
    /// @warning 索引重建路径：仅二分查找，不遍历时间线实体。
    double getUnscaledRawAbsY(double t) const;

    /// @brief 获取播放渲染锚点使用的绝对 Y 坐标。
    /// @param t 当前播放动画时间。
    /// @return 渲染锚点 AbsY。
    /// @warning 热路径：每次渲染快照生成时调用；只允许做二分查找。
    double getVisualAnchorAbsY(double t) const;

    /// @brief 获取给定绝对 Y 坐标对应的时间戳 (反向映射)
    double getTime(double absY) const;

    /// @brief 将动画 AbsY 还原为缓存重建时的原始 AbsY。
    /// @param animatedAbsY 已应用动画缩放的 AbsY。
    /// @return 原始 AbsY。
    /// @warning 热路径：可见性索引查询时调用；只做一次除法。
    double toUnscaledAbsY(double animatedAbsY) const;

    /// @brief 获取给定时间戳对应的流速倍率
    double getSpeedAt(double t) const;

    /// @brief 获取给定时间戳对应的 Malody HS 音符速度倍率
    double getHsAt(double t) const;

    /// @brief 获取给定时间戳所在滚动段的 BPM 与 SV。
    /// @param t 查询时间，单位秒。
    /// @return 当前段落生效的 BPM 与 SV；缓存为空时返回保守默认值。
    /// @warning 逻辑热路径：每个 Session update 调用一次；只允许二分查找，
    /// 禁止遍历完整时间线。
    ScrollTimingState getTimingStateAt(double t) const;

    /// @brief 获取从当前卷轴位置到目标时间的显示偏移
    double getDisplayDelta(double t, double currentAbsY,
                           double anchorTime) const;

    /// @brief 获取 Malody Slide 虚拟节点附近 Jump 往返的投影采样时间。
    /// @warning 逐节点热路径，只在重建生成的窄脉冲索引中二分查找。
    double malodySlideProjectionTime(double t, double rootTime) const;

    /// @brief 是否存在 Jump 效果，存在时可见物件集合不再是连续时间区间
    bool hasJumpEffects() const;

    /// @brief 是否存在会使物件位移不同于统一画布位移的有效 HS。
    /// @return 任一生效段的 HS 不为 1 时返回真；线性显示模式下为假。
    /// @warning 每份渲染快照读取，仅访问重建时缓存的标志，不扫描时间线。
    bool hasNonUnitHs() const { return integralSource().m_hasNonUnitHs; }

    /// @brief 判断给定播放窗口是否可以用当前瞬时速度做 UI 侧线性补间。
    /// @param startTime 播放窗口起点时间。
    /// @param duration 播放窗口持续时间。
    /// @return 窗口内不跨 ScrollSegment 边界、微脉冲窗口或 Jump 事件时返回
    /// true。
    /// @warning 热路径：渲染快照生成时调用；只做二分查找和局部邻近检查。
    bool canInterpolateLinearly(double startTime, double duration) const;

    /// @brief 获取指定时间范围附近 Jump 的最大影响秒数
    double getMaxJumpSecondsInRange(double startTime, double endTime,
                                    double padding = 0.0) const;

    /// @brief 获取给定绝对 Y 可视窗口对应的所有时间区间
    std::vector<std::pair<double, double>> getTimeRangesForAbsYWindow(
        double minAbsY, double maxAbsY) const;

    /// @brief 获取从 startTime 到 endTime 被 ScrollSegment
    /// 边界切割后的所有时间子区间
    std::vector<std::pair<double, double>> getTimeSlices(double startTime,
                                                         double endTime) const;

    /// @brief 获取所有分段信息 (只读)
    const std::vector<ScrollSegment>& getSegments() const
    {
        return integralSource().m_segments;
    }

    /// @brief 拷贝已应用动画缩放的分段信息到输出容器。
    /// @param out 接收动画分段的输出容器。
    /// @warning 渲染快照路径：Timeline 或播放插值需要时执行一次全量拷贝。
    void copyAnimatedSegmentsTo(std::vector<ScrollSegment>& out) const;

    /// @brief 获取缓存重建版本号。
    /// @return 每次 rebuild 后递增的版本号。
    std::uint64_t getRevision() const { return integralSource().m_revision; }

    /// @brief 脏标记，用于触发延迟重建
    bool isDirty{ true };

    /// @brief 借用重建时生成的段落描述，不遍历注册表。
    const std::vector<Common::Render::TimingInterpolationElement>&
    getInterpolations() const
    {
        return integralSource().m_interpolations;
    }

private:
    /// @brief 非空时借用会话缓存的积分数据；投影销毁时不释放源缓存。
    const ScrollCache* m_projectionSource{};

    std::vector<ScrollSegment> m_segments;
    /// @brief 原始段落定义与运行时积分采样分开保存。
    std::vector<Common::Render::TimingInterpolationElement> m_interpolations;

    /// @brief 记录最后一次 rebuild 使用的目标缩放。
    double m_lastZoom{ 1.0 };

    /// @brief 当前动画缩放相对 m_lastZoom 的比例。
    double m_animatedZoomScale{ 1.0 };

    /// @brief 亚帧正负高速 SV 抵消窗口。
    struct MicroImpulseWindow {
        /// @brief 窗口起始时间。
        double startTime{ 0.0 };
        /// @brief 窗口结束时间。
        double endTime{ 0.0 };
        /// @brief 窗口起点原始 AbsY。
        double startAbsY{ 0.0 };
        /// @brief 窗口终点原始 AbsY。
        double endAbsY{ 0.0 };
    };

    /// @brief 按起始时间排序的亚帧抵消脉冲窗口。
    std::vector<MicroImpulseWindow> m_microImpulseWindows;

    /// @brief 按起点排序的亚毫秒 Jump 往返区间，供 Slide 虚拟节点投影。
    std::vector<std::pair<double, double>> m_malodyJumpPulses;

    /// @brief Malody 整数毫秒轴相对本缓存谱面秒轴的原点差。
    double m_malodySlideClockOffsetMs{ 0.0 };

    /// @brief 低频整理可应用整数毫秒投影的短 Jump 往返。
    void rebuildMalodyJumpPulses();

    /// @brief 当前缓存是否包含 Jump 断层。
    bool m_hasJumpEffects{ false };
    /// @brief 根据最终生效段缓存非单位 HS，供统一顶点补间判定使用。
    bool m_hasNonUnitHs{ false };

    struct TimingEntry {
        entt::entity             entity;
        const TimelineComponent* component;
    };
    std::vector<TimingEntry> m_rebuildScratch;

    /// @brief 单个滚动段覆盖的 AbsY 区间索引项。
    struct AbsYRangeEntry {
        /// @brief 区间下界。
        double minAbsY{ 0.0 };
        /// @brief 区间上界。
        double maxAbsY{ 0.0 };
        /// @brief 对应的 m_segments 下标。
        std::size_t segmentIndex{ 0 };
    };

    /// @brief 按 AbsY 下界排序的滚动段区间索引。
    std::vector<AbsYRangeEntry> m_absYRangeIndex;

    /// @brief 重建 AbsY 区间索引。
    void rebuildAbsYRangeIndex();

    /// @brief 重建亚帧抵消脉冲窗口。
    /// @warning 逻辑低频路径：仅在 ScrollCache rebuild 时完整扫描分段。
    void rebuildMicroImpulseWindows();

    /// @brief 获取应用动画缩放后的分段积分 AbsY，不应用亚帧脉冲窗口修正。
    /// @param t 查询时间。
    /// @return 动画 AbsY。
    /// @warning 热路径：每次坐标查询可能调用；只能做二分查找和一次乘法。
    double getRawAbsY(double t) const;

    /// @brief 应用当前动画缩放比例。
    /// @param absY 原始 AbsY。
    /// @return 动画 AbsY。
    /// @warning 热路径：坐标查询和快照拷贝时调用；只做一次乘法。
    double applyAnimatedZoomScale(double absY) const;

    /// @brief 将原始 AbsY 投影到渲染用亚帧脉冲窗口。
    /// @param t 查询时间。
    /// @param rawAbsY 原始分段积分 AbsY。
    /// @return 渲染用 AbsY。
    /// @warning 热路径：每次坐标查询可能调用；只能做二分查找。
    double applyMicroImpulseWindow(double t, double rawAbsY) const;

    /// @brief 获取指定滚动段覆盖的 AbsY 区间。
    std::pair<double, double> getSegmentAbsYRange(std::size_t index) const;

    /// @brief 缓存重建版本号，用于外部低频索引失效。
    std::uint64_t m_revision{ 0 };
};

/// @brief 同一谱面只需一套备用滚动坐标，所有反向映射的对比视口共用。
struct ComparisonScrollCache {
    /// @brief 地址在会话期间保持稳定，渲染端据此区分两份位置索引。
    ScrollCache cache;
    /// @brief 主缓存修订涵盖 BPM、变速、跳跃和目标缩放变化。
    std::uint64_t mainRevision{};
    /// @brief 缓存实际采用的映射，避免设置刚切换时解释旧坐标。
    bool linearMapping{ false };
};

}  // namespace MMM::Logic::System
