#pragma once

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <future>
#include <string_view>

namespace MMM::Config
{
struct CollaborationServerSettings;
}

namespace MMM::UI
{
/// @brief 比较云端与本地时间，明确确认两次后才覆盖设置。
class EditorCloudSettingsSync
{
public:
    /// @brief 渲染两种同步方向及对应确认步骤。
    /// @warning 每帧只显示状态。只有明确点击才调用后台任务或冻结本机设置。
    void draw(const Config::CollaborationServerSettings& server,
              std::string_view                           token);
    /// @brief 非阻塞消费已完成请求，下载成功后应用到编辑器。
    /// @warning 每帧调用。配置写入只由已确认下载的成功回执触发。
    void poll();
    /// @brief 登出时清除当前账号状态，旧设备请求不能修改新账号的本机设置。
    void reset();

private:
    /// @brief 同步分为读取元数据、两步确认及提交。空闲状态可以重新选择方向。
    enum class Stage { Idle, Loading, Compare, Confirm, Sending };
    /// @brief 冻结服务端点及已经确认的请求，任务不持有面板引用。
    void request(const Config::CollaborationServerSettings& server,
                 std::string_view token, nlohmann::json payload, Stage stage);

    /// @brief 当前确认或传输阶段。
    Stage m_stage = Stage::Idle;
    /// @brief 当前方向为从本机覆盖云端。
    bool m_upload = false;
    /// @brief 首次展开分别等待卡片测量和父级滚动范围更新，之后不再干预滚动。
    int m_revealFrames = 0;
    /// @brief 最近一次操作的反馈翻译键。
    const char* m_status = nullptr;
    /// @brief 已展示并等待用户确认的云端版本。
    std::int64_t m_version = 0;
    /// @brief 该版本的服务端同步时间。
    std::int64_t m_cloudTime = 0;
    /// @brief 本地时钟的秒级刷新边界。
    double m_nextTimeUpdate = 0.0;
    /// @brief 当前本机时间的显示缓存。
    std::array<char, 24> m_localTimeText{};
    /// @brief 已确认云端时间的显示缓存。
    std::array<char, 24> m_cloudTimeText{};
    /// @brief 同步请求与统计和头像使用不同的槽位。
    std::future<nlohmann::json> m_job;
};
}  // namespace MMM::UI
