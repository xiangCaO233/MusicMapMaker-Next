#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace MMM::UI
{
class EditorAccountAvatar;
class EditorActivityCalendar;

/// @brief 账号概览及二级详情共用的设置卡片与皮肤样式。
/// @details 复用外层设置滚动，窗口太窄时不创建子窗口。
/// @warning UI 每帧成对管理 ImGui 状态，无存储访问。
class CreatorSettingsCard
{
public:
    /// @brief 在当前设置正文创建使用稳定 ID 的卡片。
    explicit CreatorSettingsCard(const char* id);
    /// @brief 结束卡片并恢复调用者原有的皮肤样式。
    ~CreatorSettingsCard();
    /// @brief 成对管理 ImGui 作用域，禁止复制。
    CreatorSettingsCard(const CreatorSettingsCard&) = delete;
    /// @brief 禁止用另一张卡片替换活动作用域。
    CreatorSettingsCard& operator=(const CreatorSettingsCard&) = delete;
    /// @brief 返回 ImGui 当前帧是否允许继续绘制卡片正文。
    [[nodiscard]] bool visible() const { return m_visible; }

    /// @brief 在设置页和公开资料中使用相同的居中头像和下方留白。
    /// @warning 每帧只借用已准备好的头像，不能在此加载图片。
    static void drawCenteredAvatar(EditorAccountAvatar& avatar);
    /// @brief 在卡片当前行居中绘制文字，可选的数值在放不下时另起一行。
    /// @warning 每帧按当前字体测量，文字仅借用到绘制结束。
    static void drawCenteredText(const char* label,
                                 const char* value = nullptr);
    /// @brief 按当前皮肤和译文绘制居中的反馈按钮，返回本帧是否点击。
    /// @warning 可见帧仅测量当前按钮，不跨帧保存控件宽度。
    [[nodiscard]] static bool centeredButton(const char* label);

private:
    /// @brief 已经创建子窗口时，即使正文被裁剪也需要结束。
    bool m_begun = false;
    /// @brief 当前帧正文没有被外层滚动完全裁剪。
    bool m_visible = false;
};

/// @brief 供账号设置绘制的已确认资料，生命周期仅覆盖当前绘制。
struct EditorAccountProfileView {
    /// @brief 为空时显示未登录表单。
    std::string_view m_name;
    /// @brief 已验证邮箱，可在资料加载期间为空。
    std::string_view m_email;
    /// @brief 当前服务端头像是否存在，独立于 Vulkan 预览状态。
    bool m_hasAvatar = false;
    /// @brief 周报确认的累计创作时间，空指针表示尚未取得有效数据。
    /// @details 借用调用方本帧的零结尾文本，不持有报告或发起额外请求。
    const char* m_totalCreationTime = nullptr;
    /// @brief 同一份报告的累计秒数，仅在显示文本非空时有效。
    /// @details 徽标按原始秒数选级，不从已经格式化的时长文本反推。
    std::int64_t m_totalCreationSeconds = 0;
};

/// @brief 账号页表单只产生用户动作，网络与会话状态由调用者处理。
class EditorAccountForm
{
public:
    /// @brief 凭据表单的流程，已登录时 Login 对应账号详情。
    enum class Page {
        Login,
        Register,
        ResetPassword,
        ChangePassword,
        ChangeUsername
    };
    /// @brief 一帧内可提交的单一用户意图。
    enum class Action {
        None,             ///< 继续绘制，无需修改会话。
        ChangedPage,      ///< 释放上一页在调用方保存的验证码挑战和错误。
        RequestCode,      ///< 依据当前页面提交注册或密码重置的发码请求。
        Login,            ///< 使用创作者名称和密码提交登录。
        Verify,           ///< 使用验证码或旧密码提交当前流程。
        ChangeUsername,   ///< 使用现有会话提交修改用户名。
        ChooseAvatar,     ///< 请求打开文件选择器，确认后才上传。
        RemoveAvatar,     ///< 请求删除服务端保存的头像。
        AvatarPlacement,  ///< 请求保存新的头像所在位置。
        AvatarShape,      ///< 请求保存新的头像轮廓。
        OpenStatistics,   ///< 打开当前账号的统计二级页。
        Logout            ///< 清除会话并恢复本地 Creator。
    };

    /// @brief 绘制账号状态或凭据表单，返回请求信息仍保存在本对象中。
    /// @param status 当前请求的本地化状态，空指针表示没有待显示的信息。
    /// @details 账号卡片使用设置内容区的可用宽度，并由外层处理滚动。
    /// @warning 设置页每帧入口。只做排版和改写表单，不读取文件或请求网络。
    [[nodiscard]] Action draw(bool chinese, bool busy,
                              EditorAccountProfileView      profile,
                              EditorAccountAvatar&          avatar,
                              const EditorActivityCalendar& calendar,
                              const char*                   status);

    /// @brief 服务端发码后才开放验证码提交；新代码不能沿用旧输入。
    void noteCodeSent(bool sent);
    /// @brief 清除私密字段并返回登录页；重置密码后可预填邮箱验证得到的名称。
    /// @param verifiedUsername 服务端确认的账号名，空值保留已有名称。
    void reset(std::string_view verifiedUsername = {});
    /// @brief 当前页面决定验证码的业务用途，必须与服务端挑战一致。
    [[nodiscard]] Page page() const;
    /// @brief 借用表单用户名，调用者在派发后台任务前应复制。
    [[nodiscard]] const char* username() const;
    /// @brief 借用表单邮箱，找回密码使用已绑定的地址。
    [[nodiscard]] const char* email() const;
    /// @brief 借用验证码数字文本，保留前导零。
    [[nodiscard]] const char* code() const;
    /// @brief 借用密码字节，只用于派发一次认证请求。
    [[nodiscard]] const char* password() const;
    /// @brief 借用当前密码，只用于已登录的改密请求。
    [[nodiscard]] const char* currentPassword() const;
    /// @brief 借用此次选择的位置值，只在 AvatarPlacement 动作后读取。
    [[nodiscard]] int avatarPlacement() const { return m_avatarPlacement; }
    /// @brief 借用此次选择的形状，只在 AvatarShape 动作后读取。
    [[nodiscard]] bool avatarCircular() const { return m_avatarCircular; }

private:
    /// @brief 暂存本帧选择，UI 仍以服务端确认的配置绘制。
    int m_avatarPlacement = 0;
    /// @brief 形状选择与位置独立上报，避免覆盖其他设备的修改。
    bool m_avatarCircular = false;
    /// @brief 绘制资料与头像操作，打开密码重置时锁定绑定邮箱。
    /// @warning 设置页每帧绘制，只使用已有纹理并返回用户操作。
    [[nodiscard]] Action drawProfile(bool chinese, bool busy,
                                     EditorAccountProfileView      profile,
                                     EditorAccountAvatar&          avatar,
                                     const EditorActivityCalendar& calendar);
    /// @brief 绘制凭据输入，已登录重置时邮箱只读，取消后返回详情。
    /// @warning 每帧只处理表单状态，无阻塞任务。
    [[nodiscard]] Action drawCredentials(bool chinese, bool signedIn);
    /// @brief 切换页面后清除邮箱、验证码和密码，只保留创作者名称。
    void openPage(Page page);

    /// @brief 32 个 Unicode 字符预留最多 128 个 UTF-8 字节和终止符。
    std::array<char, 129> m_username{};
    /// @brief 邮箱 RFC 长度上限加终止符。
    std::array<char, 255> m_email{};
    /// @brief 固定六位验证码及终止符，以文本保存前导零。
    std::array<char, 7> m_code{};
    /// @brief 密码最多 256 个 UTF-8 字节，切换页面时清空。
    std::array<char, 257> m_password{};
    /// @brief 旧密码与新密码分开保存，仅用于已登录的改密。
    std::array<char, 257> m_currentPassword{};
    /// @brief 注册或重置时的确认输入，仅在本地比较。
    std::array<char, 257> m_passwordConfirmation{};
    /// @brief 界面启动时只显示用户名和密码。
    Page m_page = Page::Login;
    /// @brief 当前身份与后台已确认的验证码挑战匹配。
    bool m_codeSent = false;
    /// @brief 验证码输入 ID 的代次；变更后 ImGui 不再恢复旧挑战的编辑缓冲。
    unsigned int m_codeInputRevision = 0;
};
}  // namespace MMM::UI
