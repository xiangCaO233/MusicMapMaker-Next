#include "ui/imgui/markdown/AnnotationImageCache.h"

#include "config/skin/translation/Translation.h"
#include "graphic/imguivk/VKTexture.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include "runtime/AppThreadPool.h"
#include "ui/UIManager.h"
#include "ui/imgui/ClipboardImage.h"
#include "ui/imgui/MessageInputFrame.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"
#include "ui/utils/AnnotationTextInput.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/workspace/MobileInputEditor.h"

#include <ice/thread/ThreadPool.hpp>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <imgui.h>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

/// @file AnnotationImageCache.cpp
/// @brief 谱面内嵌图片的字符串协议、附件草稿和纹理生命周期。
/// @details 批注继续写入原生谱面与协作操作既有的内容字段，普通文本无需迁移。
/// 附件标记使用 SHA-256 标识，可由画布、表格或跨谱面的相同附件共享。
/// 正文与 Base64 之间有明确边界，渲染器不会把压缩数据当作 Markdown。
/// 仅用户显式粘贴的图像可作为附件，正文不能通过图片地址访问文件或网址。
/// 展览资产使用服务端投影的地址及会话缓存，不经过本机编码与解码。
///
/// 线程职责：
/// - UI 线程登记附件标识、维护草稿，并以零等待查询后台工作。
/// - 文件线程负责压缩数据的读取、完整性校验、缩放与摘要计算。
/// - 纹理阶段取得 CPU 图集，上传后才发布给 Markdown 绘制。
/// - 同一份不可变压缩数据在画布和表格重复可见时只启动一次后台解码。
/// - 纹理驱逐必须等设备完成之前的绘制，不能从 Markdown 排版中执行。
///
/// 原始输入与显存占用分开限制，压缩小文件仍可能展开为很大的动画。
/// 坏图有失败占位，避免视口停留在原位置时反复解码相同内容。
/// 正文只需展示有界动画图集，保存与协作保留原始压缩格式。
namespace MMM::UI
{
namespace
{
/// @brief 同时间限制解码任务、压缩输入和 GPU 图集占用。
/// 等待中的压缩数据和已上传内容分别计数，避免排队突破显存预算的含义。
/// 失败缓存也占条目预算，滚动期间看到损坏的旧批注不能累积无限状态。
/// 每张图片仅用一页纹理，动画帧共享同一个描述符。
constexpr std::size_t      MAX_IMAGES      = 32U;
constexpr std::size_t      MAX_PENDING     = 4U;
constexpr std::size_t      MAX_ATLAS_BYTES = 96U * 1024U * 1024U;
constexpr std::size_t      DIGEST_BYTES    = 64U;
constexpr std::string_view IMAGE_MARKER    = "\n\n![Image](";

/// @brief 内嵌文件、编码中间结果和像素都按无符号字节处理。
using ImageBytes = std::vector<unsigned char>;

}  // namespace

/// @brief 获取内容摘要，避免在会话切换或重载后将附件误用作另一张图片。
/// @param bytes 文件原始字节，身份与路径名、扩展名和解码色彩空间无关。
/// @return 64 位小写十六进制字符，摘要失败返回空。
std::string clipboardPreviewKey(std::span<const unsigned char> bytes)
{
    std::array<unsigned char, 32> digest{};
    if ( mbedtls_sha256(bytes.data(), bytes.size(), digest.data(), 0) != 0 )
        return {};
    // 使用 ASCII 固定字符表，不让操作系统语言影响内容寻址。
    // Base64 位于摘要计算之后，相同字节不因编码布局不同而得到新键。
    constexpr std::string_view HEX = "0123456789abcdef";
    std::string                text(DIGEST_BYTES, '0');
    for ( std::size_t i = 0; i < digest.size(); ++i ) {
        text[2 * i]     = HEX[digest[i] >> 4U];
        text[2 * i + 1] = HEX[digest[i] & 0x0FU];
    }
    return text;
}

namespace
{
/// @brief 返回已通过有界结构检查的附件信息，各视图均借用源字符串。
struct ImagePacket {
    std::string_view key;      ///< 仅用于去重和绘制，不作为数据可信依据。
    std::string_view payload;  ///< 仅由后台任务解码的标准 Base64。
    std::string_view text;     ///< 可再次编辑的普通 Markdown。
};

/// @brief 保持正文可独立加载，仅识别当前版本且与尾部摘要匹配的标记。
/// @warning 每帧解析有限正文和固定长度摘要，不扫描 Base64。
/// @param serialized 可来自本机编辑或联机用户的完整批注字段。
/// @return 无合法附件时 key 为空，text 仍提供正文。
/// @details 图片标记和尾部摘要需要完全一致；后台还要重新以实际字节计算摘要。
/// 该层只借用字符串，首次把解码加入队列时才复制有限压缩字节。
ImagePacket splitPacket(std::string_view serialized)
{
    const auto markdown = beatmapAnnotationMarkdown(serialized);
    if ( markdown.size() == serialized.size() ||
         !validBeatmapAnnotationContent(serialized) )
        return { {}, {}, markdown };
    const auto tail = serialized.substr(markdown.size() +
                                        BEATMAP_ANNOTATION_IMAGE_TAIL.size());
    // 固定协议头尺寸已经验证，按字节视图读取摘要，不遍历随后的大负载。
    // 旧文件没有附件或遇到新版本时，仍能按原路径阅读普通 Markdown。
    const auto key = tail.substr(0, DIGEST_BYTES);
    // 仅允许最后一行自动生成的地址绑定附件；其他 Markdown 保持普通文本。
    // 借用当前原字符串范围，不在等待 UI 画布期间复制附件数据。
    const auto markerPos = markdown.rfind(IMAGE_MARKER);
    if ( markerPos == std::string_view::npos ) return { {}, {}, markdown };
    // 图片标记必须位于正文最后且引用尾部的同一个摘要。
    const auto ref = markdown.substr(markerPos + IMAGE_MARKER.size());
    if ( !ref.starts_with(BEATMAP_ANNOTATION_IMAGE_SCHEME) ||
         !ref.ends_with(')') ||
         ref.substr(BEATMAP_ANNOTATION_IMAGE_SCHEME.size(),
                    ref.size() - BEATMAP_ANNOTATION_IMAGE_SCHEME.size() - 1U) !=
             key )
        return { {}, {}, markdown };
    return { key,
             tail.substr(DIGEST_BYTES + 1U, tail.size() - DIGEST_BYTES - 4U),
             markdown.substr(0, markerPos) };
}

/// @brief 验证剪贴板快照并封装为已有批注的持久格式。
/// @warning 附件读取、摘要和动画解码均在后台执行，不持有编辑器状态。
/// @param image 拥有独立数据的快照，可能是已授权、尚未读取的文件。
/// @return 成功返回摘要和编码负载，失败不生成可提交的半包。
std::string readImagePacket(ClipboardImage image)
{
    const auto bytes =
        std::move(image).read(MAX_BEATMAP_ANNOTATION_IMAGE_BYTES);
    // 统一解码验证实际签名和帧预算；拒绝损坏 GIF 而非把它悄悄保存成静态图。
    if ( decodeInlineMedia(bytes).pixels.empty() ) return {};
    auto digest = clipboardPreviewKey(bytes);
    if ( digest.empty() ) return {};
    // 编码器需要一个 NUL 位置，写入谱面时不包含该额外字节。
    // 实际附件不携带文件名或本机路径，重新打开谱面能够独立恢复。
    ImageBytes  encoded((bytes.size() + 2U) / 3U * 4U + 1U);
    std::size_t used{};
    if ( mbedtls_base64_encode(encoded.data(),
                               encoded.size(),
                               &used,
                               bytes.data(),
                               bytes.size()) != 0 )
        return {};
    // 分隔符紧跟定长摘要，使草稿每帧可常数时间取得缓存键。
    digest.push_back(':');
    digest.append(reinterpret_cast<const char*>(encoded.data()), used);
    return digest;
}

/// @brief 将内嵌包解码为单页图集，摘要不匹配时保留批注替代文字。
/// @warning 后台任务。大小验证必须先于解码分配。
/// @param encoded 不带尾部的标准 Base64 文本。
/// @param key 内容字段声称拥有的身份，不能作为实际字节可信的证明。
/// @return 同时通过图片格式、解码预算与摘要的像素图集。
MarkdownImagePixels unpackImage(std::string_view encoded, std::string_view key)
{
    // 从不以协作者的输入来决定分配，压缩文件预算是固定上限。
    // 重算原始文件摘要，不能把正文声称的身份直接绑定给图像。
    ImageBytes  bytes(MAX_BEATMAP_ANNOTATION_IMAGE_BYTES);
    std::size_t used{};
    if ( mbedtls_base64_decode(
             bytes.data(),
             bytes.size(),
             &used,
             reinterpret_cast<const unsigned char*>(encoded.data()),
             encoded.size()) != 0 )
        return {};
    // 从旧文件或其他联机用户取得的包也必须通过摘要核验。
    bytes.resize(used);
    if ( bytes.empty() || clipboardPreviewKey(bytes) != key ) return {};
    return decodeInlineMedia(bytes);
}
}  // namespace

/// @brief 纹理与压缩下载状态只在 UI 资源帧更新，无需跨线程共享可变成员。
/// @details 在途任务捕获自己的编码字符串，窗口关闭后仍可独立完成。
/// 所有集合共用附件摘要；缺少纹理的失败结果也记账，保证长期滚动时的上限。
/// 纹理上传完成后清理 CPU 像素容量，只保留 GPU 纹理与 UV 计算需要的布局。
struct AnnotationImageCache::Impl {
    /// @brief 图集安装后保留布局、纹理和最近一次被使用的时间。
    struct Entry {
        MarkdownImagePixels layout;  ///< 像素转交 GPU 后释放。
        std::unique_ptr<Graphic::VKTexture>
                    texture;            ///< 活动纹理，替换时安全回收。
        double      touched{};          ///< 仅供超预算时选择驱逐项。
        std::size_t bytes{};            ///< 归还显存时计量。
        bool        finished{ false };  ///< 失败项也缓存已完成状态。
    };
    std::map<std::string, Entry, std::less<>>
        entries;  ///< 透明查找不复制摘要。
    /// @brief 已有批注传 Base64，展览草稿传已清洗的二进制，避免来回编码。
    struct Job {
        std::string key;      ///< 接收结果前按此摘要核对内容。
        std::string payload;  ///< 包含所有编码字节，可脱离草稿独立解码。
        bool        raw;      ///< 区分原始编码和谱面内嵌包。
    };
    std::vector<Job> pending;  ///< 条目上限同时约束所有窗口的排队内存。
    std::future<MarkdownImagePixels> future;   ///< 唯一运行中的解码任务。
    std::string                      active;   ///< 运行中结果对应的摘要。
    std::size_t                      bytes{};  ///< 当前 GPU 图集总字节数。
};

/// @brief 注册纹理加载能力，不在构造期触碰文件或网络。
/// @details 纹理能力和查找能力用同一对象，避免多个视图各自解码同一张图。
/// 通过统一视图注册挂接纹理生命周期，批注无需自行处理 GPU 回收。
AnnotationImageCache::AnnotationImageCache()
    : IUIView("AnnotationImages")
    , ITextureLoader("AnnotationImages")
    , m_impl(std::make_unique<Impl>())
{
}

/// @brief 纹理依赖项目 UI 的统一回收时机，此处不等待后台解码。
AnnotationImageCache::~AnnotationImageCache() = default;

/// @brief 可见时登记附件，已就绪或排队过的摘要只刷新使用时间。
/// @details 首次见到有界附件才复制编码；后续测量或绘制只刷新同一条目的时间。
/// 队列满时允许原正文继续渲染，稍后滚动或下帧可重新尝试。
void AnnotationImageCache::prepareDocument(std::string_view serialized)
{
    const auto packet = splitPacket(serialized);
    prepare(packet.key, packet.payload, false);
}

/// @brief 为未提交的附件借用已发布批注的动画时钟及纹理资源。
/// @param key 对未编码成 Base64 的原始图片字节求得的摘要。
/// @param payload 调用期间借用，只有未命中时才转为队列自有缓冲。
/// @param raw 展览持有压缩文件字节，本地批注则沿用持久化字段。
/// @warning 预览和 Markdown 复用同一条目，不在输入帧展开 GIF。
MarkdownImage AnnotationImageCache::preview(std::string_view key,
                                            std::string_view payload, bool raw)
{
    prepare(key, payload, raw);
    return frame(key);
}

/// @brief 可见窗口按原始图像的摘要去重，缓存逐出后可再次登记。
/// @warning 仅首次登记才复制有界编码；每帧命中不创建字符串。
void AnnotationImageCache::prepare(std::string_view key,
                                   std::string_view payload, bool raw)
{
    // 摘要长度与待排队数据同时受限，避免载入外来批注时无限复制负载。
    // 已经通过格式检查的草稿还需要遵循相同的缓存预算。
    if ( key.size() != DIGEST_BYTES || payload.empty() ||
         payload.size() > CLIPBOARD_IMAGE_LIMIT )
        return;
    // 使用摘要作为统一身份，正文与草稿可共用一张动态图集。
    const auto existing = m_impl->entries.find(key);
    if ( existing != m_impl->entries.end() ) {
        existing->second.touched = ImGui::GetTime();
        return;
    }
    // 先检查已有条目再判断容量，排队和解码期间的重复绘制也必须命中。
    // 任务队列饱和时只延后预览，不影响草稿的原始附件。
    if ( m_impl->pending.size() >= MAX_PENDING ) return;
    // 入队前登记身份，防止同一帧另一处预览重复排队。
    m_impl->entries[std::string(key)].touched = ImGui::GetTime();
    m_impl->pending.push_back({ std::string(key), std::string(payload), raw });
}

/// @brief 根据内部地址取当前动画帧，其他地址一律没有图片。
/// @return 准备中返回加载占位，格式不合格时返回失败占位。
/// @warning 测量及绘制可在同帧重复调用，不运行文件任务或分配纹理。
MarkdownImage AnnotationImageCache::findImage(
    std::string_view destination) const
{
    if ( !destination.starts_with(BEATMAP_ANNOTATION_IMAGE_SCHEME) ) return {};
    return frame(destination.substr(BEATMAP_ANNOTATION_IMAGE_SCHEME.size()));
}

/// @brief 当前帧 UV 随动画时钟更新，调用者不持有纹理所有权。
/// @warning 可见图片每帧调用；失败项保持占位，不能在此重试解码。
MarkdownImage AnnotationImageCache::frame(std::string_view key) const
{
    const auto it = m_impl->entries.find(key);
    if ( it == m_impl->entries.end() || !it->second.finished ) return {};
    // 当前 UI 时间只用于计算帧坐标；图片正在等待时不预设有效纹理描述符。
    const auto& entry = it->second;
    if ( !entry.texture ) return { .failed = true };
    return inlineMediaFrame(
        entry.layout, entry.texture->getImTextureID(), ImGui::GetTime());
}

/// @brief 每一资源帧推进至多一个任务，不等待像素变换或文件读取。
/// @details 仅保留一个活动后台任务，使多个 GIF 不会同时展开。
/// 在上传阶段消费结果之前不能启用新的活动键；纹理方以该键关联当前结果。
bool AnnotationImageCache::needReload()
{
    if ( !m_impl->future.valid() && !m_impl->pending.empty() ) {
        auto* worker = Runtime::AppThreadPool::instance().get();
        if ( !worker ) return false;
        // 将拥有型压缩文本移交闭包；仅 64 字节的键在 UI 与任务之间各保留一份。
        // 缓存对象不被任务捕获，退出应用不需要等待此前的 UI 请求结束。
        auto job = std::move(m_impl->pending.back());
        m_impl->pending.pop_back();
        m_impl->active = job.key;
        m_impl->future = worker->enqueue([job = std::move(job)] {
            // Base64 负载先校验编码和长度。展览的压缩字节则跳过这次转换，
            // 两个分支最后仍以相同像素预算生成动画图集。
            if ( !job.raw ) return unpackImage(job.payload, job.key);
            // 对二进制草稿同样校验内容寻址，错误摘要不能污染已发布批注。
            const std::span<const unsigned char> bytes{
                reinterpret_cast<const unsigned char*>(job.payload.data()),
                job.payload.size()
            };
            if ( clipboardPreviewKey(bytes) != job.key )
                return MarkdownImagePixels{};
            return decodeInlineMedia(bytes);
        });
    }
    // 非阻塞轮询只检查底层任务状态，不查询像素或磁盘。
    // 解码任务不操作 Vulkan，纹理始终由设备准备阶段安装。
    return m_impl->future.valid() &&
           m_impl->future.wait_for(std::chrono::seconds(0)) ==
               std::future_status::ready;
}

/// @brief 在纹理安全刷新阶段驱逐旧图集并安装新结果。
/// @warning 仅当缓存满且确实驱逐 GPU 纹理时等待设备，普通渲染帧没有此等待。
/// @details 优先释放最近没有显示的结果，仍在处理的任务不能被清理。
/// 强制刷新与常规轮询共用此入口；没有可消费的解码结果时直接返回。
/// 按图集预估和预算决定驱逐数量；无论成功或失败都要完成本条键的生命周期。
/// 已经失败的占位无显存，只参与条目数量驱逐，不需要触发设备等待。
void AnnotationImageCache::reloadTextures(vk::PhysicalDevice& physical,
                                          vk::Device&         device,
                                          vk::CommandPool&    pool,
                                          vk::Queue&          queue)
{
    // 换肤会直接刷新纹理加载器，可能没有任务，或者任务还在解码。
    // 每次只消费已就绪的结果，既不读空 future，也不等待后台线程。
    if ( !m_impl->future.valid() ||
         m_impl->future.wait_for(std::chrono::seconds(0)) !=
             std::future_status::ready )
        return;

    // 失败和预算拒绝路径释放本地像素容量，不留下半张 GPU 图集。
    auto  image     = m_impl->future.get();
    auto& entry     = m_impl->entries.at(m_impl->active);
    entry.finished  = true;
    const auto size = image.pixels.size();
    // 只淘汰已处理且不等于当前任务的条目。其他队列成员暂时保留自己的摘要身份。
    bool waited = false;
    while (
        m_impl->entries.size() > MAX_IMAGES ||
        (size <= MAX_ATLAS_BYTES && m_impl->bytes > MAX_ATLAS_BYTES - size) ) {
        // 淘汰仅随新资源到达执行，正文排版不遍历后台或纹理表。
        // 活动项要等待本轮消费结束，不会被驱逐其他纹理的逻辑回收。
        auto victim = m_impl->entries.end();
        for ( auto it = m_impl->entries.begin(); it != m_impl->entries.end();
              ++it ) {
            if ( !it->second.finished || it->first == m_impl->active ) continue;
            if ( victim == m_impl->entries.end() ||
                 it->second.touched < victim->second.touched )
                victim = it;
        }
        if ( victim == m_impl->entries.end() ) break;
        // 纹理描述符可能被前一帧持有。确实要释放 GPU 资源时只统一等待一次。
        // 回收后才扣除占用，避免尚未归还的像素被再次分配。
        if ( victim->second.texture && !waited ) {
            (void)device.waitIdle();
            waited = true;
        }
        // 先保证设备已结束使用，随实际销毁一起归还像素预算。
        // GIF 与静态图都按 RGBA 计量，源文件大小不决定显示占用。
        m_impl->bytes -= victim->second.bytes;
        m_impl->entries.erase(victim);
    }
    // 解码失败只留下占位，不对该附件回退到其他格式解析器或外部地址。
    if ( !size || size > MAX_ATLAS_BYTES - m_impl->bytes ) return;
    // 共享解码器输出的帧宽和行数能由单页上传，避免半页描述符外泄。
    // 新纹理经有效性确认才公布，上传失败时保留普通 Markdown 占位。
    auto texture = std::make_unique<Graphic::VKTexture>(image.pixels.data(),
                                                        image.width,
                                                        image.height,
                                                        physical,
                                                        device,
                                                        pool,
                                                        queue);
    if ( !texture->isValid() ) return;
    // GPU 已持有 RGBA 数据，帧选择只读取图集布局，不保留像素副本。
    m_impl->bytes += size;
    entry.bytes   = size;
    entry.texture = std::move(texture);
    ImageBytes().swap(image.pixels);
    entry.layout = std::move(image);
}

/// @brief 只在已注册的批注缓存中解析图片；展览附件通过独立服务端投影取得。
/// @param manager 可见工作区的 UI 宿主，未注册缓存时允许为空。
/// @param document 初始内容字段或服务端准备好的展览 Markdown。
/// @details 仅访问与内容来源对应的缓存。没有图片标记的普通批注不访问视图表。
/// 该入口不会为 Markdown 中的任意路径创建本地或网络请求。
MarkdownRenderOptions annotationMarkdownOptions(UIManager*            manager,
                                                std::string_view      document,
                                                MarkdownRenderOptions options)
{
    if ( !manager ) return options;
    if ( const auto visible = beatmapAnnotationMarkdown(document);
         visible.size() != document.size() ) {
        if ( auto* local = manager->annotationImages() ) {
            // 此处只登记内嵌附件；显示正文照常与缓存解耦。
            // 文件尚未解码时按替代文本布局，不阻塞任何交互。
            local->prepareDocument(document);
            options.images = local;
        }
    } else if ( visible.find("mmm-gallery-image:") != std::string_view::npos ) {
        // 仅查当前展览已经同步的资产，不能借内容提供器访问外部 URL。
        // 退出展览时可返回空缓存，已失效请求不会串到另一个项目。
        options.images = manager->galleryAnnotationImages();
    }
    return options;
}

namespace
{
/// @param image 纹理来自当帧缓存，GIF 的 UV 指向当前帧。
/// @param width 可用宽度，独立于原图像素数和帧数。
/// @param height 固定图块高度，防止正文输入区域随动画跳动。
/// @brief 图片在预留区域内等比居中，不让图集安装或切换动画帧改变行高。
/// @warning 仅使用当前帧纹理和 UV，不等待后台任务或持有纹理。
void drawPreview(const MarkdownImage& image, float width, float height)
{
    const auto pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy({ width, height });
    if ( !ImGui::IsItemVisible() ) return;
    auto* draw = ImGui::GetWindowDrawList();
    if ( !image.texture || image.size.x <= 0 || image.size.y <= 0 ) {
        // 等待与失败使用不同占位，避免把正在准备的图片误认为空白。
        draw->AddRectFilled(pos,
                            { pos.x + width, pos.y + height },
                            ImGui::GetColorU32(ImGuiCol_FrameBg),
                            ImGui::GetStyle().FrameRounding);
        draw->AddText(pos,
                      ImGui::GetColorU32(ImGuiCol_TextDisabled),
                      image.failed ? "!" : "...");
        return;
    }
    // 同一缩放比例保留截图的长宽比；剩余部分沿用整个输入框的底色。
    const float  scale = std::min(width / image.size.x, height / image.size.y);
    const ImVec2 size{ image.size.x * scale, image.size.y * scale };
    const ImVec2 start{ pos.x + (width - size.x) * .5F,
                        pos.y + (height - size.y) * .5F };
    draw->AddImage(image.texture,
                   start,
                   { start.x + size.x, start.y + size.y },
                   image.uv0,
                   image.uv1);
}
}  // namespace

/// @brief 展览草稿无需落盘或上传即可预览原始压缩数据。
/// @param manager 可空，退出时即使缓存已经释放仍要提交占位矩形。
/// @param bytes 预检后的图片，不接受路径和未经授权的远程引用。
/// @details 这里的字节可包含 NUL，必须显式传入长度。空缓冲对应预检中的槽位。
/// @warning 仅可见草稿登记后台加载；临时关闭预览时不销毁共享纹理。
void drawClipboardPreview(UIManager* manager, std::string_view key,
                          std::span<const unsigned char> bytes, float width,
                          float height)
{
    auto* cache = manager ? manager->annotationImages() : nullptr;
    // 预检未结束时不能登记失败条目，否则相同内容完成后仍会命中失败缓存。
    const auto image =
        cache && !bytes.empty()
            ? cache->preview(
                  key,
                  { reinterpret_cast<const char*>(bytes.data()), bytes.size() },
                  true)
            : MarkdownImage{};
    drawPreview(image, width, height);
}

/// @brief 任务只捕获剪贴板的快照，退出后不再访问草稿。
struct AnnotationImageDraft::Pending {
    std::future<std::string> future;  ///< 成功时包含摘要及 Base64，失败时为空。
};

/// @brief 恢复纯文本和编码包；切换目标时对话框的旧结果失效。
/// @return 可放入定长文本输入的正文，不含生成的图片标记行或 Base64。
/// @details 只有用户明确进入编辑才复制源附件，日常 hover 不建立编辑副本。
std::string_view AnnotationImageDraft::open(std::string_view stored)
{
    m_pending.reset();
    m_failed = false;
    m_packet.clear();
    // 旧附件恢复时只取编码内容；无需再次访问发布当时选择的原始路径。
    // 从源批注复制压缩包后，外部更新或容器重排不影响本次编辑。
    const auto packet = splitPacket(stored);
    if ( !packet.key.empty() ) {
        m_packet = packet.key;
        m_packet += ':';
        m_packet += packet.payload;
    }
    return packet.text;
}

/// @brief 把草稿附件和多行正文绘制到同一输入框中。
/// @details 预览按需在上方扩展，不占用正文已有的可见行数。
/// 文本缓冲仍由各窗口持有，输入法提交与图片任务回执不会相互覆盖。
/// @warning 只在用户粘贴时投递预检。任务持有图片快照，不能捕获草稿或窗口。
/// @param manager 由当前编辑器持有，仅在 UI 线程查询缓存。
/// @param text 外部正文缓冲，预览不会在里面插入占位字符。
/// @param capacity 容量只约束用户文字，编码后的图片另有限制。
/// @param label 由各入口提供的稳定标识，不随附件数量或正文变化。
/// @return 键盘确认意图，不能代替调用方的权限和非空检查。
bool AnnotationImageDraft::input(UIManager* manager, const char* label,
                                 char* text, std::size_t capacity, ImVec2 size,
                                 bool editable, bool submitWithShiftEnter,
                                 bool keyboardSubmit)
{
    // 在测量布局前消费上一次粘贴，避免已显示的新图与旧草稿高度错开一帧。
    // 请求来自线程池，草稿被放弃时无需等待文件或管道返回。
    if ( m_pending && (!m_pending->future.valid() ||
                       m_pending->future.wait_for(std::chrono::seconds(0)) ==
                           std::future_status::ready) ) {
        // 失败保留先前可提交的附件，不清空正文或选择区域。
        auto packet =
            m_pending->future.valid() ? m_pending->future.get() : std::string{};
        m_failed = packet.empty();
        if ( !m_failed ) m_packet = std::move(packet);
        m_pending.reset();
    }
    // 右边距只换算一次，弹窗的自动测量不能让缩略图反向撑宽父窗口。
    if ( size.x <= 0.0F )
        size.x = std::max(1.0F, ImGui::GetContentRegionAvail().x + size.x);
    const auto& style = ImGui::GetStyle();
    const float side =
        std::max(1.0F,
                 std::min({ ImGui::GetFontSize() * 6,
                            ImGui::GetIO().DisplaySize.y * .18F,
                            size.x - style.FramePadding.x * 2 }));
    // 加载与解码结束使用相同的图块高度，输入光标只随首次粘贴移动一次。
    const float extra  = hasImage() || pending()
                             ? side + style.FramePadding.y + style.ItemSpacing.y
                             : 0.0F;
    bool        submit = false;
    ImGui::BeginDisabled(!editable);
    {
        MessageInputFrame frame(size.x, size.y + extra);
        if ( extra > 0.0F ) {
            // 预检替换期间不把旧附件误画成新图片。失败后恢复原图，禁止误提交。
            MarkdownImage preview{};
            if ( auto* cache = manager ? manager->annotationImages() : nullptr;
                 cache && hasImage() && !pending() ) {
                // 字段在 open 或后台编码时已经检查，正文不会参与 Base64 解码。
                const std::string_view packet = m_packet;
                preview = cache->preview(packet.substr(0, DIGEST_BYTES),
                                         packet.substr(DIGEST_BYTES + 1),
                                         false);
            }
            // 正文换行后恢复行首，缩略图与文字拥有相同的左内边距。
            const auto pos = ImGui::GetCursorScreenPos();
            ImGui::SetCursorScreenPos(
                { pos.x + style.FramePadding.x, pos.y + style.FramePadding.y });
            drawPreview(preview, side, side);
            if ( removePreviewButton(
                     TR("ui.annotation.image.remove").data()) ) {
                // 释放旧任务的投递目标，已取消的结果不能覆盖后来粘贴的图片。
                m_pending.reset();
                m_packet.clear();
                m_failed = false;
            }
        }
        // 正文保持稳定 ID。附件出现时不能重新聚焦或全选原文，否则下一次
        // 键入会替换用户粘贴前的文字，撤销栈也会丢失。
        ImagePasteScope paste(editable);
        submit = annotationTextInput(
            label, text, capacity, size, submitWithShiftEnter, keyboardSubmit);
        // 此时最后一项仍是正文，移动端只滚动键盘安全区内的输入区域。
        if ( !keyboardSubmit ) keepMobileInputItemVisible();
        // 在输入控件结束后才提取快照，避免移动端滚动逻辑读到移除按钮的区域。
        // 即使同帧按下确认，下面设置的待处理状态也会阻止部分发送。
        if ( auto image = paste.take() ) {
            auto* worker =
                Runtime::AppThreadPool::instance().getFileThreadPool();
            m_failed = !worker;
            if ( worker ) {
                // 每次粘贴更换结果接收端。文件线程只持有快照，过时任务晚到也无处写回。
                // 这里的共享状态仅在粘贴时分配，轮询不复制所有权。
                m_pending = std::make_shared<Pending>();
                m_pending->future =
                    worker->enqueue([input = std::move(*image)]() mutable {
                        return readImagePacket(std::move(input));
                    });
            }
        }
    }
    ImGui::EndDisabled();
    // 错误信息不作为输入框内容，修正时不影响草稿的正文与图片。
    if ( m_failed )
        ImGui::TextWrapped("%s", TR("ui.annotation.image.error").data());
    return submit;
}

/// @brief 仅预检通过或已载入的附件可参与保存。
bool AnnotationImageDraft::hasImage() const
{
    return !m_packet.empty();
}

/// @brief 预检期间禁止提交旧附件或仅提交正文。
bool AnnotationImageDraft::pending() const
{
    return m_pending != nullptr;
}

/// @brief 拼成可兼容现有谱面字段和联机文章操作的文本。
/// @param text 固定正文框内的 UTF-8 文本。
/// @return 拥有独立生命周期的内容字段，能安全移动进命令和序列化器。
/// @details 只在明确保存时拼接大字符串。正文部分只额外呈现 SHA-256 图片地址，
/// 消费方可有限扫描并剥离尾部，避免读卡片时碰到 Base64 数据。
std::string AnnotationImageDraft::build(std::string_view text) const
{
    // 只在提交边沿拼接正文与大尾部，编辑每帧不重建二进制字符串。
    // 固定版本和地址的组合能让读取端有限扫描后显示普通正文。
    std::string result(text);
    if ( !hasImage() ) return result;
    // Markdown 仅保留固定长度的图片身份；二进制尾部不参与文本排版。
    result += IMAGE_MARKER;
    result += BEATMAP_ANNOTATION_IMAGE_SCHEME;
    result.append(m_packet, 0, DIGEST_BYTES);
    result += ')';
    result += BEATMAP_ANNOTATION_IMAGE_TAIL;
    result += m_packet;
    result += "-->";
    return result;
}
}  // namespace MMM::UI
