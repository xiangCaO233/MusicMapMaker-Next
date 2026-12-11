#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace MMM::UI
{
/// @brief 当前设备上一次成功验证的会话与原服务器身份。
/// @details 只留存可撤销的会话令牌，不保存密码或邮件验证码。
struct EditorAccountSession {
    std::string m_host;  ///< @brief 发放令牌的服务器，恢复时不得改指另一地址。
    std::uint16_t m_port{};      ///< @brief 发放令牌的服务端口。
    bool          m_tls = true;  ///< @brief 远程服务器必须使用 TLS。
    std::string   m_username;    ///< @brief 服务端认证过的规范用户名。
    std::string   m_token;       ///< @brief 设备令牌，永不进入日志和通用配置。
    /// @brief 离线创作时间所属的固定名称，旧文件缺少该字段时用用户名。
    std::string m_activityName{};
};

/// @brief 判断账号请求目的地能否传递令牌，明文只允许回环开发服务。
/// @param host 主机名或地址，不能包含 URL 路径或用户信息。
/// @param tls 是否通过带证书校验的安全连接。
[[nodiscard]] bool allowsEditorAccountServer(std::string_view host, bool tls);
/// @brief 从私有目录恢复同一设备的凭据；损坏或不安全的记录视为不可用。
/// @param directory 独立用户配置子目录，不能是符号链接。
/// @return 读取失败时为空，成功仍需联系签发服务器确认有效性。
[[nodiscard]] std::optional<EditorAccountSession> loadEditorAccountSession(
    const std::filesystem::path& directory);
/// @brief 原子发布一份已验证凭据；调用方仅在认证成功时保存。
/// @param session 认证响应和签发端点组成的设备记录。
/// @return 写完完整记录并设置私有权限后才返回真。
[[nodiscard]] bool saveEditorAccountSession(
    const std::filesystem::path& directory,
    const EditorAccountSession&  session);
/// @brief 退出或服务端撤销后移除本机记录。
/// @details 允许首次退出时凭据尚未落盘，删除操作可重试。
[[nodiscard]] bool forgetEditorAccountSession(
    const std::filesystem::path& directory);
}  // namespace MMM::UI
