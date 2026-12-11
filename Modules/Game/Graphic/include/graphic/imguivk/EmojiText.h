#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

struct ImDrawList;
struct ImVec2;
struct ImGuiInputTextCallbackData;

namespace MMM::Graphic
{

/// @brief ImGui 文本输入的调用方回调，代理保留原始 UserData 和过滤结果。
using EmojiInputCallback = int (*)(ImGuiInputTextCallbackData*);

/// @brief 在当前 ImGui 窗口换行绘制 UTF-8 正文和系统表情字形。
/// @warning 每帧调用，字体文件通过资源线程加载，绘制不会等待后台任务。
void drawEmojiText(std::string_view text);

/// @brief 识别从文本开头起的表情字节数，用于外部排版的无状态测量。
/// @return 不以表情开头则为零，否则相应排版宽度为当前字号。
/// @warning 绘制和测量共用；不访问文件、图集或线程池。
[[nodiscard]] std::size_t emojiGlyphLength(std::string_view text);

/// @brief 在调用方已安排的行内位置绘制一个表情。
/// @pre glyph 以 emojiGlyphLength 识别的 UTF-8 表情开头。
/// @warning 每帧按字形调用，对未准备的字形只提交有界后台请求。
void drawEmojiGlyph(ImDrawList& list, const ImVec2& screenTopLeft,
                    float fontSize, std::string_view glyph,
                    std::uint32_t color);

/// @brief 保留粘贴到 ImGui 多行输入框里的完整 UTF-8 文本。
/// @param label ImGui 控件 ID。
/// @param buffer 要编辑的空字符结尾缓冲区。
/// @param capacity 缓冲区含终止符的字节容量。
/// @param size 多行输入区尺寸。
/// @return 文本发生修改时返回 true。
/// @warning 每帧调用，只在当前输入控件读取剪贴板时检查原始 UTF-8。
bool emojiInputTextMultiline(const char* label, char* buffer,
                             std::size_t capacity, const ImVec2& size,
                             int                flags    = 0,
                             EmojiInputCallback callback = nullptr,
                             void*              userData = nullptr);

/// @brief 保留完整 UTF-8 的单行 ImGui 输入，转发普通输入标志和回调。
/// @warning UI 帧调用；除本控件收到输入的帧外，不构造临时正文。
bool emojiInputText(const char* label, char* buffer, std::size_t capacity,
                    int flags = 0, EmojiInputCallback callback = nullptr,
                    void* userData = nullptr);

/// @brief 保留输入框提示和正常提交键行为的单行输入。
/// @warning UI 帧调用；额外 UTF-8 处理仅发生于当前控件收到输入时。
bool emojiInputTextWithHint(const char* label, const char* hint, char* buffer,
                            std::size_t capacity, int flags = 0,
                            EmojiInputCallback callback = nullptr,
                            void*              userData = nullptr);

/// @brief 将 SDL 等平台提供的原始 UTF-8 码点提交给 ImGui 原始事件队列。
/// @warning 输入事件路径，其他控件仍遵循原 ImGui 的 ImWchar 处理方式。
void queueUtf8TextInput(std::string_view text);

/// @brief 在重建 ImGui 图集之前丢弃已失效的表情矩形 ID。
void resetEmojiTextAtlas();

}  // namespace MMM::Graphic
