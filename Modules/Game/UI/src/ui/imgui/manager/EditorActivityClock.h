#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

namespace MMM::UI
{
/// @brief 从相邻有效操作结算已发生的写谱时段，独立于窗口刷新和上传频率。
/// @details 单调时钟判断间隔，UTC 整数秒用于服务端现有的半开区间协议。
/// 单次操作只建立锚点，断开处既不补尾也不额外计入当前秒。
class EditorActivityClock
{
public:
    /// @brief 连续性判定使用不受墙钟调整影响的时钟。
    using Clock = std::chrono::steady_clock;

    /// @brief 两次操作已确认的 UTC 半开区间。
    struct Interval {
        std::int64_t m_start;  ///< @brief 前一次操作的 UTC 秒。
        std::int64_t m_end;    ///< @brief 当前操作的 UTC 秒，不含该秒。
    };

    /// @brief 记录有效操作；间隔超过 45 秒时以当前操作重新起算。
    /// @param now 本次有效输入的单调时间，用原精度判断是否超时。
    /// @param utc 同一输入的 UTC 秒，用于服务端按日期切分。
    /// @return 仅在出现新的非空、连续区间时提供上传端点。
    /// @details 计时边界与上报批次独立；调用方可以合并相邻的已确认区间。
    /// @warning 仅由 UI 在有效操作帧调用；该算法不自行读取时钟或生成空闲尾段。
    [[nodiscard]] std::optional<Interval> observe(Clock::time_point now,
                                                  std::int64_t      utc)
    {
        const auto previous = m_previous;
        // 即使两个操作在同一 UTC 秒内，也必须更新单调锚点。这会让拖动每帧
        // 都能延长连续段的资格，即使采样没有产生用于上传的完整秒。
        m_previous = Sample{ now, utc };
        if ( !previous ) return std::nullopt;
        const auto gap = now - previous->m_time;
        if ( gap <= Clock::duration::zero() ||
             gap > std::chrono::seconds{ 45 } )
            return std::nullopt;

        // UTC 秒取整可造成一个边界秒的差异。墙钟回拨或明显跳变时切开区间，
        // 避免把不存在的撰写时间落入周报，后续从新日期重新建立连续段。
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::seconds>(gap).count();
        const auto wallGap = utc - previous->m_utc;
        if ( wallGap <= 0 || wallGap < elapsed - 1 || wallGap > elapsed + 1 )
            return std::nullopt;
        return Interval{ previous->m_utc, utc };
    }

    /// @brief 退出账户或停用统计时清除前一次操作，禁止跨授权边界拼接。
    void reset() { m_previous.reset(); }

private:
    /// @brief 同一个有效操作的单调时刻和用于归档的 UTC 端点。
    struct Sample {
        Clock::time_point m_time;  ///< @brief 用于判断连续性的单调时间。
        std::int64_t      m_utc;   ///< @brief 用于区间端点的 UTC 秒。
    };
    /// @brief 空值表示本次授权还未发现首个有效操作。
    std::optional<Sample> m_previous;
};
}  // namespace MMM::UI
