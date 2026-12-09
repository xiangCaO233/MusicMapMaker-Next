#pragma once

#include <cstdint>

namespace MMM::Logic
{
/// @brief 触控游玩与编辑共用会话，但独立维护计分和输入状态。
enum class MobilePlayPhase : std::uint8_t { Editor, Playing, Paused, Results };

/// @brief 随画布快照发布的只读游玩状态。
struct MobilePlayStatus {
    /// @brief 当前界面与传输状态。
    MobilePlayPhase m_phase{ MobilePlayPhase::Editor };
    /// @brief 成功和漏判的计数；分数从成功数派生，避免两个数据源。
    std::uint64_t m_hits{}, m_misses{};
};

/// @brief 走活动会话的播放队列，按原始触摸顺序处理输入。
struct CmdMobilePlay {
    /// @brief 模式切换和触点边沿共用同一个有序通道。
    enum class Action : std::uint8_t {
        Start,
        Pause,
        Resume,
        Edit,
        Restart,
        RestartEditor,
        RestartBeginning,
        Press,
        Release,
        CancelAll
    };
    /// @brief 本次操作。
    Action m_action{};
    /// @brief 输入对应的画布时间（秒），包括用户的音画偏移。
    double m_time{};
    /// @brief 触点在 UI 实例中的稳定槽号。
    int m_contact{};
    /// @brief 正式玩家轨道序号。
    int m_lane{};
};
}  // namespace MMM::Logic
