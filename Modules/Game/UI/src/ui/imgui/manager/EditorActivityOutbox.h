#pragma once

#include "EditorActivityClock.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::UI
{
/// @brief 局部设备上持久化的待补传写谱时段。账号令牌始终由调用方管理。
/// @details 每批先写为独立文件再上传，只有服务端确认后才能删除。
/// 只接收已绑定账号的时段。不同账号或服务器的批次彼此隔离。
class EditorActivityOutbox
{
public:
    /// @brief 借给传输层的一批本机时段。一个文件只含同一种平台的区间。
    struct Batch {
        std::string m_platform;  ///< @brief 服务端支持的平台名称。
        std::vector<EditorActivityClock::Interval>
            m_intervals;  ///< @brief UTC 半开区间。
    };

    /// @brief 在应用启动阶段恢复本机记录开关，不加载任何账号凭据。
    EditorActivityOutbox(std::filesystem::path root, std::string_view platform);
    /// @brief 正常退出时写出尚未落盘的区间，并收束已经开始的后台文件操作。
    /// @warning 退出阶段可能等待本机磁盘，不能在设置页关闭或注销时销毁。
    ~EditorActivityOutbox();

    /// @brief 查询本机记录开关，默认开启；采集还需要绑定账号。
    [[nodiscard]] bool tracking() const;
    /// @brief 修改本机记录许可；已经采集的时段仍保留至确认同步。
    void setTracking(bool enabled);
    /// @brief 为成功认证的服务端身份生成可用作目录名的稳定键。
    /// @details 目的地和用户名共同决定归属，参与摘要的输入不写入待传文件。
    [[nodiscard]] static std::string ownerKey(std::string_view host,
                                              std::uint16_t port, bool tls,
                                              std::string_view username);
    /// @brief 绑定下一批记录；空键表示会话结束，停止接受新时段。
    void bind(std::string owner);
    /// @brief 为当前账号追加区间。断网时也可保留同一账号的连续工作。
    /// @warning 操作帧调用，只改内存，不能在这里访问文件系统或等候后台任务。
    void record(EditorActivityClock::Interval interval);
    /// @brief 退出开始时封存本帧前的最后一批时段，后台准备重新检查账号目录。
    /// @warning 本方法只更新内存，随后由 tick 推进磁盘动作。
    void prepareFlush();
    /// @brief 当前账号的已结算时段已全部确认同步并清理。
    /// @warning 每帧调用，只读队列状态。
    [[nodiscard]] bool flushed() const;
    /// @brief 推进低频持久化以及当前账号要上传的已落盘批次。
    /// @param now UI 单调时间，避免频繁轮询有空闲的磁盘队列。
    /// @param latestEnd 允许上传的最晚 UTC 秒，负值表示尚无可信远端时钟。
    /// @param flush 退出期间允许提前加载本机积压以确认是否需要同步。
    /// 没有远端时钟时，调用者不得把提前加载的待传批次发往服务端。
    void tick(double now, std::int64_t latestEnd, bool flush = false);
    /// @brief 借用已落盘且待确认的批次；取走时段不等于已送达。
    [[nodiscard]] const Batch* pending() const;
    /// @brief 服务端确认本批后安排文件清理，失败或连接丢失时原文件可重试。
    void acknowledge();
    /// @brief 报告本机保存失败，区间继续保留并重试。
    [[nodiscard]] bool persistenceFailed() const;

private:
    class Impl;
    /// @brief 隔离异步读写和批次路径，不向账号 UI 泄露存储实现。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
