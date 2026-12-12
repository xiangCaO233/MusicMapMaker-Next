#pragma once

#include <nlohmann/json_fwd.hpp>

#include <chrono>
#include <functional>
#include <stop_token>

namespace MMM::Network
{
struct GallerySession;

namespace Internal
{
/// @brief 串行收发一个版本化展览帧的借用函数。
/// @details 只在 withGallerySocket 的事务回调内有效；同一 socket 复用握手。
/// @details
/// 调用者顺序消费每个应答后再发送下一帧，避免多个缓冲或服务器任务交叉。
/// 同一批分片共用取消来源或截止时间，单个回包不会重置事务策略。
using GalleryExchange = std::function<nlohmann::json(nlohmann::json)>;

/// @brief 使用账户网络栈对展览固定路由执行不同长度的后台事务。
/// @param timeout 无取消入口时的事务上限，避免后台预取无限占用线程。
/// @param stop 交互传输提供的取消令牌，建连后取代事务时限。
/// @warning 仅在后台任务调用，提供令牌的窗口必须在销毁时发出取消。
/// @note 使用固定回环或 TLS 路由，不由帖子文本、资产 ID 或 URL 字段选择目标。
[[nodiscard]] nlohmann::json withGallerySocket(
    const GallerySession& session, std::chrono::seconds timeout,
    const std::function<nlohmann::json(const GalleryExchange&)>& task,
    std::stop_token                                              stop = {});
}  // namespace Internal
}  // namespace MMM::Network
