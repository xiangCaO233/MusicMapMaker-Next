#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <string_view>

namespace MMM::Network
{
/// @brief 执行一次版本化的身份验证、账户资料或写谱统计请求。
/// @param host 与协作信令共用的服务器主机名，不含 URL 路径。
/// @param port 与协作信令共用的监听端口。
/// @param tls 生产环境必须使用 WSS；仅回环夹具允许明文。
/// @param request 含字符串 type 的账户操作对象，传输层补入协议版本。
/// @return 服务端应答，或包含本地传输错误码的 JSON 对象。
/// @details 头像始终以完整 Base64 值交付，传输层在同一连接内自动分块和重组。
/// 普通登录、注册和统计继续单次交换；各字段的业务验证由调用方负责。
/// @warning 后台线程专用；进行 TLS 握手并等待有界远端应答。
[[nodiscard]] nlohmann::json requestEditorActivity(std::string_view host,
                                                   std::uint16_t port, bool tls,
                                                   nlohmann::json request);
}  // namespace MMM::Network
