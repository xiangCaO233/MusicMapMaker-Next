#include "ui/imgui/ClipboardImage.h"

#include "graphic/imguivk/EmojiText.h"
#include "ui/imgui/MessageInputFrame.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>

/// @file ClipboardImageTest.cpp
/// @brief 固定图像协议与文本编辑的交界行为。
/// @details 默认用例只使用进程内数据，不依赖桌面环境和剪贴板权限。
/// 原生用例由隔离桌面的测试程序预先提供选区内容，测试进程只读不写。
/// 每种选区启动一个新进程，防止平台缓存或输入状态污染下一轮。
namespace
{
/// @brief 在普通自动化测试中校验原始动图和 Windows 截图两条路径。
/// @details 本地生成像素，不需要外部图片或读取开发机的剪贴板。
/// 两帧颜色相反，能区分完整保留和误转为首帧的情况。
/// @return 非零值分别标明预算、动画、转码或意外接受路径的错误。
int checkImages()
{
    using namespace MMM::UI;
    // 帧延时和结束符必须和像素一起保留。只检查扩展名或首帧会漏掉
    // 读取剪贴板时丢失动画、重复编码以及截断尾部三种回归。
    constexpr unsigned char GIF[]{
        'G', 'I', 'F',  '8', '9',  'a',  1, 0, 1,  0,    0x80, 0, 0,    0,    0,
        0,   255, 255,  255, 0x21, 0xf9, 4, 0, 10, 0,    0,    0, 0x2c, 0,    0,
        0,   0,   1,    0,   1,    0,    0, 2, 2,  0x44, 1,    0, 0x21, 0xf9, 4,
        0,   10,  0,    0,   0,    0x2c, 0, 0, 0,  0,    1,    0, 1,    0,    0,
        2,   2,   0x4c, 1,   0,    0x3b
    };
    ClipboardImage image;
    image.m_bytes.assign(std::begin(GIF), std::end(GIF));
    // 同一个快照在两个接收端上限不同，不能用截断后的字节冒充较小动图。
    if ( !ClipboardImage(image).read(sizeof(GIF) - 1).empty() ) return 1;
    // 上一轮对副本执行限制检查，原始数据仍能验证等于上限的边界。
    const auto bytes = std::move(image).read(sizeof(GIF));
    if ( !std::ranges::equal(bytes, GIF) ||
         decodeInlineMedia(bytes).frames != 2 )
        return 2;

    // 保留完整双帧数据，尾部补齐到聊天允许的最大编码体积。
    // 既检查快照未被截断，也检查草稿缩略图和接收端各自的解码入口。
    ClipboardImage large;
    large.m_bytes = bytes;
    large.m_bytes.resize(16U * 1024U * 1024U);
    const auto attachment = std::move(large).read(CLIPBOARD_IMAGE_LIMIT);
    if ( attachment.size() != 16U * 1024U * 1024U ||
         decodeInlineMedia(attachment, 128U).frames != 2 ||
         decodeInlineMedia(attachment).frames != 2 )
        return 20;

    // 构造 24 位、单像素位图。行高只有一行，仍需保留末尾的行对齐字节。
    // 剪贴板后端给 DIB 补文件头，公共层在后台将蓝绿红顺序转换成 PNG。
    ClipboardImage bmp;
    auto&          raw = bmp.m_bytes;
    raw.resize(58);
    // 14 字节文件头和 40 字节信息头之后才是第一行像素。
    // 未赋值的调色板、压缩标志以及行填充由零初始化提供。
    raw[0]  = 'B';
    raw[1]  = 'M';
    raw[2]  = 58;
    raw[10] = 54;
    raw[14] = 40;
    raw[18] = 1;
    raw[22] = 1;
    raw[26] = 1;
    raw[28] = 24;
    // 红色放在 BGR 的第三个通道，检测转码过程中红蓝颠倒。
    raw[56]          = 255;
    const auto png   = std::move(bmp).read(512);
    const auto frame = decodeInlineMedia(png);
    // 接收端不接受 BMP，本次必须能够通过与消息展示相同的解码器。
    if ( frame.pixels.size() < 4 || frame.pixels[0] != 255 ||
         frame.pixels[2] != 0 )
        return 3;
    // 即使外部错误地把普通字符串标为图像，也不能解析为文件 URI 或外部链接。
    ClipboardImage text;
    text.m_bytes = { 'f', 'i', 'l', 'e', ':', '/', '/', '/', 'x' };
    if ( std::move(text).read(512).empty() ) return 0;
    return 4;
}

/// @brief 用隔离的真实系统剪贴板驱动一轮带焦点的表情输入。
/// @details 只有显式传参时进入，常规 CTest 不接触系统剪贴板。
/// 上游测试进程先提供静态图片、动画或文本。模拟原后端同时提供文字，
/// 这样即使图像识别失败也不会将文件名混入已有的草稿。
/// @param mode 期望从外部剪贴板得到的格式。
/// @return 非零值用于区分回调未恢复、输入焦点异常和图像解码错误。
int checkNative(std::string_view mode)
{
    using namespace MMM::UI;
    // 不创建窗口或 GPU 资源。构建默认字体图集使输入框可测量，
    // 同时禁止写出测试窗口的位置和尺寸到用户的 imgui.ini。
    ImGui::CreateContext();
    auto& io       = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = { 640, 480 };
    io.Fonts->Build();
    auto& hook = ImGui::GetPlatformIO().Platform_GetClipboardTextFn;
    // 用可辨认的普通文本模拟原平台回调，区分“无图”和“没有执行粘贴”。
    // 即使平台同时提供文字与图片也只能消费其中一种。
    const auto fallback = +[](ImGuiContext*) { return "text"; };
    hook                = fallback;
    std::array<char, 64>          body{};
    std::optional<ClipboardImage> result;
    bool                          restored = true;
    // 首帧激活控件，下一帧处理导航。按键送交 ImGui 实际输入逻辑，
    // 不直接调用剪贴板读取函数，否则测不到表情回调的嵌套恢复顺序。
    // 先键入正文再粘贴，最后在增高后的框里继续输入。中途不再调用
    // SetKeyboardFocusHere，确保失焦或错误全选能在断言里体现。
    for ( int frame = 0; frame < 8; ++frame ) {
        if ( frame == 2 ) io.AddInputCharactersUTF8("a");
        if ( frame == 4 ) {
            // 松开修饰键后再输入，否则文本可能仍被解释成快捷键。
            io.AddKeyEvent(ImGuiKey_V, false);
            io.AddKeyEvent(ImGuiMod_Ctrl, false);
        }
        // 为平台按键队列保留一帧完成修饰键松开；后续字符必须写在原文后。
        if ( frame == 6 ) io.AddInputCharactersUTF8("b");
        // 按键只在一个边沿触发，避免持续按住产生多次粘贴，掩盖首次请求失败。
        if ( frame == 3 ) {
            io.AddKeyEvent(ImGuiMod_Ctrl, true);
            io.AddKeyEvent(ImGuiKey_V, true);
        }
        ImGui::NewFrame();
        ImGui::SetNextWindowSize({ 500, 300 });
        ImGui::Begin("Input");
        {
            // 模拟附件预检后在原输入框上方新增一行。这里不需要实际 GPU
            // 纹理，但必须让控件的真实光标位置进入增高后的布局。
            const MessageInputFrame background(320, result ? 180 : 120);
            if ( result )
                ImGui::Dummy({ 64, 60 - ImGui::GetStyle().ItemSpacing.y });
            if ( frame == 0 ) ImGui::SetKeyboardFocusHere();
            ImagePasteScope paste;
            MMM::Graphic::emojiInputTextMultiline(
                "##Paste", body.data(), body.size(), { 320, 120 });
            // 空帧不能清掉草稿。图片处理完成也不需要重新激活或重建输入框。
            if ( auto value = paste.take() ) result = std::move(value);
            // 不仅检查最终状态，还要确认同一帧下一个控件能立即使用原回调。
            restored = restored && hook == fallback;
        }
        ImGui::End();
        ImGui::EndFrame();
    }
    ImGui::DestroyContext();
    // 先检查钩子，防止输入结果正确但下一控件仍被代理接管。
    if ( !restored ) return 5;
    // 普通文本与粘贴前后的输入均应存在，不能误作图片预览。
    // 如果代理把 URI 当文字转发，图片分支的精确比较也会失败。
    if ( mode == "--native-text" )
        return !result && std::string_view(body.data()) == "atextb" ? 0 : 6;
    if ( !result || std::string_view(body.data()) != "ab" ) return 7;
    // 上下文销毁后继续消费快照，验证草稿不借用系统选择区的指针。
    // 和发送端一样走实际解码路径，静态图片与 GIF 通过帧数区分。
    const auto data  = std::move(*result).read(512 * 1024);
    const auto image = decodeInlineMedia(data);
    if ( image.pixels.empty() ) return 8;
    // 文件管理器提供的 GIF 也须完整保留；若退回到静态缩略图，帧数会不同。
    return (mode == "--native-gif") == (image.frames > 1) ? 0 : 9;
}
}  // namespace

/// @brief 默认离线运行；只有专用的原生探针才读取宿主机剪贴板。
/// @return 返回第一个失败场景，便于区分纯内存用例和平台选区问题。
int main(int argc, char** argv)
{
    if ( const int status = checkImages() ) return status;
    // 原生探针必须明确选择，套件传入的其他参数不会触发系统访问。
    if ( argc == 2 && std::string_view(argv[1]).starts_with("--native-") )
        return checkNative(argv[1]);
    return 0;
}
