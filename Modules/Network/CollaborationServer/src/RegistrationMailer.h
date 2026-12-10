#pragma once

#include <nlohmann/json_fwd.hpp>

#include <string>
#include <string_view>

namespace MMM::Network::CollaborationServer
{
/// @brief 从服务器冷加载邮件模板，从部署环境读取与 Fider 共用的 SMTP 设置。
class RegistrationMailer
{
public:
    /// @brief 校验传输与模板设置；凭据留在环境文件。
    [[nodiscard]] bool configure(const nlohmann::json& config);
    /// @brief 通过 TLS 投递 UTF-8 验证邮件；失败由上层撤销对应挑战。
    /// @warning 仅由后台服务工作线程调用，最久阻塞到 SMTP 传输超时。
    [[nodiscard]] bool send(std::string_view email,
                            std::string_view code) const;

private:
    /// @brief libcurl 专用 SMTP URL，包含端口与 TLS 模式。
    std::string m_url;
    /// @brief 发信地址，同时用于信封发送方与 From 头。
    std::string m_from;
    /// @brief 中继认证用户名，空值表示中继无需认证。
    std::string m_username;
    /// @brief 中继认证密码，来自部署环境。
    std::string m_password;
    /// @brief 认证服务器证书所用的系统或部署专用 CA 文件。
    std::string m_caFile;
    /// @brief 邮件标题，按 RFC 2047 编码后发送。
    std::string m_subject;
    /// @brief UTF-8 正文模板，用 {{code}} 代入注册或登录验证码。
    std::string m_body;
};

/// @brief 判定账户地址是否符合服务支持的 ASCII 邮箱格式及邮件头限制。
[[nodiscard]] bool validAccountEmail(std::string_view email);
}  // namespace MMM::Network::CollaborationServer
