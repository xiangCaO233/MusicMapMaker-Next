#pragma once

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <optional>

namespace MMM::UI
{
/// @brief 创作者资料页的已确认年度活跃日历。
/// @details 日期采用查看设备的本地日历，秒数来自服务端跨设备并集。
class EditorActivityCalendar
{
public:
    /// @brief 构建最近 365 个当地日的查询，保存解析应答所需的日期范围。
    /// @return 无法构建有效的本地午夜时返回 JSON null。
    /// @warning 只在安排低频刷新时调用，不从绘制函数查询系统日历。
    [[nodiscard]] nlohmann::json request();
    /// @brief 验证完整日序列后替换显示快照，失败时保留最后已确认的数据。
    /// @return 成功或旧服务器不支持时为真，供调用者使用常规刷新间隔。
    bool accept(const nlohmann::json& reply);
    /// @brief 从公开主页指定的公历首日开始读入固定 UTC+8 日序。
    /// @return 旧版本缺少统计或日期非法时返回假，不能当成零时长显示。
    bool acceptPublic(const nlohmann::json& reply);
    /// @brief 绘制月标、每日格子、颜色图例及悬浮提示。
    /// @warning 每帧读取固定大小快照，不联网、不解析 JSON、不等待锁。
    void draw(bool chinese) const;

private:
    /// @brief 与服务端协议一致。首日可以从一周中间开始。
    static constexpr std::size_t DAY_COUNT = 365;
    /// @brief 一次成功应答的本地首日及每日创作时长。
    struct Snapshot {
        /// @brief 用公历日期做格子坐标，不用 UTC 秒近似日期。
        std::chrono::sys_days m_firstDay{};
        /// @brief 依照消息日序保存时长，零表示服务端确认当天没有创作。
        std::array<int, DAY_COUNT> m_seconds{};
    };
    /// @brief 当前单个在途请求的第一天，用于解释该请求对应的回复。
    std::chrono::sys_days m_requestedStart{};
    /// @brief 每个查询日的真实长度，用于验证相应时长并保持夏令时精度。
    std::array<int, DAY_COUNT> m_requestedLengths{};
    /// @brief 账号内最近一次有效快照，首包抵达前为空。
    std::optional<Snapshot> m_snapshot;
    /// @brief 区分首次加载、暂时失败以及服务端版本不支持。
    enum class State { Loading, Available, Failed, Unsupported };
    /// @brief 数据为空时据此选择说明，有快照时继续显示最近的结果。
    State m_state = State::Loading;
};
}  // namespace MMM::UI
