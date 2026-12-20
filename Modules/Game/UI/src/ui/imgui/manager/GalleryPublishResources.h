#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace MMM
{
class BeatMap;
class Project;
}  // namespace MMM

namespace MMM::UI
{

/// @brief 展览上传项，同时保留本机来源和供浏览端还原的相对路径。
struct GalleryCompanion {
    /// @brief 只在文件线程打开的本机文件。
    std::filesystem::path m_source;
    /// @brief 要写入协议清单的展览内相对路径。
    std::filesystem::path m_name;
    /// @brief 是否可登记为音频资源。
    bool m_audio{};
    /// @brief 是否属于此谱面的主音轨。
    bool m_main{};

    /// @brief 仅作谱面音效覆盖的附件在传输预检时允许缺失。
    /// 同一路径还有显式用途时以显式引用为准。
    bool m_optional{};
};

/// @brief 预检结果和匿名导出所需的资源映射。
struct GalleryPublishResources {
    /// @brief 原谱的展览相对路径。IMD 必须保留文件名及相邻资源。
    std::filesystem::path m_chartName;
    /// @brief 已收集的图像，可直接复用为列表封面。
    std::filesystem::path m_cover;
    /// @brief 已定位且仍存在的配套文件。
    std::vector<GalleryCompanion> m_assets;
    /// @brief 缺失主音轨的关联名，便于补选正确文件。
    std::vector<std::string> m_missingMain;
    /// @brief 用于将匿名 MMM 副本的旧路径和项目资源 ID 转成展览路径。
    std::unordered_map<std::string, std::string> m_references;
    /// @brief 存在至少一项能作为主音轨的资源。
    bool m_hasMain{};
    /// @brief 同一清单路径被两个不同文件占用。
    bool m_conflictingPaths{};
};

/// @brief 检查文件是否满足封面上传的后缀和体积限制。
/// @warning 在工作线程调用，文件大小需访问磁盘。
[[nodiscard]] bool canUploadGalleryCover(const std::filesystem::path& path);

/// @brief 按保存谱面的引用及当前项目快照收集待上传文件。
/// @warning 涉及文件探测、路径归一化和谱面引用扫描，只能在文件线程调用。
/// @param project 项目内谱面使用同代项目索引，外部文件传空。
/// @param selected 用户单独选择的资源，可位于项目外。
/// @param replacement 用户补选的单个主音轨，用于唯一缺失引用或 IMD 的隐式音轨。
[[nodiscard]] GalleryPublishResources resolveGalleryPublishResources(
    const BeatMap& map, const std::filesystem::path& chart,
    const Project* project, const std::vector<std::filesystem::path>& selected,
    const std::filesystem::path& replacement);

/// @brief 把派生的 MMM 副本改为使用展览内资源路径。
/// @note 原谱字节不参与改写；该函数仅作用于上传任务持有的独立副本。
void bindGalleryProjectionResources(BeatMap&                       map,
                                    const GalleryPublishResources& resources);

}  // namespace MMM::UI
