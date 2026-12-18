#include "graphic/imguivk/EmojiText.h"

#include <imgui.h>

#include <array>
#include <string_view>

/// @file EmojiTextInputTest.cpp
/// @brief 回归展览介绍中表情变成替代符或错误插入句首的问题。
/// @details 验证的是最终传给发布请求的 UTF-8 字节顺序。
/// 彩色字形是否可用取决于系统字体，不能靠屏幕上的字形判断数据是否完好。
namespace
{
/// @brief 用与展览介绍相同的多行编辑器验证输入法、粘贴和选区替换。
/// @details 只模拟平台投递的原始字符，不直接写编辑缓冲或内部光标位置。
/// 每次按键分开处理按下和松开，确保文本事件不继承上一次的组合键。
/// @return 失败码对应首次出现文字丢失或位置错误的编辑步骤。
int checkDescription()
{
    auto& io = ImGui::GetIO();
    // 剪贴板数据带换行和四字节字符，必须整体替换选区或插入光标处。
    // 独立上下文内的回调只返回常量，不依赖实际的系统剪贴板。
    ImGui::GetPlatformIO().Platform_GetClipboardTextFn = [](ImGuiContext*) {
        return "\n节奏🎵";
    };
    // 沿用发布表单的字节容量及结尾零字符；表情不得占用额外的占位文本。
    std::array<char, 8193> body{};
    // 每帧都用同一个控件 ID，保留原生光标、选区以及尚未消费的输入事件。
    const auto frame = [&](bool focus = false) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize({ 460, 300 });
        ImGui::Begin("Gallery");
        // 仅首次请求焦点。后续帧保持原控件活跃，才能复现连续输入时的选区状态。
        if ( focus ) ImGui::SetKeyboardFocusHere();
        MMM::Graphic::emojiInputTextMultiline(
            "##GalleryBodyText", body.data(), body.size(), { -1, 120 });
        ImGui::End();
        ImGui::EndFrame();
    };
    // 第一帧发起导航请求，第二帧接收焦点。正文和表情来自两次独立的输入法确认。
    frame(true);
    frame();
    MMM::Graphic::queueUtf8TextInput("晴天像雨天");
    frame();
    // 桌面输入法提交的是一个完整码点，不能在测试里先转成窄 ImWchar。
    // 中文先上屏后，光标已在行尾，此时折叠的选区端点仍可能停在零。
    io.AddInputCharacter(0x1F440);
    frame();
    // 完整比较也能捕获代理恢复原字符后重复写入替代符的情况。
    if ( std::string_view(body.data()) != "晴天像雨天👀" ) return 1;

    // 在表情后键入标点再退回一格。粘贴不能覆盖末尾标点或跑到旧选区之前。
    MMM::Graphic::queueUtf8TextInput("！!");
    frame();
    // 修饰键必须先于主键进入队列，否则同一帧可能按普通按键处理。
    const auto key = [&](ImGuiKey code, ImGuiKey modifier = ImGuiKey_None) {
        if ( modifier != ImGuiKey_None ) io.AddKeyEvent(modifier, true);
        io.AddKeyEvent(code, true);
        frame();
        // 单独提交释放边沿，下一次方向键操作不能继承 Ctrl。
        io.AddKeyEvent(code, false);
        if ( modifier != ImGuiKey_None ) io.AddKeyEvent(modifier, false);
        frame();
    };
    // 末尾用单字节叹号作定位标记，前面保留全角符号来区分字节偏移和字符下标。
    key(ImGuiKey_LeftArrow);
    key(ImGuiKey_V, ImGuiMod_Ctrl);
    if ( std::string_view(body.data()) != "晴天像雨天👀！\n节奏🎵!" ) return 2;

    // 从右向左选择一个多字节字符，确认仅删除这段选区并从较小偏移处插入。
    // 紧贴光标左侧的是四字节音符，右端的定位标记必须保持不变。
    key(ImGuiKey_LeftArrow, ImGuiMod_Shift);
    MMM::Graphic::queueUtf8TextInput("🐳");
    frame();
    return std::string_view(body.data()) == "晴天像雨天👀！\n节奏🐳!" ? 0 : 3;
}
}  // namespace

/// @brief 隔离测试窗口、文本事件和图集，不读取或保存实际桌面布局。
int main()
{
    // 套件可能已有活动上下文。显式切换保证假的剪贴板只服务于当前用例。
    auto* previous = ImGui::GetCurrentContext();
    auto* context  = ImGui::CreateContext();
    ImGui::SetCurrentContext(context);
    auto& io       = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = { 640, 480 };
    // 统一使用 Ctrl+V 作为测试组合，避免宿主平台的默认修饰键影响输入序列。
    io.ConfigMacOSXBehaviors = false;
    // 没有平台渲染器驱动首帧，因此在事件处理前先建立默认字体度量。
    // 测试不初始化文件线程池，字形回退也必须保留缓冲区内的原始文本。
    io.Fonts->Build();
    // 外层统一执行清理，使中途任意断言失败都不会遗留测试上下文。
    const auto status = checkDescription();
    // 图集的矩形 ID 仅属于当前测试上下文，测试套件后续用例不能复用。
    MMM::Graphic::resetEmojiTextAtlas();
    ImGui::DestroyContext(context);
    ImGui::SetCurrentContext(previous);
    return status;
}
