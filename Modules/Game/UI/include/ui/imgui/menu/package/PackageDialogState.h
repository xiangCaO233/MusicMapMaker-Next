#pragma once

#include "common/LogicCommands.h"
#include "mmm/beatmap/MalodyMode.h"
#include "mmm/metadata/BaseMapMeta.h"
#include "mmm/project/PackageFileTypes.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace MMM::UI
{

/// @brief 打包候选文件条目。
struct PackageCandidateFile {
    /// @brief 项目相对路径，使用 UTF-8 编码和通用分隔符。
    std::string relativePath;

    /// @brief 用户界面显示的资源分类名称。
    std::string typeLabel;

    /// @brief 打包资源分类，用于区分谱面与可被谱面绑定的资源。
    PackageResourceType resourceType{ PackageResourceType::Beatmap };

    /// @brief 是否将该文件写入最终包；候选构建后按前台画布策略初始化。
    bool selected{ false };

    /// @brief 选中该谱面时必须一起打包的资源相对路径列表。
    std::vector<std::string> dependencyRelativePaths;

    /// @brief 已选谱面建议携带的覆盖音效，没有候选时不计入缺件。
    std::vector<std::string> optionalDependencyRelativePaths;

    /// @brief 当前是否有选中谱面建议携带本资源。
    /// @note 用于识别首次选中，避免每次刷新依赖都覆盖用户的取消操作。
    bool suggestedBySelectedBeatmaps{ false };

    /// @brief 当前格式候选列表中找不到的谱面依赖资源路径。
    std::vector<std::string> missingDependencyRelativePaths;

    /// @brief 当前文件被多少个已选中谱面依赖；大于 0 时不可取消。
    uint32_t requiredBySelectedBeatmaps{ 0 };

    /// @brief 谱面是否含 Flick/折线，决定是否显示 MCZ 上架 mode_ext 选项。
    bool hasStoreModeExtEligibleElements{ false };

    /// @brief 谱面默认 Main 音频是否为非 OGG，决定原点对齐选项是否可用。
    bool hasNonOggMainAudio{ false };
};

/// @brief 打包转换前临时编辑的目标谱面元数据。
struct PackageBeatmapMetadataEdit {
    /// @brief 项目相对谱面路径，使用 UTF-8 编码和通用分隔符。
    std::string relativePath;

    /// @brief 当前编辑中的基础谱面元数据。
    BaseMapMeta baseMeta;

    /// @brief 目标谱面标题输入缓存。
    std::array<char, 192> titleBuffer{};

    /// @brief 目标谱面原标题输入缓存。
    std::array<char, 192> titleUnicodeBuffer{};

    /// @brief 目标谱面艺术家输入缓存。
    std::array<char, 192> artistBuffer{};

    /// @brief 目标谱面原艺术家输入缓存。
    std::array<char, 192> artistUnicodeBuffer{};

    /// @brief 目标谱面谱师输入缓存。
    std::array<char, 192> creatorBuffer{};

    /// @brief 目标谱面难度名输入缓存。
    std::array<char, 192> versionBuffer{};
};

/// @brief 主菜单打包流程的全部 UI 状态。
struct PackageDialogState {
    /// @brief 候选扫描与后续导出都绑定打开打包流程时的工程实例。
    std::uint64_t projectGeneration{};
    /// @brief 是否在下一帧打开打包格式选择弹窗。
    bool showFormatPicker{ false };

    /// @brief 打包格式选择弹窗当前是否保持打开。
    bool formatPickerOpen{ false };

    /// @brief 是否显示打包文件复选列表窗口。
    bool showFileSelectionWindow{ false };

    /// @brief 是否在下一帧打开打包文件复选列表弹窗。
    bool openFileSelectionWindow{ false };

    /// @brief 是否显示打包前目标谱面元数据补充窗口。
    bool showBeatmapMetadataWindow{ false };

    /// @brief 是否等待显示 Key 模式自动转换兼容性警告。
    bool showMalodyCompatibilityWarning{ false };

    /// @brief 当前打包目标格式。
    PackageFileType selectedFileType{ PackageFileType::Osz };

    /// @brief MCZ 包内谱面统一使用的 Malody 模式。
    MalodyMode selectedMalodyMode{ MalodyMode::Slide };

    /// @brief BMS 首拍对齐始终选中一种策略，点击另一项只切换策略。
    /// @note 不使用可空值或两个布尔值，避免出现全选或全不选。
    BmsPackageAlignmentMode bmsAlignmentMode{
        BmsPackageAlignmentMode::ShiftEvents
    };

    /// @brief 本次打包是否显式进行有损 MyO2 网格吸附。
    /// @note 默认保留原精度，避免密集变速被吸附合并后累计偏移。
    bool m_bmsMyO2Grid{ false };

    /// @brief 当前打包格式下可选择的候选文件。
    std::vector<PackageCandidateFile> candidateFiles;

    /// @brief 等待输出路径确认的已选项目相对文件路径。
    std::vector<std::string> pendingRelativePaths;

    /// @brief 同一批已选路径中允许缺失的子集，不能跨批复用。
    std::vector<std::string> pendingOptionalPaths;

    /// @brief 重算谱面依赖，必需文件锁定，软引用只建议勾选。
    /// @warning 仅候选变化时调用，纯内存操作，不访问文件系统。
    void syncDependencies();

    /// @brief 在打开输出对话框前冻结同一时刻的选择和依赖强度。
    void freezeSelection();

    /// @brief 等待打包命令使用的元数据覆盖项。
    std::vector<Logic::PackageBeatmapMetadataOverride> pendingMetadataOverrides;

    /// @brief 打包前正在编辑的目标谱面元数据项。
    std::vector<PackageBeatmapMetadataEdit> beatmapMetadataEdits;

    /// @brief 是否将打包转换产物保存回项目目录。
    bool saveConvertedBeatmapsToProject{ false };

    /// @brief MCZ 打包时是否额外在包内写入旧皮肤兼容的 IMD 谱面。
    bool includeLegacyImdBeatmaps{ false };

    /// @brief MCZ 打包时是否删除 Main 音轨自动采样的 vol 字段。
    bool stripMainAudioVolumeFromMalodyExport{ false };

    /// @brief MCZ 打包时是否把非 OGG Main 音频和首 BPM 红线对齐到原点。
    bool alignNonOggMainAudioToOrigin{ false };

    /// @brief 用户是否已在本次打包流程中手动修改非 OGG 音频对齐选项。
    bool alignNonOggMainAudioUserOverridden{ false };

    /// @brief 本次打包流程中用户最近一次手动选择的非 OGG 音频对齐值。
    bool alignNonOggMainAudioUserValue{ false };
};

}  // namespace MMM::UI
