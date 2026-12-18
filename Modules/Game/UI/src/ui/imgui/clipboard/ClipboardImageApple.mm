#include "ui/imgui/ClipboardImage.h"

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <TargetConditionals.h>

// 文件 URL 和图像数据在两端的类型标识一致，系统剪贴板入口由各自框架提供。
#if TARGET_OS_OSX
#    import <AppKit/AppKit.h>
#else
#    import <UIKit/UIKit.h>
#endif

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace MMM::UI
{
namespace
{
/// @brief 管理 ImageIO 和 Core Graphics 的 Create 返回值。
/// @details 这些引用按 Core Foundation 的规则持有，ARC 不负责释放。
/// RAII 保证任一检查失败时，已经创建的系统对象仍按逆序释放。
template<typename Ref>
using CoreObject =
    std::unique_ptr<std::remove_pointer_t<Ref>, decltype(&CFRelease)>;

/// @brief 解码前限制像素总数，避免压缩图像在转换时消耗过多内存。
/// @details 图像的压缩字节数和解码后的像素内存是两项独立的限制。
/// 16 兆像素覆盖常见 Retina 截图，并限制转换导致的瞬时内存增长。
constexpr double MAX_DECODED_PIXELS = 16.0 * 1024.0 * 1024.0;
/// @brief 约束单边大小，防止像素总数合法的细长图像创建超大行缓冲区。
constexpr double MAX_DECODED_EDGE = 16384.0;
/// @brief 原始 GIF 优先于所有静态剪贴板表示，保留完整帧序列。
/// @details 使用两端都能识别的 UTI，避免部署目标依赖更新的类型框架。
NSString* const GIF_TYPE = @"com.compuserve.gif";
/// @brief PNG 与剪贴板附件接受的编码一致，无需中间转码。
/// @details ImageIO 目标也使用此标识，使转换结果与直接粘贴走相同的后续流程。
NSString* const PNG_TYPE = @"public.png";
/// @brief 区分原生文件引用和文本中的文件地址。
/// @details 只从声明了这一 UTI 的条目取文件，文本中的同样字符串仍走文本粘贴。
NSString* const FILE_URL_TYPE = @"public.file-url";

/// @brief 仅接受有限的正尺寸，并限制最大解码成本。
/// @param width 由 ImageIO 元数据或 UIKit 图像提供的像素宽度。
/// @param height 由 ImageIO 元数据或 UIKit 图像提供的像素高度。
/// @return 每个维度和面积都在转换预算内时返回 true。
bool dimensionsAllowed(const double width, const double height)
{
    // 两个维度先与正数边界比较，自然排除无穷和 NaN，再计算面积。
    return width >= 1.0 && height >= 1.0 && width <= MAX_DECODED_EDGE &&
           height <= MAX_DECODED_EDGE && width * height <= MAX_DECODED_PIXELS;
}

/// @brief 将本次粘贴取得的系统数据复制为后台可独立持有的字节。
/// @param data 系统返回的 NSData，可能在剪贴板内容变化后变为 nil。
/// @return 有效的编码快照，系统未交付数据或已超限时返回空快照。
ClipboardImage copyData(NSData* data)
{
    ClipboardImage result;
    // NSData 长度包含整个表示，超过上限时直接丢弃，避免再申请同样大小的向量。
    if ( data.length == 0 || data.length > CLIPBOARD_IMAGE_LIMIT )
        return result;
    // 系统对象可能随当前 autorelease pool 销毁，后台只接收独立的值对象。
    const auto* begin = static_cast<const unsigned char*>(data.bytes);
    result.m_bytes.assign(begin, begin + data.length);
    return result;
}

/// @brief 把系统文件引用转换为候选图片路径，后台负责实际访问和验证内容。
/// @param url 已从剪贴板的原生文件类型获取的引用。
/// @return 支持的本地图片路径，普通 URL 或其他文件类型返回空 optional。
std::optional<ClipboardImage> readFileUrl(NSURL* url)
{
    if ( !url.isFileURL ) return std::nullopt;
    // file URL 也允许主机字段。只接受本地引用，避免把远程地址映射到本机路径。
    const auto host = url.host;
    if ( host.length != 0 &&
         ![host.lowercaseString isEqualToString:@"localhost"] )
        return std::nullopt;

    // 只通过名称辨认允许派发的本地图像类型，内容读取和校验仍需在后台完成。
    // Finder 保留多种文件类型的
    // URL，只有公共附件入口支持的扩展名才能占用粘贴事件。
    // 用扩展名的小写副本识别格式，文件路径继续保留文件系统给出的拼写。
    const auto extension = url.pathExtension.lowercaseString;
    if ( ![extension isEqualToString:@"gif"] &&
         ![extension isEqualToString:@"png"] &&
         ![extension isEqualToString:@"jpeg"] &&
         ![extension isEqualToString:@"jpg"] &&
         ![extension isEqualToString:@"bmp"] ) {
        return std::nullopt;
    }
    // 取系统文件路径的原始字节，避免把 URL 的百分号编码交给文件系统。
    // 必须传递绝对路径，不能让后台针对当前工作目录补全来源不明的地址。
    const auto* path = url.fileSystemRepresentation;
    if ( !path || *path != '/' ) return ClipboardImage{};
    ClipboardImage result;
    result.m_file = std::filesystem::path(path);
    return result;
}

/// @brief 有界的 ImageIO 写入目标，由转换线程独占。
/// @details CGDataConsumer 同步传入编码数据片段，状态由调用方在栈上持有。
/// 即使系统没有立刻传播一个短写，也能根据状态丢弃所有已写入片段。
struct PngOutput {
    /// @brief 保存消费者已接受的 PNG 数据。
    std::vector<unsigned char> m_bytes;
    /// @brief 保留超过上限的状态，防止错误返回部分 PNG。
    bool m_exceeded = false;
};

/// @brief 拒绝使输出超过上限的写入，避免先编码出任意大小的 PNG。
/// @param info 由 ImageIO 原样传回的 PngOutput 地址。
/// @param data 编码器提供的临时数据，返回后不再有效。
/// @param count 本次请求写入的字节数。
/// @return 已复制的字节数。超限返回零，且后续写入继续拒绝。
std::size_t appendPngData(void* info, const void* data, const std::size_t count)
{
    auto& output = *static_cast<PngOutput*>(info);
    // 零长写入可能没有数据指针，必须在建立迭代器范围之前返回。
    if ( output.m_exceeded || count == 0 ) return 0;
    // 先用剩余容量判断，避免 size + count 发生整数回绕。
    if ( count > CLIPBOARD_IMAGE_LIMIT - output.m_bytes.size() ) {
        output.m_exceeded = true;
        return 0;
    }
    const auto* begin = static_cast<const unsigned char*>(data);
    output.m_bytes.insert(output.m_bytes.end(), begin, begin + count);
    return count;
}

/// @brief 把 TIFF 或 HEIF 等系统剪贴板表示转成附件可接受的 PNG。
/// @param bytes 独立拥有的源数据，不再依赖系统剪贴板或主线程的对象。
/// @return 在剪贴板字节上限内的完整 PNG，转换失败时返回空向量。
/// @warning 只在工作线程调用，ImageIO 读属性之后才允许有界的像素解码。
std::vector<unsigned char> convertAppleClipboardImageToPng(
    std::vector<unsigned char> bytes)
{
    if ( bytes.empty() || bytes.size() > CLIPBOARD_IMAGE_LIMIT ) return {};
    @autoreleasepool {
        // NSData 的外部缓冲区在 ImageIO 源销毁后才归还给向量。
        // 由调用线程持有独立 autorelease pool，避免跨任务保留系统解码对象。
        NSData* data = [NSData dataWithBytesNoCopy:bytes.data()
                                            length:bytes.size()
                                      freeWhenDone:NO];
        if ( !data ) return {};
        // 一次转换只消费一个图像，关闭源缓存以避免转换期间额外保留解码位图。
        // 对象的编码数据仍由原输入向量持有，不需要再构造一份独立的 NSData
        // 内容。
        NSDictionary* sourceOptions =
            @{(__bridge NSString*)kCGImageSourceShouldCache: @NO};
        const CoreObject<CGImageSourceRef> source(
            CGImageSourceCreateWithData(
                (__bridge CFDataRef)data,
                (__bridge CFDictionaryRef)sourceOptions),
            &CFRelease);
        if ( !source ) return {};

        // 读取第一帧的宽高元数据。动画 GIF 在前面的原样复制路径处理。
        // 图片容器损坏或缺少尺寸时会得到零，不能继续尝试申请像素缓冲区。
        // 只有属性字典由 ARC 接管，原始源对象须持续到像素图像已输出。
        NSDictionary* metadata =
            (__bridge_transfer NSDictionary*)CGImageSourceCopyPropertiesAtIndex(
                source.get(), 0, nullptr);
        const auto width =
            [metadata[(__bridge NSString*)kCGImagePropertyPixelWidth]
                doubleValue];
        const auto height =
            [metadata[(__bridge NSString*)kCGImagePropertyPixelHeight]
                doubleValue];
        if ( !dimensionsAllowed(width, height) ) return {};

        // 以原图长边作为输出上限，让 ImageIO
        // 应用系统记录的方向，同时保留分辨率。
        // 总是由原图创建，防止有内嵌缩略图时得到尺寸更小的低质量附件。
        // 在这里应用旋转和翻转，也能让后续显示模块不依赖源容器的方向标记。
        NSDictionary* options = @{
            (__bridge NSString*)
            kCGImageSourceCreateThumbnailFromImageAlways: @YES,
            (__bridge NSString*)
            kCGImageSourceCreateThumbnailWithTransform: @YES,
            (__bridge NSString*)
            kCGImageSourceThumbnailMaxPixelSize: @(std::max(width, height))
        };
        const CoreObject<CGImageRef> image(
            CGImageSourceCreateThumbnailAtIndex(
                source.get(), 0, (__bridge CFDictionaryRef)options),
            &CFRelease);
        if ( !image ) return {};

        // 消费者借用栈上的输出状态，目标与消费者须先于状态销毁。
        // 目标只添加一个图像。逐段限制 PNG 输出，保留像素透明度。
        PngOutput                     output;
        const CGDataConsumerCallbacks callbacks{ appendPngData, nullptr };
        // 回调没有释放函数，因为它借用 output，销毁顺序由 C++ 栈范围保证。
        const CoreObject<CGDataConsumerRef> consumer(
            CGDataConsumerCreate(&output, &callbacks), &CFRelease);
        if ( !consumer ) return {};
        const CoreObject<CGImageDestinationRef> destination(
            CGImageDestinationCreateWithDataConsumer(
                consumer.get(), (__bridge CFStringRef)PNG_TYPE, 1, nullptr),
            &CFRelease);
        if ( !destination ) return {};
        // 只写像素，不复制可能含位置等附加信息的源容器元数据。
        CGImageDestinationAddImage(destination.get(), image.get(), nullptr);
        // 写入回调可以先触达预算，显式再检查状态以避免返回截断数据。
        // Finalize 成功表示结束数据也已写出，可以交给只接受完整图像的附件入口。
        if ( !CGImageDestinationFinalize(destination.get()) ||
             output.m_exceeded )
            return {};
        return std::move(output.m_bytes);
    }
}

#if TARGET_OS_OSX
/// @brief 读取 Finder 等应用写入的单个原生文件引用。
/// @details 先检查条目总数，避免多个选择项碰巧只读出了一个支持的类型。
/// 只接受 Finder 的文件 URL
/// 表示，网页链接和延迟导出的文件承诺都由其原用途处理。
std::optional<ClipboardImage> readCopiedFile(NSPasteboard* pasteboard)
{
    const auto items = pasteboard.pasteboardItems;
    if ( items.count != 1 ||
         ![items.firstObject.types containsObject:FILE_URL_TYPE] )
        return std::nullopt;
    // 已确认存在原生文件类型，限制 NSURL 读出文件引用，不读取普通文本。
    const auto urls = [pasteboard
        readObjectsForClasses:@[[NSURL class]]
                      options:@{
                          NSPasteboardURLReadingFileURLsOnlyKey: @YES
                      }];
    // 声明了类型仍可能在读取前被另一应用替换，需以实际返回值为准。
    if ( urls.count != 1 ) return std::nullopt;
    return readFileUrl((NSURL*)urls.firstObject);
}
#else
/// @brief 读取 UIKit 剪贴板中明确声明的单个本地文件引用。
/// @details UIKit 的通用 URL 接口可匹配网页链接，必须先检查文件专用类型。
/// 系统可返回对象或数据，两类表示都只能通过相同的文件 URL 约束。
std::optional<ClipboardImage> readCopiedFile(UIPasteboard* pasteboard)
{
    if ( pasteboard.numberOfItems != 1 ||
         ![pasteboard.pasteboardTypes containsObject:FILE_URL_TYPE] ) {
        return std::nullopt;
    }
    // 读取由原生剪贴板声明的文件类型后，按其实际表示选择 URL 构造方式。
    id value = [pasteboard valueForPasteboardType:FILE_URL_TYPE];
    if ( [value isKindOfClass:[NSURL class]] ) return readFileUrl(value);
    if ( [value isKindOfClass:[NSString class]] )
        return readFileUrl([NSURL URLWithString:value]);
    // 写入方也可以把同一文件 URL 序列化成 UTF-8 原始数据。
    // 解码失败表示该文件类型不可用，不能改为尝试文本剪贴板的数据。
    if ( [value isKindOfClass:[NSData class]] ) {
        auto* address = [[NSString alloc] initWithData:value
                                              encoding:NSUTF8StringEncoding];
        if ( address ) return readFileUrl([NSURL URLWithString:address]);
    }
    return std::nullopt;
}

/// @brief 兼容仅提供 UIImage 的写入方，编码前检查其真实像素尺寸。
/// @return UIKit 声明图片但是无法获取或规模超限时返回空快照。
/// @warning UIKit 图像仅在显式粘贴时获取，其他表示优先以原始字节交给后台编码。
std::optional<ClipboardImage> readUIKitImage(UIPasteboard* pasteboard)
{
    // hasImages 只检查元数据，避免文本粘贴也去获取并解码 UIKit 图片。
    if ( !pasteboard.hasImages ) return std::nullopt;
    UIImage* image = pasteboard.image;
    // UIKit 报告的是逻辑点而非像素。Retina 资源需同时考虑 scale。
    if ( !image || !dimensionsAllowed(image.size.width * image.scale,
                                      image.size.height * image.scale) ) {
        return ClipboardImage{};
    }
    // 这一路径只在系统提供 UIImage 而没有上述可交接的原始编码时进入。
    // UIImage 不离开 UIKit 调用范围，和工作线程之间仍只交付 PNG 字节。
    return copyData(UIImagePNGRepresentation(image));
}
#endif
}  // namespace

/// @brief 读出 Apple 系统剪贴板的已知图片表示。
/// @return 仅在发现图片时交付快照，已声明图片读取失败时交付空快照。
/// @details 优先使用可直接交付的编码。文件引用会返回给后台按实际内容读取，
/// 平台替代编码则带上转换入口，由统一的附件创建流程处理。
/// @warning 只在主线程处理显式粘贴事件时进入，读取可能触发系统粘贴权限界面。
std::optional<ClipboardImage> readPlatformClipboardImage()
{
    @autoreleasepool {
#if TARGET_OS_OSX
        // AppKit 提供全部条目的类型并集，数据读取方法返回首个匹配项。
        // 先看声明再读取，避免触发发送方为应用不需要的类型准备数据。
        auto*      pasteboard = [NSPasteboard generalPasteboard];
        const auto types      = pasteboard.types;
        const auto readData   = [pasteboard](NSString* type) {
            return [pasteboard dataForType:type];
        };
#else
        // UIKit 的快捷读取入口针对首个条目，保持和原生文本粘贴的选择范围一致。
        // 检查剪贴板类型本身不取数据，只在确定读取目标时调用数据访问方法。
        auto*      pasteboard = [UIPasteboard generalPasteboard];
        const auto types      = pasteboard.pasteboardTypes;
        const auto readData   = [pasteboard](NSString* type) {
            return [pasteboard dataForPasteboardType:type];
        };
#endif

        // 只有原始 GIF 比文件优先。文件可以是动画，不能被 PNG/JPEG 预览替代。
        if ( [types containsObject:GIF_TYPE] )
            return copyData(readData(GIF_TYPE));
        if ( auto file = readCopiedFile(pasteboard) ) return file;
        // PNG 优先于 JPEG，以保留原始透明度及无损截图。
        for ( NSString* type in @[PNG_TYPE, @"public.jpeg"] ) {
            if ( [types containsObject:type] ) return copyData(readData(type));
        }
        // 截图和照片可只提供平台专用编码。留待工作线程转码，不在粘贴事件中展开像素。
        // 同一快照保留转换函数与原始数据，剪贴板随后改变也不影响任务。
        for ( NSString* type in @[
                  @"public.tiff",
                  @"public.heic",
                  @"public.heif",
                  @"com.microsoft.bmp"
              ] ) {
            if ( ![types containsObject:type] ) continue;
            auto image = copyData(readData(type));
            // 转换函数无状态，快照跨线程只传函数地址和有界的图像字节。
            image.m_convert = convertAppleClipboardImageToPng;
            return image;
        }
#if TARGET_OS_OSX
        // 类型清单中只有非图像表示时，交回外层继续原生的文字粘贴。
        return std::nullopt;
#else
        return readUIKitImage(pasteboard);
#endif
    }
}
}  // namespace MMM::UI
