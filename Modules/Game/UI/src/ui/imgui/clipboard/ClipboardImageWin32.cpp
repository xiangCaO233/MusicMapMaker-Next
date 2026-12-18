#include "ui/imgui/ClipboardImage.h"

// 只在这个翻译单元引入 Win32 声明，避免宏影响公共剪贴板接口。
// clipboard API 在 User32 中，读取 Explorer 文件列表则通过 Shell32。
#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif

#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace MMM::UI
{
namespace
{
/// @brief 在显式粘贴期间借用剪贴板拥有的全局内存。
/// @details GetClipboardData 返回的是剪贴板持有的句柄，调用方不得释放。
/// 生产方可以延迟提供数据，所以调用本构造函数之前应先确认候选格式。
/// 字节视图既不延长 Windows 句柄的生命周期，也不转移底层内存所有权。
class ClipboardMemory
{
public:
    /// @brief 只锁定非空且未超出应用上限的内存块。
    /// @param format 可通过全局内存句柄访问的剪贴板表示编号。
    explicit ClipboardMemory(const UINT format)
        : m_handle(GetClipboardData(format))
    {
        if ( !m_handle ) return;
        const auto size = GlobalSize(m_handle);
        // GlobalSize 返回底层分配大小。限制它可同时限制后续向量复制量，
        // 也防止把非全局内存句柄交给 GlobalLock。
        if ( size == 0 || size > CLIPBOARD_IMAGE_LIMIT ) return;
        if ( const auto* data =
                 static_cast<const unsigned char*>(GlobalLock(m_handle)) ) {
            m_bytes = { data, size };
        }
    }

    /// @brief 每个内存锁只允许一个作用域解锁。
    ClipboardMemory(const ClipboardMemory&) = delete;
    /// @brief 同一实例只管理构造时收到的句柄。
    ClipboardMemory& operator=(const ClipboardMemory&) = delete;

    /// @brief 结束借用，句柄仍由系统剪贴板持有。
    ~ClipboardMemory()
    {
        // GlobalUnlock 在锁计数回零时也可返回零，无需为正常解锁处理错误。
        if ( !m_bytes.empty() ) GlobalUnlock(m_handle);
    }

    /// @brief 返回由当前锁保护的视图，调用方须在关闭剪贴板前复制。
    [[nodiscard]] std::span<const unsigned char> bytes() const
    {
        return m_bytes;
    }

private:
    /// @brief 句柄的生命期由外层 OpenClipboard 和 CloseClipboard 保证。
    HGLOBAL m_handle;
    /// @brief 空视图表示未取得可读取的锁，析构时无需解锁。
    std::span<const unsigned char> m_bytes;
};

/// @brief 在所有返回路径上释放本次剪贴板访问。
/// @details 创建后只保留到图像快照复制完毕，不能跨后台任务存活。
struct ClipboardScope {
    /// @brief 调用方仅在 OpenClipboard 成功后建立作用域。
    ~ClipboardScope() { CloseClipboard(); }
};

/// @brief 按同一种编码的常见注册名称查找数据。
/// @param formats 按编码优先级排列的 Win32 注册编号。
/// @return 无格式时返回空 optional，系统声明格式但读取失败时返回空图像。
/// @details 编码随生产方提供的图像保留，解码和内容校验属于后台任务。
/// 按应用设置的顺序读取，剪贴板自身的数据格式枚举顺序不参与选择。
template<std::size_t Size>
std::optional<ClipboardImage>
readRegisteredImage(const std::array<UINT, Size>& formats)
{
    for ( const auto format : formats ) {
        // 注册失败返回 0，不能将它作为标准剪贴板格式查询。
        if ( format == 0 || !IsClipboardFormatAvailable(format) ) continue;
        const ClipboardMemory memory(format);
        const auto            bytes = memory.bytes();
        ClipboardImage        image;
        // 内存只在当前 Win32 锁及剪贴板打开期间有效，不能将 data
        // 指针传给工作线程。
        // 原始动画数据整块保留，具体长度由对应编码的内部结构判定。
        if ( !bytes.empty() ) image.m_bytes.assign(bytes.begin(), bytes.end());
        return image;
    }
    return std::nullopt;
}

/// @brief 从系统文件复制格式取一个受支持的图像路径，文件读取交给后台。
/// @details CF_HDROP 由 Explorer 等应用使用。通过 Unicode API 取出原路径，
/// 以便文件名包含非 ASCII 字符时仍可保持与源文件对应。
/// 文件列表与文本是独立的系统格式，不能从文本回退到路径解析。
std::optional<ClipboardImage> readCopiedFile()
{
    if ( !IsClipboardFormatAvailable(CF_HDROP) ) return std::nullopt;
    const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    // 此索引查询全部条目数，多个文件的复制操作没有唯一的图片候选项。
    if ( !drop || DragQueryFileW(drop, 0xFFFFFFFFU, nullptr, 0) != 1 )
        return std::nullopt;

    // 先查询缓冲区大小，保留完整的 UTF-16 路径和结尾空字符。
    const auto length = DragQueryFileW(drop, 0, nullptr, 0);
    // Windows 长路径的上限是约 32K 个字符。异常长度直接结束复制。
    if ( length == 0 || length > 32767 ) return std::nullopt;
    std::wstring path(length + 1U, L'\0');
    // 第二次读取必须完整，不能把系统返回的截断路径交给后台。
    if ( DragQueryFileW(drop, 0, path.data(), length + 1U) != length )
        return std::nullopt;
    path.resize(length);
    ClipboardImage image;
    image.m_file = std::filesystem::path(path);
    // 只接受盘符下的绝对文件路径，避免粘贴时访问 UNC 主机或设备命名空间。
    // 这也排除了依赖进程当前工作目录的卷相对路径。
    const auto volume = image.m_file.root_name().native();
    if ( !image.m_file.is_absolute() || volume.size() != 2 ||
         volume[1] != L':' )
        return std::nullopt;

    // 扩展名用于区分文件复制操作和图片粘贴。后台仍须检查内容签名。
    // 比较前仅调整扩展名大小写，保留文件名和路径的原始字节。
    auto extension = image.m_file.extension().native();
    std::transform(extension.begin(),
                   extension.end(),
                   extension.begin(),
                   [](wchar_t value) {
                       return static_cast<wchar_t>(std::towlower(value));
                   });
    if ( extension != L".gif" && extension != L".png" && extension != L".jpg" &&
         extension != L".jpeg" && extension != L".bmp" ) {
        return std::nullopt;
    }
    return image;
}

/// @brief 验证 packed DIB 的颜色表及像素区，在前面补写 BMP 文件头。
/// @param bytes 已锁定的系统剪贴板数据，不包含 BMP 文件头。
/// @return 由调用方独立持有的完整 BMP，尺寸或内部偏移无效时返回空图像。
/// @note 这里只做有界的头部检查和数据复制，后台再负责解码。
/// @details packed DIB 依次存放信息头、可选掩码、可选调色板和像素。
/// V5 还可在像素区之后携带色彩配置。拼接文件头不改变这些内部数据。
/// Windows 直接交付像素而非编码文件时，保留原始通道布局供后台解码。
ClipboardImage wrapDib(const std::span<const unsigned char> bytes)
{
    // 给附加的文件头预留空间，避免构造完成后的 BMP 超出后端的字节上限。
    if ( bytes.size() < sizeof(BITMAPINFOHEADER) ||
         bytes.size() > CLIPBOARD_IMAGE_LIMIT - sizeof(BITMAPFILEHEADER) ) {
        return {};
    }

    // V4 与 V5 的开头布局和 BITMAPINFOHEADER 一致。
    // memcpy 保证读取一个正常对齐的本地结构，也只依赖已校验的输入长度。
    BITMAPINFOHEADER header{};
    std::memcpy(&header, bytes.data(), sizeof(header));
    // 剪贴板中的头长和尺寸是外部输入，只能通过已知的头版本推导后续偏移。
    if ( (header.biSize != sizeof(BITMAPINFOHEADER) &&
          header.biSize != sizeof(BITMAPV4HEADER) &&
          header.biSize != sizeof(BITMAPV5HEADER)) ||
         header.biSize > bytes.size() || header.biWidth <= 0 ||
         header.biHeight == 0 || header.biPlanes != 1 ) {
        return {};
    }
    // 只允许 Windows 未压缩 DIB 定义的像素深度，再用深度推算颜色表项数。
    const auto bitCount = header.biBitCount;
    if ( bitCount != 1 && bitCount != 4 && bitCount != 8 && bitCount != 16 &&
         bitCount != 24 && bitCount != 32 ) {
        return {};
    }
    // 截图使用未压缩像素。BI_BITFIELDS 仅对 16 位和 32 位布局有效。
    // 压缩格式的像素长度无法使用未压缩行跨度验证，因此不能用当前路径封装。
    const bool bitfields = header.biCompression == BI_BITFIELDS &&
                           (bitCount == 16 || bitCount == 32);
    if ( header.biCompression != BI_RGB && !bitfields ) return {};

    // 只有基础头部的 RGB 掩码位于头之后，V4/V5 已把掩码编入结构。
    // 调色板位于掩码之后。颜色索引位图未指定表长度时覆盖其完整索引范围。
    // 调色板条目为 RGBQUAD，32 位或 24 位直接像素也可能显式提供条目数。
    std::uint64_t offset = header.biSize;
    if ( bitfields && header.biSize == sizeof(BITMAPINFOHEADER) )
        offset += 3U * sizeof(DWORD);
    const auto colorCount = header.biClrUsed == 0 && bitCount <= 8
                                ? (1U << bitCount)
                                : header.biClrUsed;
    if ( bitCount <= 8 && colorCount > (1U << bitCount) ) return {};
    offset += std::uint64_t{ colorCount } * sizeof(RGBQUAD);

    // 像素行按 DWORD 对齐。先用宽类型算跨度，再用除法校验总大小。
    // 负高度表示自顶向下排列，取绝对值之前须提升以容纳 LONG 最小值。
    // 保持高度符号留给解码器，应用无需在粘贴事件中重新排列像素行。
    const auto stride =
        ((static_cast<std::uint64_t>(header.biWidth) * bitCount + 31U) / 32U) *
        4U;
    std::int64_t height = header.biHeight;
    if ( height < 0 ) height = -height;
    // 只有在颜色表范围有效后才能计算留给像素的字节数。
    // 不使用 biSizeImage 校验，因为 Windows 允许未压缩位图将该字段留为零。
    if ( offset > bytes.size() || static_cast<std::uint64_t>(height) >
                                      (bytes.size() - offset) / stride ) {
        return {};
    }

    // 文件头的像素偏移相对整个文件，DIB 和 V5 色彩配置的内部偏移继续相对 DIB。
    // 文件大小已被 16 MiB 约束，可以安全写入 BMP 定义的 32 位字段。
    BITMAPFILEHEADER fileHeader{};
    fileHeader.bfType = 0x4D42;
    fileHeader.bfSize = static_cast<DWORD>(sizeof(fileHeader) + bytes.size());
    fileHeader.bfOffBits = static_cast<DWORD>(sizeof(fileHeader) + offset);
    ClipboardImage image;
    image.m_bytes.resize(fileHeader.bfSize);
    std::memcpy(image.m_bytes.data(), &fileHeader, sizeof(fileHeader));
    std::memcpy(
        image.m_bytes.data() + sizeof(fileHeader), bytes.data(), bytes.size());
    return image;
}
}  // namespace

/// @brief 读取 Windows 剪贴板中的图像表示或原生文件副本。
/// @return 未声明图片时继续文本粘贴，已声明但无法读取时返回空快照。
/// @details 只取得本次粘贴的数据。持有剪贴板时不访问源文件或做像素解码。
/// @warning
/// 只在主线程处理显式粘贴事件时进入，系统可能同步请求剪贴板所有者渲染数据。
std::optional<ClipboardImage> readPlatformClipboardImage()
{
    // 其他应用可能正持有剪贴板。本次读取失败即可，由上层走原始的文本读取。
    if ( !OpenClipboard(nullptr) ) return std::nullopt;
    const ClipboardScope clipboard;

    // 先保留 GIF 编码，避免同一对象的静态预览覆盖动画。
    // 注册名称由系统按进程共享，既支持 Windows 常用写法也支持 MIME 写法。
    static const std::array gifFormats{
        RegisterClipboardFormatW(L"GIF"), RegisterClipboardFormatW(L"image/gif")
    };
    if ( auto gif = readRegisteredImage(gifFormats) ) return gif;
    // 文件管理器可能同时提供静态预览，因此在 PNG/JPEG 前优先定位原文件。
    if ( auto file = readCopiedFile() ) return file;

    // 对静态图片优先使用发送方已经编码的表示，节省 DIB 复制及后台转码。
    // 浏览器及图片编辑器使用 PNG，也有发送方沿用 JPEG 的 JFIF 注册名。
    static const std::array stillFormats{
        RegisterClipboardFormatW(L"PNG"),
        RegisterClipboardFormatW(L"image/png"),
        RegisterClipboardFormatW(L"JFIF"),
        RegisterClipboardFormatW(L"JPEG"),
        RegisterClipboardFormatW(L"image/jpeg")
    };
    if ( auto image = readRegisteredImage(stillFormats) ) return image;

    // 优先保留 V5 的布局。旧 DIB 仍可作为系统生成的兼容表示。
    // CF_BITMAP 可由 Windows 转成 CF_DIB，不必在应用里绑定 GDI 位图对象。
    // 截图大小按其实际原始缓冲计算，避免在主线程对超限截图做额外转码。
    bool hasDib = false;
    for ( const auto format : std::array<UINT, 2>{ CF_DIBV5, CF_DIB } ) {
        if ( !IsClipboardFormatAvailable(format) ) continue;
        hasDib = true;
        const ClipboardMemory memory(format);
        if ( auto image = wrapDib(memory.bytes()); !image.m_bytes.empty() )
            return image;
    }
    // 记录过任一位图声明，就由图片粘贴入口报告读取失败。
    if ( hasDib ) return ClipboardImage{};
    return std::nullopt;
}
}  // namespace MMM::UI
