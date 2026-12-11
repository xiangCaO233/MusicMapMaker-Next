#include "font/EmojiRasterizer.h"

#include "common/UnicodeCodepoint.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>

/// @file
/// @brief 用系统 CoreText 绘制 AppleColorEmoji 的嵌入彩色位图。
/// @details Apple 预编译 FreeType 未链接 PNG，不能用通用路径读取 Apple
/// 的颜色图。
/// 此实现的生命周期与通用栅格器一致，仅在文件任务实际请求字形时分配原生资源。
/// 产出的 RGBA 独立于 Apple API 和本次调用的位图上下文。

namespace MMM::Font
{
namespace
{
/// @brief 图集输出尺寸统一为有界小图，为高 DPI 的正文显示保留采样余量。
constexpr int BITMAP_SIDE = 48;
/// @brief 使用略小字号，避免 Apple 表情向标称 em 边界外伸展时发生裁剪。
/// @note 不读取设备 DPI，上传后按当前 ImGui 字号缩放相同的源位图。
constexpr CGFloat FONT_SIZE = 36;

/// @brief 释放由 Create 规则产生的 CoreFoundation 或 Quartz 对象。
struct ReleaseObject {
    /// @brief 析构按成员逆序，借用的对象永远先于它的持有者被释放。
    void operator()(CFTypeRef object) const noexcept
    {
        if ( object ) CFRelease(object);
    }
};

/// @brief 保留有类型的系统资源析构，避免业务层维护手工引用计数。
template<typename T>
using UniqueObject = std::unique_ptr<std::remove_pointer_t<T>, ReleaseObject>;

/// @brief 把完整标量转换成 CoreFoundation 使用的 UTF-16。
/// @param value 已验证的 Unicode 标量，不包括未配对代理项。
/// @return 包含一个或一对 UTF-16 单元的独占字符串。
/// @note 传入固定大小的局部数组；CFString 在返回前复制需要的单元，
/// 不会借用这些局部字节进入后面的 CTLine 生命周期。
UniqueObject<CFStringRef> makeGlyphString(std::uint32_t value)
{
    std::array<UniChar, 2> units{};
    CFIndex                length = 1;
    if ( value > 0xFFFFU ) {
        // 在 UTF-16 中不能截断补充平面，CoreText 必须接收完整代理项对。
        value -= 0x10000U;
        units[0] = static_cast<UniChar>(0xD800U + (value >> 10U));
        units[1] = static_cast<UniChar>(0xDC00U + (value & 0x3FFU));
        length   = 2;
    } else {
        units[0] = static_cast<UniChar>(value);
    }
    return UniqueObject<CFStringRef>(
        CFStringCreateWithCharacters(nullptr, units.data(), length));
}

/// @brief Quartz 颜色缓冲是预乘 RGBA，纹理后端使用普通混合。
/// @param bitmap 已完成原生绘制、由当前任务独占的像素缓冲。
/// @return false 表示系统没有产出可见字形。
bool convertAlpha(EmojiBitmap& bitmap)
{
    bool drawn = false;
    for ( std::size_t i = 0; i < bitmap.m_pixels.size(); i += 4 ) {
        auto* const    rgba  = bitmap.m_pixels.data() + i;
        const unsigned alpha = rgba[3];
        // 完全透明像素已经是预期零值，直接跳过且避免除零。
        if ( alpha == 0 ) continue;
        drawn = true;
        // 将每个颜色分量解除预乘，避免渲染端再次乘 Alpha 导致阴影边变黑。
        for ( int channel = 0; channel < 3; ++channel )
            rgba[channel] = static_cast<unsigned char>(
                std::min(255U, (rgba[channel] * 255U + alpha / 2) / alpha));
    }
    return drawn;
}
}  // namespace

/// @brief 有序后台任务复用字体与属性，仅位图缓冲随字形请求创建。
/// @details 颜色空间与固定字号在会话内复用。
/// 图集更新和主题变化不改变系统字体，因此后端可以按需重复提交同一像素。
struct EmojiRasterizer::Impl {
    /// @brief CoreText 负责读取系统的 AppleColorEmoji 颜色字形。
    UniqueObject<CTFontRef> m_font{ CTFontCreateWithName(
        CFSTR("AppleColorEmoji"), FONT_SIZE, nullptr) };
    /// @brief 以目标字体作为属性绘制 CoreText 行。
    UniqueObject<CFDictionaryRef> m_attributes;
    /// @brief 位图上下文使用设备 RGB，以字节顺序产生预乘 RGBA。
    UniqueObject<CGColorSpaceRef> m_colorSpace{ CGColorSpaceCreateDeviceRGB() };

    /// @brief 为整条会话创建一次字体属性，避免每字构造新的字典。
    /// @post 系统找不到可用的彩色字体时，属性保持为空。
    Impl()
    {
        if ( !m_font || (CTFontGetSymbolicTraits(m_font.get()) &
                         kCTFontColorGlyphsTrait) == 0 )
            return;
        // CoreText
        // 布局阶段需要字体属性，否则会依据用户环境选中任意正文回退字体。
        const void* attribute = kCTFontAttributeName;
        const void* font      = m_font.get();
        // 字典持有自己的字体引用，不借用构造栈上的键值指针数组。
        m_attributes.reset(
            CFDictionaryCreate(nullptr,
                               &attribute,
                               &font,
                               1,
                               &kCFTypeDictionaryKeyCallBacks,
                               &kCFTypeDictionaryValueCallBacks));
    }
};

/// @brief 构造时尚未打开任何 Apple 框架资源。
EmojiRasterizer::EmojiRasterizer() = default;
/// @brief 系统资源在最后一个任务完成、会话离开作用域后释放。
EmojiRasterizer::~EmojiRasterizer() = default;

/// @brief 将单个标量交给原生字体绘制，并把系统坐标折合到固定图块。
/// @param codepoint 排版方得到的 Unicode 标量。
/// @return 无法定位实际颜色字图时为空。
/// @warning 每个会话只由一个正在执行的文件池任务访问。
EmojiBitmap EmojiRasterizer::rasterize(std::uint32_t codepoint)
{
    if ( !Common::isValidUnicodeCodepoint(codepoint) ) return {};
    if ( !m_impl ) m_impl = std::make_unique<Impl>();
    if ( !m_impl->m_attributes || !m_impl->m_colorSpace ) return {};

    // 使用本机 UTF-16 对象，避免补充平面字符被 ImWchar 边界截断。
    const auto text = makeGlyphString(codepoint);
    if ( !text ) return {};
    const UniqueObject<CFAttributedStringRef> attributed(
        CFAttributedStringCreate(
            nullptr, text.get(), m_impl->m_attributes.get()));
    if ( !attributed ) return {};
    // 即使是宽字符，成功时也应由系统排成一个可绘制的字形。
    const UniqueObject<CTLineRef> line(
        CTLineCreateWithAttributedString(attributed.get()));
    if ( !line || CTLineGetGlyphCount(line.get()) != 1 ) return {};

    // 位图拥有紧密排列的顶行到末行像素；Quartz 文本原点仍采用本地基线。
    EmojiBitmap bitmap{ BITMAP_SIDE, BITMAP_SIDE, {} };
    bitmap.m_pixels.resize(BITMAP_SIDE * BITMAP_SIDE * 4);
    // Quartz 只借用像素存储。向 UI 线程返回后位图本身拥有全部字节。
    const UniqueObject<CGContextRef> context(CGBitmapContextCreate(
        bitmap.m_pixels.data(),
        BITMAP_SIDE,
        BITMAP_SIDE,
        8,
        BITMAP_SIDE * 4,
        m_impl->m_colorSpace.get(),
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast) |
            kCGBitmapByteOrder32Big));
    if ( !context ) return {};
    // 不继承上层画布的形变和皮肤缩放；原生字号和 ImGui 显示尺寸分别应用。
    CGContextSetTextMatrix(context.get(), CGAffineTransformIdentity);
    // 字形测量依赖上下文的文本变换，使用与之后绘制相同的坐标系。
    const auto bounds = CTLineGetImageBounds(line.get(), context.get());
    // 空白或缺字不向图集占用矩形；上层继续使用正常正文回退。
    if ( CGRectIsEmpty(bounds) || CGRectIsInfinite(bounds) ) return {};

    // 居中完整墨迹而非 advance，保留原始宽高比与基线外的描边。
    CGContextSetTextPosition(context.get(),
                             BITMAP_SIDE / 2.0 - CGRectGetMidX(bounds),
                             BITMAP_SIDE / 2.0 - CGRectGetMidY(bounds));
    CTLineDraw(line.get(), context.get());
    // 刷新可能延迟的绘制操作，再转换像素的 Alpha 形式。
    CGContextFlush(context.get());
    // Quartz 不再借用像素后再将位图移动给图集线程。
    // 移动不改变底层字节地址，位图上下文会在离开当前作用域时释放。
    return convertAlpha(bitmap) ? std::move(bitmap) : EmojiBitmap{};
}
}  // namespace MMM::Font
