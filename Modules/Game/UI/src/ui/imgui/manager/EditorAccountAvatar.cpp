#include "EditorAccountAvatar.h"

#include "config/AppConfig.h"
#include "config/skin/translation/Translation.h"
#include "graphic/imguivk/VKTexture.h"
#include "ui/image/ImageRegion.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>
#include <mbedtls/base64.h>
#include <stb_image.h>
#include <stb_image_write.h>
#include <vulkan/vulkan.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace MMM::UI
{
/// @file
/// @brief 把本地源文件、账户协议载荷与渲染器纹理隔离在三段转换中。
/// @details 磁盘图像只进入后台编码。服务器应答只参与本机预览，
/// 不按账号字段生成文件路径，也不把收到的图片写入项目资源。
/// Vulkan 资源准备在 UI 绘制之前消费待上传状态，绘制只借用已注册的描述符。
namespace
{
/// @brief 输出小于服务端 256 边长上限，使未压缩 RGBA 也可进入上传预算。
/// @details 160×160 的源像素约 100 KiB，低压缩率的图片也仍有头部和滤波行余量。
constexpr int AVATAR_SIDE = 160;
/// @brief 服务端接受的二进制 PNG 大小，Base64 文本另有四比三的编码开销。
/// @details 此上限同时约束本地上传编码和远端预览解码，避免在两端使用不同口径。
constexpr std::size_t PNG_LIMIT = 120 * 1024;
/// @brief 解码头像源文件前的有界预算，限制大图导致的堆分配。
/// @details 编码大小和像素体积是独立的上限，压缩后很小的大图仍须通过尺寸检查。
/// 2048 方形 16 位 RGBA PNG 即使未压缩也仍可放入此预算。
constexpr std::size_t FILE_LIMIT = 40 * 1024 * 1024;
/// @brief 尺寸上限同时适用于 PNG 和 JPEG，每个轴独立判定。
/// @details 以 8 位 RGBA 输出时，允许的方图像素体积最多为 16 MiB。
constexpr int SOURCE_SIDE_LIMIT = 2048;
/// @brief 从账户接口接收的头像最大边长，与协议其余字段的容量约束独立。
/// @details 预览解码后的 RGBA 缓冲不超过 256 KiB，适合同一线程交给资源准备。
constexpr int PREVIEW_SIDE_LIMIT = 256;
/// @brief 按 PNG 文件签名检查协议图像，不用通用解码器自动接受其余图像格式。
constexpr std::array<unsigned char, 8> PNG_SIGNATURE{ 0x89, 'P',  'N',  'G',
                                                      0x0d, 0x0a, 0x1a, 0x0a };
/// @brief JPEG 的 SOI 与后续段标记。完整段结构由图像解码器确认。
constexpr std::array<unsigned char, 3> JPEG_SIGNATURE{ 0xff, 0xd8, 0xff };
/// @brief 预览和上传共用四通道顺序，避免丢失透明度。
/// @details stb 输出连续 RGBA8，与 Vulkan 纹理上传接口使用的默认格式一致。
constexpr int RGBA = 4;
/// @brief stb 解码返回独立缓冲；正确配对其自定义释放函数。
using Pixels = std::unique_ptr<stbi_uc, decltype(&stbi_image_free)>;

/// @brief 判断图像尺寸是否位于裁切、上传和索引运算支持的范围内。
/// @details 原图和预览的尺寸预算不同，均要求两轴为正。
/// @param width 已解析的像素列数。
/// @param height 已解析的像素行数。
/// @param sideLimit 由原图或服务器应答的不同信任边界选择。
bool dimensionsFit(int width, int height, int sideLimit)
{
    return width > 0 && height > 0 && width <= sideLimit && height <= sideLimit;
}

/// @brief 依据实际文件头限制源文件类型，选择器扩展名仅供用户筛选。
/// @param bytes 已受文件大小约束的原始内容。
/// @return 仅当签名为 PNG 或 JPEG 时进入后续头部解析。
/// @note 签名匹配不能证明文件完整，后续仍须检查尺寸及解码结果。
bool isAvatarSource(const std::vector<unsigned char>& bytes)
{
    // 在比较之前保证完整的签名字节都存在，拒绝空文件和截断文件。
    return (bytes.size() >= PNG_SIGNATURE.size() &&
            std::equal(
                PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), bytes.begin())) ||
           (bytes.size() >= JPEG_SIGNATURE.size() &&
            std::equal(
                JPEG_SIGNATURE.begin(), JPEG_SIGNATURE.end(), bytes.begin()));
}

/// @brief 只在文件选择后的工作线程读取准确大小的二进制数据。
/// @details 对 Unicode 路径使用 filesystem 接口；大小限制在分配前生效。
/// @param path 选择器返回的本机图片路径，允许解析指向普通文件的符号链接。
/// @return 不可读、非普通文件或超过预算时返回空向量。
std::vector<unsigned char> readSource(const std::filesystem::path& path)
{
    std::error_code error;
    // 设备、管道等路径不符合一次读取固定长度的约定，也不交给图片解析器。
    if ( !std::filesystem::is_regular_file(path, error) ) return {};
    const auto size = std::filesystem::file_size(path, error);
    // 空文件及超预算文件不交给解码器，两次访问之间若被截断则 read 会失败。
    if ( error || size == 0 || size > FILE_LIMIT ) return {};
    // 最多读取已经核验过的字节数；文件后来增长也不会额外扩大缓冲。
    // 已知上限保证 uintmax_t 到 size_t 和 streamsize 的转换不会截断。
    std::vector<unsigned char> bytes(static_cast<std::size_t>(size));
    std::ifstream              input(path, std::ios::binary);
    if ( !input.read(reinterpret_cast<char*>(bytes.data()),
                     static_cast<std::streamsize>(size)) )
        return {};
    return bytes;
}

/// @brief 中心裁切保留等比例区域，用双线性插值构造小型 RGBA 方图。
/// @pre 图像宽高都至少为一，pixels 已由 stb 扩成四通道。
/// @param pixels 解码器提供的原图像素，从左上角起按行连续存放。
/// @param width 原图每行的像素数，用于定位裁切区域内的起始位置。
/// @param height 原图行数，用来确定最大可内接正方形。
/// @return AVATAR_SIDE × AVATAR_SIDE 的紧密 RGBA 数据供 PNG 编码。
std::vector<unsigned char> squareAvatar(const unsigned char* pixels, int width,
                                        int height)
{
    std::vector<unsigned char> output(AVATAR_SIDE * AVATAR_SIDE * RGBA);
    // 以短轴为裁切边长，两轴只平移裁切框，不在采样之前拉伸原图。
    const int  edge  = std::min(width, height);
    const int  left  = (width - edge) / 2;
    const int  top   = (height - edge) / 2;
    const auto pixel = [=](int sx, int sy) {
        return pixels + ((top + sy) * width + left + sx) * RGBA;
    };
    // 用像素中心相互映射。放大极小的图片时，首尾采样点不能越过原图。
    // 一像素宽的图被钳制在同一点，随后插值不需要特殊索引分支。
    const auto coordinate = [edge](int position) {
        return std::clamp((position + 0.5F) * edge / AVATAR_SIDE - 0.5F,
                          0.0F,
                          static_cast<float>(edge - 1));
    };
    for ( int y = 0; y < AVATAR_SIDE; ++y ) {
        // 同一输出行共用纵向两个采样行，逐像素只计算横向坐标。
        const auto sourceY = coordinate(y);
        const auto y0      = static_cast<int>(sourceY);
        const auto y1      = std::min(y0 + 1, edge - 1);
        for ( int x = 0; x < AVATAR_SIDE; ++x ) {
            const auto sourceX = coordinate(x);
            const auto x0      = static_cast<int>(sourceX);
            const auto x1      = std::min(x0 + 1, edge - 1);
            // 四个采样点全在裁切框内；同一坐标映射对四个通道都适用。
            // 在一次采样结束后再舍入，避免分轴插值各自引入量化误差。
            // 先沿两个源行各自插值，再取纵向混合，PNG 输出仍使用未预乘的 RGBA。
            for ( int component = 0; component < RGBA; ++component ) {
                const auto first = std::lerp(pixel(x0, y0)[component],
                                             pixel(x1, y0)[component],
                                             sourceX - x0);
                const auto last  = std::lerp(pixel(x0, y1)[component],
                                             pixel(x1, y1)[component],
                                             sourceX - x0);
                output[(y * AVATAR_SIDE + x) * RGBA + component] =
                    static_cast<unsigned char>(
                        std::lround(std::lerp(first, last, sourceY - y0)));
            }
        }
    }
    return output;
}

/// @brief 保存本次 PNG 写入回调可累计的有界输出。
struct PngOutput {
    /// @brief 当前已接受的字节；仅在编码成功且未超限时交给 Base64。
    std::vector<unsigned char> m_bytes;
    /// @brief 回调不能中止 stb 写入；记住失败状态并忽略之后的分片。
    bool m_overLimit = false;
};

/// @brief 累加 stb 产生的 PNG 分片，并在复制之前执行总长约束。
/// @param context 指向当前调用持有的 PngOutput，回调返回后不保留该指针。
/// @param data 编码器持有的分片缓冲，须立即复制。
/// @param size 分片长度，异常的非正值不参与指针移位。
void appendPng(void* context, void* data, int size)
{
    auto& output = *static_cast<PngOutput*>(context);
    if ( size <= 0 || output.m_overLimit ) return;
    // 剩余容量随每次回调递减，即使编码器分多次回调也不会突破 PNG 上限。
    if ( static_cast<std::size_t>(size) > PNG_LIMIT - output.m_bytes.size() ) {
        output.m_overLimit = true;
        return;
    }
    const auto* first = static_cast<const unsigned char*>(data);
    output.m_bytes.insert(output.m_bytes.end(), first, first + size);
}

/// @brief 在 Base64 布局允许的最大输入之前检查长度，拒绝大头像响应。
/// @param encoded 服务端账户资料中的标准 Base64 PNG，不含媒体类型前缀。
/// @return 校验签名后的 PNG 数据，失败时为空；具体像素尺寸另由调用方检查。
/// @details
/// 对旧服务器或自托管端的应答独立复核，避免预览接受其他解码器支持的格式。
std::vector<unsigned char> decodeAvatar(std::string_view encoded)
{
    constexpr auto MAX_ENCODED = ((PNG_LIMIT + 2) / 3) * 4;
    if ( encoded.empty() || encoded.size() > MAX_ENCODED ||
         encoded.size() % 4 != 0 )
        return {};
    // 解码器即使接受了带空白的输入，也只能写入这一固定容量的缓冲。
    std::vector<unsigned char> png(PNG_LIMIT);
    std::size_t                size = 0;
    if ( mbedtls_base64_decode(
             png.data(),
             png.size(),
             &size,
             reinterpret_cast<const unsigned char*>(encoded.data()),
             encoded.size()) != 0 ||
         size < PNG_SIGNATURE.size() ||
         !std::equal(PNG_SIGNATURE.begin(), PNG_SIGNATURE.end(), png.begin()) )
        return {};
    // 后续头部解析只看实际解码区间，不能读取过量的零填充值。
    png.resize(size);
    return png;
}
}  // namespace

/// @brief 图片状态与业务状态独立。仅本机 UI 线程读写待上传缓冲。
/// @details
/// 最后一次收到的像素覆盖尚未上传的像素。独立的脏位负责区分无更新和清除。
class EditorAccountAvatar::Impl
{
public:
    /// @brief 最近确认的有限尺寸 RGBA8。纹理上传和长截图借用同一份原始像素。
    /// @details 用户换图或退出时替换引用，仍在导出的旧快照可以继续读取。
    std::shared_ptr<const ImagePixels> m_image;
    /// @brief 串行 UI 资源准备阶段消费，清除头像也会产生一次更新。
    bool m_dirty = false;
    /// @brief 当前 Vulkan 资源，在准备阶段交换，绘制阶段只借用。
    std::unique_ptr<Graphic::VKTexture> m_texture;
    /// @brief 缓存已注册的 ImGui 纹理 ID，绘制时无需进入描述符同步路径。
    ImTextureID m_id = ImTextureID_Invalid;
};

/// @brief 建立只含空 CPU 状态的占位，构造时不请求 Vulkan 资源。
EditorAccountAvatar::EditorAccountAvatar() : m_impl(std::make_unique<Impl>()) {}
/// @brief 收尾顺序由退出流程保证，释放纹理后才能销毁 ImGui Vulkan 后端。
/// @warning 退出流程等待设备空闲后再销毁，VKTexture 本身不会等待在途命令。
EditorAccountAvatar::~EditorAccountAvatar() = default;

/// @brief 转换候选图片为可持久化到服务端的纯文本头像值。
/// @details 读取完才检查图像头，限制原图分配；用户图只输出无元数据的 PNG。
/// @warning 后台执行读取、解码和放缩。该静态方法不会写入预览或账户字段。
std::string EditorAccountAvatar::encodeFile(const std::filesystem::path& path)
{
    auto bytes = readSource(path);
    if ( !isAvatarSource(bytes) ) return {};
    int width = 0, height = 0, components = 0;
    // readSource 的编码预算保证长度能转换为 stb 使用的 int。
    const auto length = static_cast<int>(bytes.size());
    // 文件压缩大小不足以界定实际解码体积，先验证源图像的宽高。
    if ( !stbi_info_from_memory(
             bytes.data(), length, &width, &height, &components) ||
         !dimensionsFit(width, height, SOURCE_SIDE_LIMIT) )
        return {};
    Pixels source(stbi_load_from_memory(
                      bytes.data(), length, &width, &height, &components, RGBA),
                  stbi_image_free);
    // 全量解码返回的尺寸也得满足裁切的索引前置条件。
    if ( !source || !dimensionsFit(width, height, SOURCE_SIDE_LIMIT) )
        return {};
    // 统一 PNG 后，无须按 JPEG/PNG 源格式分别传递媒体类型和元信息。
    const auto output = squareAvatar(source.get(), width, height);
    // stb 的回调不返回错误码，必须同时检查编码结果和累计输出上限。
    PngOutput png;
    if ( stbi_write_png_to_func(appendPng,
                                &png,
                                AVATAR_SIDE,
                                AVATAR_SIDE,
                                RGBA,
                                output.data(),
                                AVATAR_SIDE * RGBA) == 0 ||
         png.m_overLimit || png.m_bytes.empty() )
        return {};
    // 编码前一次性分配四乘以向上取整的三字节组数，尾部另留终止位置。
    std::string encoded(((png.m_bytes.size() + 2) / 3) * 4 + 1, '\0');
    std::size_t size = 0;
    // 额外的终止位置只供编码库使用，不会被传到 JSON 中。
    if ( mbedtls_base64_encode(reinterpret_cast<unsigned char*>(encoded.data()),
                               encoded.size(),
                               &size,
                               png.m_bytes.data(),
                               png.m_bytes.size()) != 0 )
        return {};
    encoded.resize(size);
    return encoded;
}

/// @brief 接受头像应答并准备下一次渲染资源更新。
/// @param encoded 账户资料的头像字段，空输入表示资料中无头像。
/// @return 解码和边界验证成功时返回 true；失败不会替换有效像素。
/// @details 仅在会话返回资料时解码，旧图在下一个安全的资源阶段才释放。
/// @warning 低频账户资料应答路径，解码边长有限；此处不调用 Vulkan 或文件系统。
bool EditorAccountAvatar::receive(std::string_view encoded)
{
    if ( encoded.empty() ) {
        // 登出或移除时取消尚未提交的图；上一张已提交的纹理交由准备阶段回收。
        m_impl->m_image.reset();
        m_impl->m_dirty = m_impl->m_texture != nullptr;
        return true;
    }
    const auto png = decodeAvatar(encoded);
    if ( png.empty() ) return false;
    int        width = 0, height = 0, components = 0;
    const auto length = static_cast<int>(png.size());
    // 对服务端图像独立检查尺寸，不能仅依赖远端部署版本的限制。
    if ( !stbi_info_from_memory(
             png.data(), length, &width, &height, &components) ||
         !dimensionsFit(width, height, PREVIEW_SIDE_LIMIT) )
        return false;
    Pixels decoded(stbi_load_from_memory(
                       png.data(), length, &width, &height, &components, RGBA),
                   stbi_image_free);
    // 损坏的远端头像不覆盖已确认状态；全部验证后才发布新的像素和尺寸。
    if ( !decoded || !dimensionsFit(width, height, PREVIEW_SIDE_LIMIT) )
        return false;
    // 保留最多 256×256 的已验证像素，避免导出时同步读回 GPU 或重复解码。
    const auto* first = decoded.get();
    const auto  size  = static_cast<std::size_t>(width) * height * RGBA;
    m_impl->m_image   = std::make_shared<const ImagePixels>(
        ImagePixels{ width, height, { first, first + size } });
    // 最后设置脏位。资源准备看到它时，尺寸和像素始终来自同一次应答。
    m_impl->m_dirty = true;
    return true;
}

/// @brief 在界面线程捕获可独立于 GPU 预览使用的像素引用。
/// @details 与已验证头像换图和退出使用相同的生命周期，空值表示没有头像。
std::shared_ptr<const ImagePixels> EditorAccountAvatar::snapshot() const
{
    return m_impl->m_image;
}

/// @brief 查询下一次资源准备是否需要更新或回收头像预览。
/// @warning 每帧资源准备调用，只读一个由同一线程维护的标记。
bool EditorAccountAvatar::needsUpload() const
{
    return m_impl->m_dirty;
}

/// @brief 创建新的 GPU 预览或安全回收已有预览。
/// @param physical 纹理分配时用于查询显存类型的物理设备。
/// @param device 与预览描述符和图像绑定的逻辑设备。
/// @param commands 渲染器提供的一次性上传命令池。
/// @param queue 执行 staging 复制与图像布局转换的上传队列。
/// @warning 低频头像换图或登出时执行，等待保证旧描述符不再被帧引用。
/// @details
/// 先准备可绘制的替换纹理，创建失败时保留上一张预览，清除时无需分配纹理。
void EditorAccountAvatar::upload(vk::PhysicalDevice& physical,
                                 vk::Device& device, vk::CommandPool& commands,
                                 vk::Queue& queue)
{
    // 无论本次上传成功与否都消费脏位，设备故障不能触发每帧重新上传。
    m_impl->m_dirty = false;
    std::unique_ptr<Graphic::VKTexture> texture;
    ImTextureID                         id = ImTextureID_Invalid;
    if ( const auto* image = m_impl->m_image.get() ) {
        // staging 复制结束后仍保留 CPU 像素，导出只借用这份不可变数据。
        texture = std::make_unique<Graphic::VKTexture>(image->m_pixels.data(),
                                                       image->m_width,
                                                       image->m_height,
                                                       physical,
                                                       device,
                                                       commands,
                                                       queue);
        if ( !texture->isValid() ) return;
        id = texture->getImTextureID();
        // 描述符分配成功后才交换资源；没有有效句柄时继续显示上一张。
        if ( id == ImTextureID_Invalid ) return;
    }
    // 此时尚未开始当前帧的绘制。等待已提交的帧结束后才销毁旧描述符。
    // 未曾显示过头像时没有旧资源，不额外等待设备空闲。
    if ( m_impl->m_texture ) (void)device.waitIdle();
    m_impl->m_id      = id;
    m_impl->m_texture = std::move(texture);
}

/// @brief 在设置页或独立窗按本机偏好裁剪同一份头像。
/// @warning UI 每帧渲染，仅使用预先注册的描述符，不修改纹理或图片文件。
void EditorAccountAvatar::draw(float side)
{
    // 资料页的预览只占位，上传及移除沿用各自的独立入口。
    ImGui::Dummy({ side, side });
    drawImage(side);
}

/// @brief 用统一反馈按钮承载工作区的头像，保留原来的矩形或圆形遮罩。
/// @param side 独立头像窗的内容边长。
/// @return 鼠标或键盘激活后的单帧导航请求。
/// @warning UI 每帧只绘制当前预览，点击反馈使用已加载资源。
bool EditorAccountAvatar::drawButton(float side)
{
    // 三种状态的底板都透明，避免在圆形图片外露出方形按钮色。
    constexpr auto transparent = IM_COL32(0, 0, 0, 0);
    ImGui::PushStyleColor(ImGuiCol_Button, transparent);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, transparent);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, transparent);
    const bool clicked =
        FeedbackButton("##WorkspaceCreatorProfile", { side, side });
    ImGui::PopStyleColor(3);
    // 纹理只覆盖按钮区域，按钮仍保有焦点、键盘激活及统一音效。
    drawImage(side);
    if ( ImGui::IsItemHovered() ) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImGui::SetItemTooltip("%s", TR_CACHE("ui.creator.account").data());
    return clicked;
}

/// @brief 按账号偏好将当前头像放入最近提交的布局项。
/// @warning 工作区和资料页每帧共用此绘制，无纹理或文件更新。
void EditorAccountAvatar::drawImage(float side)
{
    const auto min  = ImGui::GetItemRectMin();
    const auto max  = ImGui::GetItemRectMax();
    auto*      draw = ImGui::GetWindowDrawList();
    // 矩形保留主题圆角但限制曲率，窄栏里仍能与半径为半边长的圆形区分。
    // 两种形状只改变绘制遮罩，上传格式和裁剪后的原始头像均保持一致。
    const bool circular = Config::AppConfig::instance().creatorAvatarCircular();
    const auto radius   = side * 0.5F;
    const auto rounding =
        circular ? radius
                 : std::min(ImGui::GetStyle().FrameRounding, side * 0.2F);
    if ( m_impl->m_id != ImTextureID_Invalid ) {
        // 全白调色不改动原图 RGB。保留 ImGui 原有 alpha 混合用于透明边缘。
        draw->AddImageRounded(m_impl->m_id,
                              min,
                              max,
                              ImVec2(0, 0),
                              ImVec2(1, 1),
                              IM_COL32_WHITE,
                              rounding);
    } else {
        // 没有头像或首次上传未完成时保持相同大小，避免下方表单在加载后移动。
        const auto color = ImGui::GetColorU32(ImGuiCol_FrameBg);
        // 占位符也随选择切换，不必先上传图片才看见效果。
        if ( circular )
            draw->AddCircleFilled(
                { min.x + radius, min.y + radius }, radius, color);
        else
            draw->AddRectFilled(min, max, color, rounding);
        // 文字宽高取当前主题字体度量，与尺度变化一起重新居中。
        const auto label = ImGui::CalcTextSize("MMM");
        draw->AddText({ min.x + (side - label.x) * 0.5F,
                        min.y + (side - label.y) * 0.5F },
                      ImGui::GetColorU32(ImGuiCol_TextDisabled),
                      "MMM");
    }
}
}  // namespace MMM::UI
