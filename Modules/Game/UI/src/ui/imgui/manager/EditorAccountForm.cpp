#include "EditorAccountForm.h"

#include "EditorAccountAvatar.h"
#include "config/skin/translation/Translation.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

#include <algorithm>

namespace MMM::UI
{
namespace
{
/// @brief 设置页内容和装饰分组使用的内缩量，与其他页签的 Clay 分组一致。
/// @details Clay 布局以屏幕像素传入该值，ImGui 卡片也使用同一坐标单位。
constexpr float SETTINGS_INSET = 8.0F;
/// @brief 设置分组相邻控件的纵向间距，横向间距由外层设置页提供。
constexpr float SETTINGS_GROUP_SPACING = 4.0F;

/// @brief 预检密码是否达到可提交的最小字符数。
/// @param value ImGui 文本框维护的 UTF-8 密码，首尾空格也是密码内容。
/// @return 按 Unicode 码点计数，至少四个时返回真。
/// @details 此处只判断按钮可用性。服务端以收到的完整文本为准，
/// 仍独立校验字节上限和 UTF-8 格式。
/// @note 不施加字母、数字或大小写规则。
/// @warning 设置页每帧最多扫描固定长度的密码缓冲一次，不复制密码。
bool hasMinimumPassword(std::string_view value)
{
    // UTF-8 续字节以二进制 10 开头，单个汉字或表情不能按多个字符通过门槛。
    return std::ranges::count_if(value, [](unsigned char byte) {
               return (byte & 0xC0) != 0x80;
           }) >= 4;
}

/// @brief 仅允许验证码控件接收服务端可验证的 ASCII 数字。
/// @param input ImGui 字符过滤回调提供的当前输入或粘贴字符。
/// @return 允许字符时返回零，其余字符返回非零并保持原输入。
/// @warning 仅对实际输入事件执行，只比较当前字符。
int filterCodeDigit(ImGuiInputTextCallbackData* input)
{
    // 默认 CharsDecimal 还允许运算符，此处显式拒绝符号和全角数字。
    return input->EventChar < '0' || input->EventChar > '9' ? 1 : 0;
}

/// @brief 取中英文静态界面文案。
/// @param zh 当前界面是否使用简体中文。
/// @param chinese 中文文案字面量。
/// @param english 其余界面使用的英文回退文案。
/// @return 可直接交给 ImGui 的稳定零结尾字符串。
const char* text(bool zh, const char* chinese, const char* english)
{
    return zh ? chinese : english;
}

/// @brief 在登录、注册和资料视图使用相同的卡片标题字号。
/// @param title 已本地化的标题；较窄的卡片允许文字换行。
/// @details 每个状态只在卡片内显示一次标题，设置分类名已在侧栏。
/// @warning UI 每帧入口，只调整当前字体栈和控件间距。
void drawHeading(const char* title)
{
    // FontSizeBase 是未缩放字号，ImGui 会统一应用字体和 DPI 缩放。
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.4F);
    ImGui::TextWrapped("%s", title);
    ImGui::PopFont();
    // 使用当前分组间距建立层级，标题和输入不另计字号倍数留白。
    ImGui::Spacing();
}

/// @brief 绘制服务器已确认的账号资料和头像操作。
/// @details 此区域不保存认证凭据；在资料请求期间允许使用已知创作者名称绘制。
/// @param zh 是否显示简体中文。
/// @param profile 当前会话的资料视图；头像状态由服务端成功响应确认。
/// @param avatar 仅借用已经准备好的头像预览资源。
/// @return 本帧唯一的媒体或会话操作，没有按钮激活时返回 None。
/// @warning 设置页热路径，使用已有纹理和字符串视图，点击才返回操作。
EditorAccountForm::Action drawProfile(bool zh, EditorAccountProfileView profile,
                                      EditorAccountAvatar& avatar)
{
    using Action = EditorAccountForm::Action;
    drawHeading(TR_CACHE("ui.creator.account").data());
    // 头像尺寸取当前字体行高的倍数，使放大皮肤和窄屏保留同样的相对密度。
    avatar.draw(ImGui::GetFrameHeightWithSpacing() * 3.0F);
    ImGui::SameLine();
    // 创作者名称和邮箱用 TextUnformatted，避免将用户提供的百分号解释为格式串。
    ImGui::BeginGroup();
    // 资料列只占头像右侧的剩余空间，长用户名和邮箱在窄设置页也能完整阅读。
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(profile.m_name.data(),
                           profile.m_name.data() + profile.m_name.size());
    // 首次恢复会话时，待资料回包前不绘制占位邮箱，避免与已验证邮箱混淆。
    if ( !profile.m_email.empty() )
        ImGui::TextUnformatted(profile.m_email.data(),
                               profile.m_email.data() + profile.m_email.size());
    ImGui::PopTextWrapPos();
    ImGui::EndGroup();
    ImGui::Spacing();
    // 头像可直接替换；服务端尚无头像时不显示无效的移除按钮。
    auto action = Action::None;
    if ( FeedbackButton(text(zh, "上传头像", "Upload avatar")) )
        action = Action::ChooseAvatar;
    // 远端状态决定能否删除，GPU 预览延迟不影响已存在图片的操作。
    if ( profile.m_hasAvatar ) {
        ImGui::SameLine();
        if ( FeedbackButton(text(zh, "移除头像", "Remove avatar")) )
            action = Action::RemoveAvatar;
    }
    // 在选择文件前显示源格式和尺寸规则，避免上传失败后才告知限制。
    // 显示的是原图限制，头像在保存和预览时使用统一的方形布局。
    ImGui::TextDisabled("%s",
                        text(zh,
                             "PNG 或 JPEG，最大 2048 × 2048",
                             "PNG or JPEG, up to 2048 × 2048"));
    ImGui::Spacing();
    // 退出放到单独一行，避免与更新头像并列时误触会话操作。
    if ( FeedbackButton(text(zh, "退出登录", "Sign out")) )
        action = Action::Logout;
    return action;
}
}  // namespace

/// @brief 绘制设置页所需的登录表单或已验证资料。
/// @details 通过稳定的外层 ID，避免账号设置控件与独立统计窗口中的按钮共享状态。
/// 外层设置页保留已有滚动状态，卡片只影响右侧内容的行宽。
/// 无账号时仍复用原有表单状态，重新排版不会清除用户已输入的字段。
/// @param zh 当前界面是否使用简体中文。
/// @param busy 存在尚未完成的请求或文件选择时，拒绝其他会话动作。
/// @param profile 已验证资料视图；名称非空时不展示凭据输入。
/// @param avatar 与 profile 属于同一会话的已有预览。
/// @param status 当前请求的本地化状态；没有提示时不占用高度。
/// @return 一个同步动作；调用者在提交后台工作前复制借用的表单字段。
/// @warning 每帧绘制期间不访问服务端，也不准备纹理。
EditorAccountForm::Action EditorAccountForm::draw(
    bool zh, bool busy, EditorAccountProfileView profile,
    EditorAccountAvatar& avatar, const char* status)
{
    const auto  available = ImGui::GetContentRegionAvail().x;
    const float inset     = std::min(SETTINGS_INSET, available * 0.125F);
    const float width     = available - inset * 2.0F;
    // 停靠区域可能正缩到零宽。此时不创建退化容器，也不消耗表单动作。
    if ( width < 1.0F ) return Action::None;

    // 卡片铺满设置内容区，只在两侧预留与其他设置页一致的边距。
    // 登录和注册都沿用这一起点，注册面板增高仍交给外层设置页滚动。
    const auto origin = ImGui::GetCursorPos();
    ImGui::SetCursorPos({ origin.x + inset, origin.y + SETTINGS_INSET });
    // 背景、描边透明度和圆角沿用 Clay 装饰组的着色规则。
    // 输入框和按钮保留皮肤的 FramePadding，避免账号页出现另一套控件高度。
    const auto& style   = ImGui::GetStyle();
    auto        surface = style.Colors[ImGuiCol_FrameBg];
    auto        border  = style.Colors[ImGuiCol_Border];
    surface.w *= 0.35F;
    border.w *= 0.60F;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, surface);
    ImGui::PushStyleColor(ImGuiCol_Border, border);
    // 普通宽度保留与其他分组相同的内缩量，极窄时才减小水平内边距。
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        { std::min(SETTINGS_INSET, width * 0.125F), SETTINGS_INSET });
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, style.FrameRounding);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        { style.ItemSpacing.x, SETTINGS_GROUP_SPACING });
    auto action = Action::None;
    // 卡片随当前页面内容增高，不捕获设置窗口的滚轮或建立第二条滚动条。
    if ( ImGui::BeginChild(
             "EditorAccountSettings",
             { width, 0.0F },
             ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
             ImGuiWindowFlags_NoScrollbar |
                 ImGuiWindowFlags_NoScrollWithMouse) ) {
        // 一个任务槽使回包始终属于当前可见表单，等待期间统一禁用账号动作。
        ImGui::BeginDisabled(busy);
        action = profile.m_name.empty() ? drawCredentials(zh)
                                        : drawProfile(zh, profile, avatar);
        ImGui::EndDisabled();
        if ( status ) {
            // 状态与表单同宽；不中断热区和 Tab 键顺序，网络状态也不会变成控件。
            // 多行错误文案由自动高度计入外层窗口的滚动范围。
            ImGui::Spacing();
            ImGui::TextWrapped("%s", status);
        }
    }
    // 即使外部滚动裁掉卡片，也要结束 Child 并恢复皮肤样式。
    // 样式作用域不影响相邻设置页，也不会在卡片外留下额外颜色覆盖。
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    // Enter 与鼠标提交共用禁用条件；在途请求一律不接收新动作。
    return busy ? Action::None : action;
}

/// @brief 绘制未认证凭据，并将有效的单次提交转换成后台意图。
/// @details 注册与密码找回共用邮箱及验证码字段，只有注册需要填写创作者名称。
/// 发码和兑换的用途由调用方读取当前页面决定；密码登录不依赖发码状态。
/// @param zh 当前界面是否使用简体中文。
/// @return 本帧选择的操作；收到动作前，编辑字段不触发网络请求。
/// @warning 设置页每帧绘制，仅更新调用线程独占的有限表单缓冲。
EditorAccountForm::Action EditorAccountForm::drawCredentials(bool zh)
{
    const bool login      = m_page == Page::Login;
    const bool recovering = m_page == Page::ResetPassword;
    // 每套表单有独立 ImGui 输入状态，切换后不沿用上一页选区或活动输入控件。
    // 输入框仍使用原字段标识，调整尺寸不改变键盘导航或掩码行为。
    ImGui::PushID(static_cast<int>(m_page));
    // 账户状态的标题与字段都从目录读取，设置页和自定义语言可统一身份用语。
    drawHeading(login ? TR_CACHE("ui.creator.login").data()
                      : (recovering ? TR_CACHE("ui.creator.reset.title").data()
                                    : TR_CACHE("ui.creator.register").data()));
    // 找回页保留邮箱作为唯一身份输入，账号名由验证后的响应安全预填。
    // 返回登录仍在原设置卡片里，不打开第二个弹窗或改变工作区焦点。
    if ( recovering ) {
        ImGui::TextWrapped("%s", TR_CACHE("ui.creator.reset.hint").data());
    } else {
        ImGui::TextUnformatted(TR_CACHE("ui.creator.name").data());
        ImGui::SetNextItemWidth(-1.0F);
        // 注册挑战绑定发送时的账号。恢复入口只需要原邮箱，不要求知道原名称。
        if ( ImGui::InputText(
                 "##MapperName", m_username.data(), m_username.size()) )
            noteCodeSent(false);
    }
    ImGui::Spacing();

    auto action = Action::None;
    // 已有密码的账号只凭创作者名称和密码登录，避免把邮箱作为常规登录条件。
    if ( !login ) {
        ImGui::TextUnformatted(text(zh, "邮箱", "Email"));
        const auto* button = text(zh, "发送验证码", "Send code");
        const auto& style  = ImGui::GetStyle();
        // 在内容区足够时，邮箱输入框和发码按钮共享行。宽度计算包含皮肤留白，
        // 窄栏下若邮箱只剩几个像素，则把按钮移到下一行的右边。
        // 按钮自身也不超出可用宽度，避免英文长标签撑开外层设置窗口。
        const auto availableWidth = ImGui::GetContentRegionAvail().x;
        const auto buttonWidth    = std::min(
            availableWidth,
            ImGui::CalcTextSize(button).x + style.FramePadding.x * 2.0F);
        const auto fieldWidth =
            availableWidth - buttonWidth - style.ItemSpacing.x;
        const bool sideBySide = fieldWidth >= ImGui::GetFrameHeight() * 3.0F;
        ImGui::SetNextItemWidth(sideBySide ? fieldWidth : -1.0F);
        // 改变收件地址禁用兑换，即使上次请求成功也不沿用旧身份。
        // 改邮箱即切换收件人，先让原挑战失效，再允许新的发码操作。
        if ( ImGui::InputText("##Email", m_email.data(), m_email.size()) )
            noteCodeSent(false);
        if ( sideBySide ) {
            ImGui::SameLine();
        } else {
            // 下移仍靠右对齐，保持按钮与邮箱字段的关联并避免横向滚动。
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                                 std::max(0.0F, availableWidth - buttonWidth));
        }
        // 邮箱格式由服务端校验；此处只挡住没有输入的无效请求。
        ImGui::BeginDisabled(m_email.front() == '\0' ||
                             (!recovering && m_username.front() == '\0'));
        // 成功重发才替换短码；触发服务端冷却时允许继续使用先前的验证码。
        if ( FeedbackButton(button, { buttonWidth, 0.0F }) )
            action = Action::RequestCode;
        ImGui::EndDisabled();
        ImGui::Spacing();
        ImGui::TextUnformatted(text(zh, "验证码", "Verification code"));
        // 仅在服务器回复已发码后开放输入；代次切换可断开 ImGui 对旧缓冲的引用。
        ImGui::PushID(static_cast<int>(m_codeInputRevision));
        ImGui::BeginDisabled(!m_codeSent);
        ImGui::SetNextItemWidth(-1.0F);
        ImGui::InputText("##EmailCode",
                         m_code.data(),
                         m_code.size(),
                         ImGuiInputTextFlags_CallbackCharFilter |
                             ImGuiInputTextFlags_NoUndoRedo,
                         filterCodeDigit);
        ImGui::EndDisabled();
        ImGui::PopID();
        // 提示仅反映真实应答，等待发码和发送错误统一由外层展示。
        // 找回挑战的公开应答并不能证明邮箱已绑定，提示语也保持条件式。
        if ( m_codeSent )
            ImGui::TextDisabled(
                "%s",
                recovering
                    ? TR_CACHE("ui.creator.reset.code_requested").data()
                    : text(zh, "验证码已发送", "Verification code sent"));
        ImGui::Spacing();
    }

    ImGui::TextUnformatted(
        recovering ? TR_CACHE("ui.creator.reset.new_password").data()
                   : text(zh, "密码", "Password"));
    ImGui::SetNextItemWidth(-1.0F);
    // 使用掩码且禁止复制密码，禁用撤销也减少控件中的凭据历史。
    // 回车与登录按钮走同一准备条件，不会因密码字段先获得焦点而绕过校验。
    // 重置的两处密码字段使用一致的输入限制与回车行为。
    constexpr ImGuiInputTextFlags PASSWORD_FLAGS =
        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue |
        ImGuiInputTextFlags_NoUndoRedo;
    bool enter = ImGui::InputText(
        "##Password", m_password.data(), m_password.size(), PASSWORD_FLAGS);
    if ( recovering ) {
        ImGui::Spacing();
        ImGui::TextUnformatted(
            TR_CACHE("ui.creator.reset.confirm_password").data());
        ImGui::SetNextItemWidth(-1.0F);
        // 确认字段只在本地比对。密码重置也允许从确认框按回车提交。
        enter |= ImGui::InputText("##PasswordConfirmation",
                                  m_passwordConfirmation.data(),
                                  m_passwordConfirmation.size(),
                                  PASSWORD_FLAGS);
    }
    // 两次新密码按完整 UTF-8 字节比较。仅第一个值交给服务端验证。
    // 普通登录和新注册都不读取确认缓冲。
    const bool passwordsMatch =
        !recovering ||
        std::string_view(m_password.data()) == m_passwordConfirmation.data();
    if ( login ) {
        // 说明账号身份仅提供新建草稿的默认署名，创建者仍可编辑该字段。
        ImGui::TextWrapped("%s", TR_CACHE("ui.creator.login.hint").data());
    } else {
        ImGui::TextDisabled("%s",
                            text(zh, "至少 4 个字符", "At least 4 characters"));
        if ( !passwordsMatch && m_passwordConfirmation.front() != '\0' )
            ImGui::TextWrapped(
                "%s", TR_CACHE("ui.creator.reset.password_mismatch").data());
    }
    // 控件限制数字和长度，提交时检查是否已经填满六位，保留开头的零。
    const std::string_view codeText(m_code.data());
    const bool ready = (recovering || m_username.front() != '\0') &&
                       passwordsMatch &&
                       hasMinimumPassword(m_password.data()) &&
                       (login || (m_codeSent && codeText.size() == 6));

    // 最后一行输入与动作区留出独立间距，保持同一页内的交互顺序。
    ImGui::Spacing();
    const auto* submitLabel =
        login ? text(zh, "登录", "Sign in")
              : (recovering ? TR_CACHE("ui.creator.reset.submit").data()
                            : text(zh, "注册", "Register"));
    const auto* alternateLabel = login
                                     ? text(zh, "注册", "Register")
                                     : text(zh, "返回登录", "Back to sign in");
    const auto* recoveryLabel =
        login ? TR_CACHE("ui.creator.reset.open").data() : nullptr;
    const auto  available = ImGui::GetContentRegionAvail().x;
    const auto& style     = ImGui::GetStyle();
    // 登录同时提供注册和找回入口，其他页面只需要返回登录。
    const auto secondaryCount = login ? 2 : 1;
    // 先扣掉 SameLine 使用的实际间距，让最后一个按钮和输入框右沿对齐。
    const auto buttonSpace = available - style.ItemSpacing.x * secondaryCount;
    // 次按钮统一宽度，给最长译文留足空间，其余宽度给表单主操作。
    float secondaryTextWidth = ImGui::CalcTextSize(alternateLabel).x;
    if ( recoveryLabel )
        secondaryTextWidth =
            std::max(secondaryTextWidth, ImGui::CalcTextSize(recoveryLabel).x);
    const auto padding        = style.FramePadding.x * 2.0F;
    const auto secondaryWidth = std::max(secondaryTextWidth + padding,
                                         buttonSpace * (login ? 0.23F : 0.35F));
    const auto primaryWidth   = buttonSpace - secondaryWidth * secondaryCount;
    // 无法在同一行完整显示各按钮时改为等宽竖排，沿用同一套控件高度和间距。
    const bool inlineActions =
        primaryWidth >= ImGui::CalcTextSize(submitLabel).x + padding;
    const ImVec2 secondarySize{ inlineActions ? secondaryWidth : available,
                                0.0F };
    // 禁用状态只包住提交按钮，表单不完整时仍能在登录和注册间切换。
    ImGui::BeginDisabled(!ready);
    // 提交按钮采用皮肤中的强调色，次操作继续使用普通按钮背景。
    // 继续通过项目反馈入口绘制，启用态和悬停都保有既有的音效与颜色过渡。
    ImGui::PushStyleColor(ImGuiCol_Button, style.Colors[ImGuiCol_HeaderActive]);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          style.Colors[ImGuiCol_HeaderHovered]);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                          style.Colors[ImGuiCol_HeaderActive]);
    const bool pressed = FeedbackButton(
        submitLabel, { inlineActions ? primaryWidth : available, 0.0F });
    ImGui::PopStyleColor(3);
    // 重发验证码与提交同时出现时只保留重发，不使用已失效的旧挑战。
    if ( ready && (pressed || enter) && action == Action::None )
        action = login ? Action::Login : Action::Verify;
    ImGui::EndDisabled();
    if ( inlineActions ) ImGui::SameLine();
    // 页面切换优先于本帧的提交意图，切换后调用方清除旧错误和挑战。
    // 次按钮和主按钮使用同一高度，禁用主操作不会压缩其它按钮。
    if ( FeedbackButton(alternateLabel, secondarySize) ) {
        openPage(login ? Page::Register : Page::Login);
        action = Action::ChangedPage;
    }
    // 找回入口仍只切换表单页面。验证码的一次性请求由进入该页面后的显式操作发出。
    // 两个次操作走相同按钮入口，在窄栏下也保留正常的垂直内边距。
    if ( recoveryLabel ) {
        if ( inlineActions ) ImGui::SameLine();
        if ( FeedbackButton(recoveryLabel, secondarySize) ) {
            openPage(Page::ResetPassword);
            action = Action::ChangedPage;
        }
    }
    ImGui::PopID();
    return action;
}

/// @brief 刷新验证码的可编辑状态并废弃上一挑战的输入。
/// @param sent 仅在服务器确认当前挑战已发码时为 true。
/// @details 新挑战的验证码可能和旧邮件相同，清空文本可避免误把旧输入作为确认。
void EditorAccountForm::noteCodeSent(bool sent)
{
    m_codeSent = sent;
    m_code.fill(0);
    // 变更控件 ID，避免 ImGui 将仍有焦点的旧编辑状态写回已清空的字段。
    ++m_codeInputRevision;
}

/// @brief 只重置认证相关输入；常用账号名依旧可供再次登录使用。
/// @details 状态清理由页面切换实现，回到默认登录页时不会发送用户数据。
void EditorAccountForm::reset(std::string_view verifiedUsername)
{
    openPage(Page::Login);
    // 成功找回的名称来自已验证邮箱，覆盖用户此前可能填错的登录名。
    if ( !verifiedUsername.empty() ) {
        m_username.fill(0);
        // 预留终止符，服务端返回的名称遵循注册和登录的相同字节上限。
        std::ranges::copy(verifiedUsername.substr(0, m_username.size() - 1),
                          m_username.begin());
    }
}

/// @brief 进入指定页面并清除上一页验证码、邮箱和密码。
/// @param page 本次切换目标；外部已发邮件的挑战由调用方单独清除。
void EditorAccountForm::openPage(Page page)
{
    m_page = page;
    // 仅保留名称便于再次填写，验证码和密码不得跨注册、登录和找回流程复用。
    m_email.fill(0);
    m_password.fill(0);
    // 重置页额外持有确认缓冲，离开页面及成功重置时一起清理。
    m_passwordConfirmation.fill(0);
    noteCodeSent(false);
}

/// @brief 获取当前表单的用途，认证控制器据此选择发码和兑换协议。
EditorAccountForm::Page EditorAccountForm::page() const
{
    return m_page;
}

/// @brief 返回本帧可提交的创作者名称；表单字段始终以零字符结尾。
/// @return 借用成员缓冲，只可在 UI 线程同步使用。
const char* EditorAccountForm::username() const
{
    return m_username.data();
}

/// @brief 返回发送验证码所需的收件地址。
/// @return 当前表单的借用字符串，登录页没有需要发送的邮箱。
const char* EditorAccountForm::email() const
{
    return m_email.data();
}

/// @brief 返回保留前导零的验证码，而非可丢失位数的整数。
/// @return 借用当前挑战的表单输入；刷新发码状态后旧值即失效。
const char* EditorAccountForm::code() const
{
    return m_code.data();
}

/// @brief 返回本次登录或验证使用的原始密码字节。
/// @return 短期借用，仅在调用者复制进当次认证请求时使用。
const char* EditorAccountForm::password() const
{
    return m_password.data();
}
}  // namespace MMM::UI
