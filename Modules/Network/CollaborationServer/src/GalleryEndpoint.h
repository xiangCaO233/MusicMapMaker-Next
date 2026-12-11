#pragma once

#include <nlohmann/json_fwd.hpp>

#include <memory>

namespace MMM::Network::CollaborationServer
{
class AccountEndpoint;

/// @brief 创建独立展览端点，复用账户身份但使用独立工作线程和展览数据库。
/// @pre 账户端点已启动并初始化 curl。展览端点必须先于账户端点释放。
/// @return 配置和存储均就绪时返回服务，失败返回空指针。
/// @param config 启用独立展览的服务配置，仅在冷加载阶段借用。
/// @param accountConfig 现有设备会话所在的账户数据库配置。
[[nodiscard]] std::unique_ptr<AccountEndpoint> createGalleryEndpoint(
    const nlohmann::json& config, const nlohmann::json& accountConfig);
}  // namespace MMM::Network::CollaborationServer
