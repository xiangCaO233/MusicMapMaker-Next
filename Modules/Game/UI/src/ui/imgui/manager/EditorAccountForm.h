#pragma once

#include <array>
#include <string_view>

namespace MMM::UI
{
class EditorAccountAvatar;

/// @brief 供账号设置绘制的已确认资料，生命周期仅覆盖当前绘制。
struct EditorAccountProfileView {
    /// @brief 为空时显示未登录表单。
    std::string_view m_name;
    /// @brief 已验证邮箱，可在资料加载期间为空。
    std::string_view m_email;
    /// @brief 当前服务端头像是否存在，独立于 Vulkan 预览状态。
    bool m_hasAvatar = false;
};

/// @brief 账号页表单只产生用户动作，网络与会话状态由调用者处理。
class EditorAccountForm
{
public:
    /// @brief 未登录账号页的可见流程，清除会话后回到 Login。
    enum class Page { Login, Register, SetPassword };
    /// @brief 一帧内可提交的单一用户意图。
    enum class Action {
        None,          ///< 继续绘制，无需修改会话。
        ChangedPage,   ///< 释放上一页在调用方保存的验证码挑战和错误。
        RequestCode,   ///< 依据当前页面提交注册或旧账号升级的发码请求。
        Login,         ///< 使用谱师名和密码提交登录。
        Verify,        ///< 使用已发的验证码和新密码提交当前流程。
        ChooseAvatar,  ///< 请求打开文件选择器，确认后才上传。
        RemoveAvatar,  ///< 请求删除服务端保存的头像。
        Logout         ///< 清除会话并恢复本地 Creator。
    };

    /// @brief 绘制账号状态或凭据表单，返回请求信息仍保存在本对象中。
    /// @param status 当前请求的本地化状态，空指针表示没有待显示的信息。
    /// @details 设置的大内容区只用于定位卡片，表单列不会随内容区无限增长。
    /// @warning 设置页每帧入口。只做排版和改写表单，不读取文件或请求网络。
    [[nodiscard]] Action draw(bool chinese, bool busy, bool offerPasswordSetup,
                              EditorAccountProfileView profile,
                              EditorAccountAvatar& avatar, const char* status);

    /// @brief 服务端发码后才开放验证码提交；新代码不能沿用旧输入。
    void noteCodeSent(bool sent);
    /// @brief 登录或退出后清除私密字段，保留谱师名以便再次登录。
    void reset();
    /// @brief 用于区分新注册验证码和旧账号迁移验证码。
    [[nodiscard]] bool isRegistering() const;
    /// @brief 借用表单用户名，调用者在派发后台任务前应复制。
    [[nodiscard]] const char* username() const;
    /// @brief 借用表单邮箱，旧账号迁移时也必须验证该地址。
    [[nodiscard]] const char* email() const;
    /// @brief 借用验证码数字文本，保留前导零。
    [[nodiscard]] const char* code() const;
    /// @brief 借用密码字节，只用于派发一次认证请求。
    [[nodiscard]] const char* password() const;

private:
    /// @brief 绘制三种未登录状态共用的输入，修改发码身份使验证码失效。
    /// @warning 每帧只处理表单状态，无阻塞任务。
    [[nodiscard]] Action drawCredentials(bool chinese, bool offerPasswordSetup);
    /// @brief 切换页面后清除邮箱、验证码和密码，只保留谱师名。
    void openPage(Page page);

    /// @brief 32 个 Unicode 字符预留最多 128 个 UTF-8 字节和终止符。
    std::array<char, 129> m_username{};
    /// @brief 邮箱 RFC 长度上限加终止符。
    std::array<char, 255> m_email{};
    /// @brief 固定六位验证码及终止符，以文本保存前导零。
    std::array<char, 7> m_code{};
    /// @brief 密码最多 256 个 UTF-8 字节，切换页面时清空。
    std::array<char, 257> m_password{};
    /// @brief 界面启动时只显示用户名和密码。
    Page m_page = Page::Login;
    /// @brief 当前身份与后台已确认的验证码挑战匹配。
    bool m_codeSent = false;
    /// @brief 验证码输入 ID 的代次；变更后 ImGui 不再恢复旧挑战的编辑缓冲。
    unsigned int m_codeInputRevision = 0;
};
}  // namespace MMM::UI
