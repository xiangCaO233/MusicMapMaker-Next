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
/// 匿名批次在成功登录后原子转交给对应账号；不同账号或服务器的批次彼此隔离。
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

    /// @brief 查询持续记录许可，在未联网或未登录时也可记录。
    [[nodiscard]] bool tracking() const;
    /// @brief 修改本机记录许可；已经采集的时段仍保留至确认同步。
    void setTracking(bool enabled);
    /// @brief 为成功认证的服务端身份生成可用作目录名的稳定键。
    /// @details 目的地和用户名共同决定归属，参与摘要的输入不写入待传文件。
    [[nodiscard]] static std::string ownerKey(std::string_view host,
                                              std::uint16_t port, bool tls,
                                              std::string_view username);
    /// @brief 绑定下一批记录；空键代表用户显式退出后重新开始匿名记录。
    void bind(std::string owner);
    /// @brief 低开销追加区间，同一段连续工作可合并；队列无需服务器在线。
    /// @warning 操作帧调用，只改内存，不能在这里访问文件系统或等候后台任务。
    void record(EditorActivityClock::Interval interval);
    /// @brief 推进低频持久化以及当前账号要上传的已落盘批次。
    /// @param now UI 单调时间，避免频繁轮询有空闲的磁盘队列。
    /// @param latestEnd
    /// 已拉取远端后允许的最晚区间终点；负值只落盘，不加载待传批次。
    void tick(double now, std::int64_t latestEnd);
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
