#include "graphic/imguivk/EmojiText.h"

#include "common/Utf8Codepoints.h"
#include "font/EmojiRasterizer.h"
#include "runtime/AppThreadPool.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <imgui_internal.h>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

/// @file
/// @brief 在 ImGui 窄字符 ABI 上保留评论与批注中的完整 UTF-8 并绘制表情。
///
/// 预编译后端以 16 位 ImWchar 保存字体索引，但用户数据和剪贴板一直使用 UTF-8。
/// 这两者的边界独立，接收到补充平面字符时只替换控件使用的编辑路径。
/// 自定义排版使用同一个动态 ImGui 图集，不会更改主界面字体或纹理更新协议。
/// 系统字体位图仅由文件池生产，绘图线程不会等待字体文件。
/// 输入框的普通字形、图块与光标共用原生控件的坐标。修改输入文字时，
/// ImGui 仍直接操作调用方的 UTF-8 缓冲区，渲染层不需要建立另一份代理字符串。
/// 预编译字体 ABI 保持不变，原生选区、滚动和 IME 位置均由 ImGui 提交。
namespace MMM::Graphic
{
namespace
{
/// @brief 有效 Unicode 标量及其在 UTF-8 中的字节长度。
struct Utf8Scalar {
    /// @brief Unicode 标量值，解码失败时用 U+FFFD。
    std::uint32_t m_value = 0xFFFDU;
    /// @brief 解码成功或遇到非法内容后已消费的字节长度。
    std::size_t m_bytes = 1;
};

/// @brief 解码一个完整标量，不受 ImGui 当前 ImWchar ABI 的最大字值限制。
/// @param position 当前 UTF-8 字符的首字节。
/// @param end 正文末尾的下一字节。
/// @pre position 位于 end 之前。
Utf8Scalar readUtf8(const char* position, const char* end)
{
    std::size_t bytes = 0;
    // 与画布共用替代字符和错误序列消费策略，非法剪贴板字节不会写入正文。
    const auto value = Common::decodeNextUtf8Codepoint(
        { position, static_cast<std::size_t>(end - position) }, bytes);
    return { value, bytes };
}

/// @brief 返回表情字形后的位置；普通文本则返回原位置。
/// @details
/// 保留普通符号在正文中的字体，只将带有表情选择符的符号和默认表情送往彩图。
/// @param position 当前 UTF-8 字符的首字节。
/// @param end 正文结束的位置。
/// @param scalar 已解码的字符，避免再次读取开始的字节。
/// @return 表情结束位置，或表示正文的原位置。
/// @note 本函数按单标量字形定位，字形组合中的字符仍保留在原文。
const char* emojiEnd(const char* position, const char* end, Utf8Scalar scalar)
{
    auto       next = position + scalar.m_bytes;
    const auto hasEmojiSelector =
        next < end && readUtf8(next, end).m_value == 0xFE0FU;
    const auto hasTextSelector =
        next < end && readUtf8(next, end).m_value == 0xFE0EU;
    if ( hasTextSelector ) return position;
    const auto value = scalar.m_value;
    // 显式的呈现选择优先于默认范围，保留普通符号在正文中的字体。
    if ( hasEmojiSelector ) return next + 3;
    if ( (value >= 0x1F000U && value <= 0x1FAFFU) ||
         (value >= 0x231AU && value <= 0x231BU) ||
         (value >= 0x23E9U && value <= 0x23ECU) ||
         (value >= 0x2614U && value <= 0x2615U) ||
         (value >= 0x2648U && value <= 0x2653U) || value == 0x2705U ||
         value == 0x2728U || value == 0x274CU || value == 0x2B50U )
        return next;
    return position;
}

/// @brief 找到下一处可用彩图显示的字符，未找到时返回结束地址。
/// @warning 仅扫描给定文本片段，不读取或更新图集。
const char* findEmoji(const char* begin, const char* end)
{
    for ( auto at = begin; at < end; ) {
        const auto scalar = readUtf8(at, end);
        if ( emojiEnd(at, end, scalar) != at ) return at;
        at += scalar.m_bytes;
    }
    return end;
}

/// @brief ImGui 彩色字图和后台输出之间的单任务队列。
/// @details 缓存保存矩形 ID。图集可能在扩展其他字形时重排，UV 不跨调用保存。
/// 图集状态只由 ImGui 线程读取和改变，工作线程只生成与上下文无关的 RGBA。
/// 维持一个在途任务，既保证同一 FreeType Face 串行访问，也不积累屏外工作。
class EmojiAtlas
{
public:
    /// @brief 清除即将失效的矩形 ID；已启动的无图集结果仍可跨重载使用。
    /// @warning 只由持有 ImGui 上下文的线程调用。
    void reset()
    {
        m_rects.clear();
        m_atlas = nullptr;
    }

    /// @brief 获取字图，或者在空闲时请求该字图的后台栅格化。
    /// @param atlas 已启用动态纹理支持的当前 ImGui 图集。
    /// @param value 需要显示的 Unicode 标量，而非 ImWchar。
    /// @param rect 成功时返回当前图集版本下的实际矩形。
    /// @return 可以直接绘制图集位图时返回 true。
    /// @warning 显示含表情的正文时逐字调用；不等后台、不读取磁盘。
    bool get(ImFontAtlas& atlas, std::uint32_t value, ImFontAtlasRect& rect)
    {
        if ( m_atlas != &atlas ) {
            reset();
            m_atlas = &atlas;
        }
        // 当前可见字符可能正是后台输出，先发布再查找即可省下一帧等待。
        publishReady(atlas);
        if ( const auto found = m_rects.find(value); found != m_rects.end() ) {
            return found->second != ImFontAtlasRectId_Invalid &&
                   atlas.GetCustomRect(found->second, &rect);
        }

        // 限制收到大量任意 Unicode 标量时的图集大小和后台工作数。
        if ( m_pending.valid() || m_rects.size() >= MAX_GLYPHS ) return false;
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool ) return false;
        if ( !m_rasterizer )
            m_rasterizer = std::make_shared<Font::EmojiRasterizer>();
        m_pendingValue = value;
        // 单个结果完成后方可请求下一字；仅跨线程任务复制一次持有关系。
        m_pending = pool->enqueue([rasterizer = m_rasterizer, value] {
            return rasterizer->rasterize(value);
        });
        return false;
    }

private:
    /// @brief 当字体线程已经发布结果时，在下一次渲染前将像素写入 ImGui 更新区。
    /// @param atlas 当前渲染图集，通过既有 Vulkan 后端更新像素。
    /// @details 只在 CPU 侧复制一个已加载字形的像素。图集布局变化时由
    /// ImGui 保留已提交几何仍在引用的纹理版本。
    /// @warning 绘制时只做零超时轮询；图集重排仅在成功发现新字形时发生。
    void publishReady(ImFontAtlas& atlas)
    {
        if ( !m_pending.valid() || m_pending.wait_for(std::chrono::seconds(
                                       0)) != std::future_status::ready )
            return;
        auto              bitmap = m_pending.get();
        ImFontAtlasRectId id     = ImFontAtlasRectId_Invalid;
        if ( bitmap.m_width > 0 &&
             atlas.TexDesiredFormat == ImTextureFormat_RGBA32 ) {
            ImFontAtlasRect rect;
            atlas.TexPixelsUseColors = true;
            id = atlas.AddCustomRect(bitmap.m_width, bitmap.m_height, &rect);
            if ( id != ImFontAtlasRectId_Invalid ) {
                // AddCustomRect 已将当前区域放入 ImGui 的纹理更新队列。
                // 每次绘制从图集实时取得 UV，避免新增字图导致重排后访问旧位置。
                auto* texture = atlas.TexData;
                // 字形源像素紧密排列，图集行宽另包含周围字形，因此逐行写入。
                texture->UseColors = true;
                const auto stride =
                    static_cast<std::size_t>(bitmap.m_width) * 4U;
                for ( int row = 0; row < bitmap.m_height; ++row ) {
                    std::memcpy(texture->GetPixelsAt(rect.x, rect.y + row),
                                bitmap.m_pixels.data() + row * stride,
                                stride);
                }
            }
        }
        // 将缺失字也标记为已处理，避免视图中的缺字每帧访问线程池。
        m_rects.emplace(m_pendingValue, id);
    }

    /// @brief 每个 ImGui 图集最多保留约千张 48px 字图。
    static constexpr std::size_t MAX_GLYPHS = 1024;
    /// @brief 矩形所属的借用图集，图集重建时由上下文执行 reset。
    ImFontAtlas* m_atlas = nullptr;
    /// @brief Unicode 标量到图集矩形 ID 的有界映射。
    std::unordered_map<std::uint32_t, ImFontAtlasRectId> m_rects;
    /// @brief 保持已解析的字体和当前后台任务使用的 FreeType 状态存活。
    /// @warning 绘制线程持有一份，仅提交新字形时为文件池任务复制持有关系。
    std::shared_ptr<Font::EmojiRasterizer> m_rasterizer;
    /// @brief 文件池发布的单字结果，零等待轮询后移动进入当前线程。
    std::future<Font::EmojiBitmap> m_pending;
    /// @brief 在途栅格化任务对应的 Unicode 标量。
    std::uint32_t m_pendingValue = 0;
};

/// @brief 当前线程的图集辅助状态，不共享 ImGui 上下文和纹理状态。
thread_local EmojiAtlas emojiAtlas;

/// @brief 把彩图保持比例嵌进调用者的字形占位。
/// @param list 当前窗口或画布已设置裁剪区的绘制列表。
/// @param position 行内占位的屏幕坐标。
/// @param box 占位的宽高，输入控件使用原始 glyph advance 作为宽度。
/// @param scalar Unicode 字符及 UTF-8 字节长度。
/// @param color 正文颜色，其中 Alpha 也用于表情位图。
/// @return 此字形已绘制或被裁剪时为真。图集未就绪时由调用者决定如何回退。
/// @warning 每个可见表情每帧调用，缓存命中时仅提交一个图集矩形。
bool drawEmojiBitmap(ImDrawList& list, ImVec2 position, ImVec2 box,
                     Utf8Scalar scalar, ImU32 color)
{
    // 绘制列表仍负责精确裁剪，先过滤屏外字避免一次滚动加载整页的字体。
    const auto clipMin = list.GetClipRectMin();
    const auto clipMax = list.GetClipRectMax();
    if ( box.x <= 0.0F || position.x + box.x < clipMin.x ||
         position.x >= clipMax.x || position.y + box.y < clipMin.y ||
         position.y >= clipMax.y )
        return true;
    auto&           atlas = *ImGui::GetIO().Fonts;
    ImFontAtlasRect rect;
    if ( !emojiAtlas.get(atlas, scalar.m_value, rect) ) return false;
    const auto   scale  = std::min(box.x / rect.w, box.y / rect.h);
    const auto   width  = rect.w * scale;
    const auto   height = rect.h * scale;
    const ImVec2 top{ position.x + (box.x - width) * 0.5F,
                      position.y + (box.y - height) * 0.5F };
    const ImVec2 bottom{ top.x + width, top.y + height };
    // 保留字图自带的颜色，只继承正文的透明度。
    const auto tint = IM_COL32(255, 255, 255, 0) | (color & IM_COL32_A_MASK);
    list.AddImage(atlas.TexRef, top, bottom, rect.uv0, rect.uv1, tint);
    return true;
}

/// @brief 正文使用一个字号的方形占位。栅格化尚未完成时沿用字体回退。
/// @warning 每个可见表情每帧调用，绘制过程中不等待文件线程。
void drawEmoji(ImDrawList& list, ImVec2 position, float size, Utf8Scalar scalar,
               const char* text, ImU32 color)
{
    if ( !drawEmojiBitmap(list, position, { size, size }, scalar, color) )
        list.AddText(position, color, text, text + scalar.m_bytes);
}

/// @brief 只在文本控件实际处理粘贴或扩展输入的帧代理原回调。
/// @details 生命周期仅覆盖同步控件调用，工作线程不得读取。
/// 平台剪贴板内存由原回调管理，之后的读取可能使本次指针失效。
struct EmojiEdit {
    /// @note 仅在当前控件请求特殊粘贴时临时替换，在同步调用出口恢复。
    /// @brief 进入控件前的平台原始回调，在控件退出后恢复。
    decltype(ImGuiPlatformIO::Platform_GetClipboardTextFn) m_original;
    /// @note 一次粘贴最多读取一次，指针的有效期由平台负责。
    /// @brief 暂时借用的平台字符串，提交发生在同一次控件调用内。
    std::string_view m_pasted;
    /// @brief 当前 UI 帧收到的原始 UTF-8 输入；与粘贴数据独立。
    std::string m_typed;
    /// @brief 外部回调使用的选项，与代理增加的编辑回调标志分开储存。
    ImGuiInputTextFlags m_flags;
    /// @brief 独占本次同步调用，无需延长调用方回调的生命周期。
    EmojiInputCallback m_callback;
    /// @brief 原样转交给外部回调的数据。
    void* m_userData;
    /// @brief 调用方使用的输入模式，决定粘贴中的换行是否有效。
    bool m_multiline;
};

/// @brief 只在当前线程同步调用多行控件时指向链入的剪贴板捕获对象。
thread_local EmojiEdit* activeClipboard = nullptr;

/// @brief 将含补充平面标量的剪贴板转给 UTF-8 编辑回调。
/// @param context 请求剪贴板内容的 ImGui 上下文。
/// @return 普通文本继续沿用原回调，需要完整 UTF-8 时返回空串供代理接管。
/// @warning 仅控件处理粘贴指令时运行；剪贴板读取由既有平台入口负责。
const char* readClipboard(ImGuiContext* context)
{
    const auto* original = activeClipboard->m_original(context);
    if ( !original ) return nullptr;
    // 有四字节序列才需要跳过 ImWchar 过滤，普通粘贴仍使用 ImGui 路径。
    if ( std::none_of(
             original, original + std::strlen(original), [](char byte) {
                 return static_cast<unsigned char>(byte) >= 0xF0U;
             }) )
        return original;
    // 防止 ImGui 先插入过滤后的部分，整次粘贴作为一个编辑事务。
    activeClipboard->m_pasted = original;
    return "";
}

/// @brief 转发调用者指定的回调，同时恢复 ImGui 回调返回时验证的标志。
/// @param edit 临时代理，能够取回调用者原始数据。
/// @param data 对应本控件的 ImGui 编辑回调事件。
/// @return 原回调的返回值，未请求该事件时为零。
int forwardCallback(EmojiEdit& edit, ImGuiInputTextCallbackData& data)
{
    if ( !edit.m_callback || (edit.m_flags & data.EventFlag) == 0 ) return 0;
    // 向业务回调隐藏转换逻辑添加的 CallbackAlways。
    const auto activeFlags = data.Flags;
    data.Flags             = edit.m_flags;
    data.UserData          = edit.m_userData;
    const auto result      = edit.m_callback(&data);
    data.Flags             = activeFlags;
    data.UserData          = &edit;
    return result;
}

/// @brief 把一个有效标量编码到临时 UTF-8 文本，补充平面不需要 ImWchar。
/// @param text 接收合法 UTF-8 的临时缓冲。
/// @param value 调用方已验证的 Unicode 标量。
/// @details 首字节同时容纳长度标志和高位，连续字节依次由高位向低位编码。
void appendScalar(std::string& text, unsigned value)
{
    if ( value < 0x80U ) {
        text += static_cast<char>(value);
        return;
    }
    const int  trailing = value < 0x800U ? 1 : value < 0x10000U ? 2 : 3;
    const auto prefix   = 0x100U - (0x80U >> trailing);
    text += static_cast<char>(prefix | (value >> (trailing * 6)));
    for ( int shift = (trailing - 1) * 6; shift >= 0; shift -= 6 )
        text += static_cast<char>(0x80U | ((value >> shift) & 0x3FU));
}

/// @brief 对特殊路径中的可表示字符调用原有字符过滤器，保留 Enter 等规则。
/// @param edit 当前输入框的编辑标志和字符过滤器。
/// @param data 用于拷贝 ImGui 上下文和控件 ID 的回调对象。
/// @param value 候选 Unicode 标量。
/// @return 原值或原回调转换后的值，零表示拒绝。
/// @note EventChar 的类型仍是 ImWchar，不能把补充平面传给旧过滤器。
unsigned filterScalar(EmojiEdit& edit, ImGuiInputTextCallbackData& data,
                      unsigned value)
{
    if ( value == '\n' && !edit.m_multiline ) return 0;
    if ( value < 0x20U && value != '\n' &&
         (value != '\t' ||
          !(edit.m_flags & ImGuiInputTextFlags_AllowTabInput)) )
        return 0;
    // 保留不可经回调表示的原始字符，避免误用替代符参与业务校验。
    if ( value > IM_UNICODE_CODEPOINT_MAX ) return value;
    // 过滤器允许修改 EventChar，单独的对象避免污染外层原生编辑事件。
    ImGuiInputTextCallbackData filter;
    // 原过滤器看到事件字段和字符，不接触标准编辑阶段的可写缓冲。
    filter.Ctx       = data.Ctx;
    filter.ID        = data.ID;
    filter.Flags     = data.Flags;
    filter.EventFlag = ImGuiInputTextFlags_CallbackCharFilter;
    filter.EventChar = static_cast<ImWchar>(value);
    return forwardCallback(edit, filter) == 0 ? filter.EventChar : 0;
}

/// @brief 用编辑器自己的撤销事务插入一组原始字符。
/// @param data ImGui 的可变编辑状态，索引以字节为单位。
/// @return 现有业务回调的处理结果；缓冲变动由编辑接口另行记录。
/// @warning 仅包含补充平面文字的实际输入帧进入；不在常态输入帧复制正文。
int applyEmojiInput(ImGuiInputTextCallbackData* data)
{
    auto&                  edit = *static_cast<EmojiEdit*>(data->UserData);
    const std::string_view source =
        edit.m_pasted.empty() ? std::string_view(edit.m_typed) : edit.m_pasted;
    // 只在拥有可写缓冲区的事件阶段替换字符。重设数据指针等事件仍由外部负责。
    if ( source.empty() ||
         data->EventFlag == ImGuiInputTextFlags_CallbackCharFilter ||
         data->EventFlag == ImGuiInputTextFlags_CallbackResize )
        return forwardCallback(edit, *data);

    // 普通输入或方向键移动后，折叠的选区端点可能仍停留在上次选择的位置。
    // 无选区时必须使用当前光标，否则在中文后输入表情可能插入到句首。
    const bool replacing = data->HasSelection();
    const auto begin = replacing
                           ? std::min(data->SelectionStart, data->SelectionEnd)
                           : data->CursorPos;
    // 反向拖选也从字节偏移较小的一端替换，只回收实际选中的容量。
    const auto selected =
        replacing ? std::max(data->SelectionStart, data->SelectionEnd) - begin
                  : 0;
    const auto remaining =
        // 在转入无符号容量前将负数归零，防止异常状态导致分配过量。
        std::max(0, data->BufSize - 1 - data->BufTextLen + selected);
    std::string text;
    // 临时文字受控件总容量约束，不随剪贴板原始文本长度任意增加。
    text.reserve(std::min(static_cast<std::size_t>(remaining), source.size()));
    const auto* end = source.data() + source.size();
    for ( auto cursor = source.data(); cursor < end; ) {
        const auto scalar = readUtf8(cursor, end);
        cursor += scalar.m_bytes;
        const auto value = filterScalar(edit, *data, scalar.m_value);
        // 在 UTF-8 字符边界停止，避免给其他客户端留下无法解析的半字符。
        const unsigned bytes = value < 0x80U      ? 1U
                               : value < 0x800U   ? 2U
                               : value < 0x10000U ? 3U
                                                  : 4U;
        if ( value == 0 ) continue;
        if ( text.size() + bytes > static_cast<std::size_t>(remaining) ) break;
        appendScalar(text, value);
    }
    // 没有可插入的字符时保留选区，不能把容量不足等同于删除操作。
    if ( text.empty() ) return forwardCallback(edit, *data);
    if ( selected > 0 ) data->DeleteChars(begin, selected);
    // 使用标准接口维持光标、选区、撤销快照的字节位置一致。
    data->InsertChars(begin, text.data(), text.data() + text.size());
    // 代理的插入发生在 CallbackAlways
    // 阶段，向需要编辑通知的调用方转发语义事件。
    if ( data->EventFlag == ImGuiInputTextFlags_CallbackAlways &&
         (edit.m_flags & ImGuiInputTextFlags_CallbackEdit) ) {
        data->EventFlag   = ImGuiInputTextFlags_CallbackEdit;
        const auto result = forwardCallback(edit, *data);
        data->EventFlag   = ImGuiInputTextFlags_CallbackAlways;
        return result;
    }
    return forwardCallback(edit, *data);
}

/// @brief 验证原始队列与 16 位字符队列一一对应，再恢复补充平面的字符。
/// @details ImGui 会保留本帧已处理事件的原始码点，其他控件可能已消费窄队列。
/// 映射完整匹配时才接管，否则不修改本帧其他控件的输入。
/// @param context 经过当前 ImGui NewFrame 事件合并的上下文。
/// @return 有补充平面字符并能确认事件归属时，返回按原顺序编码的整批文字。
/// @warning 只有已经聚焦的控件且队列实际包含 U+FFFD 才扫描事件。
std::string takeTypedUtf8(ImGuiContext& context)
{
    auto& queue = context.IO.InputQueueCharacters;
    // 窄队列可能已被同帧的其他控件消费，空队列时无需遍历原始事件。
    if ( queue.empty() ) return {};
    if ( context.IO.KeyCtrl &&
         (!context.IO.KeyAlt || context.IO.ConfigMacOSXBehaviors) )
        return {};
    if ( std::find(queue.begin(), queue.end(), IM_UNICODE_CODEPOINT_INVALID) ==
         queue.end() )
        return {};

    // 不为普通字符批次分配临时缓冲，先判断替代符能否对应到可恢复码点。
    bool supplementary = false;
    int  index         = 0;
    for ( const auto& event : context.InputEventsTrail ) {
        if ( event.Type != ImGuiInputEventType_Text ) continue;
        const auto value  = event.Text.Char;
        const auto narrow = value > IM_UNICODE_CODEPOINT_MAX
                                ? IM_UNICODE_CODEPOINT_INVALID
                                : value;
        // 跨窗口焦点变化时原队列可能在中途清空，不能从旧事件重新注入。
        // ImGui 按顺序写入窄队列，每个 text 对应一个窄字符或替代符。
        if ( index >= queue.Size || queue[index++] != narrow ) return {};
        supplementary |= value > IM_UNICODE_CODEPOINT_MAX && value <= 0x10FFFFU;
    }
    // 焦点变动可能截断队列，只在完整一一对应时接管字节。
    if ( !supplementary || index != queue.Size ) return {};
    std::string text;
    for ( const auto& event : context.InputEventsTrail ) {
        if ( event.Type == ImGuiInputEventType_Text &&
             event.Text.Char <= 0x10FFFFU )
            appendScalar(text, event.Text.Char);
    }
    // 全部字符已验证并编码后才从原输入队列取走文字。
    // 整批输入一起替换，可保持输入法产出的汉字、标点、表情的原始顺序。
    queue.resize(0);
    return text;
}

/// @brief 将一行正文内的表情绘制在原生输入框为其预留的位置。
/// @param list 属于输入框本身的绘制列表，已与输入区相交裁剪。
/// @param clip 同一裁剪范围，普通文字仍使用原生的细粒度裁剪。
/// @param pos 本行在应用水平滚动后的起点。
/// @param line 原生换行索引公开的 UTF-8 字节区间，不包含本行末尾的换行符。
/// @param color 已应用主题和禁用透明度的正文颜色。
/// @details 普通文本段仍走 ImGui 的字形绘制；表情的宽度使用相同的字体测量。
/// 如果实际位图更宽则等比缩小，保证选区和光标仍与每个字形的边界对齐。
/// 即使系统字形尚未加载，光标位置也只依赖原生 advance，不随位图状态跳动。
/// 直接借用正文视图，避免构造与用户文字平行的 UTF-8
/// 副本，确保撤销和复制读取原文。
/// @warning 仅可见行调用，不修改 UTF-8 缓冲区或 ImGui 的编辑状态。
void drawInputLine(ImDrawList& list, const ImRect& clip, ImVec2 pos,
                   std::string_view line, ImU32 color)
{
    auto&       font = *ImGui::GetFont();
    const float size = ImGui::GetFontSize();
    const auto* end  = line.data() + line.size();
    // 连续的普通正文保留原字体和字距。复制前手工整形整行会让选择区偏离原生控件。
    const auto drawText = [&](const char* begin, const char* stop) {
        if ( begin != stop )
            font.RenderText(&list,
                            size,
                            pos,
                            color,
                            clip.AsVec4(),
                            begin,
                            stop,
                            0.0F,
                            ImDrawTextFlags_CpuFineClip);
    };
    const auto measure = [&](const char* begin, const char* stop) {
        // CalcTextSizeA 保留浮点 advance，避免逐段使用 CalcTextSize
        // 的宽度取整。
        return font.CalcTextSizeA(size, FLT_MAX, 0.0F, begin, stop).x;
    };
    // 原生 RenderText 的起点按像素对齐，后续 advance 保留小数。
    pos.x = std::trunc(pos.x);
    for ( auto at = line.data(); at < end; ) {
        const auto* emoji = findEmoji(at, end);
        drawText(at, emoji);
        if ( emoji == end ) break;
        // 每个字形的前距从原生 UTF-8
        // 内容求出，不把发表后使用的方形图块直接搬进来。
        pos.x += measure(at, emoji);
        const auto  scalar = readUtf8(emoji, end);
        const auto* next   = emojiEnd(emoji, end, scalar);
        const float width  = measure(emoji, next);
        // 表情选择符也参与原生宽度计算，使紧挨它的字符仍落在原来的光标位置。
        // 图集未准备好时仍保留原生字符占位，下一帧可原地换成彩色图。
        if ( !drawEmojiBitmap(list, pos, { width, size }, scalar, color) )
            drawText(emoji, next);
        pos.x += width;
        at = next;
    }
}

/// @brief 使用本帧原生输入控件计算的裁剪区、换行及滚动位置绘制正文。
/// @param parent 输入控件所在窗口。多行控件另有一个包含滚动条的子窗口。
/// @param frame 输入区的外框，独立于标签的额外宽度。
/// @param id 由原控件使用的输入 ID。
/// @param activeBefore 编辑处理前的活动 ID，覆盖提交后停止编辑的那一帧。
/// @param text 同一次原生调用返回的 UTF-8 正文。
/// @param multiline 是否拥有独立子窗口。单行正文继续随父窗口裁剪和停靠。
/// @param flags 原控件布局标志，用于复现单行反向省略时的原始对齐。
/// @param color 由原控件主题求出的实际前景色。
/// @pre 必须紧跟同一个 InputText 调用消费 ImGui 的行索引；
/// 下一个输入框会复用这份缓冲，不能保存该数据供后续帧读取。
/// @details 原生输入框会先绘制选区和光标。此处按每个字符的占位添加图片，
/// 不写入活动 ID、IME 位置、鼠标命中或编辑命令栈。
/// @warning UI 热路径：只遍历可见行，始终由原控件管理光标、选区和输入法。
void drawInputText(ImGuiWindow& parent, ImRect frame, ImGuiID id,
                   ImGuiID activeBefore, std::string_view text, bool multiline,
                   ImGuiInputTextFlags flags, ImU32 color)
{
    auto& context = *ImGui::GetCurrentContext();
    if ( text.empty() || !(color & IM_COL32_A_MASK) ) return;

    const float inputRight = frame.Max.x;
    const auto  padding    = context.Style.FramePadding;
    auto*       window     = &parent;
    ImVec2      pos{ frame.Min.x + padding.x, frame.Min.y + padding.y };
    ImGuiID     scrollbar = 0;
    if ( multiline ) {
        // InputTextMultiline 会结束自己的子窗口。取本控件刚提交的子窗口，
        // 不把正文画入外层窗口，否则同级标签或滚动条可能盖在错误的层次上。
        // 子窗口列表只检查尾项，避免每帧遍历停靠布局。被滚出视口的输入可能未进入
        // BeginChild。
        auto& children = parent.DC.ChildWindows;
        if ( children.empty() || children.back()->ChildId != id ) return;
        window = children.back();
        if ( window->LastFrameActive != context.FrameCount ||
             window->SkipItems )
            return;
        scrollbar = ImGui::GetWindowScrollbarID(window, ImGuiAxis_Y);
        // EndChild 已还原 DrawList
        // 的裁剪栈；从保存的内部范围恢复，不覆盖滚动条。
        frame.ClipWith(window->InnerClipRect);
        // 跟随光标会在原生调用内部立即更新 Scroll.y，不能使用调用前的值。
        pos = { window->DC.CursorStartPos.x + padding.x,
                window->Pos.y + window->WindowPadding.y +
                    window->DecoOuterSizeY1 - window->Scroll.y + padding.y };
    } else {
        // 表格、滚动父窗口和弹窗已有更小的裁剪边界，不能只使用输入框外缘。
        frame.ClipWith(parent.ClipRect);
    }
    if ( frame.IsInverted() ) return;

    const auto* state = ImGui::GetInputTextState(id);
    // 按住滚动条时 Activity 从编辑器交给滚动条，STB 的水平滚动仍影响正文。
    const bool scrolling =
        scrollbar != 0 &&
        (context.ActiveId == scrollbar || activeBefore == scrollbar ||
         context.ActiveIdPreviousFrame == scrollbar);
    // 失焦的输入框沿用原生控件的起点。拖动多行滚动条期间仍保留水平偏移。
    if ( state && (activeBefore == id || context.ActiveId == id || scrolling) )
        pos.x -= state->Scroll.x;
    else if ( !multiline && (flags & ImGuiInputTextFlags_ElideLeft) )
        pos.x = std::min(
            pos.x,
            inputRight - padding.x -
                ImGui::CalcTextSize(text.data(), text.data() + text.size()).x);

    auto& list = *window->DrawList;
    list.PushClipRect(frame.Min, frame.Max, true);
    if ( multiline ) {
        // 偏移来自本次
        // InputTextMultiline，软换行与显式换行都和光标使用同一索引。
        const auto& index  = context.InputTextLineIndex;
        const float height = ImGui::GetFontSize();
        // 本帧可能只构建到视口尾部，使用 Offsets
        // 的有效边界，且保留顶部半可见行。
        const int first = static_cast<int>(
            std::clamp((frame.Min.y - pos.y) / height,
                       0.0F,
                       static_cast<float>(index.Offsets.Size)));
        for ( int line = first; line < index.Offsets.Size; ++line ) {
            const float y = pos.y + line * height;
            if ( y >= frame.Max.y ) break;
            const auto begin = static_cast<std::size_t>(index.Offsets[line]);
            if ( begin >= text.size() ) break;
            const auto next = line + 1 < index.Offsets.Size
                                  ? index.Offsets[line + 1]
                                  : index.EndOffset;
            // 索引包含文本源中真实的字节位置。末行可能位于编辑器刚删除的数据附近，
            // 用提交后的实际长度再钳制一次，保证传给绘制层的片段有效。
            auto end = std::min(text.size(), static_cast<std::size_t>(next));
            // 换行符有编辑含义，绘制时只取本行的有效正文，避免额外推进一行。
            if ( end > begin && text[end - 1] == '\n' ) --end;
            if ( end > begin )
                drawInputLine(list,
                              frame,
                              { pos.x, y },
                              text.substr(begin, end - begin),
                              color);
        }
    } else {
        drawInputLine(list, frame, pos, text, color);
    }
    list.PopClipRect();
}

/// @brief 保持普通编辑路径，并只为当前有补充平面输入的控件装临时代理。
/// @param label 参与当前窗口 ID 计算的名称。
/// @param hint 单行控件为空时显示的提示，允许为 null。
/// @param buffer 调用方管理的 NUL 结尾正文。
/// @param capacity 总字节容量，包含 NUL。
/// @param size 允许为空，非空时按多行输入的给定尺寸显示。
/// @param flags 调用者的 ImGui 输入标志。
/// @param callback 业务需要继续保留的回调。
/// @param userData 业务回调的数据，仅在一次同步调用中借用。
/// @return 原控件的返回语义，支持 EnterReturnsTrue。
/// @warning 每帧运行，无补充平面输入时不启用 CallbackAlways 的正文备份。
bool editEmojiText(const char* label, const char* hint, char* buffer,
                   std::size_t capacity, const ImVec2* size,
                   ImGuiInputTextFlags flags, EmojiInputCallback callback,
                   void* userData)
{
    auto&      context    = *ImGui::GetCurrentContext();
    const auto id         = ImGui::GetID(label);
    const auto editNative = [&](ImGuiInputTextFlags activeFlags,
                                EmojiInputCallback  activeCallback,
                                void*               activeData) {
        return size ? ImGui::InputTextMultiline(label,
                                                buffer,
                                                capacity,
                                                *size,
                                                activeFlags,
                                                activeCallback,
                                                activeData)
                    : ImGui::InputTextWithHint(label,
                                               hint,
                                               buffer,
                                               capacity,
                                               activeFlags,
                                               activeCallback,
                                               activeData);
    };
    const auto edit = [&](ImGuiInputTextFlags activeFlags,
                          EmojiInputCallback  activeCallback,
                          void*               activeData) {
        // 密码框必须由 ImGui 自己屏蔽内容；动态缓冲也可能在回调中被替换。
        if ( flags & (ImGuiInputTextFlags_Password |
                      ImGuiInputTextFlags_CallbackResize) )
            return editNative(activeFlags, activeCallback, activeData);
        const auto  activeBefore = context.ActiveId;
        const auto* end          = buffer + std::strlen(buffer);
        // 聚焦时本帧可能刚输入或粘贴表情，直接使用同一绘制路径，不等下一帧。
        if ( activeBefore != id && findEmoji(buffer, end) == end )
            return editNative(activeFlags, activeCallback, activeData);

        // 在原生函数消耗 NextItemWidth 和推进布局前读取几何。
        // 保留 label 原始 ID，提交监听器仍能按同一控件检测激活状态。
        auto&      parent = *ImGui::GetCurrentWindow();
        const auto origin = ImGui::GetCursorScreenPos();
        const auto dimensions =
            ImGui::CalcItemSize(size ? *size : ImVec2{},
                                ImGui::CalcItemWidth(),
                                (size ? 8.0F : 1.0F) * ImGui::GetFontSize() +
                                    context.Style.FramePadding.y * 2.0F);
        const ImRect frame{
            origin.x, origin.y, origin.x + dimensions.x, origin.y + dimensions.y
        };
        const auto* labelEnd = ImGui::FindRenderedTextEnd(label);
        const auto  color    = ImGui::GetColorU32(ImGuiCol_Text);
        // 原生控件仍绘制背景、提示、选区、光标和滚动条，只让正文改走富文本绘制。
        ImGui::PushStyleColor(ImGuiCol_Text, ImU32{ 0 });
        const bool changed =
            editNative(activeFlags, activeCallback, activeData);
        ImGui::PopStyleColor();
        // 失焦可能恰好发生在 Enter 提交的那帧。已写回的缓冲区仍用于绘制，
        // 而返回值维持调用方选择的 EnterReturnsTrue 或普通内容修改语义。
        if ( !parent.SkipItems && parent.ClipRect.Overlaps(frame) ) {
            // 标签与正文共享 Text 颜色，恢复标签本身但不改变控件布局或最近项
            // ID。
            if ( labelEnd != label ) {
                parent.DrawList->AddText(
                    { frame.Max.x + context.Style.ItemInnerSpacing.x,
                      frame.Min.y + context.Style.FramePadding.y },
                    color,
                    label,
                    labelEnd);
            }
            drawInputText(parent,
                          frame,
                          id,
                          activeBefore,
                          buffer,
                          size != nullptr,
                          flags,
                          color);
        }
        return changed;
    };
    // 使用原控件的活动 ID 避免在悬浮或切换窗口时抢走其他输入。
    // 补充输入仅供拥有焦点的编辑器消费；只读框保持 ImGui 默认的复制能力。
    if ( activeClipboard || (flags & ImGuiInputTextFlags_ReadOnly) ||
         context.ActiveId != id )
        return edit(flags, callback, userData);
    auto  typed    = takeTypedUtf8(context);
    auto& platform = ImGui::GetPlatformIO();
    // 两种已绑定的粘贴组合。检查按下状态也可覆盖连续按住时的重复粘贴。
    const bool mayPaste =
        platform.Platform_GetClipboardTextFn &&
        ((context.IO.KeyCtrl && ImGui::IsKeyDown(ImGuiKey_V)) ||
         (context.IO.KeyShift && ImGui::IsKeyDown(ImGuiKey_Insert)));
    if ( !mayPaste && typed.empty() ) return edit(flags, callback, userData);

    EmojiEdit state{ platform.Platform_GetClipboardTextFn,
                     {},
                     std::move(typed),
                     flags,
                     callback,
                     userData,
                     size != nullptr };
    // 代理不直接处理快捷键，仍由 ImGui 确定粘贴动作所属的控件。
    if ( mayPaste ) {
        activeClipboard                      = &state;
        platform.Platform_GetClipboardTextFn = readClipboard;
    }
    const auto changed = edit(
        flags | ImGuiInputTextFlags_CallbackAlways, applyEmojiInput, &state);
    // IO 和调用者数据都只在同步编辑内借用；后继控件继续使用原平台回调。
    platform.Platform_GetClipboardTextFn = state.m_original;
    activeClipboard                      = nullptr;
    return changed;
}
}  // namespace

/// @brief 只读探测起始表情；按调用方传入的结束地址验证选择符范围。
/// @param text 带边界的 UTF-8 片段。
/// @return 起始表情所消耗的字节数；正文片段返回零。
/// @warning 自定义文本逐片测量时调用，纯字节计算不会访问运行时字体状态。
std::size_t emojiGlyphLength(std::string_view text)
{
    if ( text.empty() ) return 0;
    const auto* start = text.data();
    const auto* end   = start + text.size();
    return static_cast<std::size_t>(emojiEnd(start, end, readUtf8(start, end)) -
                                    start);
}

/// @brief 使用同一字符探测及图集绘制，无需改变调用方所在的窗口光标。
/// @param list 已由调用者设置裁剪框的 ImGui 绘制列表。
/// @param screenTopLeft 行内占位左上角的屏幕坐标。
/// @param fontSize 正文字号，用于确定独立图块尺寸。
/// @param glyph 以已识别表情起始的 UTF-8 视图。
/// @param color 正文颜色及表情图块透明度。
/// @warning ImDrawList 路径不访问文件，只在缓存未命中时异步请求字形。
void drawEmojiGlyph(ImDrawList& list, const ImVec2& screenTopLeft,
                    float fontSize, std::string_view glyph, std::uint32_t color)
{
    if ( glyph.empty() ) return;
    drawEmoji(list,
              screenTopLeft,
              fontSize,
              readUtf8(glyph.data(), glyph.data() + glyph.size()),
              glyph.data(),
              color);
}

/// @brief 绘制保留默认换行和图集字体的普通文本，以及独立的小型表情图。
/// @param text 有界 UTF-8 视图，借用至本函数返回。
/// @details 内容登记为单个 ImGui 布局项，保留父容器的滚动和鼠标命中行为。
/// 文本和表情使用相同剪裁框，并在剩余内容区域内换行。
/// @warning UI 帧调用，只线性扫描有界正文；字体工作委托给文件池。
void drawEmojiText(std::string_view text)
{
    if ( text.empty() ) return;
    const auto* end = text.data() + text.size();
    // 素文本直接沿用默认换行，免于按 UTF-8 片段重复提交文本。
    if ( findEmoji(text.data(), end) == end ) {
        ImGui::PushTextWrapPos();
        ImGui::TextUnformatted(text.data(), end);
        ImGui::PopTextWrapPos();
        return;
    }

    // 同时保存窗口的屏幕坐标和相对行高，最终统一更新布局游标。
    const auto start = ImGui::GetCursorScreenPos();
    // 拖拽到极窄区域时仍设宽度下限，保持后续分词单调推进。
    const float maxWidth   = std::max(1.F, ImGui::GetContentRegionAvail().x);
    const float size       = ImGui::GetFontSize();
    const float lineHeight = ImGui::GetTextLineHeight();
    const auto  color      = ImGui::GetColorU32(ImGuiCol_Text);
    auto&       drawList   = *ImGui::GetWindowDrawList();
    auto&       font       = *ImGui::GetFont();
    float       x          = 0;
    float       y          = 0;
    float       usedWidth  = 0;
    const auto  nextLine   = [&] {
        // 父容器的滚动仅需最长行和总高度，无需为每行增加虚拟项。
        usedWidth = std::max(usedWidth, x);
        x         = 0;
        y += lineHeight;
    };
    for ( auto at = text.data(); at < end; ) {
        // 显式换行和空行绕过分词策略，保留编辑者原本输入的边界。
        if ( *at == '\n' ) {
            nextLine();
            ++at;
            continue;
        }
        const auto scalar = readUtf8(at, end);
        if ( const auto* after = emojiEnd(at, end, scalar); after != at ) {
            // 保持表情是不可拆分的图块，行尾容不下时整体进入下一行。
            if ( x > 0.F && x + size > maxWidth ) nextLine();
            drawEmoji(drawList,
                      { start.x + x, start.y + y },
                      size,
                      scalar,
                      at,
                      color);
            x += size;
            // 选择符附属于当前表情占位，不应另行绘制或增加行宽。
            at = after;
            // 组合字缺少整簇栅格化时逐字回退；不要单独绘制不可见连接符。
            if ( at < end && readUtf8(at, end).m_value == 0x200DU ) at += 3;
            continue;
        }

        // 尽可能把连续正文交回 ImGui 的行拆分规则，保留已有语言和标点行为。
        // 纯正文片段不能覆盖换行或新表情，否则字宽交给普通字体时会度量错误。
        auto spanEnd = at + scalar.m_bytes;
        while ( spanEnd < end && *spanEnd != '\n' ) {
            const auto next = readUtf8(spanEnd, end);
            if ( emojiEnd(spanEnd, end, next) != spanEnd ) break;
            spanEnd += next.m_bytes;
        }
        while ( at < spanEnd ) {
            if ( x >= maxWidth ) nextLine();
            auto lineEnd =
                font.CalcWordWrapPosition(size, at, spanEnd, maxWidth - x);
            const auto firstEnd = at + readUtf8(at, spanEnd).m_bytes;
            // 在有前缀的行尾不要切断 UTF-8，移至新行后再次计算可用空间。
            if ( lineEnd < firstEnd && x > 0.F ) {
                nextLine();
                continue;
            }
            // 极窄布局也要消耗一个完整标量，避免切断 UTF-8 或循环无法前进。
            lineEnd = std::max(firstEnd, lineEnd);
            drawList.AddText({ start.x + x, start.y + y }, color, at, lineEnd);
            // 由与当前绘制相同的字号和字体计算片段 advance。
            x += ImGui::CalcTextSize(at, lineEnd).x;
            at = lineEnd;
            if ( at < spanEnd ) {
                // 折行位置的横向分隔空格不会出现在新行开头。
                while ( at < spanEnd && *at == ' ' ) ++at;
                if ( at < spanEnd ) nextLine();
            }
        }
    }
    // 用普通 ImGui 项目登记布局，以沿用父窗口的裁剪和滚动范围。
    ImGui::Dummy({ std::max(usedWidth, x), y + lineHeight });
}

/// @brief 多行编辑器沿用 ImGui 选择、撤销和键盘行为，并保留补充平面粘贴。
/// @details 维持既有提交组合键与 Enter 过滤；活动控件仍是原多行输入。
/// 调用者可继续沿用 ImGui 控件焦点和本地编辑活动统计。
/// @warning UI 帧调用，剪贴板代理仅存在于本次控件调用的作用域。
bool emojiInputTextMultiline(const char* label, char* buffer,
                             std::size_t capacity, const ImVec2& size,
                             int flags, EmojiInputCallback callback,
                             void* userData)
{
    return editEmojiText(
        label, nullptr, buffer, capacity, &size, flags, callback, userData);
}

/// @brief 复用同一代理处理聊天等单行输入。
/// @warning UI 帧调用，普通文本仍由既有输入控件处理。
bool emojiInputText(const char* label, char* buffer, std::size_t capacity,
                    int flags, EmojiInputCallback callback, void* userData)
{
    return editEmojiText(
        label, nullptr, buffer, capacity, nullptr, flags, callback, userData);
}

/// @brief 聊天输入保留原有提示文字，其余语义与单行输入相同。
/// @warning UI 帧调用；只有发生粘贴或补充输入的帧才装临时代理。
/// @param label 所属 ImGui 窗口稳定的输入 ID。
/// @param hint 没有正文时显示在原生输入区域的提示。
/// @param buffer 由调用者维护的空字符结尾正文。
/// @param capacity 包括 NUL 在内的总容量。
/// @param flags 原生输入标志，允许通过 Enter 报告提交。
/// @param callback 原有的业务编辑或字符过滤回调。
/// @param userData 业务回调同步借用的数据。
/// @return 与原生控件一致的变更或提交状态。
bool emojiInputTextWithHint(const char* label, const char* hint, char* buffer,
                            std::size_t capacity, int flags,
                            EmojiInputCallback callback, void* userData)
{
    return editEmojiText(
        label, hint, buffer, capacity, nullptr, flags, callback, userData);
}

/// @brief 按 Unicode 标量提交原始平台输入，避免窄 ImWchar 影响事件记录。
/// @param text SDL 等后端提交的原始 UTF-8。
/// @details ImGui
/// 原始输入事件可存储无符号码点，完整值供需要扩展输入的控件恢复。
/// 常规控件仍会按现有 ImWchar 上限处理，可保持其他窗口的原生行为。
/// @warning 平台事件泵调用，每个字符只提交一次到 ImGui 队列。
void queueUtf8TextInput(std::string_view text)
{
    if ( text.empty() ) return;
    auto&       io  = ImGui::GetIO();
    const auto* end = text.data() + text.size();
    for ( auto cursor = text.data(); cursor < end; ) {
        const auto scalar = readUtf8(cursor, end);
        // 用事件队列入口绕开带窄字符检查的 UTF-8 便捷入口。
        io.AddInputCharacter(scalar.m_value);
        cursor += scalar.m_bytes;
    }
}

/// @brief 清理旧图集的矩形映射，仍保留系统字体的已加载内存。
/// @note 在切换主题清理图集之前调用。在途任务不持有图集，因此可以完成。
void resetEmojiTextAtlas()
{
    emojiAtlas.reset();
}

}  // namespace MMM::Graphic
