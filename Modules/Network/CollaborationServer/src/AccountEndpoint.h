#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <deque>
#include <memory>
#include <string>

namespace MMM::Network::CollaborationServer
{
/// @brief 连接代次随任务往返，避免将响应发给复用同一 RTC 句柄的连接。
struct AccountFrame {
    /// @brief 当前 WebSocket 句柄。
    int m_socket = 0;
    /// @brief 由信令监听器分配的唯一连接代次。
    std::uint64_t m_generation = 0;
    /// @brief 原始请求或序列化响应，所有权随队列转移。
    std::string m_body;
};

/// @brief 绑定到 /mmm-account 的后台服务。信令线程只交换有界消息队列。
/// @note SQLite 和 SMTP 的生命周期由实现独占，信令只借用已启动实例。
class AccountEndpoint
{
public:
    /// @brief 等待后台工作线程离开后释放 SQLite 和网络资源。
    virtual ~AccountEndpoint() = default;
    /// @brief 提交请求；队列已满时返回 false 供客户端按限流处理。
    [[nodiscard]] virtual bool submit(AccountFrame frame) = 0;
    /// @brief 移出当前已经完成的响应，不等待后台任务。
    virtual void drain(std::deque<AccountFrame>& ready) = 0;
};

/// @brief 根据冷加载设置启动 SQLite 与发信后台；创建失败返回空。
[[nodiscard]] std::unique_ptr<AccountEndpoint> createAccountEndpoint(
    const nlohmann::json& config);
}  // namespace MMM::Network::CollaborationServer
