#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <string>

namespace MMM::UI
{
/// @brief 从已校验的公开谱面提取的加载页摘要，不依赖帖子所属的服务版本。
/// @details 值由文件线程独立持有，交给界面后不再需要保留原谱或临时目录。
struct GalleryChartMetadata {
    /// @brief 固定顺序为曲师、曲名、创作者、谱面版本，空项不占用显示位置。
    std::array<std::string, 4> m_values;

    /// @brief 在展览原有读谱校验期间提取摘要，匿名时不保留作者字符串。
    /// @return 无法打开的谱面返回空，四项均缺失的合法谱面仍返回有效值。
    /// @warning 只能在资产工作线程读取已完成校验的临时文件。
    static std::optional<GalleryChartMetadata> load(
        const std::filesystem::path& chart, bool anonymous);
};

/// @brief 在封面和帖子介绍之间显示非空字段。
/// @warning 只访问当前帖的界面快照，不扫描目录或重新解析文件。
void drawGalleryChartMetadata(const GalleryChartMetadata& metadata, bool zh);
}  // namespace MMM::UI
