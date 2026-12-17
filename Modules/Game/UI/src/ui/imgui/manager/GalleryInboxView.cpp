#include "ui/imgui/manager/GalleryInboxView.h"

#include "GalleryImages.h"

#include "config/skin/SkinConfig.h"
#include "config/skin/translation/Translation.h"
#include "graphic/glfw/window/NativeWindow.h"
#include "graphic/imguivk/EmojiText.h"
#include "graphic/imguivk/VKContext.h"
#include "network/EditorActivityClient.h"
#include "network/GalleryClient.h"
#include "runtime/AppThreadPool.h"
#include "ui/Icons.h"
#include "ui/UIManager.h"
#include "ui/imgui/DockNodeIds.h"
#include "ui/utils/UIThemeUtils.h"
#include "ui/utils/UIWidgetUtils.h"

#ifdef MMM_MOBILE
#    include <SDL3/SDL_video.h>
#else
#    include <GLFW/glfw3.h>
#endif
#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

/// @file GalleryInboxView.cpp
/// @brief 展览回复与点赞通知的工作区视图。
/// @details 标签关闭时仍接收全局提醒，可见时才布局分类与正文。
/// 两种布局共享分页和已读状态，调整停靠区宽度不发起新的网络请求。
namespace MMM::UI
{
namespace
{
/// @brief 列表、未读计数和已读确认都使用同一个有类型的协议载体。
using Json = nlohmann::json;

/// @brief 消费单个已完成的整数结果。坏响应不产生可点击目标。
/// @param value 消息行、列表或提醒回执。
/// @param key 需要按非负整数解释的字段。
/// @return 缺失、非整数或负值返回零，调用方按字段语义处理。
std::int64_t number(const Json& value, const char* key)
{
    const auto found = value.find(key);
    if ( found == value.end() || !found->is_number_integer() ) return 0;
    // 消息编号从一开始，零可安全地作为无目标标记。
    // 对计数和游标，零分别表示无未读和无下一页。
    const auto id = found->get<std::int64_t>();
    return std::max<std::int64_t>(0, id);
}

/// @brief 跨帧展示的文本不能继续借用响应对象的缓冲。
/// @param value 一条消息的公开字段集合。
/// @param key 待复制的文本字段名。
/// @return 可选字段缺失时使用空串，保留同一行的其余内容。
std::string text(const Json& value, const char* key)
{
    const auto found = value.find(key);
    if ( found == value.end() || !found->is_string() ) return {};
    return found->get<std::string>();
}

/// @brief 将服务时间一次性转换为本机显示时区。
/// @param timestamp 服务器给出的 Unix 秒数。
/// @return 无有效时间时省略日期，保留可导航的消息。
std::string date(std::int64_t timestamp)
{
    // 先检查目标平台的时间范围，避免缩窄后将异常时间显示成另一天。
    if ( timestamp <= 0 || !std::in_range<std::time_t>(timestamp) ) return {};
    const auto seconds = static_cast<std::time_t>(timestamp);
    // 使用调用方持有的缓冲，不借用其他线程可能同时改写的日历对象。
    // Windows 与 POSIX 接口的参数顺序和失败值不同。
    std::tm local{};
#ifdef _WIN32
    if ( localtime_s(&local, &seconds) != 0 ) return {};
#else
    if ( !localtime_r(&seconds, &local) ) return {};
#endif
    char buffer[24]{};
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local);
    return buffer;
}

/// @brief 一页消息在 UI 内使用的确认快照，点击目标包含同一个讨论串的 ID。
/// @details 通知自身、来源帖子和讨论楼层有独立的编号空间。
/// 点开时用通知编号确认已读，用其余三个编号跳转，不能用行号代替。
/// 同一评论可能收到不同人的赞，因此条目编号也不能作为界面行键。
struct Message {
    /// @brief 该消息对应的稳定 ImGui 身份。
    std::string m_key;
    /// @brief 向本账号消息列表确认已读的标识。
    std::int64_t m_id;
    /// @brief 展览帖子。
    std::int64_t m_post;
    /// @brief 展览回复串主楼。
    std::int64_t m_root;
    /// @brief 实际滚动到的评论。
    std::int64_t m_entry;
    /// @brief 是否在任意设备查看过。
    bool m_seen;
    /// @brief 当前公开身份，匿名时为空。
    std::string m_author;
    /// @brief 匿名消息不会包含创作者链接。
    /// @details 展示名可以修改，公开资料入口以稳定身份为准。
    std::string m_creatorId;
    /// @brief 公开头像的版本。
    /// @details 只保留版本标识，解码与纹理生命周期交给公共头像控件。
    std::string m_avatarDigest;
    /// @brief 消息所属展览的谱面标题。
    std::string m_title;
    /// @brief 回复或收到赞的原评论摘要。
    std::string m_body;
    /// @brief 回复引用的原评论摘要。
    std::string m_target;
    /// @brief 回复所带的配图，点赞时对应收件人原评论的配图。
    std::vector<std::string> m_images;
    /// @brief 只在回复中提供，指向直接被回复的楼层，不一定是主楼。
    std::vector<std::string> m_targetImages;
    /// @brief 按本地时区格式化的交互时间。
    std::string m_date;
    /// @brief 批注导航不进入评论回复串。
    bool m_annotation = false;
    /// @brief 展览作者收到的新活动没有被回复的原评论。
    /// @details 主评论、批注与直接回复都由服务端明确区分，
    /// 纯图片正文同样可能为空，不能用正文长度推测消息类型。
    bool m_postActivity = false;
};

/// @brief 将消息列表转成界面快照，并跳过缺少导航身份的畸形行。
/// @param response 与当前筛选条件相符的成功响应。
/// @return 保持服务端的通知顺序，客户端不按本地化时间重新排序。
/// @warning 只在后台回执完成时解析，从不在绘制过程中创建整页字符串。
std::vector<Message> readMessages(const Json& response)
{
    std::vector<Message> result;
    const auto           rows = response.find("notifications");
    if ( rows == response.end() || !rows->is_array() ) return result;
    // 服务器已经分页，按本次回执的上限预留容量。
    // 缺少目标的行会被跳过，因此不能先扩充为等量的默认消息。
    result.reserve(rows->size());
    for ( const auto& row : *rows ) {
        const auto id    = number(row, "id");
        const auto post  = number(row, "postId");
        const auto root  = number(row, "threadRootId");
        const auto entry = number(row, "entryId");
        // 最新页的首行也是分类已读上界，不能让无效记录抢占这个位置。
        // 正常响应按通知编号降序，时间戳相同也由服务器确定稳定次序。
        // 批注没有讨论串主楼，导航只要求帖子与条目完整。
        // 老服务省略类型时仍按原有评论协议处理，不改变其可点击入口。
        const bool annotation = text(row, "entryKind") == "annotation";
        if ( !id || !post || (!root && !annotation) || !entry ) continue;
        // 只接受明确的已读标记，提醒送达不代表用户看过内容。
        const auto seen = row.find("seen");
        // 字符串键和本地时间仅在接收页面时生成，后续绘制直接复用。
        result.push_back(
            { std::to_string(id),
              id,
              post,
              root,
              entry,
              seen != row.end() && *seen == true,
              text(row, "author"),
              text(row, "creatorId"),
              text(row, "avatarDigest"),
              text(row, "title"),
              text(row, "body"),
              text(row, "targetBody"),
              readCommentImageIds(row),
              readCommentImageIds(row, "targetImages"),
              date(number(row, "createdAt")),
              annotation,
              row.contains("postActivity") && row["postActivity"] == true });
    }
    return result;
}

/// @brief 次要信息从当前正文色降低不透明度，保证深浅皮肤下的相对层次。
/// @param opacity 相对正文的不透明度，不包含全局的窗口透明度。
/// @warning 每帧读取当前主题。不能缓存换肤前的色值或重复乘入全局透明度。
ImVec4 secondaryInk(float opacity)
{
    auto color = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    color.w *= opacity;
    return color;
}

/// @brief 署名使用独立的正文起点，名称和互动说明只在宽度允许时同排。
/// @param manager 只有点击实名署名时才请求切换资料页。
/// @param item 来自公开投影的发送者，不能用收件人或展览作者补全匿名身份。
/// @param author 与头像共用的已处理显示名。
/// @param action 由当前分类提供的本地化说明，不能由正文是否为空推断。
/// @warning 每帧按当前字体测量，不保存换肤前的尺寸或字体指针。
void drawSender(UIManager& manager, const Message& item, const char* author,
                const char* action)
{
    const float width = ImGui::GetContentRegionAvail().x;
    const float gap   = ImGui::GetFontSize() * 0.7F;
    // 仅放大姓名，保留皮肤字体和主题正文色。长名字直接换行，不能截掉后缀。
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.15F);
    // 使用放大后的实际尺寸决定说明能否跟在名字后面，英文长名也适用。
    const float nameWidth = ImGui::CalcTextSize(author).x;
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(author);
    ImGui::PopTextWrapPos();
    // 名称不是控件标签，用户名中的井号照常显示，匿名占位也没有链接。
    if ( !item.m_creatorId.empty() && ImGui::IsItemHovered() ) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if ( ImGui::IsItemClicked() )
            manager.openPublicCreator(item.m_creatorId, author);
    }
    ImGui::PopFont();

    // 恢复普通字体再测量动词，避免长用户名在临界宽度下与说明重叠。
    // 互动说明仍是区分回复、点赞的重要内容，不使用皮肤可能极淡的禁用色。
    if ( nameWidth + gap + ImGui::CalcTextSize(action).x <= width )
        ImGui::SameLine(0.0F, gap);
    ImGui::PushStyleColor(ImGuiCol_Text, secondaryInk(0.72F));
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(action);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

/// @brief 竖线内只列出收件人的原评论，避免把原文误认成对方发来的内容。
/// @param manager 提供展览共用的图片缓存和大图弹窗。
/// @param body 通知中附带的原文摘要，纯图片评论可能没有文字。
/// @param images 原文附件与回复附件使用不同控件作用域，但共享纹理。
/// @param em 正文字号，同时用于缩进和细线宽度。
/// @warning 每帧按实际换行高度绘制，表情仍走讨论区的字形缓存。
void drawOriginalComment(UIManager& manager, const std::string& body,
                         const std::vector<std::string>& images, float em)
{
    if ( body.empty() && images.empty() ) return;
    const auto start = ImGui::GetCursorScreenPos();
    // 缩进同时收窄可换行范围，第二行也从引用文字的左沿起笔。
    const float indent = em * 0.6F;
    ImGui::Indent(indent);
    ImGui::PushStyleColor(ImGuiCol_Text, secondaryInk(0.68F));
    Graphic::drawEmojiText(body);
    ImGui::PopStyleColor();
    // 只给文字降亮度。即使原文没有文字，竖线也会延伸至最后一排图片。
    if ( !images.empty() ) {
        // 同一条消息中两组图片均从第零格开始编号，单独划分引用的点击范围。
        // 点击原图只打开该附件，不消费下方的查看评论动作。
        ImGui::PushID("OriginalImages");
        manager.drawGalleryCommentImages(images);
        ImGui::PopID();
    }
    ImGui::Unindent(indent);
    // 表情混排时同样以最后一个布局项为准，不按字节数估算行数。
    const float end = ImGui::GetItemRectMax().y;
    ImGui::GetWindowDrawList()->AddLine(
        start,
        { start.x, end },
        ImGui::GetColorU32(ImGuiCol_Text, 0.25F),
        std::max(1.0F, em * 0.13F));
}

/// @brief 展览标题作为来源链接，保持原始表情和自动折行。
/// @param title 通知返回的谱面标题，空标题不绘制孤立的图标。
/// @return 点击时与查看评论使用相同的已读确认和楼层定位。
/// @warning 每帧绘制已有通知数据，不额外逐条请求展览详情。
bool drawMessageSource(const std::string& title)
{
    if ( title.empty() ) return false;
    // 窄窗口里标题紧邻评论内容，用展览馆入口的同一个图标标明出处。
    // 按图标的实际宽度预留缩进，避免换行时第二行覆盖图标列。
    const float inset =
        ImGui::CalcTextSize(ICON_MMM_GALLERY).x + ImGui::GetFontSize() * 0.4F;
    ImGui::PushStyleColor(ImGuiCol_Text, secondaryInk(0.66F));
    ImGui::BeginGroup();
    if ( ImGui::GetContentRegionAvail().x > 3.0F * inset ) {
        ImGui::TextUnformatted(ICON_MMM_GALLERY);
        ImGui::SameLine(0.0F, ImGui::GetFontSize() * 0.4F);
    }
    // 组的内外边界各有用途：外层合并命中区，内层更新文字的左侧缩进。
    // 将标题本身分组，使多行文本保持同一个起点。
    ImGui::BeginGroup();
    Graphic::drawEmojiText(title);
    ImGui::EndGroup();
    ImGui::EndGroup();
    ImGui::PopStyleColor();
    // 整组共用一处点击判断，点图标或任何一行标题均定位到该楼层。
    if ( !ImGui::IsItemHovered() ) return false;
    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    return ImGui::IsItemClicked();
}

/// @brief 在正文列下方放置时间和查看评论入口。
/// @param item 时间已在消息返回时格式化，已读状态使用服务端确认值。
/// @return 点击查看入口时为真，悬浮或滚动不会触发确认。
/// @warning 每帧使用当前语言测量。窄栏回退到图标时不创建临时标签。
bool drawMessageFooter(const Message& item)
{
    const auto* caption =
        item.m_annotation
            ? (item.m_seen ? TR_CACHE("ui.inbox.open_annotation").data()
                           : TR_CACHE("ui.inbox.open_annotation_unread").data())
            : (item.m_seen ? TR_CACHE("ui.inbox.open").data()
                           : TR_CACHE("ui.inbox.open_unread").data());
    const auto& style = ImGui::GetStyle();
    const float space = ImGui::GetContentRegionAvail().x;
    // 透明按钮与时间属于同一行，缩小左右内边距，换行后仍与正文对齐。
    const float pad     = ImGui::GetFontSize() * 0.15F;
    const bool  compact = ImGui::CalcTextSize(caption).x + 2.0F * pad > space;
    const auto* label   = compact ? ICON_MMM_COMMENT : caption;
    const float button  = ImGui::CalcTextSize(label).x + 2.0F * pad;
    // 以最终选用的按钮宽度决定是否换行，时间本身也允许在日期后折行。
    const bool sameRow = ImGui::CalcTextSize(item.m_date.c_str()).x +
                             style.ItemSpacing.x + button <=
                         space;
    // 与按钮同行才需要对齐基线，否则会把按钮内边距叠加到单行日期上。
    if ( sameRow ) ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, secondaryInk(0.6F));
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(item.m_date.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    if ( sameRow ) ImGui::SameLine();
    // 保留统一点击反馈，用主题链接色突出尚未查看的楼层。
    // 图标模式也提供未读文案，防止使用者仅能通过颜色判断。
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        { pad, style.FramePadding.y });
    Utils::UIThemeUtils::pushTransparentButtonStyles();
    ImGui::PushStyleColor(ImGuiCol_Text,
                          item.m_seen
                              ? secondaryInk(0.75F)
                              : ImGui::GetStyleColorVec4(ImGuiCol_TextLink));
    const bool clicked = FeedbackButton(label);
    ImGui::PopStyleColor();
    Utils::UIThemeUtils::popTransparentButtonStyles();
    ImGui::PopStyleVar();
    if ( compact && ImGui::IsItemHovered() )
        ImGui::SetItemTooltip("%s", caption);
    return clicked;
}

/// @brief 头像、消息内容和来源按列排布，窄窗口把来源移到正文下方。
/// @param manager 提供公共身份组件和头像缓存，不要求已经打开展览标签。
/// @param item 本帧借用的通知快照，点击结果必须在替换分页数据前消费。
/// @pre 调用方已按通知编号划分 ID 作用域，同一楼层可出现多位点赞者。
/// @param replies 当前页的消息类型，决定正文和被引用内容的归属。
/// @return 仅在用户明确打开评论或来源时返回真，打开作者主页不消费通知。
/// @warning 每帧只渲染当前页的公开快照，头像复用展览的异步纹理缓存。
bool drawMessage(UIManager& manager, const Message& item, bool replies)
{
    const float em    = ImGui::GetFontSize();
    const float width = ImGui::GetContentRegionAvail().x;
    const auto  start = ImGui::GetCursorScreenPos();
    // 右栏给展览标题保留有限宽度，窗口增宽时优先把空间分给正文。
    // 断点只取消息区净宽，侧边栏、停靠分割线和滚动条都不计入。
    // 头像在极窄停靠区随宽度收缩，给用户名留出连续的文字空间。
    const bool  separate = width >= 32.0F * em && !item.m_title.empty();
    const float side     = std::floor(std::min(width * 0.18F, em * 3.1F));
    const float gap      = std::min(width * 0.05F, em * 0.9F);
    const auto* author = item.m_author.empty()
                             ? TR_CACHE("ui.annotation.table.anonymous").data()
                             : item.m_author.c_str();
    bool        open   = false;
    // CellPadding 作用于左右两个单元格，所以两边只各取半份间距。
    // 外侧已经有消息列表的窗口内边距，不再让首列头像二次缩进。
    // 每条通知独立测量行高。单元格限制正文和表情的折行范围，右栏不被长回复挤走。
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,
                        ImVec2{ gap * 0.5F, em * 0.95F });
    if ( ImGui::BeginTable("##Notification",
                           separate ? 3 : 2,
                           ImGuiTableFlags_NoPadOuterX |
                               ImGuiTableFlags_SizingStretchProp) ) {
        ImGui::TableSetupColumn(
            "##Avatar", ImGuiTableColumnFlags_WidthFixed, std::max(1.0F, side));
        ImGui::TableSetupColumn(
            "##Content", ImGuiTableColumnFlags_WidthStretch, 1.0F);
        if ( separate )
            ImGui::TableSetupColumn("##Source",
                                    ImGuiTableColumnFlags_WidthFixed,
                                    std::min(width * 0.2F, em * 9.0F));
        // 固定列由当前可用宽度重新计算，正文列吸收 DPI 取整带来的差额。
        // 不为不同高度的消息建立内部滚动区，整页只有外层窗口滚动。
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        // 头像控件会按可用宽度裁剪署名。固定列只显示头像，点击仍指向真实作者。
        // 头像形状沿用当前用户设置，匿名或尚未加载时占位尺寸不变。
        manager.drawPublicCreatorIdentity(
            item.m_creatorId,
            item.m_avatarDigest,
            author,
            std::max(1.0F, ImGui::GetContentRegionAvail().x));
        ImGui::TableNextColumn();
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                            ImVec2{ gap, em * 0.55F });
        drawSender(
            manager,
            item,
            author,
            replies
                ? (item.m_annotation     ? TR_CACHE("ui.inbox.annotated").data()
                   : item.m_postActivity ? TR_CACHE("ui.inbox.commented").data()
                                         : TR_CACHE("ui.inbox.replied").data())
                : (item.m_annotation
                       ? TR_CACHE("ui.inbox.liked_annotation").data()
                       : TR_CACHE("ui.inbox.liked").data()));
        // 回复的正文来自对方，引用的是自己的评论。点赞没有新正文，只列一次原文。
        if ( replies ) {
            Graphic::drawEmojiText(item.m_body);
            // 图片按钮只打开放大预览，不会触发已读请求或跳转到展览。
            if ( !item.m_images.empty() )
                manager.drawGalleryCommentImages(item.m_images);
            if ( !item.m_postActivity )
                drawOriginalComment(
                    manager, item.m_target, item.m_targetImages, em);
        } else {
            // 点赞没有额外的回复内容，避免在署名下和引用内重复绘制同一组图。
            drawOriginalComment(manager, item.m_body, item.m_images, em);
        }
        if ( !separate ) open = drawMessageSource(item.m_title);

        // 点击来源仍须画完本行，不能因短路跳过按钮导致下一行位置跳动。
        if ( drawMessageFooter(item) ) open = true;
        ImGui::PopStyleVar();
        if ( separate ) {
            ImGui::TableNextColumn();
            if ( drawMessageSource(item.m_title) ) open = true;
        }
        ImGui::EndTable();
        // 分隔线从正文左沿开始，头像列保持连贯。
        // 使用整行底边，长标题高于内容时也不会与分隔线相交。
        const float bottom = ImGui::GetItemRectMax().y;
        ImGui::GetWindowDrawList()->AddLine(
            { start.x + side + gap, bottom },
            { start.x + width, bottom },
            ImGui::GetColorU32(ImGuiCol_Separator));
    }
    ImGui::PopStyleVar();
    return open;
}

/// @brief 在宽屏分类栏顶部居中绘制纸飞机和消息中心标题。
/// @param width 分类子窗口的实际内容宽度，已扣除可能出现的滚动条。
/// @param em 当前皮肤菜单字体的显示字号。
/// @warning 每帧只借用当前翻译和字体，换肤后不能复用旧字形或颜色。
void drawInboxHeading(float width, float em)
{
    // 停靠页与栏头共用翻译，直接绘制时需截去不可见的稳定窗口 ID。
    const auto  window = TR_CACHE("ui.inbox.window").view();
    const auto  title  = window.substr(0, window.find("###"));
    const auto* end    = title.data() + title.size();
    // 使用合并到菜单字体的字形宽度。图标与中英文字体的字宽可能不同，
    // 因此需要居中整个组合，不能按固定字符数量推算偏移。
    const float icon = ImGui::CalcTextSize(ICON_MMM_PAPER_PLANE).x;
    const float gap  = em * 0.55F;
    const float span = icon + gap + ImGui::CalcTextSize(title.data(), end).x;

    // 标题只占位，不参与键盘焦点或整行点击。与下方分类使用同一基线高度。
    ImGui::Dummy({ width, em * 3.5F });
    const auto  origin = ImGui::GetItemRectMin();
    const float left   = origin.x + std::max(0.0F, (width - span) * 0.5F);
    const float top    = origin.y + em * 1.25F;
    // 通过当前窗口取色，保留窗口整体淡入时的透明度。
    const auto color = ImGui::GetColorU32(ImGuiCol_Text);
    auto*      draw  = ImGui::GetWindowDrawList();
    draw->AddText({ left, top }, color, ICON_MMM_PAPER_PLANE);
    draw->AddText({ left + icon + gap, top }, color, title.data(), end);
}

/// @brief 绘制消息分类的整行命中区，文字强调选中态，圆点只标识未读。
/// @param id 固定交互标识，语言切换不改变按钮身份。
/// @param label 本地化分类名称。
/// @param icon 顶栏放不下最长分类时传入语义图标，其余情况传空。
/// @param selected 分类是否处于选中状态。
/// @param unread 是否有未读消息，蓝点与选中态分开绘制。
/// @param wide 宽屏使用左对齐的列表，窄屏使用居中的双列导航。
/// @param width 此行或此列分得的完整宽度。
/// @return 只在激活未选中的分类时返回真。
/// @warning 每帧固定两项，禁止在此查询消息或缓存皮肤资源。
bool drawCategory(const char* id, const char* label, const char* icon,
                  bool selected, bool unread, bool wide, float width)
{
    const float em     = ImGui::GetFontSize();
    const float height = em * 2.35F;
    // 单一控件覆盖整行空白、圆点和文字，统一处理鼠标、触摸和键盘反馈。
    const bool clicked = FeedbackButton(id, { width, height });
    // 取按钮提交后的屏幕坐标，滚动或移出主视口时无需另算窗口偏移。
    const auto  origin = ImGui::GetItemRectMin();
    const float center = origin.y + height * 0.5F;
    auto*       draw   = ImGui::GetWindowDrawList();

    // 选中态沿用菜单链接色。普通项保持主题文字色并稍微弱化，避免依赖底色。
    const auto color = selected ? ImGui::GetColorU32(ImGuiCol_TextLink)
                                : ImGui::GetColorU32(ImGuiCol_Text, 0.76F);
    if ( wide ) {
        // 分类标签预留固定缩进。已读后只隐藏圆点，不让文字横向移动。
        // 不额外画选中圆点，以免主题链接色与未读标记看起来完全相同。
        draw->AddText(
            { origin.x + em * 2.35F, center - em * 0.5F }, color, label);
    } else {
        // 顶栏不保留侧栏缩进，极窄时不让本地化文本越过相邻按钮的边界。
        const auto* caption = icon ? icon : label;
        const float span    = ImGui::CalcTextSize(caption).x;
        draw->AddText({ origin.x + (width - span) * 0.5F, center - em * 0.5F },
                      color,
                      caption);
        // 图标模式下，悬浮说明仍使用完整本地化名称。
        if ( icon && ImGui::IsItemHovered() ) ImGui::SetTooltip("%s", label);
    }
    // 宽屏使用标签前的缩进，窄屏使用右上角；图标与文字共用同一命中区。
    // 保持已读和未读时的字体测量一致，避免临界宽度在两种布局间抖动。
    if ( unread ) {
        const ImVec2 mark = wide ? ImVec2{ origin.x + em * 1.45F, center }
                                 : ImVec2{ origin.x + width - em * 0.55F,
                                           origin.y + em * 0.55F };
        draw->AddCircleFilled(
            mark, em * 0.22F, ImGui::GetColorU32(ImGuiCol_TextLink));
    }
    // 重复选择当前分类不应丢失用户所在的分页。
    return clicked && !selected;
}

/// @brief 确认主窗口正在接收输入，避免中央提示在后台过期。
/// @warning 仅有待展示消息时在 UI 线程查询，后台计时器不访问窗口。
bool canShowReminder(UIManager& manager)
{
    // AppFocusLost 只描述当前帧的焦点事件，不能代表之后的整个失焦区间。
    auto* native = manager.getNativeWindow();
    if ( !native || !native->getWindowHandle() ) return false;
#ifdef MMM_MOBILE
    return (SDL_GetWindowFlags(native->getWindowHandle()) &
            SDL_WINDOW_INPUT_FOCUS) != 0;
#else
    return glfwGetWindowAttrib(native->getWindowHandle(), GLFW_FOCUSED) ==
           GLFW_TRUE;
#endif
}

/// @brief 单次登录独占的提醒回执。旧任务只持有旧回执，不得访问视图。
/// @details 未读数量是可覆盖的快照，送达信号则要一直保留到前台消费。
/// 联系人回执只在锁内交换句柄，网络、任务入队、旧快照析构均在锁外。
/// 两类请求各自限流。联系人分页慢时仍能正常领取消息，反之亦然。
struct Delivery {
    /// @brief 界面热路径只尝试加锁，锁忙时留到下一帧交付。
    std::mutex m_mutex;
    /// @brief 请求完成、显式已读和退出登录都能中断后台等待。
    std::condition_variable_any m_wake;
    /// @brief 一次只允许一个认领请求排队或执行，避免慢连接上堆积任务。
    bool m_busy = false;
    /// @brief 已读确认使下次计数提前，多次确认合并为一次刷新。
    bool m_refresh = false;
    /// @brief 联系人请求在途时屏蔽同类派发，直到完整分页到达。
    bool m_contactsBusy = false;
    /// @brief 打开好友页或完成关系操作时提前查询，不改变消息到期时间。
    bool m_refreshContacts = false;
    /// @brief 采用单调时钟，初始值让第一次登录立即同步两个入口。
    std::chrono::steady_clock::time_point m_nextMessage{};
    /// @brief 联系人读取同时承担已有的在线心跳。
    std::chrono::steady_clock::time_point m_nextContacts{};
    /// @brief 只保留最近一轮回执，空值表示当前没有待消费结果。
    Json m_contacts;
    /// @brief 最近一次成功查询的全分类未读数。
    std::int64_t m_unread = 0;
    /// @brief 服务端分别统计两类未读，不能从当前分页推算。
    std::int64_t m_unreadReplies = 0, m_unreadLikes = 0;
    /// @brief 已读确认更新版本，使较早的在途计数失效。
    /// @details 两个网络连接可能乱序回执。版本只在回执锁内读取和修改，
    /// 已过期计数不能让已清除的蓝点重新出现，也不抑制下一轮服务器查询。
    std::uint64_t m_revision = 0;
    /// @brief 合并后台期间新送达的消息，恢复焦点只提醒一次。
    bool m_pending = false;
};

/// @brief 按实际经过的时间调度提醒，不依赖标签可见性、帧率或渲染时钟。
/// @details 文件线程仅负责一轮网络交换，空闲期将线程归还给其它资源任务。
/// 以两路可派发时间的较早者为唤醒点，响应结束或用户操作可提前唤醒。
/// 锁内预订任务，锁外派发。即使渲染暂停，也持续更新本设备的在线状态。
/// @param stop 当前视图在注销或析构时发出的停止信号。
/// @param pool 应用在清空视图之后才关闭的文件线程池。
/// @param session 登录时冻结的服务入口与凭据。
/// @param state 只在此次登录期间交付的回执。
/// @warning 仅专用计时线程等待。每次低频请求复制一份回执所有权，
/// 让正在联网的任务可安全晚于账号注销完成，不必让 UI 等待网络超时。
void scheduleReminders(std::stop_token stop, ice::ThreadPool& pool,
                       const Network::GallerySession&   session,
                       const std::shared_ptr<Delivery>& state)
{
    std::unique_lock lock(state->m_mutex);
    while ( !stop.stop_requested() ) {
        using Clock = std::chrono::steady_clock;
        // 繁忙的通道没有到期时间，完成后由工作线程重新设定。
        // 显式刷新优先于正常间隔，但不能越过本通道已经在途的查询。
        // 两种特殊时间点只用于先后比较，不加减时长，避免越界。
        // 刷新先于普通截止点，在途请求则无条件推迟到完成通知。
        const auto deadline =
            [](bool busy, bool refresh, Clock::time_point next) {
                if ( busy ) return Clock::time_point::max();
                return refresh ? Clock::time_point::min() : next;
            };
        const auto messages =
            deadline(state->m_busy, state->m_refresh, state->m_nextMessage);
        const auto contacts = deadline(state->m_contactsBusy,
                                       state->m_refreshContacts,
                                       state->m_nextContacts);
        const auto next     = std::min(messages, contacts);
        if ( next > Clock::now() ) {
            // 即使计时线程尚未进入等待，谓词也能识别提前完成的任务。
            // 注销直接打断等待，无需排空线程池或等到下一次心跳。
            // 每次唤醒重新评估两个通道，避免只监听较早的截止点，
            // 导致另一通道在用户刚完成应答后仍等待原来的轮询间隔。
            const auto changed = [&] {
                return deadline(state->m_busy,
                                state->m_refresh,
                                state->m_nextMessage) != messages ||
                       deadline(state->m_contactsBusy,
                                state->m_refreshContacts,
                                state->m_nextContacts) != contacts;
            };
            // 两路都在途时没有可用的超时点。不要把最大时间传给系统等待，
            // 不同平台的时钟转换可能使极远的截止时间被解释为立即超时。
            if ( next == Clock::time_point::max() )
                state->m_wake.wait(lock, stop, changed);
            else
                state->m_wake.wait_until(lock, stop, next, changed);
            continue;
        }
        // 相同截止点先提交联系人，再回到循环提交消息，不串行等待网络。
        if ( contacts == next ) {
            state->m_contactsBusy = true;
            // 在释放互斥量前占用槽位，允许新到的刷新请求留待下一轮。
            state->m_refreshContacts = false;
            lock.unlock();
            (void)pool.enqueue([state, session, stop] {
                if ( stop.stop_requested() ) return;
                // 复用已有账号客户端的分页合并与身份校验，避免只数第一页。
                auto reply = Network::requestEditorActivity(
                    session.m_host,
                    session.m_port,
                    session.m_tls,
                    { { "type", "creator_contacts" },
                      { "token", session.m_token } });
                {
                    std::lock_guard guard(state->m_mutex);
                    // 旧列表随局部回执在锁外销毁，渲染暂停期间不积压多个版本。
                    // 应答完成时若旧查询仍未返回，那份结果不能再恢复已处理的申请。
                    // 保留刷新位，计时线程将立即用同一登录凭据重新查询。
                    if ( !state->m_refreshContacts )
                        state->m_contacts.swap(reply);
                    // 失败也必须归还槽位。断网时按正常间隔重试，避免持续空转。
                    state->m_contactsBusy = false;
                    state->m_nextContacts =
                        Clock::now() + std::chrono::seconds(8);
                }
                state->m_wake.notify_one();
            });
            lock.lock();
            continue;
        }
        // 只清除这一轮消费的刷新意图。等待响应时收到的已读仍会触发校准。
        state->m_refresh    = false;
        state->m_busy       = true;
        const auto revision = state->m_revision;
        lock.unlock();
        (void)pool.enqueue([state, session, stop, revision] {
            // 线程池繁忙时，尚未开始的旧任务不再消耗服务端的一次性送达标记。
            if ( stop.stop_requested() ) return;
            const auto response = Network::requestGallery(
                session, { { "type", "gallery_claim_notifications" } });
            // 在锁外解析协议字段。未读跨多次查询保持非零是正常情况，
            // 只有服务端确认首次交付时才需要一条新的中央提示。
            const auto unread    = number(response, "unread");
            const bool delivered = number(response, "delivered") > 0;
            {
                std::lock_guard guard(state->m_mutex);
                // 过期计数可以丢弃，一次性送达信号仍须留给下一轮真实计数校准。
                // 否则阅读期间新到的另一分区消息会失去中央提醒。
                state->m_pending = state->m_pending || delivered;
                // 查询失败保留上次结果。其它设备读完或撤赞后清除过期提示。
                if ( response.contains("unread") &&
                     state->m_revision == revision ) {
                    state->m_unread        = unread;
                    state->m_unreadReplies = number(response, "unreadReplies");
                    state->m_unreadLikes   = number(response, "unreadLikes");
                    // 渲染暂停期间下一次响应的 delivered 可能已经归零。
                    // 保留前次交付，避免首次恢复渲染时只看到未读角标。
                    state->m_pending =
                        unread > 0 && (state->m_pending || delivered);
                }
                state->m_busy = false;
                // 从回执计时，慢连接不补发等待期间错过的提醒轮次。
                state->m_nextMessage = Clock::now() + std::chrono::seconds(4);
            }
            state->m_wake.notify_one();
        });
        lock.lock();
    }
}

}  // namespace

/// @brief 列表、单条已读和全局提醒分别推进，慢列表不阻塞提醒交付。
/// @details 分类切换和翻页只影响列表，注销同时作废三个通道的旧回执。
class GalleryInboxView::Impl
{
public:
    /// @brief 以派发时的分类和游标识别过期响应。
    struct Refresh {
        /// @brief 只有窗口可见时才请求列表。
        Json m_page;
        /// @brief 响应对应的分类。
        bool m_replies;
        /// @brief 响应对应的游标。
        std::int64_t m_cursor;
    };

    /// @brief 阅读回执带上派发分类，切换页面后仍只确认原分类的边界。
    struct Read {
        /// @brief 服务端成功状态，不从 HTTP 或连接成功推测落库结果。
        Json m_result;
        /// @brief 确认时冻结的消息分区。
        bool m_replies;
        /// @brief 批量确认边界，单条兼容请求使用零。
        std::int64_t m_through;
    };

    /// @brief 登录后只启动一个计时器，标签开关不影响其生命周期。
    /// @warning 仅登录边沿分配共享回执。后台请求可能跨越注销，不能借用视图。
    void start(UIManager& manager)
    {
        auto  session = manager.creatorGallerySession();
        auto* pool    = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool || !session || session->m_token.empty() ) return;
        // 每次登录换一份回执，即使同一账号重新登录也不复用旧请求。
        // 计时器的凭据不能随设置中的服务器地址变化被转发到其它端点。
        m_delivery = std::make_shared<Delivery>();
        m_timer    = std::jthread([pool,
                                   session = std::move(*session),
                                   state   = m_delivery](std::stop_token stop) {
            scheduleReminders(stop, *pool, session, state);
        });
    }

    /// @brief 在当前帧取走已送达提醒，只有中央通知可以显示时才消费它。
    /// @param manager 提供当前主窗口，恢复焦点后才开始计算提示的存活时间。
    /// @details 渲染暂停期间由任务回执暂存送达信号，恢复更新后转交给界面。
    /// 两者均以未读总数归零为撤销条件，避免跨设备已读后再弹过期提醒。
    /// @warning 每帧只借用回执，锁忙时留给下一帧，绘制时不持锁。
    void pollReminder(UIManager& manager)
    {
        if ( !m_delivery ) return;
        {
            std::unique_lock lock(m_delivery->m_mutex, std::try_to_lock);
            if ( !lock ) return;
            m_unread        = m_delivery->m_unread;
            m_unreadReplies = m_delivery->m_unreadReplies;
            m_unreadLikes   = m_delivery->m_unreadLikes;
            // 窗口失焦时仍更新角标。服务器不会再次发出这次送达信号。
            if ( !m_unread )
                m_showReminder = false;
            else if ( std::exchange(m_delivery->m_pending, false) )
                m_showReminder = true;
        }
        if ( !m_showReminder || !canShowReminder(manager) ) return;
        // 图形上下文暂时不可用时，下一帧仍有机会展示，无需重发请求。
        if ( auto graphic = Graphic::VKContext::get() ) {
            graphic->get().showCenterNotification(
                TR_CACHE("ui.inbox.new_message").toString());
            m_showReminder = false;
            // 仅更新最新页，浏览历史时不改变当前游标。
            if ( !m_cursor ) m_refreshAt = 0.0;
        }
    }

    /// @brief 冻结筛选和账号，派发有界的服务器查询。
    /// @param manager 提供当前登录会话，不跨线程持有管理器。
    /// @pre 上一轮列表请求已被消费。
    void refresh(UIManager& manager)
    {
        const auto session = manager.creatorGallerySession();
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        // 应用正在退出或会话已经失效时，不创建无法交付的请求。
        if ( !pool || !session || session->m_token.empty() ) return;
        // 标签可能在任务开始前关闭，后台线程不能借用视图或读取实时筛选值。
        m_request = pool->enqueue(
            [session = *session, reply = m_replies, cursor = m_cursor] {
                auto request = Json{ { "type", "gallery_notifications" },
                                     { "kind", reply ? "reply" : "like" } };
                // 首页约定省略游标，续页才传上一页返回的消息边界。
                if ( cursor ) request["cursor"] = cursor;
                return Refresh{ Network::requestGallery(session,
                                                        std::move(request)),
                                reply,
                                cursor };
            });
    }

    /// @brief 只在收到成功回执时更新列表，已读后主动校准全局计数。
    /// @warning 每帧零等待检查，隐藏页面仍消费已经完成的任务。
    void poll()
    {
        // 先确认句柄有效，再检查就绪状态。get 消费后不能重复轮询旧句柄。
        if ( m_request.valid() && m_request.wait_for(std::chrono::seconds(0)) ==
                                      std::future_status::ready ) {
            auto result = m_request.get();
            // 两个分类的首页游标都是零，仅比较游标会把旧分类覆盖到新标题下。
            // 同一分类翻页也会使上一页的成功和错误回执一同失效。
            const bool samePage =
                result.m_replies == m_replies && result.m_cursor == m_cursor;
            if ( samePage && result.m_page.contains("notifications") ) {
                // 列表和翻页入口必须来自同一次响应，避免中间有消息被撤销后跳页。
                m_items = readMessages(result.m_page);
                // 阅读写入与列表读取使用不同连接，列表快照可能早于已读回执。
                // 以本次登录已确认的边界补齐快照，不能恢复刚消失的未读文字。
                const auto confirmed = m_replies ? m_readReplies : m_readLikes;
                for ( auto& item : m_items )
                    if ( item.m_id <= confirmed ) item.m_seen = true;
                m_next  = number(result.m_page, "nextCursor");
                m_error = false;
            } else if ( samePage && result.m_page.contains("error") ) {
                // 临时离线仍允许浏览已确认的条目，只有切页才主动清空旧内容。
                m_error = true;
            }
        }
        if ( m_read.valid() && m_read.wait_for(std::chrono::seconds(0)) ==
                                   std::future_status::ready ) {
            // 已读请求与全局刷新可能交错，不能在本地对旧总数简单减一。
            // 无论确认是否成功，都重新以服务端状态为准。
            // 读取本区的过程中，另一区可能刚收到消息；总数不能跟着本区一起归零。
            const auto read = m_read.get();
            if ( read.m_through > 0 && read.m_result.contains("read") &&
                 read.m_result["read"] == true ) {
                // 只前移确认边界。查询期间新产生的通知编号更大，留待下一轮显示。
                auto& confirmed = read.m_replies ? m_readReplies : m_readLikes;
                confirmed       = std::max(confirmed, read.m_through);
                // 限频只服务于失败重试。刚读完又收到新消息时不必等待旧期限。
                m_nextReadAt = 0.0;
                if ( read.m_replies == m_replies )
                    for ( auto& item : m_items )
                        if ( item.m_id <= confirmed ) item.m_seen = true;
            }
            if ( m_delivery ) {
                {
                    std::lock_guard guard(m_delivery->m_mutex);
                    ++m_delivery->m_revision;
                    m_delivery->m_refresh = true;
                }
                // 请求在途时只置位，等其完成后再校准，避免较旧的响应覆盖新计数。
                // 计时器已进入间隔等待时，这次通知直接结束间隔。
                m_delivery->m_wake.notify_one();
            }
            m_refreshAt = 0.0;
        }
    }

    /// @brief 当前分区的最新消息已经显示时，按已取得的编号边界确认整个分区。
    /// @param manager 仅在派发时借用当前登录会话。
    /// @details 不使用服务器最新编号，以免把查询后才收到的新消息也标成已读。
    /// 确认失败按协议轮询间隔重试，旧分类回执不能清除新分类的提示。
    /// @warning 每帧只检查内存状态；网络和数据库写入在文件线程池中执行。
    void readSection(UIManager& manager)
    {
        if ( m_cursor || m_freshPage || m_read.valid() || m_items.empty() ||
             ImGui::GetTime() < m_nextReadAt )
            return;
        const auto confirmed = m_replies ? m_readReplies : m_readLikes;
        const auto through   = m_items.front().m_id;
        // 只用当前登录会话看到的首页编号确认。用户翻到历史页时不确认新消息，
        // 也不能按最新时间戳替代编号，否则同一秒内的新回复可能被意外清空。
        if ( through <= confirmed ) return;
        const auto session = manager.creatorGallerySession();
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool || !session || session->m_token.empty() ) return;
        // 串行确认本次登录的阅读写入。网络断开时不在每帧重新创建失败任务。
        // 只保存一个在途确认，切换分区会等待它结束，随后立即检查新分区。
        // 此处不清除蓝点，服务器成功回执后会主动重取各分区真实计数。
        m_nextReadAt = ImGui::GetTime() + 4.0;
        m_read =
            pool->enqueue([session = *session, replies = m_replies, through] {
                return Read{ Network::requestGallery(
                                 session,
                                 { { "type", "gallery_read_notifications" },
                                   { "kind", replies ? "reply" : "like" },
                                   { "throughId", through } }),
                             replies,
                             through };
            });
    }

    /// @brief 将消息确认和导航分开，由收到的楼层编号打开实际展览。
    /// @param manager 提供会话和展览评论定位入口。
    /// @param message 当前页中被点击的行，仅在本次同步调用中借用。
    /// @warning 由明确的用户点击触发。已读确认或加载失败不会锁住当前工作区。
    void follow(UIManager& manager, const Message& message)
    {
        // 已读消息仍可反复打开，无需重复提交写操作。
        if ( !message.m_seen && !m_read.valid() ) {
            const auto session = manager.creatorGallerySession();
            auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
            if ( pool && session && !session->m_token.empty() ) {
                // 下一个刷新可能替换整页，后台确认只需拷贝通知编号。
                m_read = pool->enqueue([session = *session,
                                        id      = message.m_id,
                                        replies = m_replies] {
                    return Read{ Network::requestGallery(
                                     session,
                                     { { "type", "gallery_read_notification" },
                                       { "notificationId", id } }),
                                 replies,
                                 0 };
                });
            }
        }
        // 即使确认队列不可用，也不阻止跳转。主楼用于加载讨论串，
        // 实际条目用于定位其中的回复，两者在子楼时并不相同。
        manager.openGalleryComment(message.m_post,
                                   message.m_annotation ? 0 : message.m_root,
                                   message.m_entry);
    }

    /// @brief 账号切换后丢弃旧权限下的结果、提醒状态与列表。
    /// @warning 仅注销时停止并回收计时线程，其可中断等待不依赖网络完成。
    void clear()
    {
        // 先停止派发，再释放界面一侧的回执。网络任务未完成也无法写入新会话。
        m_timer = {};
        m_delivery.reset();
        m_showReminder = false;
        // 丢弃观察句柄后，旧账号的任务即使随后完成也无法发布到新账号。
        // 这不会撤销已经提交到服务器的已读确认。
        m_request = {};
        m_read    = {};
        // 游标与未读数同样具有账号归属，不能只清空可见文字。
        m_unread = m_cursor = m_next = 0;
        m_unreadReplies = m_unreadLikes = m_readReplies = m_readLikes = 0;
        m_nextReadAt                                                  = 0.0;
        m_items.clear();
        m_refreshAt = 0.0;
        m_error     = false;
    }

    /// @brief 下一次查询可见列表的最早应用时间。
    double m_refreshAt = 0.0;
    /// @brief 仅登录时创建，后台请求和 UI 共享该次登录的回执。
    /// @warning 每帧不复制所有权，注销时允许未完成请求独立释放回执。
    std::shared_ptr<Delivery> m_delivery;
    /// @brief 失焦后由 UI 暂存的提示，直到恢复焦点或未读清零。
    bool m_showReminder = false;
    /// @brief 视图析构时先停止计时，再释放当前账号的回执。
    /// @warning 只在注销和退出阶段回收，计时线程不直接执行网络请求。
    std::jthread m_timer;
    /// @brief true 表示回复我的，false 表示收到的赞。
    bool m_replies = true;
    /// @brief 翻页冻结的起始消息 ID，零从最新记录开始。
    std::int64_t m_cursor = 0;
    /// @brief 响应附带了更旧页面时才有值。
    std::int64_t m_next = 0;
    /// @brief 经服务器确认的全分类未读总数。
    std::int64_t m_unread = 0;
    /// @brief 两个分区的服务端未读数，只在提醒回执到达时替换。
    std::int64_t m_unreadReplies = 0, m_unreadLikes = 0;
    /// @brief 本次登录已经成功确认的分页边界，避免可见帧重复写数据库。
    /// @details 两类通知共享全局编号，但各自确认与展示，不能共用一个水位。
    /// 新消息编号大于已读水位，所以保持窗口打开时仍会读取并确认新活动。
    std::int64_t m_readReplies = 0, m_readLikes = 0;
    /// @brief 阅读请求失败后的非阻塞重试时间。
    double m_nextReadAt = 0.0;
    /// @brief 标签打开后尚待设置的停靠与焦点。
    bool m_focus = false;
    /// @brief 分类或游标切换后清空正文，但仍接收已认领的提醒回执。
    bool m_freshPage = false;
    /// @brief 读取失败后仍保留上一份已确认的消息列表。
    bool m_error = false;
    /// @brief 当前分类仅保留一页，外加一个继续向旧消息浏览的游标。
    std::vector<Message> m_items;
    /// @brief 批量读取不占用发帖传输队列。
    std::future<Refresh> m_request;
    /// @brief 当前一次显式阅读确认，网络结果只触发下一次刷新。
    std::future<Read> m_read;
};

/// @brief 标签初始隐藏，后台轮询要等用户登录才开始。
GalleryInboxView::GalleryInboxView()
    : IUIView(VIEW_NAME), m_impl(std::make_unique<Impl>())
{
    // 视图始终注册以便推进提醒，标签的可见性由独立开关维护。
    m_isOpen = false;
}

/// @brief 普通线程池任务并不以窗口对象为所有者。
/// @warning 应用清空视图时回收计时线程，须早于文件线程池销毁。
GalleryInboxView::~GalleryInboxView() = default;

/// @brief 请求将消息标签定位到与设置相同的中心停靠区域。
void GalleryInboxView::open()
{
    // 入口可能从其他停靠页触发，聚焦操作推迟到消息窗口自己的 Begin 前。
    m_isOpen = m_impl->m_focus = true;
    m_impl->m_refreshAt        = 0.0;
    // 回到最新页后才能用本次读取的上界确认整个分区，历史页保留正常分页语义。
    m_impl->m_cursor = m_impl->m_next = 0;
    m_impl->m_freshPage               = true;
    m_impl->m_nextReadAt              = 0.0;
}

/// @brief 好友标签与全局角标共用该回执，不再各自请求关系表。
/// @warning 每帧借用本次登录的信箱。不要在临界区遍历、解析或释放联系人。
bool GalleryInboxView::takeContacts(bool& refresh, Json& reply)
{
    // 只有 UI 线程会开始或终止一次登录，借用范围内不会换成另一个信箱。
    // 后台只操作信箱字段，不持有好友视图和联系人容器的引用。
    auto* state = m_impl->m_delivery.get();
    if ( !state ) return false;
    std::unique_lock lock(state->m_mutex, std::try_to_lock);
    if ( !lock ) return false;
    // 取得锁后才清除本地意图。锁忙时，用户的应答不会丢失。
    if ( std::exchange(refresh, false) ) {
        // 已确认的写操作使未消费快照过期，下一次更新以新请求为准。
        // 过期结果交给调用方的临时对象释放，不在临界区销毁分页数组。
        state->m_refreshContacts = true;
        state->m_contacts.swap(reply);
        lock.unlock();
        state->m_wake.notify_one();
        return false;
    }
    // 查询途中若又发生写入，必须等计时器消费刷新信号再展示新关系。
    // 空数组表示已无关系，与尚未得到新响应的空槽必须区分。
    if ( state->m_contacts.is_null() || state->m_refreshContacts ) return false;
    state->m_contacts.swap(reply);
    return true;
}

/// @brief 侧栏只取最后一次成功请求的轻量计数。
/// @return 全部消息分类的未读和，未登录时由会话清理归零。
/// @warning 侧栏每帧查询，不在此推进刷新或访问后台句柄。
std::int64_t GalleryInboxView::unread() const
{
    return m_impl->m_unread;
}

/// @brief 独立标签使用左侧分类、右侧消息列表，窄窗口切为两项顶部导航。
/// @param manager 当前工作区的 UI 管理器，在视图更新阶段保持有效。
/// @details 登录检查先于回执处理，避免登出后仍显示旧账号的消息。
/// 隐藏时只维护提醒，停靠标签可见时才计算导航和列表布局。
/// @warning 热路径不等待网络。分类和已读均从用户的实际动作启动。
void GalleryInboxView::update(UIManager* manager)
{
    const bool signedIn = manager->isCreatorSignedIn();
    if ( !signedIn ) {
        // 只在退出登录的边沿释放快照，之后的未登录帧无需重复清理。
        if ( m_impl->m_delivery ) m_impl->clear();
        m_isOpen = false;
        return;
    }
    // 提醒属于账号。标签从未打开、被关闭或被其它停靠页遮挡时仍处理回执。
    // 列表的可见性判断必须放在这两类回执的处理之后。
    if ( !m_impl->m_delivery ) m_impl->start(*manager);
    m_impl->pollReminder(*manager);
    m_impl->poll();
    if ( !m_isOpen ) return;
    if ( m_impl->m_focus ) {
        // 首次布局可能尚无中心节点。只有找到有效目标后才能清除停靠请求。
        const auto dock = DockNodeIds::getCenterDockId();
        if ( dock ) {
            ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
            m_impl->m_focus = false;
        }
        ImGui::SetNextWindowFocus();
    }
    // 原生标签关闭可能在 Begin 内改写开关，反馈控件需要之前的值。
    const bool wasOpen = m_isOpen;
    const bool visible =
        ImGui::Begin(TR_CACHE("ui.inbox.window").data(), &m_isOpen);
    FeedbackCurrentWindowCloseButton(wasOpen, &m_isOpen);
    if ( visible && m_isOpen ) {
        // 只有实际处于前台的分区才代表阅读，遮挡标签不消耗未读消息。
        if ( ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) )
            m_impl->readSection(*manager);
        // 打开标签只加载正文，不改变账号提醒的同步节奏。
        const auto now = ImGui::GetTime();
        if ( !m_impl->m_request.valid() && now >= m_impl->m_refreshAt ) {
            m_impl->m_refreshAt = now + 8.0;
            m_impl->refresh(*manager);
        }
        // 与设置分类使用同一套菜单字体；缺少菜单字体时沿用窗口字体。
        auto* menu = Config::SkinManager::instance().getFont("menu");
        if ( menu ) ImGui::PushFont(menu, menu->LegacySize);
        const auto* replies = TR_CACHE("ui.inbox.replies").data();
        const auto* likes   = TR_CACHE("ui.inbox.likes").data();
        // 在切换到菜单字体后测量，避免 DPI 或皮肤字号变化导致断点漂移。
        const float em        = ImGui::GetFontSize();
        const float available = ImGui::GetContentRegionAvail().x;
        // 给最长翻译保留圆点缩进和尾部留白，正文不足时才切到顶部导航。
        const float longest  = std::max(ImGui::CalcTextSize(replies).x,
                                        ImGui::CalcTextSize(likes).x);
        const float navWidth = std::max(em * 8.5F, longest + em * 3.5F);
        const bool  wide     = available >= navWidth + em * 16.0F;
        // 按钮可在绘制中切换下一页，当前帧的标题、引用和正文仍取同一快照。
        const bool showingReplies = m_impl->m_replies;
        // 窄屏直接在父窗口排布，宽屏的子窗口即便被裁剪也必须配对结束。
        if ( !wide ||
             ImGui::BeginChild("MessageCategories", { navWidth, 0 }) ) {
            // 两个行框紧邻，外层窗口与正文仍保留主题默认间距。
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2{});
            Utils::UIThemeUtils::pushTransparentButtonStyles();
            // 从实际子窗口重新测量，皮肤留白与垂直滚动条不能算入可点击区域。
            const float width =
                std::max(1.0F, ImGui::GetContentRegionAvail().x);
            if ( wide ) drawInboxHeading(width, em);
            // 用最长标签统一选择两项的表现，避免临界宽度下只有一项变成图标。
            // 奇数宽度的余量给第二列，避免半像素累积导致右端越界。
            const float first =
                wide ? width : std::max(1.0F, std::floor(width * 0.5F));
            const bool compact = !wide && first < longest + em;
            const bool toReplies =
                drawCategory("##Replies",
                             replies,
                             compact ? ICON_MMM_COMMENT : nullptr,
                             showingReplies,
                             m_impl->m_unreadReplies > 0,
                             wide,
                             first);
            if ( !wide ) ImGui::SameLine();
            const bool toLikes =
                drawCategory("##Likes",
                             likes,
                             compact ? ICON_MMM_THUMBS_UP : nullptr,
                             !showingReplies,
                             m_impl->m_unreadLikes > 0,
                             wide,
                             wide ? width : std::max(1.0F, width - first));
            Utils::UIThemeUtils::popTransparentButtonStyles();
            ImGui::PopStyleVar();
            // 在两个按钮绘制完毕后一次切换，避免点击这一帧两项同时高亮。
            if ( toReplies || toLikes ) {
                // 两类的分页边界彼此独立，切换时回到新分类的最新一页。
                m_impl->m_replies = toReplies;
                m_impl->m_cursor = m_impl->m_next = 0;
                m_impl->m_freshPage               = true;
                m_impl->m_nextReadAt              = 0.0;
            }
        }
        if ( wide ) {
            ImGui::EndChild();
            ImGui::SameLine();
        }
        // 分组使标题和列表落在同一个右栏。标题在列表外，翻页滚动时仍可见。
        ImGui::BeginGroup();
        if ( wide ) {
            // 栏头占据剩余宽度，左边距按菜单字号确定，避免跟随消息头像宽度漂移。
            if ( ImGui::BeginChild("MessageHeading", { 0, em * 2.5F }) ) {
                ImGui::SetCursorPos({ em, em * 0.75F });
                ImGui::TextUnformatted(showingReplies ? replies : likes);
            }
            ImGui::EndChild();
        }
        // 菜单字号只影响分类与栏头，讨论摘要保留正文样式。
        if ( menu ) ImGui::PopFont();
        // 列表背景与标题使用相同的子窗口主题色，隐藏边线后仍需保留正文内边距。
        if ( ImGui::BeginChild("MessageList",
                               { 0, 0 },
                               ImGuiChildFlags_AlwaysUseWindowPadding) ) {
            for ( const auto& item : m_impl->m_items ) {
                // 刷新可在列表头插入消息。使用通知标识使悬浮反馈跟随原记录。
                ImGui::PushID(item.m_key.c_str());
                // 导航只带本次点击的通知和楼层标识，匿名消息也能打开原讨论。
                // 切换分类时尚未清除旧页，用与栏头相同的类型解释这一帧。
                if ( drawMessage(*manager, item, showingReplies) )
                    m_impl->follow(*manager, item);
                ImGui::PopID();
            }
            // 初次请求尚未完成时不显示空状态，避免在正常网络延迟期间闪烁。
            if ( m_impl->m_error )
                ImGui::TextDisabled("%s", TR_CACHE("ui.inbox.error").data());
            else if ( m_impl->m_items.empty() && !m_impl->m_request.valid() )
                ImGui::TextDisabled("%s", TR_CACHE("ui.inbox.empty").data());
            // 首页入口由当前游标决定，即使最后一页没有续页也能返回最新记录。
            if ( m_impl->m_cursor &&
                 FeedbackButton(TR_CACHE("ui.inbox.latest").data()) ) {
                m_impl->m_cursor    = 0;
                m_impl->m_freshPage = true;
            }
            // 续页完全依赖服务端给出的边界，不能从跳过畸形记录后的行数推断。
            if ( m_impl->m_next &&
                 FeedbackButton(TR_CACHE("ui.inbox.older").data()) ) {
                m_impl->m_cursor    = m_impl->m_next;
                m_impl->m_freshPage = true;
            }
        }
        ImGui::EndChild();
        ImGui::EndGroup();
    }
    ImGui::End();
    // 在所有控件结束后统一释放行数据，保证同帧各处借用的文本始终有效。
    // 保留已有在途句柄，分类和游标校验会拦截其过期列表。
    if ( std::exchange(m_impl->m_freshPage, false) ) {
        // 允许已经派发的请求交付提醒；处理完之后按新分类派发。
        m_impl->m_items.clear();
        m_impl->m_refreshAt = 0.0;
    }
}
}  // namespace MMM::UI
