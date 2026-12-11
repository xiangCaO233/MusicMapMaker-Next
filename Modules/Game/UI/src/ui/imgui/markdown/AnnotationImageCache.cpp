#include "ui/imgui/markdown/AnnotationImageCache.h"

#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "graphic/imguivk/VKTexture.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include "runtime/AppThreadPool.h"
#include "ui/UIManager.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ice/thread/ThreadPool.hpp>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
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
/// 只有明确选择本机文件才进入文件读取，图片地址不能访问文件或网址。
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

/// @brief 获取内容摘要，避免在会话切换或重载后将附件误用作另一张图片。
/// @param bytes 文件原始字节，身份与路径名、扩展名和解码色彩空间无关。
/// @return 64 位小写十六进制字符，摘要失败返回空。
std::string imageDigest(std::span<const unsigned char> bytes)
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

/// @brief 从显式文件选择读入压缩图片，校验格式和像素预算并保留 GIF 原始帧。
/// @warning 文件线程负责读取、预检解码、计算摘要及编码。
/// @param path 用户明确授权的文件路径，移动端可来自系统提供的工作副本。
/// @return 摘要和 Base64。无权限、损坏、超尺寸、超帧预算及短读均返回空。
std::string readImagePacket(const std::filesystem::path& path)
{
    std::error_code error;
    if ( !std::filesystem::is_regular_file(path, error) || error ) return {};
    const auto size = std::filesystem::file_size(path, error);
    if ( error || size == 0 || size > MAX_BEATMAP_ANNOTATION_IMAGE_BYTES )
        return {};
    // 确认可读文件的初始长度后才建立缓冲。
    // 如果文件稍后缩短，放弃短读结果，不把不完整 GIF 存为附件。
    // 如果文件稍后增长，本次仍只读取已经授权的有限长度。
    ImageBytes    bytes(static_cast<std::size_t>(size));
    std::ifstream stream(path, std::ios::binary);
    if ( !stream.read(reinterpret_cast<char*>(bytes.data()),
                      static_cast<std::streamsize>(bytes.size())) )
        return {};
    // 统一解码验证实际签名和帧预算；拒绝损坏 GIF 而非把它悄悄保存成静态图。
    if ( decodeInlineMedia(bytes).pixels.empty() ) return {};
    auto digest = imageDigest(bytes);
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
    if ( bytes.empty() || imageDigest(bytes) != key ) return {};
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
    std::vector<std::pair<std::string, std::string>>
                                     pending;  ///< 短队列限制压缩输入内存。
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
    if ( packet.key.empty() ) return;
    // 透明 map 查找借用固定摘要，缓存命中不会分配临时字符串。
    // 时间只决定资源回收先后，碰到同帧其他批注仍必须按摘要比较。
    const auto existing = m_impl->entries.find(packet.key);
    if ( existing != m_impl->entries.end() ) {
        existing->second.touched = ImGui::GetTime();
        return;
    }
    // 太多可见批注时，当前帧不会为每一项复制附件；以后仍可重新尝试。
    if ( m_impl->pending.size() >= MAX_PENDING ) return;
    // 先登记键再进入队列，同帧另一个窗口不能重复复制同一编码包。
    // 暂未就绪时允许正文照常可见，后续纹理上传才触发图片显示。
    m_impl->entries[std::string(packet.key)].touched = ImGui::GetTime();
    m_impl->pending.emplace_back(packet.key, packet.payload);
}

/// @brief 根据内部地址取当前动画帧，其他地址一律没有图片。
/// @return 准备中返回加载占位，格式不合格时返回失败占位。
/// @warning 测量及绘制可在同帧重复调用，不运行文件任务或分配纹理。
MarkdownImage AnnotationImageCache::findImage(
    std::string_view destination) const
{
    if ( !destination.starts_with(BEATMAP_ANNOTATION_IMAGE_SCHEME) ) return {};
    const auto it = m_impl->entries.find(
        destination.substr(BEATMAP_ANNOTATION_IMAGE_SCHEME.size()));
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
        auto [key, payload] = std::move(m_impl->pending.back());
        m_impl->pending.pop_back();
        m_impl->active = key;
        m_impl->future = worker->enqueue(
            [key = std::move(key), payload = std::move(payload)] {
                return unpackImage(payload, key);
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

/// @brief 原生选择器只持有观察引用，草稿关闭重开后不能更新上一条注释。
/// @details 部分移动端选择器跨多个帧返回。弱引用保证取消、切换或重开
/// 批注之后的旧回调只能丢弃结果，不能复用新的目标输入位置。
struct AnnotationImageDraft::Pending {
    std::future<std::string> future;          ///< 单个文件的有界读取与摘要。
    bool                     dialog{ true };  ///< 原生选择器还未交付。
    bool failed{ false };  ///< 选择失败时与后台验证失败同一路径提示。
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
    const auto packet = splitPacket(stored);
    if ( !packet.key.empty() ) {
        m_packet = packet.key;
        m_packet += ':';
        m_packet += packet.payload;
    }
    return packet.text;
}

/// @brief 选择、校验、移除一个可附于本条批注的图片。
/// @details 完成选择后只更新草稿，提交与销毁仍由各编辑器窗口决定。
/// 取消、文件读取失败或超过 GIF 展开预算均保留原有附件，允许用户继续编辑。
/// @warning 任何等待都由轮询完成；只有用户明确点击时打开原生文件选择器。
void AnnotationImageDraft::render()
{
    if ( m_pending && !m_pending->dialog &&
         (!m_pending->future.valid() ||
          m_pending->future.wait_for(std::chrono::seconds(0)) ==
              std::future_status::ready) ) {
        // 对话框取消没有 future，成功确认后才需要读取后台结果。
        // 仅在 ready 分支取值，UI 不因图片 CPU 开销停止处理键盘和退出。
        if ( m_pending->future.valid() ) {
            auto packet = m_pending->future.get();
            m_failed    = packet.empty();
            if ( !m_failed ) m_packet = std::move(packet);
        } else {
            m_failed = m_pending->failed;
        }
        m_pending.reset();
    }
    ImGui::BeginDisabled(pending());
    if ( FeedbackButton(TR("ui.annotation.image.add").data()) ) {
        m_pending = std::make_shared<Pending>();
        // 后缀过滤只简化选择；实际格式与尺寸由后台校验。
        // 过滤器是静态值，异步的移动选择器不会借用临时栈地址。
        static constexpr nfdu8filteritem_t IMAGES{ "PNG, JPEG, GIF",
                                                   "png,jpg,jpeg,gif" };
        NativeFileDialog::openFileAsync(
            &IMAGES,
            1,
            nullptr,
            [observer = std::weak_ptr<Pending>(m_pending)](
                nfdresult_t result, const std::string& path) {
                // 不捕获窗口地址。附件操作与目标谱面无关，旧请求失效后可直接丢弃。
                const auto draft = observer.lock();
                if ( !draft ) return;
                draft->dialog = false;
                draft->failed = result == NFD_ERROR;
                if ( result != NFD_OKAY ) return;
                if ( auto* worker = Runtime::AppThreadPool::instance().get() ) {
                    draft->future =
                        worker->enqueue([path = Config::utf8ToPath(path)] {
                            // 选择的路径由用户明确授权，不由 Markdown
                            // 字符串指定。 文件内容经后台提交，UI
                            // 不等待图片读取或预检。
                            return readImagePacket(path);
                        });
                } else {
                    draft->failed = true;
                }
            });
    }
    // 移除只是清理已确认的附件缓冲，不能在用户提交前改动谱面模型。
    // 短路径允许只带图片的批注，正文不需要人为加占位字符。
    if ( hasImage() ) {
        ImGui::SameLine();
        if ( FeedbackButton(TR("ui.annotation.image.remove").data()) ) {
            m_packet.clear();
            m_failed = false;
        }
    }
    ImGui::EndDisabled();
    if ( m_failed )
        ImGui::TextUnformatted(TR("ui.annotation.image.error").data());
}

/// @brief 仅已验证选择或已载入的附件可参与保存。
bool AnnotationImageDraft::hasImage() const
{
    return !m_packet.empty();
}

/// @brief 防止用户在确认原生选择与后台预检期间提前提交旧内容。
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
