#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct ImGuiContext;

namespace MMM::UI
{
class UIManager;

/// @brief 从系统复制的压缩图或位图的绝对上限；发送时还要遵守各自的协议限制。
inline constexpr std::size_t CLIPBOARD_IMAGE_LIMIT = 16U * 1024U * 1024U;

/// @brief 单次系统粘贴的快照，不能从普通文本、HTML 或网络地址推断本机文件。
/// @details 原生文件列表只接受单张本机图片。读取、压缩和解码在后台完成，
/// 切换输入框或离开房间不会让任务借用另一个草稿的生命周期。
struct ClipboardImage {
    /// @brief 系统提供的完整图像编码，动画必须保留原始 GIF 数据。
    std::vector<unsigned char> m_bytes;
    /// @brief 仅原生文件复制事件可设置，禁止解析文本剪贴板中的路径。
    std::filesystem::path m_file;
    /// @brief 可选的平台解码函数，仅在后台将系统特有格式转换为标准图像。
    std::vector<unsigned char> (*m_convert)(std::vector<unsigned char>) =
        nullptr;
    /// @brief 读取一次并转移缓冲。无效数据或超出接收方预算时返回空。
    /// @warning 后台调用；可能访问文件、解码位图和压缩静态截图。
    [[nodiscard]] std::vector<unsigned char> read(std::size_t limit) &&;
};

/// @brief 仅在原生输入控件请求粘贴时读取系统图片。
/// @return 无图返回空可选值以继续粘贴文本，已提供但无法获取的图片返回空快照。
[[nodiscard]] std::optional<ClipboardImage> readPlatformClipboardImage();

/// @brief 把图片粘贴严格限定在一个可编辑的 ImGui 文本控件内。
/// @details 外层只安装临时代理，不抢占快捷键。实际粘贴由 ImGui 判断焦点，
/// 文字和表情交还原回调，图像不替换文字选区，也不进入编辑器物件剪贴板。
class ImagePasteScope
{
public:
    /// @brief 仅在允许粘贴的控件前创建，离开时恢复原生剪贴板回调。
    explicit ImagePasteScope(bool enabled = true);
    /// @brief 即使提前退出绘制也必须恢复调用者的回调。
    ~ImagePasteScope();
    /// @brief 栈内作用域不可转移，防止回调指向已搬走的对象。
    ImagePasteScope(const ImagePasteScope&)            = delete;
    ImagePasteScope& operator=(const ImagePasteScope&) = delete;
    /// @brief 控件绘制后取走图片，立即结束本次拦截。
    [[nodiscard]] std::optional<ClipboardImage> take();

private:
    /// @brief 按当前 ImGui 请求转发文本或接收唯一的图片快照。
    static const char* readClipboard(ImGuiContext* context);
    /// @brief 只恢复当前对象实际安装的回调，可重复调用。
    void restore();
    /// @brief 平台函数指针的生命周期由当前 ImGui 上下文保证。
    const char* (*m_original)(ImGuiContext*) = nullptr;
    /// @brief 一次控件绘制至多消费一张图，避免重复获取大缓冲。
    std::optional<ClipboardImage> m_image;
};

/// @brief 在后台为已确认的图像生成与批注共用的内容摘要。
[[nodiscard]] std::string clipboardPreviewKey(
    std::span<const unsigned char> bytes);
/// @brief 用缓存的当前帧等比显示附件，加载期间也保留同样的布局空间。
/// @warning 每帧只查询摘要；首次登记时才复制编码数据，后台解码。
void drawClipboardPreview(UIManager* manager, std::string_view key,
                          std::span<const unsigned char> bytes, float width,
                          float height);
}  // namespace MMM::UI
