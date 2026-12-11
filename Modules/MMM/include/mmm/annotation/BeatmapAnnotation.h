#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace MMM
{

/// @brief 单条批注 Markdown 正文允许的最大 UTF-8 字节数。
inline constexpr std::size_t MAX_BEATMAP_ANNOTATION_CONTENT_BYTES = 8192U;

/// @brief 图片附件的原始文件上限，预留协作操作帧的序列化空间。
inline constexpr std::size_t MAX_BEATMAP_ANNOTATION_IMAGE_BYTES = 512U * 1024U;

/// @brief 正文与附件的版本化分隔符。
inline constexpr std::string_view BEATMAP_ANNOTATION_IMAGE_TAIL =
    "\n\n<!--mmm-annotation-image:v1:";

/// @brief Markdown 图片的内部地址前缀，永远不作为网络地址解析。
inline constexpr std::string_view BEATMAP_ANNOTATION_IMAGE_SCHEME =
    "mmm-annotation-image:";

/// @brief 单条批注的序列化最坏长度，包含一张有界图片和校验身份。
inline constexpr std::size_t MAX_BEATMAP_ANNOTATION_SERIALIZED_BYTES =
    MAX_BEATMAP_ANNOTATION_CONTENT_BYTES +
    ((MAX_BEATMAP_ANNOTATION_IMAGE_BYTES + 2U) / 3U) * 4U + 256U;

/// @brief 返回可见 Markdown，跳过专为保存和协作附带的附件字节。
/// @warning 可见 UI 热路径，最多扫描普通正文及固定图片引用的长度。
[[nodiscard]] inline std::string_view beatmapAnnotationMarkdown(
    std::string_view text)
{
    const auto header =
        text.substr(0, MAX_BEATMAP_ANNOTATION_CONTENT_BYTES + 128U);
    return text.substr(0, header.find(BEATMAP_ANNOTATION_IMAGE_TAIL));
}

/// @brief 验证普通文本或带版本化图片附件的批注结构上限。
/// @details 图片字节的编码与摘要在解码缓存中验证，文件和协作入口只检查结构。
[[nodiscard]] inline bool validBeatmapAnnotationContent(std::string_view text)
{
    if ( text.empty() || text.size() > MAX_BEATMAP_ANNOTATION_SERIALIZED_BYTES )
        return false;
    const auto visible = beatmapAnnotationMarkdown(text);
    if ( visible.size() == text.size() )
        return text.size() <= MAX_BEATMAP_ANNOTATION_CONTENT_BYTES &&
               text.find('\0') == std::string_view::npos;
    // 尾部只允许经过固定协议前缀引用，数据本身不会交给可点击链接解析器。
    const auto packet =
        text.substr(visible.size() + BEATMAP_ANNOTATION_IMAGE_TAIL.size());
    return visible.find(BEATMAP_ANNOTATION_IMAGE_SCHEME) !=
               std::string_view::npos &&
           visible.find('\0') == std::string_view::npos &&
           packet.size() > 68U && packet[64] == ':' && packet.ends_with("-->");
}


/// @brief 单张谱面允许保存的批注数量上限。
inline constexpr std::size_t MAX_BEATMAP_ANNOTATION_COUNT = 4096U;

/// @brief 批注及目标稳定标识允许的最大字节数。
inline constexpr std::size_t MAX_BEATMAP_ANNOTATION_ID_BYTES = 128U;

/// @brief 批注人 Creator 名称允许的最大 UTF-8 字节数。
inline constexpr std::size_t MAX_BEATMAP_ANNOTATION_AUTHOR_BYTES = 192U;

/// @brief 批注所依附的谱面位置类型。
enum class BeatmapAnnotationTargetKind : std::uint8_t {
    /// @brief 独立时间戳，不依附具体物件。
    TIMESTAMP,

    /// @brief 玩家轨道中的普通、长条、滑键或折线物件。
    PLAYER_OBJECT,

    /// @brief BGM 区中的自动采样物件。
    AUDIO_SAMPLE,
};

/// @brief 可同步、可持久化的单条谱面批注。
struct BeatmapAnnotation {
    /// @brief 批注自身的稳定协作标识。
    std::string m_id;

    /// @brief 批注所依附的位置类型。
    BeatmapAnnotationTargetKind m_targetKind{
        BeatmapAnnotationTargetKind::TIMESTAMP
    };

    /// @brief 物件目标的稳定协作标识；时间戳批注为空。
    std::string m_targetId;

    /// @brief 目标缺失时的回退时间，单位毫秒。
    double m_timestamp{ 0.0 };

    /// @brief 创建批注时记录的 Creator 名称。
    std::string m_author;

    /// @brief 批注的 Markdown 正文。
    std::string m_content;

    /// @brief 比较两条批注的全部持久化字段。
    bool operator==(const BeatmapAnnotation&) const = default;
};

}  // namespace MMM
