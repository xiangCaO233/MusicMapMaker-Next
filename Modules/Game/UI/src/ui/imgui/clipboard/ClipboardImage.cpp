#include "ui/imgui/ClipboardImage.h"

#include "../manager/GalleryImages.h"

#include <imgui.h>
#include <stb_image_write.h>

#include <algorithm>
#include <cstring>
#include <utility>

/// @file ClipboardImage.cpp
/// @brief 将输入控件的粘贴动作与附件的异步处理分离。
/// @details 前台只接收一次明确的系统请求，原始数据随后由草稿独占。
// 平台返回空可选值表示应该继续粘贴文字；空快照表示图片读取失败。
// 两者不能合并，否则复制图片文件失败时会发送本机路径。
namespace MMM::UI
{
namespace
{
/// @brief 剪贴板回调没有控件参数。只允许当前 UI 线程的最内层输入临时接管。
/// 不改写平台已有的 ClipboardUserData，避免与窗口后端或表情输入代理冲突。
thread_local ImagePasteScope* activePaste = nullptr;

/// @brief 将截图压成发送端支持的 PNG，超过预算时等比降低分辨率。
/// @details 系统位图可能包含行填充、调色板或反向行序，交给现有有界解码器。
/// 不向聊天协议透传 BMP 头和未经验证的像素布局。透明通道由 RGBA 原样保留。
/// @warning 后台调用；仅兼容静态截图，动图绝不能进入首帧编码分支。
/// @param bytes 系统提供的静态位图或超过发送限制的静态压缩图。
/// @param limit 目标协议可容纳的最终文件长度，不是像素缓冲大小。
/// @return 符合上限的完整 PNG，无法解码或压缩时为空。
std::vector<unsigned char> encodeScreenshot(
    std::span<const unsigned char> bytes, std::size_t limit)
{
    // 图像边长与像素总量由公共解码器在展开前检查。
    // 下采样使渲染和发送不再依赖原始桌面分辨率。
    auto bitmap = decodeGalleryImage(bytes, 8192, 1280);
    if ( bitmap.m_pixels.empty() ) return {};
    // 写入回调可能收到多个片段，超过预算后放弃整张，不能误发 PNG 前缀。
    struct Output {
        std::vector<unsigned char> data;  ///< 单轮压缩结果。
        std::size_t remaining;         ///< 按实际输出扣减，防止长度加法溢出。
        bool        overflow = false;  ///< 后续片段不能恢复本轮的失败状态。
    };
    // 回调不能将自定义错误返回压缩器，单独保存失败状态。
    // 剩余空间只减不增，避免用可能溢出的两段长度之和判断边界。
    const auto append = [](void* raw, void* block, int count) {
        auto& out = *static_cast<Output*>(raw);
        if ( count < 0 || static_cast<std::size_t>(count) > out.remaining ) {
            out.overflow = true;
            return;
        }
        if ( !count || out.overflow ) return;
        const auto* p = static_cast<const unsigned char*>(block);
        out.data.insert(out.data.end(), p, p + count);
        out.remaining -= static_cast<std::size_t>(count);
    };
    // 压缩器的步长取当前宽度。缩图后有效像素连续地排在原缓冲前部。
    auto& w = bitmap.m_width;
    auto& h = bitmap.m_height;
    for ( ;; ) {
        // 每轮使用新输出，防止上一轮的部分 PNG 进入下一次结果。
        Output out{ {}, limit };
        if ( !stbi_write_png_to_func(
                 append, &out, w, h, 4, bitmap.m_pixels.data(), w * 4) )
            return {};
        if ( !out.overflow ) return std::move(out.data);
        // 每轮就地缩小到原来的四分之三。写游标不会超过下一行尚未读取的像素。
        // 极窄的图也保留一个像素，避免无效尺寸或无限重试。
        if ( std::max(w, h) <= 64 ) return {};
        const int nw = std::max(1, w * 3 / 4), nh = std::max(1, h * 3 / 4);
        for ( int y = 0; y < nh; ++y )
            for ( int x = 0; x < nw; ++x ) {
                // 从目标坐标反查源像素，避免按比例前向映射留下未初始化的空洞。
                const int src = (y * h / nh * w + x * w / nw) * 4;
                const int dst = (y * nw + x) * 4;
                // 相同位置无需拷贝，其他位置相隔至少一个完整像素。
                if ( src != dst )
                    std::memcpy(bitmap.m_pixels.data() + dst,
                                bitmap.m_pixels.data() + src,
                                4);
            }
        w = nw;
        h = nh;
    }
}
}  // namespace

/// @brief 对原生数据和文件使用同一输入限制，最终解码仍由具体消息类型负责。
/// @details 输入上限控制剪贴板快照，较小的输出上限由发送协议决定。
/// 文件选择信息不参与二进制协议；不接受普通文本描述的文件或网页。
/// @param limit 批注、评论和联机消息各自允许的压缩文件上限。
/// @return 原始编码或经过缩小的静态图。失败返回空缓冲，不能作为附件。
/// @warning 仅读取一次。文件访问和平台流式转换必须在后台完成。
std::vector<unsigned char> ClipboardImage::read(std::size_t limit) &&
{
    if ( !limit ) return {};
    // 文件描述由原生剪贴板提供，不能把文本粘贴中的路径交给文件读取器。
    if ( !m_file.empty() )
        m_bytes = readGalleryImageFile(m_file, CLIPBOARD_IMAGE_LIMIT);
    // 某些平台的快照只含授权标识。转换后再次限制长度，不能按标识大小推断内容。
    if ( m_convert && m_bytes.size() <= CLIPBOARD_IMAGE_LIMIT )
        m_bytes = m_convert(std::move(m_bytes));
    // 先满足所有签名比较中的最长读取范围，短包交给草稿报错。
    if ( m_bytes.size() < 8 || m_bytes.size() > CLIPBOARD_IMAGE_LIMIT )
        return {};
    // GIF 直接交给接收端的动画校验器，超限时拒绝，避免悄悄退化为首帧。
    const auto* data = m_bytes.data();
    if ( !std::memcmp(data, "GIF87a", 6) || !std::memcmp(data, "GIF89a", 6) ) {
        if ( m_bytes.size() > limit ) return {};
        return std::move(m_bytes);
    }
    // 签名只用于选择是否转码，调用方仍须验证完整结构和动画预算。
    const bool bmp  = data[0] == 'B' && data[1] == 'M';
    const bool jpeg = data[0] == 0xff && data[1] == 0xd8 && data[2] == 0xff;
    if ( !bmp && !jpeg && std::memcmp(data, "\x89PNG\r\n\x1a\n", 8) ) return {};
    // 正常图片不重复编码，避免发送前产生额外损耗。
    if ( bmp || m_bytes.size() > limit )
        return encodeScreenshot(m_bytes, limit);
    return std::move(m_bytes);
}

/// @brief 只拦截该控件实际请求的粘贴，不在帧循环探测系统剪贴板。
/// @warning 每帧仅交换函数指针。系统操作限于输入控件的粘贴事件。
ImagePasteScope::ImagePasteScope(bool enabled)
{
    // 嵌套代理只能由最先登记的作用域解除，内层对象不保留外层指针。
    if ( !enabled || activePaste ) return;
    auto& hook  = ImGui::GetPlatformIO().Platform_GetClipboardTextFn;
    m_original  = hook;
    activePaste = this;
    hook        = readClipboard;
}

/// @brief 外层为图片代理，内层表情代理仍能对普通文本做 UTF-8 处理。
/// @return 空指针让 ImGui 保留光标和选区，不能用文件名替换原文。
const char* ImagePasteScope::readClipboard(ImGuiContext* context)
{
    auto& scope = *activePaste;
    // 同一次输入事件可能经表情代理再次查询，已有快照时不能再次消费系统数据。
    if ( !scope.m_image ) scope.m_image = readPlatformClipboardImage();
    if ( scope.m_image || !scope.m_original ) return nullptr;
    return scope.m_original(context);
}

/// @brief 不覆盖外层的自定义回调，也不把输入框代理留给后一控件。
void ImagePasteScope::restore()
{
    // take 已经恢复过回调时，析构不能再覆盖随后注册的代理。
    if ( activePaste != this ) return;
    ImGui::GetPlatformIO().Platform_GetClipboardTextFn = m_original;
    activePaste                                        = nullptr;
}

/// @brief 正常绘制和提前退出都遵循栈上作用域。
ImagePasteScope::~ImagePasteScope()
{
    restore();
}

/// @brief 先恢复平台函数再转交快照，便于调用者在同一窗口继续绘制控件。
std::optional<ClipboardImage> ImagePasteScope::take()
{
    restore();
    // 移出可选值后显式置空，保证再次调用不会取到已搬空的图片。
    return std::exchange(m_image, std::nullopt);
}
}  // namespace MMM::UI
