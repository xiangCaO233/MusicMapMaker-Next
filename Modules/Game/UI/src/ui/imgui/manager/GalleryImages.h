#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace MMM::Network
{
struct GallerySession;
}

namespace MMM::UI
{
/// @brief 从已发布的楼层或通知中提取按展示顺序排列的图片键。
/// @param field 正文使用 images，引用的原评论使用 targetImages。
/// @return 未提供或不合法的引用不会触发网络访问。
[[nodiscard]] std::vector<std::string> readCommentImageIds(
    const nlohmann::json& entry, const char* field = "images");

/// @brief 解码前的压缩体积上限，同时与下载后处理规模隔离。
/// @details 大图仍可作为资产下载，列表只预览可低成本缩略的图片。
/// 封面读取会分配原始编码缓冲，因此先用文件尺寸检查输入。
inline constexpr std::uintmax_t COVER_FILE_LIMIT = 16 * 1024 * 1024;

/// @brief 一条评论或批注的附件数量必须与展览服务协议一致。
/// @details 上传端重新编码图像，落盘后仍要检查压缩结果的完整大小。
inline constexpr std::size_t MAX_COMMENT_IMAGES = 4;

/// @brief 单张评论图片的压缩字节上限，同样约束源图与重编码结果。
inline constexpr std::size_t COMMENT_IMAGE_FILE_LIMIT = 8U * 1024U * 1024U;

/// @brief 限制单张评论预览的显存占用，放大预览与列表共享该缩图。
inline constexpr int COMMENT_IMAGE_PREVIEW_SIDE = 640;

/// @brief 由后台解码的封面缩略图，上传阶段后可释放像素。
/// @details 像素使用逐行 RGBA 交错排列，包含透明度并适用于 Vulkan 纹理。
/// 空缓冲表示失败，不把解码器内部地址或错误状态转移到 GPU。
struct CoverPixels {
    /// @brief 线性 RGBA 缓冲，最长边由用途明确限制。
    std::vector<unsigned char> m_pixels;
    /// @brief 宽度独立缩放，保留原图宽高比例。
    int m_width = 0;
    /// @brief 有效结果总是正高度。
    int m_height = 0;
};

/// @brief 预检过的附件，预览与上传都使用同一份重编码结果。
struct CommentImageDraft {
    /// @brief 后台根据净化后内容计算的缓存键。
    std::string m_key;
    /// @brief 不含源文件元数据的 PNG 或 GIF；不保存源文件名和路径。
    std::vector<unsigned char> m_bytes;
};

/// @brief 提交时共享只读附件，允许原草稿在传输失败后重试。
using CommentImageDraftPtr = std::shared_ptr<const CommentImageDraft>;

/// @brief 从内存预检并净化静态图或 GIF，失败时返回空指针。
/// @warning 在后台调用，图片解码及内容摘要都不进入渲染线程。
[[nodiscard]] CommentImageDraftPtr prepareCommentImage(
    std::span<const unsigned char> source);

/// @brief 在后台读取大小有界的本地图像文件。
/// @param path 由系统选择器授权或由已发布资产下载到的临时文件。
/// @param limit 允许的压缩文件尺寸，调用方按用途收紧预算。
/// @return 完整编码数据，不成功时为空。
[[nodiscard]] std::vector<unsigned char> readGalleryImageFile(
    const std::filesystem::path& path, std::uintmax_t limit);

/// @brief 解码展览位图并等比缩小，只有后台线程可调用。
/// @param source 大小有界的完整图像编码。
/// @param maxDimension 源图单边上限，和总像素上限一起检查。
/// @param outputSide 显示位图的最大单边尺寸，头像、封面与评论各自选择。
/// @return 独占的 RGBA 字节缓冲；无效输入返回空缓冲。
[[nodiscard]] CoverPixels decodeGalleryImage(
    std::span<const unsigned char> source, int maxDimension = 8192,
    int outputSide = 320);

/// @brief 暂存并上传当前评论中已经通过预检的图片。
/// @param session 冻结的账号和展览服务入口。
/// @param drafts 由主线程保存、提交任务独享的图片列表。
/// @param temporaryRoot 保存已验证中间文件的独占目录，由调用方回收。
/// @return 成功返回已确认的图片资产数组，失败返回错误对象。
/// @warning 含磁盘 I/O 及网络访问，只在文件线程调用。
[[nodiscard]] nlohmann::json uploadCommentImages(
    const Network::GallerySession&        session,
    std::span<const CommentImageDraftPtr> drafts,
    const std::filesystem::path&          temporaryRoot);
}  // namespace MMM::UI
