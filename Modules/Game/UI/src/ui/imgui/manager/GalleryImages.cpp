#include "GalleryImages.h"

#include "network/GalleryClient.h"
#include "ui/imgui/ClipboardImage.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <stb_image.h>
#include <stb_image_write.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace MMM::UI
{
using Json = nlohmann::json;
using Network::GallerySession;
namespace Fs = std::filesystem;

/// @brief 点阵尺寸预算，对 4K 以上或异常大图先拒绝再解码。
/// @details 即使压缩内容很小，输入最大的临时 RGBA 缓冲也保持在 64 MiB。
constexpr int GALLERY_IMAGE_MAX_PIXELS = 4096 * 4096;

/// @brief 保留截图可读性的压缩前最长边，限制 PNG 最坏体积。
/// 编码后仍根据实际文件字节数决定能否上传。
/// 共用解码函数允许调用方收紧，不允许超出这一上限。
constexpr int COMMENT_IMAGE_UPLOAD_SIDE = 1280;

/// @brief 在收到分页快照时验证公开图片键，通知和评论使用相同的准入条件。
/// @details 消息接口的正文与引用都可能只有图片，不能先判断正文是否为空。
/// @param entry 单条通知或讨论楼层，字段值仅在解析期间借用。
/// @param field 固定的协议字段名，不能作为文件路径或下载地址。
/// @return 独立保存经过选择的资产键，供界面按可见性申请纹理。
std::vector<std::string> readCommentImageIds(const Json& entry,
                                             const char* field)
{
    std::vector<std::string> result;
    const auto               images = entry.find(field);
    // 旧服务只返回文本，折叠回复也可能仅有计数，均不需要创建占位图。
    if ( images == entry.end() || !images->is_array() ) return result;
    for ( const auto& image : *images ) {
        // 只接受图片专用键，不借用封面、音频或其他类型资产的缓存入口。
        const auto key  = image.find("id");
        const auto kind = image.find("kind");
        if ( key == image.end() || kind == image.end() ||
             *kind != "comment_image" )
            continue;
        const auto* id = key->get_ptr<const std::string*>();
        // 服务端发放 i 前缀加十六字节的小写十六进制编号。
        // 先约束长度，再读取首字符，不尝试修补缺损或异形 ID。
        if ( id && id->size() == 33U && id->front() == 'i' &&
             id->find_first_not_of("0123456789abcdef", 1U) ==
                 std::string::npos )
            result.push_back(*id);
        // 单条最多四张，按消息中的次序绘制，不按异步解码完成次序排列。
        if ( result.size() == MAX_COMMENT_IMAGES ) break;
    }
    return result;
}

/// @brief 以压缩体积及像素总量双重限制解码展览缩略图。
/// @param source 完整编码字节，返回结果不借用源缓冲。
/// @param maxDimension 允许的最长边，头像使用比封面更小的限制。
/// @param outputSide 缩图最长边，调用方根据实际显示场景选择。
/// @return 缩小后的 RGBA 缓冲；输入无效时返回空结果。
/// @warning 仅在文件线程调用。解码器可能在缩图前分配原尺寸像素。
CoverPixels decodeGalleryImage(std::span<const unsigned char> source,
                               int maxDimension, int outputSide)
{
    if ( source.empty() || source.size() > COVER_FILE_LIMIT ) return {};
    const auto size  = static_cast<int>(source.size());
    int        width = 0, height = 0, channels = 0;
    // 对解码前、后重复使用同一尺寸约束，以正确验证实际像素缓冲。
    const auto dimensionsFit = [&] {
        return width > 0 && height > 0 && width <= maxDimension &&
               height <= maxDimension &&
               width <= GALLERY_IMAGE_MAX_PIXELS / height;
    };
    // 不信任扩展名或头部声明。先检查每条边与总像素数，才能交给解码器分配。
    // JPEG 与 PNG 的通道数均归一化为 RGBA，最终行宽始终为四倍像素数。
    // 在有限正高度下用除法比较，输入尺寸即使异常也不会造成乘法溢出。
    if ( !stbi_info_from_memory(
             source.data(), size, &width, &height, &channels) ||
         !dimensionsFit() )
        return {};
    const std::unique_ptr<unsigned char, decltype(&stbi_image_free)> decoded(
        stbi_load_from_memory(
            source.data(), size, &width, &height, &channels, 4),
        stbi_image_free);
    if ( !decoded || !dimensionsFit() ) return {};
    // 不放大低分辨率封面。按最长边计算同比列缩图，而不是拉伸到固定方形。
    // 最小保留一个像素，极瘦图片不因向下取整变成空纹理。
    const int   side  = std::clamp(outputSide, 1, COMMENT_IMAGE_UPLOAD_SIDE);
    const int   scale = std::max(side, std::max(width, height));
    CoverPixels result;
    result.m_width  = std::max(1, side * width / scale);
    result.m_height = std::max(1, side * height / scale);
    result.m_pixels.resize(static_cast<std::size_t>(result.m_width) *
                           result.m_height * 4);
    // 只保存显示尺寸的 RGBA 数据；后续窗口关闭无需销毁完整分辨率缓冲。
    for ( int row = 0; row < result.m_height; ++row ) {
        // 每个输出像素映射到源缓冲内的最近像素，保留原来的 RGBA 顺序。
        // 先计算纵向索引，使极宽或极窄的整数比例也不会越过最后一行。
        const int sourceRow = row * height / result.m_height;
        for ( int col = 0; col < result.m_width; ++col ) {
            const int sourceCol = col * width / result.m_width;
            std::copy_n(
                decoded.get() + (sourceRow * width + sourceCol) * 4,
                4,
                result.m_pixels.data() + (row * result.m_width + col) * 4);
        }
    }
    return result;
}

/// @brief 读取一份已授权的有界图片文件，不在界面线程调用。
/// @param path 本地源文件或从缓存校验并复制出的临时文件。
/// @param limit 此用途允许的压缩文件大小。
/// @return 完整文件字节，读取失败或大小越界时为空。
std::vector<unsigned char> readGalleryImageFile(const Fs::path& path,
                                                std::uintmax_t  limit)
{
    std::error_code error;
    // 排除目录及特殊文件，即使文件选择器返回了已经被替换的路径。
    if ( !Fs::is_regular_file(path, error) || error ) return {};
    const auto size = Fs::file_size(path, error);
    if ( error || size == 0 || size > limit ) return {};
    // 压缩文件先验尺寸有界，读取失败时避免把部分字节交给解码器。
    // 只有满足上限才转换为 size_t，文件系统大文件不会截断成较小的缓冲。
    std::vector<unsigned char> buffer(static_cast<std::size_t>(size));
    std::ifstream              stream(path, std::ios::binary);
    // 源文件可能在授权后被修改。遇到短读直接失败，发送草稿仍可重选文件。
    if ( !stream.read(reinterpret_cast<char*>(buffer.data()),
                      static_cast<std::streamsize>(size)) )
        return {};
    return buffer;
}

/// @brief 去除 GIF 里的源文件注释、文本和应用元数据，保留画布与动画帧。
/// @param bytes 具有 GIF 签名且已检查压缩大小的数据，块结构仍须逐一验证。
/// @return 可上传的同格式字节。结构与上游判定不一致则返回空。
/// @details 图像块和图形控制扩展携带颜色、透明度和帧延时，原样保留。
/// 播放端统一循环，因此无需保留可能包含源软件身份的专用循环扩展。
/// 图形控制扩展的位置保持不变，清屏和叠帧必须作用于原来对应的那帧。
/// 原文件用连续块编码。只在获取下一块类型前推进上一个块的完整长度，
/// 不会把压缩帧中出现的标记字节误认成文件注释。
static std::vector<unsigned char> stripGifMetadata(
    std::span<const unsigned char> bytes)
{
    if ( bytes.size() < 13U ) return {};
    // 头部后可紧跟全局调色板。局部调色板则随图像块一起复制。
    const auto paletteSize = [](unsigned char packed) -> std::size_t {
        // GIF 以 2 的幂描述调色板项数，每个项始终包含三个颜色分量。
        return (packed & 0x80U) ? 3U * (2U << (packed & 7U)) : 0U;
    };
    std::size_t offset = 13U + paletteSize(bytes[10]);
    if ( offset >= bytes.size() ) return {};
    std::vector<unsigned char> output(bytes.begin(), bytes.begin() + offset);
    while ( offset < bytes.size() ) {
        const std::size_t start  = offset;
        const auto        marker = bytes[offset++];
        // 终止符后可能有应用自定义附加数据，不能带入公开资产。
        if ( marker == 0x3BU ) {
            output.push_back(marker);
            return output;
        }
        bool preserve = true;
        if ( marker == 0x21U ) {
            // 扩展标签后紧跟一组子块。图形控制扩展保留，内容不必重新编码。
            if ( offset == bytes.size() ) return {};
            preserve = bytes[offset++] == 0xF9U;
        } else if ( marker == 0x2CU ) {
            if ( bytes.size() - offset < 9U ) return {};
            // 跳过九字节描述符、可选调色板和一个 LZW 最小码长。
            offset += 10U + paletteSize(bytes[offset + 8U]);
        } else {
            return {};
        }
        // 不解码 LZW 或扩展子块；计算边界时要求完整读到长度为零的终止块。
        for ( ;; ) {
            if ( offset >= bytes.size() ) return {};
            const auto count = bytes[offset++];
            if ( count == 0 ) break;
            if ( count > bytes.size() - offset ) return {};
            offset += count;
        }
        // 未公开的块从未进入输出缓冲，也不会遗留成空但仍可被工具识别的标签。
        if ( preserve )
            output.insert(
                output.end(), bytes.begin() + start, bytes.begin() + offset);
    }
    return {};
}

/// @brief 将静态图重写成有界 PNG，移除 EXIF、文本及其他源图元数据。
/// @param image 已确认压缩体积符合限制的剪贴板数据。
/// @return 可预览及上传的完整编码，任何检查失败时返回空。
/// @warning 仅由后台预检调用，包含像素解码和缩放。
static std::vector<unsigned char> encodeStaticCommentImage(
    std::span<const unsigned char> image)
{
    constexpr std::array<unsigned char, 8> PNG_SIGNATURE{ 137, 80, 78, 71,
                                                          13,  10, 26, 10 };
    // 平台转换只承诺输出候选编码。仍需按签名确认格式，以免其他动画丢失帧。
    const bool png =
        image.size() >= PNG_SIGNATURE.size() &&
        std::ranges::equal(image.first(PNG_SIGNATURE.size()), PNG_SIGNATURE);
    const bool jpeg = image.size() >= 3 && image[0] == 0xff &&
                      image[1] == 0xd8 && image[2] == 0xff;
    if ( !png && !jpeg ) return {};
    // 限制重编码的最大尺寸，RGBA 最坏情况下也接近而不会无界突破上传预算。
    // 限制 PNG 编码时的工作内存，原尺寸没有作为临时文件持久化。
    const auto pixels =
        decodeGalleryImage(image, 8192, COMMENT_IMAGE_UPLOAD_SIDE);
    if ( pixels.m_pixels.empty() ) return {};
    // 透明像素和可见像素使用相同的四通道步长。交给编码器的是缩图缓冲，
    // 其行宽既不依赖源 JPEG 通道数，也不继承从系统位图得到的行填充。
    /// @brief 记录不可提交的部分编码，回调无返回值时也能报告失败。
    struct PngOutput {
        std::vector<unsigned char> m_bytes;  ///< 已验证长度的 PNG 字节。
        bool m_failed = false;               ///< 任意回调越界后保持失败状态。
    } output;
    const auto write = [](void* context, void* data, int bytes) {
        // 回调数据由编码器借出，编码结束即失效，因此只在这里追加到独占缓冲。
        auto& target = *static_cast<PngOutput*>(context);
        if ( target.m_failed || bytes == 0 ) return;
        // 先比较剩余预算再追加，成功返回的编码器也可能触发过越界回调。
        if ( bytes < 0 ||
             static_cast<std::size_t>(bytes) >
                 COMMENT_IMAGE_FILE_LIMIT - target.m_bytes.size() ) {
            target.m_failed = true;
            return;
        }
        const auto* first = static_cast<const unsigned char*>(data);
        target.m_bytes.insert(target.m_bytes.end(), first, first + bytes);
    };
    // 回调因大小中止追加时编码器不一定报告失败，返回前同时检查两种状态。
    // 编码器的内部工作空间由前面的缩放上限控制，回调上限保护输出缓冲。
    const bool encoded = stbi_write_png_to_func(write,
                                                &output,
                                                pixels.m_width,
                                                pixels.m_height,
                                                4,
                                                pixels.m_pixels.data(),
                                                pixels.m_width * 4) != 0;
    return encoded && !output.m_failed ? std::move(output.m_bytes)
                                       : std::vector<unsigned char>{};
}

/// @brief 在接收粘贴时完成预检，发送与本地预览共用版本。
/// @details 静态图缩放后净化为 PNG。GIF 保留压缩帧和帧时长，由播放端统一循环。
/// 附件摘要只从可发布的编码产生，格式相同的源图也可共享同一个预览缓存条目。
/// @warning 调用者必须在后台读取系统快照并完成本函数。
CommentImageDraftPtr prepareCommentImage(std::span<const unsigned char> source)
{
    // 原始大小先于签名与解码检查，不能用缩图后的大小替代输入预算。
    if ( source.empty() || source.size() > COMMENT_IMAGE_FILE_LIMIT ) return {};
    const bool gif =
        source.size() >= 6U && (std::memcmp(source.data(), "GIF87a", 6U) == 0 ||
                                std::memcmp(source.data(), "GIF89a", 6U) == 0);
    auto bytes =
        gif ? stripGifMetadata(source) : encodeStaticCommentImage(source);
    if ( bytes.empty() ) return {};
    // 清理后按接收方的动画预算重新验证，避免发布无法展示的多帧附件。
    // 验证得到的像素只在本线程短暂存活，草稿只保存净化后的压缩字节。
    if ( gif && decodeInlineMedia(bytes).pixels.empty() ) return {};
    // 只在完整预检后交给界面。预览和发送共享最终附件，避免发布另一份像素内容。
    return std::make_shared<const CommentImageDraft>(
        CommentImageDraft{ clipboardPreviewKey(bytes), std::move(bytes) });
}

/// @brief 上传该评论的预检附件，返回服务端已确认的资产数组或第一项错误。
/// @param session 与评论发送相同的一次登录快照。
/// @param drafts 由编辑器在提交时冻结的附件列表。
/// @param temporaryRoot 调用方独占并负责清理的暂存目录。
/// @details 所有图片在任何上传前完成预检。失败时已暂存的对象由服务端定期回收，
/// 正文和已粘贴的附件仍保留给用户重试。
/// 暂存文件只适配上传接口，既有讨论正文或批注的修订号不由这个函数持有。
/// 调用方在资产全部确认后提交引用，刷新并重试修订号不需要重复传输图片。
/// 附件已按接收预算净化，无需重复解码，也不必再次读取系统剪贴板。
/// @warning 仅后台运行，主线程不可等待。
Json uploadCommentImages(const GallerySession&                 session,
                         std::span<const CommentImageDraftPtr> drafts,
                         const Fs::path&                       temporaryRoot)
{
    // 后台调用边界独立检查数量，避免后续新增入口绕过草稿附件限制。
    if ( drafts.size() > MAX_COMMENT_IMAGES )
        return { { "error", "invalid_images" } };
    // 没有独占目录时不改用工作目录，也不发送部分草稿。
    if ( temporaryRoot.empty() ) return { { "error", "io_error" } };
    std::vector<Fs::path> prepared;
    prepared.reserve(drafts.size());
    for ( const auto& draft : drafts ) {
        // 同一稿件的附件顺序就是评论展示顺序，私有源文件名与资产无关。
        auto staged =
            temporaryRoot / fmt::format("image-{}", prepared.size() + 1);
        if ( !draft || draft->m_bytes.empty() ||
             draft->m_bytes.size() > COMMENT_IMAGE_FILE_LIMIT )
            return { { "error", "invalid_image" } };
        // 来自同一草稿的附件使用不同序号。路径无需借用系统剪贴板的原始文件名，
        // 并且后台不会将附件重新编码为其他内容摘要或破坏原有动图帧。
        std::ofstream stream(staged, std::ios::binary);
        stream.write(reinterpret_cast<const char*>(draft->m_bytes.data()),
                     static_cast<std::streamsize>(draft->m_bytes.size()));
        // 待全部附件落盘后才开始传输，关闭失败也不会上传部分文件。
        stream.close();
        if ( !stream ) return { { "error", "io_error" } };
        prepared.push_back(std::move(staged));
    }
    // 从这里开始失败可能留有尚未引用的服务器资产。调用方仅消费完整的结果数组，
    // 因此部分上传不会改变可见评论，重试仍由同一份已预检的本地附件生成。
    Json result = Json::array();
    // 顺序上传有界文件，不持有解码像素，也不让并发请求争用同一个暂存目录。
    for ( const auto& path : prepared ) {
        auto response =
            Network::uploadGalleryAsset(session, path, "comment_image");
        // 只有注册成功的响应携带可引用对象。原始传输错误留给对应输入区提示。
        const auto asset = response.find("asset");
        // 拒绝使用未完成分片的对象；使其和评论发表具备同一可见性边界。
        if ( asset == response.end() || !asset->is_object() )
            return response.contains("error")
                       ? std::move(response)
                       : Json{ { "error", "invalid_response" } };
        // 即使传输层只返回合成的临时文件名，评论协议也无需保存这一字段。
        // 下载端以内容摘要和资产编号读取，原文件名不参与去重。
        asset->erase("name");
        result.push_back(std::move(*asset));
    }
    return result;
}

}  // namespace MMM::UI
