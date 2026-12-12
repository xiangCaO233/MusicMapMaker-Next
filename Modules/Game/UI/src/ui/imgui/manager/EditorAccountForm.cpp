#include "EditorAccountForm.h"

#include "EditorAccountAvatar.h"
#include "EditorActivityCalendar.h"
#include "EditorCreationProficiency.h"
#include "config/AppConfig.h"
#include "config/CreatorAvatarPlacement.h"
#include "config/skin/translation/Translation.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>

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

/// @brief 在卡片当前行水平居中，保留皮肤提供的左右内边距。
/// @param width 控件实际占位宽度，按钮包含皮肤内边距。
/// @details 每帧以这一行的起点重新定位，随停靠区域宽度变化。
/// @warning 每帧仅调整当前绘制游标，宽控件留给调用方约束或换行。
void centerItem(float width)
{
    ImGui::SetCursorPosX(
        ImGui::GetCursorPosX() +
        std::max(0.0F, (ImGui::GetContentRegionAvail().x - width) * 0.5F));
}

/// @brief 计算包含皮肤水平内边距的按钮自然宽度。
/// @param label 按钮实际使用的译文，使用活动字体测量。
/// @warning 每帧只测量已本地化的短标签。
float buttonWidth(const char* label)
{
    return ImGui::CalcTextSize(label).x +
           ImGui::GetStyle().FramePadding.x * 2.0F;
}

/// @brief 在头像说明下方绘制账号互斥位置选项。
/// @details 配置由账号拥有。单击仅返回新选择，待网络确认后才改变选中项。
/// 隐藏仅影响工作区两侧，账号页仍显示同一份可上传的预览。
/// 工作区只使用当前账号的确认值，退出后不会显示其他账号的偏好。
/// 使用本地化宽度决定布局，文字缩放后也能到达最后的隐藏选项。
/// @warning 热路径只测量五个短标签，只在点击不同项时返回操作。
std::optional<Config::CreatorAvatarPlacement> drawAvatarPlacement()
{
    using Placement    = Config::CreatorAvatarPlacement;
    auto&      config  = Config::AppConfig::instance();
    const auto current = config.creatorAvatarPlacement();
    // 每帧只借用已加载的翻译。不缓存显示宽度，以适应重新停靠和字体缩放。
    // 文案依语言变化，按钮与持久设置的绑定使用固定的枚举次序。
    static constexpr std::array placements{ Placement::SidebarTop,
                                            Placement::SidebarBottom,
                                            Placement::ToolbarTop,
                                            Placement::ToolbarBottom,
                                            Placement::Hidden };
    const std::array labels{ TR_CACHE("ui.creator.avatar.top_left").data(),
                             TR_CACHE("ui.creator.avatar.bottom_left").data(),
                             TR_CACHE("ui.creator.avatar.top_right").data(),
                             TR_CACHE("ui.creator.avatar.bottom_right").data(),
                             TR_CACHE("ui.creator.avatar.hidden").data() };
    const auto*      heading = TR_CACHE("ui.creator.avatar.display").data();
    // 标题单独置于选项上方，纵向降级时不与任一方位按钮配成一项。
    centerItem(ImGui::CalcTextSize(heading).x);
    ImGui::TextUnformatted(heading);

    // 同一行采用等宽按钮；窄栏整体切为纵排，保持顺序和选中样式。
    const auto available = ImGui::GetContentRegionAvail().x;
    // 必须以最长标签作为统一宽度下限，其中隐藏项常比方位短标签更宽。
    float maxWidth = 0.0F;
    for ( const auto* label : labels )
        maxWidth = std::max(maxWidth, buttonWidth(label));
    const auto spacing = ImGui::GetStyle().ItemSpacing.x;
    // 只累加实际的四段间距，末尾没有间距，才能让整行几何居中。
    const auto rowWidth =
        maxWidth * labels.size() + spacing * (labels.size() - 1);
    const bool fitsRow   = rowWidth <= available;
    const auto itemWidth = std::min(available, maxWidth);
    // 宽栏只移动整行开头，同行控件继续由 ImGui 自动推进。
    if ( fitsRow ) centerItem(rowWidth);
    // 只有绘制完成才能返回动作，行内按钮无需知道账号地址或令牌。
    // 使用单个可选值描述点击，不改变尚未获服务端确认的选中样式。
    std::optional<Placement> selected;
    for ( std::size_t index = 0; index < labels.size(); ++index ) {
        // 竖排的起点按每行重算，不继承上一项所在位置。
        if ( !fitsRow ) centerItem(itemWidth);
        // 选中状态由同一帧快照判定；切换后下一帧最多显示一个活动外观。
        // 统一按钮内部保持同样的键盘导航与主题反馈，选中只改变配色。
        if ( FeedbackSelectableButton(labels[index],
                                      current == placements[index],
                                      { itemWidth, 0.0F }) &&
             current != placements[index] )
            selected = placements[index];
        // 重复点击当前选项无需请求服务端。
        if ( fitsRow && index + 1 < labels.size() ) ImGui::SameLine();
    }
    // 最后一项后保留正常换行，后续资料字段仍使用卡片原左边距。
    return selected;
}

/// @brief 绘制两个互斥的头像形状，详情预览和独立头像窗共用此偏好。
/// @details 形状与展示位置互相独立，即使隐藏工作区头像也可预览。
/// 上传决定图片裁切范围，此处仅控制最终绘制所用的轮廓。
/// @warning 每帧只测量固定标签，选择变更时才交给会话处理。
std::optional<bool> drawAvatarShape()
{
    const auto* heading = TR_CACHE("ui.creator.avatar.shape").data();
    centerItem(ImGui::CalcTextSize(heading).x);
    ImGui::TextUnformatted(heading);
    const std::array labels{ TR_CACHE("ui.creator.avatar.rectangle").data(),
                             TR_CACHE("ui.creator.avatar.circle").data() };
    // 只在完整的一行能容下两种译文时并排。与位置按钮使用同样的选中反馈。
    // 与位置区分别测量，形状只有两个短选项，较窄时仍可保留这一行。
    const float available = ImGui::GetContentRegionAvail().x;
    const float width     = std::min(
        available, std::max(buttonWidth(labels[0]), buttonWidth(labels[1])));
    const float rowWidth   = 2.0F * width + ImGui::GetStyle().ItemSpacing.x;
    const bool  horizontal = rowWidth <= available;
    auto&       config     = Config::AppConfig::instance();
    // 直接借用当前账号确认值，旧账号默认矩形。
    const auto circular = config.creatorAvatarCircular();
    if ( horizontal ) centerItem(rowWidth);
    // 可选类型区分选择矩形与没有选择，两个状态不可用同一个假值表达。
    std::optional<bool> selected;
    // 固定顺序使矩形在前，单一布尔值保证两种选中外观互斥。
    for ( bool circle : { false, true } ) {
        if ( !horizontal ) centerItem(width);
        if ( FeedbackSelectableButton(
                 labels[circle], circular == circle, { width, 0.0F }) &&
             circular != circle )
            selected = circle;
        // 只提交新选择，确认后的外观还会供其他设备读取。
        if ( horizontal && !circle ) ImGui::SameLine();
    }
    return selected;
}
}  // namespace

/// @brief 头像尺寸跟随行高，极窄的停靠栏以卡片可用宽度为上限。
/// @warning 每帧只设置本行位置，占位图和已加载图片使用同一边长。
void CreatorSettingsCard::drawCenteredAvatar(EditorAccountAvatar& avatar)
{
    // 两个入口共享这组尺寸，切换页面时不依赖姓名长度或操作数量。
    // 先确定实际边长再移动游标，否则窄栏的剩余宽度会被减去左侧留白。
    // 头像遮罩由原有组件决定，卡片仅管理方形占位和组件之间的间距。
    const auto side = std::min(ImGui::GetContentRegionAvail().x,
                               ImGui::GetFrameHeightWithSpacing() * 3.0F);
    centerItem(side);
    avatar.draw(side);
    ImGui::Spacing();
}

/// @brief 将一行资料或提示放在当前卡片的水平中线上。
/// @param label 原始名称或译文，不将用户名中的格式字符解释为占位符。
/// @param value 可选的时长等短值，不能被分隔在标签末尾和下一行之间。
/// @warning 可见帧使用调用方当前字号，禁止缓存换肤或缩放前的测量结果。
void CreatorSettingsCard::drawCenteredText(const char* label, const char* value)
{
    const float width = ImGui::GetContentRegionAvail().x;
    if ( value ) {
        // 整行能放下时按一个整体居中，间距跟随当前皮肤。
        // SameLine 默认使用 ItemSpacing，测量也加上相同距离。
        // 分开提交两段文本，避免每帧为时间行拼接临时字符串。
        const float row = ImGui::CalcTextSize(label).x +
                          ImGui::GetStyle().ItemSpacing.x +
                          ImGui::CalcTextSize(value).x;
        if ( row <= width ) {
            centerItem(row);
            ImGui::TextUnformatted(label);
            ImGui::SameLine();
            ImGui::TextUnformatted(value);
            return;
        }
    }
    // 使用换行后的块宽，与设置页头像说明保持一致。长名称不会把
    // 下面的时长或操作一起挤向右边，按钮仍以完整的卡片宽度定位。
    centerItem(ImGui::CalcTextSize(label, nullptr, false, width).x);
    ImGui::TextWrapped("%s", label);
    if ( value ) {
        // 窄栏优先保留完整时长，即使小时数超过两位也能独立占行。
        centerItem(ImGui::CalcTextSize(value).x);
        ImGui::TextWrapped("%s", value);
    }
}

/// @brief 用与账号设置相同的自然宽度居中绘制资料页操作。
/// @warning 每帧只为当前译文计算点击范围，状态改变后立即重新对齐。
bool CreatorSettingsCard::centeredButton(const char* label)
{
    // 宽度也传给反馈按钮，保证悬停与点击范围不会延伸到卡片右侧。
    // 用自然宽度定位，短文案无需沿用上一步较长操作的左右留白。
    const float width =
        std::min(buttonWidth(label), ImGui::GetContentRegionAvail().x);
    centerItem(width);
    return FeedbackButton(label, { width, 0.0F });
}

/// @brief 绘制服务器已确认的账号资料和头像操作。
/// @details 此区域不保存认证凭据；在资料请求期间允许使用已知创作者名称绘制。
/// 媒体控件和账户操作分组，不在单个头像资源上附加会话动作。
/// @param zh 是否显示简体中文。
/// @param profile 当前会话的资料视图；头像状态由服务端成功响应确认。
/// @param avatar 仅借用已经准备好的头像预览资源。
/// @param busy 网络或文件选择器占用账号操作槽。
/// @param calendar 当前会话已确认的日历快照。
/// @return 本帧唯一的资料、页面或会话操作，没有按钮激活时返回 None。
/// @warning 设置页热路径，使用已有纹理和字符串视图，点击才返回操作。
EditorAccountForm::Action EditorAccountForm::drawProfile(
    bool zh, bool busy, EditorAccountProfileView profile,
    EditorAccountAvatar& avatar, const EditorActivityCalendar& calendar)
{
    drawHeading(TR_CACHE("ui.creator.account").data());
    const auto width = ImGui::GetContentRegionAvail().x;
    CreatorSettingsCard::drawCenteredAvatar(avatar);

    // 网络在途时只禁用可能提交新请求的操作，日历和详情入口仍可查看。
    ImGui::BeginDisabled(busy);
    const auto* upload = text(zh, "上传头像", "Upload avatar");
    const auto* remove = text(zh, "移除头像", "Remove avatar");
    // 取两种操作中较长的译文，保持上传和移除按钮宽度一致。
    const auto avatarButtonWidth =
        std::min(width, std::max(buttonWidth(upload), buttonWidth(remove)));
    centerItem(avatarButtonWidth);
    auto action = Action::None;
    if ( FeedbackButton(upload, { avatarButtonWidth, 0.0F }) )
        action = Action::ChooseAvatar;
    // 在选择文件前显示源格式和尺寸规则，避免上传失败后才告知限制。
    const auto* hint = text(
        zh, "PNG 或 JPEG，最大 2048 × 2048", "PNG or JPEG, up to 2048 × 2048");
    // 先按卡片宽度测量换行后的文本块，缩窄时仍将可见说明块居中。
    const auto hintWidth =
        std::min(width, ImGui::CalcTextSize(hint, nullptr, false, width).x);
    centerItem(hintWidth);
    // 居中后从当前游标推回卡片右沿，说明不会形成横向滚动。
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width -
                           (width - hintWidth) * 0.5F);
    ImGui::TextDisabled("%s", hint);
    ImGui::PopTextWrapPos();
    // 位置选择紧随上传说明；移除图片的入口属于已有头像的可选动作。
    ImGui::Spacing();
    if ( const auto selected = drawAvatarPlacement() ) {
        // 布局使用固定协议编号，翻译变化不会写入其他位置。
        m_avatarPlacement = static_cast<int>(*selected);
        action            = Action::AvatarPlacement;
    }
    // 两组操作分行，隐藏选项仍只负责头像出现在哪一处。
    ImGui::Spacing();
    if ( const auto selected = drawAvatarShape() ) {
        // 只提交形状字段，另一个客户端保存的位置由服务端保留。
        // 未选中旧值时没有动作，保持请求槽可供其他账号命令使用。
        m_avatarCircular = *selected;
        action           = Action::AvatarShape;
    }
    if ( profile.m_hasAvatar ) {
        // 远端状态决定能否删除，GPU 预览延迟不影响已存在图片的操作。
        centerItem(avatarButtonWidth);
        if ( FeedbackButton(remove, { avatarButtonWidth, 0.0F }) )
            action = Action::RemoveAvatar;
    }
    ImGui::EndDisabled();
    // 日历夹在头像管理和账号资料之间，保留两组各自的视觉边界。
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    // 在禁用作用域外绘制，后台刷新头像或统计时仍可悬浮读出某天时长。
    // 当前会话未加载日历时，这个位置展示独立的加载或兼容提示。
    calendar.draw(zh);
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // 资料使用同一个左起点，按原文换行，避免把账号字符解释成格式串。
    ImGui::PushTextWrapPos();
    // 标签和值分两行，给国际化文本以及长用户名留下完整的行宽。
    ImGui::TextDisabled("%s", TR_CACHE("ui.creator.profile.name").data());
    ImGui::TextUnformatted(profile.m_name.data(),
                           profile.m_name.data() + profile.m_name.size());
    // 改名使用独立表单；先以当前服务端名称覆盖上次取消时的草稿。
    // 入口与用户名相邻，在统计卡片和未登录表单中均不会出现。
    ImGui::BeginDisabled(busy);
    auto* rename = text(zh, "修改用户名", "Change username");
    if ( FeedbackButton(rename) ) {
        reset(profile.m_name);
        openPage(Page::ChangeUsername);
        action = Action::ChangedPage;
    }
    ImGui::EndDisabled();
    // 累计创作时间始终显示在创作者名称下方，头衔由独立编译选项控制。
    // 首次加载期间，调用者可以区分未知时长和已确认的零秒。
    if ( profile.m_totalCreationTime ) {
        ImGui::Spacing();
#ifdef MMM_ENABLE_CREATOR_PROFICIENCY
        drawCreationProficiency(profile.m_totalCreationTime,
                                profile.m_totalCreationSeconds);
#else
        // 默认仍使用同一条累计时长译文和已确认的统计数据。
        ImGui::TextWrapped("%s  %s",
                           TR_CACHE("ui.creator.activity.total").data(),
                           profile.m_totalCreationTime);
#endif
    }
    // 资料回包前还没有已确认的邮箱，等待回包再显示和开放发码。
    if ( !profile.m_email.empty() ) {
        ImGui::Spacing();
        ImGui::TextDisabled("%s", TR_CACHE("ui.creator.profile.email").data());
        ImGui::TextUnformatted(profile.m_email.data(),
                               profile.m_email.data() + profile.m_email.size());
    }
    ImGui::PopTextWrapPos();
    ImGui::Spacing();

    const auto* statisticsLabel = TR_CACHE("ui.creator.activity.open").data();
    const auto* resetLabel      = TR_CACHE("ui.creator.reset.submit").data();
    const auto* logoutLabel     = text(zh, "退出登录", "Sign out");
    // 三个入口共用控件宽度，窄栏下统计按钮保持在账号操作上方。
    const auto   accountButtonWidth = std::max({ buttonWidth(statisticsLabel),
                                                 buttonWidth(resetLabel),
                                                 buttonWidth(logoutLabel) });
    const ImVec2 buttonSize{ std::min(width, accountButtonWidth), 0.0F };
    // 统计入口仅切换本地视图，因此即使服务器暂时不可用也允许查看已缓存报告。
    // 账号改密和退出保留原请求占用语义，不参与统计二级页的导航。
    if ( FeedbackButton(statisticsLabel, buttonSize) )
        action = Action::OpenStatistics;
    if ( accountButtonWidth * 3.0F + ImGui::GetStyle().ItemSpacing.x * 2 <=
         width )
        ImGui::SameLine();
    ImGui::BeginDisabled(busy);
    // 打开菜单不切换表单。点击菜单外部或按 Esc 仍停留在资料页。
    // 菜单 ID 独立于本地化按钮文字，切换语言不会改变弹出层的内部标识。
    constexpr auto PASSWORD_RESET_MENU = "CreatorPasswordResetMenu";
    if ( FeedbackButton(resetLabel, buttonSize) )
        FeedbackOpenPopup(PASSWORD_RESET_MENU);
    if ( accountButtonWidth * 2.0F + ImGui::GetStyle().ItemSpacing.x <= width )
        ImGui::SameLine();
    // 会话撤销和未上传统计的归属由控制器处理。
    if ( FeedbackButton(logoutLabel, buttonSize) ) action = Action::Logout;

    if ( ImGui::BeginPopup(PASSWORD_RESET_MENU) ) {
        // 资料回包前禁用邮箱项，旧密码方式只依赖当前会话，仍可选择。
        // 邮箱必须给零结尾字节留出空间，防止复制不完整的地址用于发码。
        const bool emailAvailable =
            !profile.m_email.empty() && profile.m_email.size() < m_email.size();
        if ( FeedbackMenuItem(TR_CACHE("ui.creator.reset.via_email").data(),
                              nullptr,
                              false,
                              emailAvailable) ) {
            // 只在选中时复制绑定邮箱，进入表单后由用户主动发送验证码。
            openPage(Page::ResetPassword);
            std::ranges::copy(profile.m_email, m_email.begin());
            action = Action::ChangedPage;
        } else if ( FeedbackMenuItem(
                        TR_CACHE("ui.creator.reset.via_password").data()) ) {
            openPage(Page::ChangePassword);
            action = Action::ChangedPage;
        }
        // 菜单项激活时由 ImGui 关闭菜单，下一帧使用新表单的输入 ID。
        ImGui::EndPopup();
    }
    ImGui::EndDisabled();
    return action;
}

/// @brief 为账号页和统计页设置同一布局与皮肤。
/// @details 内缩随停靠可用宽度调整。卡片只使用外层滚动。
/// @param id 稳定子窗口 ID。账号资料和统计详情使用不同的 ID 隔离 ImGui
/// 内部状态。
/// 子类没有独立滚动偏好；父设置页决定可见范围，卡片仅根据正文自动计算高度。
CreatorSettingsCard::CreatorSettingsCard(const char* id)
{
    const auto  available = ImGui::GetContentRegionAvail().x;
    const float inset     = std::min(SETTINGS_INSET, available * 0.125F);
    const float width     = available - inset * 2.0F;
    // 停靠区域可能正缩到零宽。此时不创建退化容器，也不消耗表单动作。
    // 宽度不足时也不会修改页面，展开后仍继续之前的输入。
    if ( width < 1.0F ) return;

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
    // 即使正文被父级滚动裁剪，析构也要结束子窗口。
    m_begun   = true;
    m_visible = ImGui::BeginChild(
        id,
        { width, 0.0F },
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
}

/// @brief 样式恢复只发生在已创建的卡片作用域内。
/// @note 即使 BeginChild 返回假，它只跳过正文，不会撤销样式栈。
CreatorSettingsCard::~CreatorSettingsCard()
{
    if ( !m_begun ) return;
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

/// @brief 绘制设置页所需的登录表单或已验证资料。
/// @details 通过稳定的外层 ID，避免账号设置控件与独立统计窗口中的按钮共享状态。
/// 外层设置页保留已有滚动状态，卡片只影响右侧内容的行宽。
/// 无账号时仍复用原有表单状态，重新排版不会清除用户已输入的字段。
/// @param zh 当前界面是否使用简体中文。
/// @param busy 存在尚未完成的请求或文件选择时，拒绝其他会话动作。
/// @param profile 已验证资料视图；名称非空时默认展示资料。
/// @param avatar 与 profile 属于同一会话的已有预览。
/// @param calendar 与资料属于同一个已认证账户。
/// @param status 当前请求的本地化状态；没有提示时不占用高度。
/// @return 一个同步动作；调用者在提交后台工作前复制借用的表单字段。
/// @warning 每帧绘制期间不访问服务端，也不准备纹理。
EditorAccountForm::Action EditorAccountForm::draw(
    bool zh, bool busy, EditorAccountProfileView profile,
    EditorAccountAvatar& avatar, const EditorActivityCalendar& calendar,
    const char* status)
{
    // 账号与统计正文都借用同样的内边距和皮肤颜色。
    // 通过各自的 ID 保留当前视图身份，切换时不会复用另一个页面的输入焦点。
    const CreatorSettingsCard card("EditorAccountSettings");
    if ( !card.visible() ) return Action::None;

    auto       action   = Action::None;
    const bool signedIn = !profile.m_name.empty();
    // 登录与改密仍是凭据表单，只有本机已经恢复账号会话时才出现日历和统计入口。
    if ( signedIn && m_page == Page::Login ) {
        action = drawProfile(zh, busy, profile, avatar, calendar);
    } else if ( signedIn && m_page == Page::ChangeUsername ) {
        // 提交前允许取消。当前已验证名称只用于比较，草稿依旧保存在表单缓冲区。
        // 账号名规范化和唯一性由服务端裁决，本地输入保留用户填写的文本。
        // 请求在途期间禁用编辑和取消，以免回复覆盖同一表单的新输入。
        // 新名称沿用注册表单的 128 字节缓冲，避免另行定义协议上限。
        ImGui::BeginDisabled(busy);
        drawHeading(text(zh, "修改用户名", "Change username"));
        ImGui::TextUnformatted(text(zh, "新用户名", "New username"));
        ImGui::SetNextItemWidth(-1.0F);
        // 独立的控件 ID 不会恢复普通登录框的焦点和编辑缓存。
        ImGui::InputText(
            "##CreatorNewUsername", m_username.data(), m_username.size());
        ImGui::BeginDisabled(m_username.front() == '\0' ||
                             profile.m_name == username());
        // 输入未改动时不占用网络槽。服务端拒绝后保留草稿以便继续编辑。
        // 仅报告用户提交动作，调用者收到服务器确认后才更新显示名。
        if ( FeedbackButton(text(zh, "保存", "Save")) )
            action = Action::ChangeUsername;
        ImGui::EndDisabled();
        ImGui::SameLine();
        // 取消只切换本地状态，由控制器清空上一页的错误提示。
        if ( FeedbackButton(text(zh, "取消", "Cancel")) ) {
            // 恢复已验证名称，避免未保存的草稿留到下次登录表单。
            reset(profile.m_name);
            action = Action::ChangedPage;
        }
        ImGui::EndDisabled();
    } else {
        // 凭据表单的键盘提交和按钮都服从同一请求槽。
        ImGui::BeginDisabled(busy);
        const auto submitted = drawCredentials(zh, signedIn);
        ImGui::EndDisabled();
        if ( !busy ) action = submitted;
    }
    // 请求失败等说明不参与表单键盘导航，既有输入和切换状态保持不变。
    if ( status ) {
        // 状态与表单同宽，由自动高度计入外层的滚动范围。
        ImGui::Spacing();
        ImGui::TextWrapped("%s", status);
    }
    return action;
}

/// @brief 绘制凭据或密码重置，并将有效的单次提交转换成后台意图。
/// @details 注册与密码找回共用邮箱及验证码字段，只有注册需要填写创作者名称。
/// 发码和兑换的用途由调用方读取当前页面决定；密码登录不依赖发码状态。
/// 已登录修改读取旧密码，注册和两种重置方式都必须确认新密码。
/// 非登录页面之间不共享 ImGui 编辑状态，返回时表单不会带回密码。
/// @param zh 当前界面是否使用简体中文。
/// @param signedIn 当前是否持有已登录会话，决定绑定邮箱和返回按钮的行为。
/// @return 本帧选择的操作；收到动作前，编辑字段不触发网络请求。
/// @warning 设置页每帧绘制，仅更新调用线程独占的有限表单缓冲。
EditorAccountForm::Action EditorAccountForm::drawCredentials(bool zh,
                                                             bool signedIn)
{
    const bool login      = m_page == Page::Login;
    const bool recovering = m_page == Page::ResetPassword;
    const bool changing   = m_page == Page::ChangePassword;
    const bool needsEmail = !login && !changing;
    // 发码控件与提交条件共用 needsEmail，旧密码页不会受验证码缓存影响。
    // 每套表单有独立 ImGui 输入状态，切换后不沿用上一页选区或活动输入控件。
    // 输入框仍使用原字段标识，调整尺寸不改变键盘导航或掩码行为。
    ImGui::PushID(static_cast<int>(m_page));
    // 账户状态的标题与字段都从目录读取，设置页和自定义语言可统一身份用语。
    auto title =
        login ? TR_CACHE("ui.creator.login") : TR_CACHE("ui.creator.register");
    // 已登录入口已经由资料页选定方式，两个表单使用同一个重置标题。
    if ( signedIn )
        title = TR_CACHE("ui.creator.reset.submit");
    else if ( recovering )
        title = TR_CACHE("ui.creator.reset.title");
    drawHeading(title.data());
    // 找回页保留邮箱作为唯一身份输入，账号名由验证后的响应安全预填。
    // 返回登录仍在原设置卡片里，不打开第二个弹窗或改变工作区焦点。
    if ( recovering ) {
        // 已登录提示写明重置后会失去当前会话，取消仍能回到原资料。
        ImGui::TextWrapped("%s",
                           signedIn
                               ? TR_CACHE("ui.creator.reset.bound_hint").data()
                               : TR_CACHE("ui.creator.reset.hint").data());
    } else if ( !changing ) {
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
    if ( needsEmail ) {
        ImGui::TextUnformatted(signedIn
                                   ? TR_CACHE("ui.creator.profile.email").data()
                                   : text(zh, "邮箱", "Email"));
        const auto* button = text(zh, "发送验证码", "Send code");
        const auto& style  = ImGui::GetStyle();
        // 在内容区足够时，邮箱输入框和发码按钮共享行。宽度计算包含皮肤留白，
        // 窄栏下若邮箱只剩几个像素，则把按钮移到下一行的右边。
        // 按钮自身也不超出可用宽度，避免英文长标签撑开外层设置窗口。
        const auto availableWidth = ImGui::GetContentRegionAvail().x;
        const auto sendWidth = std::min(availableWidth, buttonWidth(button));
        const auto fieldWidth =
            availableWidth - sendWidth - style.ItemSpacing.x;
        const bool sideBySide = fieldWidth >= ImGui::GetFrameHeight() * 3.0F;
        ImGui::SetNextItemWidth(sideBySide ? fieldWidth : -1.0F);
        // 改变收件地址禁用兑换，即使上次请求成功也不沿用旧身份。
        // 改邮箱即切换收件人，先让原挑战失效，再允许新的发码操作。
        // 从资料页进入时允许复制绑定地址，但不能把验证码发到别处。
        const auto emailFlags = signedIn ? ImGuiInputTextFlags_ReadOnly : 0;
        if ( ImGui::InputText(
                 "##Email", m_email.data(), m_email.size(), emailFlags) )
            noteCodeSent(false);
        if ( sideBySide ) {
            ImGui::SameLine();
        } else {
            // 下移仍靠右对齐，保持按钮与邮箱字段的关联并避免横向滚动。
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                                 std::max(0.0F, availableWidth - sendWidth));
        }
        // 邮箱格式由服务端校验；此处只挡住没有输入的无效请求。
        ImGui::BeginDisabled(m_email.front() == '\0' ||
                             (!recovering && m_username.front() == '\0'));
        // 成功重发才替换短码；触发服务端冷却时允许继续使用先前的验证码。
        if ( FeedbackButton(button, { sendWidth, 0.0F }) )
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

    // 使用掩码且禁止复制密码，禁用撤销也减少控件中的凭据历史。
    // 回车与登录按钮走同一准备条件，不会因密码字段先获得焦点而绕过校验。
    // 用户名和邮箱都由已登录会话确定，旧密码方式只显示三项密码输入。
    constexpr ImGuiInputTextFlags PASSWORD_FLAGS =
        ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue |
        ImGuiInputTextFlags_NoUndoRedo;
    if ( changing ) {
        // 旧密码使用独立缓冲，回车只从新密码或确认字段提交。
        // 与注册页不同，此处无需在页面内重复提供已认证的姓名。
        ImGui::TextUnformatted(
            TR_CACHE("ui.creator.reset.current_password").data());
        ImGui::SetNextItemWidth(-1.0F);
        ImGui::InputText("##CurrentPassword",
                         m_currentPassword.data(),
                         m_currentPassword.size(),
                         PASSWORD_FLAGS);
        ImGui::Spacing();
    }
    ImGui::TextUnformatted(
        (recovering || changing)
            ? TR_CACHE("ui.creator.reset.new_password").data()
            : text(zh, "密码", "Password"));
    ImGui::SetNextItemWidth(-1.0F);
    bool enter = ImGui::InputText(
        "##Password", m_password.data(), m_password.size(), PASSWORD_FLAGS);
    // 注册和两种重置统一校验确认值。普通登录保留一个密码框。
    if ( !login ) {
        ImGui::Spacing();
        ImGui::TextUnformatted(
            (recovering || changing)
                ? TR_CACHE("ui.creator.reset.confirm_password").data()
                : TR_CACHE("ui.creator.register.confirm_password").data());
        ImGui::SetNextItemWidth(-1.0F);
        // 确认字段只在本地比对。注册和重置都允许从确认框按回车提交。
        enter |= ImGui::InputText("##PasswordConfirmation",
                                  m_passwordConfirmation.data(),
                                  m_passwordConfirmation.size(),
                                  PASSWORD_FLAGS);
    }
    // 两次新密码按完整 UTF-8 字节比较。仅第一个值交给服务端验证。
    // 普通登录仍使用单一密码输入，不读取确认缓冲。
    const bool passwordsMatch = login || std::string_view(m_password.data()) ==
                                             m_passwordConfirmation.data();
    if ( login ) {
        // 说明账号身份仅提供新建草稿的默认署名，创建者仍可编辑该字段。
        ImGui::TextWrapped("%s", TR_CACHE("ui.creator.login.hint").data());
    } else {
        ImGui::TextDisabled("%s",
                            text(zh, "至少 4 个字符", "At least 4 characters"));
        // 用户尚未填写第二个框时只禁用提交，避免初始状态就显示错误。
        if ( !passwordsMatch && m_passwordConfirmation.front() != '\0' )
            ImGui::TextWrapped(
                "%s", TR_CACHE("ui.creator.reset.password_mismatch").data());
    }
    // 控件限制数字和长度，提交时检查是否已经填满六位，保留开头的零。
    const std::string_view codeText(m_code.data());
    // 只有邮件流程需要验证码，旧密码方式由会话和当前密码同时验证。
    const bool ready =
        (recovering || changing || m_username.front() != '\0') &&
        (!changing || hasMinimumPassword(m_currentPassword.data())) &&
        passwordsMatch && hasMinimumPassword(m_password.data()) &&
        (!needsEmail || (m_codeSent && codeText.size() == 6));

    // 最后一行输入与动作区留出独立间距，保持同一页内的交互顺序。
    ImGui::Spacing();
    const auto* submitLabel =
        login ? text(zh, "登录", "Sign in")
              : ((recovering || changing)
                     ? TR_CACHE("ui.creator.reset.submit").data()
                     : text(zh, "注册", "Register"));
    // 登录后的重置可取消并返回资料，继续使用当前会话。
    const auto* alternateLabel =
        login ? text(zh, "注册", "Register")
              : (signedIn ? TR_CACHE("ui.common.cancel").data()
                          : text(zh, "返回登录", "Back to sign in"));
    const auto* recoveryLabel =
        login ? TR_CACHE("ui.creator.reset.open").data() : nullptr;
    const auto  available = ImGui::GetContentRegionAvail().x;
    const auto& style     = ImGui::GetStyle();
    // 登录同时提供注册和找回入口，其他页面显示一个返回或取消按钮。
    // 已登录取消仅回到详情，原会话可继续上传本机创作记录。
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
    // 旧密码不跨页面缓存，取消后再次进入需要重新输入。
    m_currentPassword.fill(0);
    // 确认输入也只属于当前表单，取消或改用其他方式时不能沿用。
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

/// @brief 借用需要服务端核验的旧密码，只在已登录改密时读取。
/// @return 在 UI 线程将值复制进单次请求后不保留该指针。
const char* EditorAccountForm::currentPassword() const
{
    return m_currentPassword.data();
}
}  // namespace MMM::UI
