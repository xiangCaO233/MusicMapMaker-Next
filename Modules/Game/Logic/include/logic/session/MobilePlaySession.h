#pragma once

#include "common/MobilePlayMode.h"

#include <array>
#include <cstddef>
#include <entt/entity/entity.hpp>
#include <vector>

namespace MMM::Logic
{
class PlaybackController;
struct SessionContext;

/// @brief 游玩期间临时挂载的显示状态，保存和协作不消费此组件。
enum class MobilePlayNote : unsigned char {
    Hit,
    HoldActive,
    HoldMissed,
    HoldComplete
};

/// @brief 单次游玩在一个谱面会话内独立计分。
class MobilePlaySession
{
public:
    /// @brief 分发传输控制和按下、抬起；时间窗以触摸事件时刻计算。
    /// @warning 仅开始或重玩建立索引，连续输入只查询当前轨道与 150ms 内的候选。
    void handle(SessionContext& ctx, PlaybackController& playback,
                const CmdMobilePlay& cmd);
    /// @brief 推进过期判定点与按住的长条；主音轨自然结束时冻结统计。
    /// @warning 每逻辑轮调用；只处理新过期的点和固定数量的活跃触点。
    void update(SessionContext& ctx, double time, bool finished);
    /// @brief 只读借用当前逻辑轮的统计。
    [[nodiscard]] const MobilePlayStatus& status() const { return m_status; }
    /// @brief 查询是否占用会话播放，包含暂停和结算。
    [[nodiscard]] bool active() const
    {
        return m_status.m_phase != MobilePlayPhase::Editor;
    }

private:
    /// @brief 索引项携带实体、头尾时间及消费标记；排序后不再挪动。
    struct Point {
        entt::entity m_entity{ entt::null };  ///< 本局所用的谱面实体。
        double m_start{}, m_end{};  ///< 画布时间，尾点与头点相同表示单 Note。
        bool   m_done{};            ///< 头点只能被消费一次。
        bool   m_hold{};            ///< 与零时长的 Hold 区分。
    };
    /// @brief 各轨道的头点时间索引和超时游标。
    struct Lane {
        std::vector<Point> m_points;  ///< 每轨按头点时间稳定排序。
        std::size_t        m_next{};  ///< 已经过期处理的前缀长度。
    };
    /// @brief 按住的实体与尾点时间只在对应触点存活时保留。
    struct Contact {
        entt::entity m_hold{
            entt::null
        };  ///< 成功按下的 Hold，单 Note 不占用。
        double m_end{};  ///< 对应 Hold 尾点的时间。
    };
    /// @brief 在开始游玩时重建索引，清理上一局显示状态与分数。
    void start(SessionContext& ctx, PlaybackController& playback, double time);
    /// @brief 判断一个触摸对应的最接近的未消费头点，并开启实时反馈。
    /// @warning 每个按下或进入判定区调用；只二分并比较邻近候选。
    void press(SessionContext& ctx, const CmdMobilePlay& cmd);
    /// @brief 收尾一个已成功按住的 Hold，弱引用实体失效时跳过显示变更。
    /// @warning 每个触点完成时调用，无全表扫描。
    void finishHold(SessionContext& ctx, Contact& contact, bool hit);
    /// @brief 清理正在响应的触点；暂停和取消都不能保留手指。
    /// @warning 最多处理十根手指。
    void cancelContacts(SessionContext& ctx, bool countMiss);

    MobilePlayStatus        m_status;        ///< 当前阶段和累计判定。
    double                  m_editorTime{};  ///< 首次进入时的编辑位置。
    double                  m_startTime{};   ///< 本局起点，结算界面重试时沿用。
    std::vector<Lane>       m_lanes;         ///< 低频建立，每个轨道独立查找。
    std::array<Contact, 10> m_contacts{};    ///< 与移动触点容量一致。
};
}  // namespace MMM::Logic
