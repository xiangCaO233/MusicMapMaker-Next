#pragma once

#include "logic/ProjectCommandResults.h"
#include "logic/ProjectResourceTypes.h"
#include "logic/ProjectTypes.h"


#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MMM
{
class BeatMap;
class Project;
}  // namespace MMM

namespace MMM::Logic
{
struct CmdCreateBeatmap;
struct CmdImportAudio;
struct CmdRemoveAudioResource;
struct CmdRemoveBeatmap;
struct CmdUpdateAudioResource;


/// @brief 处理项目级资源命令的低频服务。
class ProjectCommandService
{
public:
    /// @brief 保留原嵌套类型名，兼容现有项目命令调用方。
    using AudioRegistrationRequest = MMM::Logic::AudioRegistrationRequest;

    /// @brief 保留原服务结果类型名，数据定义与服务实现分离。
    using CreateBeatmapResult = MMM::Logic::CreateBeatmapResult;

    /// @brief 保留原服务结果类型名，数据定义与服务实现分离。
    using ImportAudioResult = MMM::Logic::ImportAudioResult;

    /// @brief 保留原服务结果类型名，数据定义与服务实现分离。
    using UpdateAudioResourceResult = MMM::Logic::UpdateAudioResourceResult;

    /// @brief 保留原服务结果类型名，数据定义与服务实现分离。
    using RemoveAudioResourceResult = MMM::Logic::RemoveAudioResourceResult;

    /// @brief 保留原服务结果类型名，数据定义与服务实现分离。
    using ProjectMutationResult = MMM::Logic::ProjectMutationResult;

    /// @brief 创建谱面文件并登记到项目资源列表。
    /// @param project 当前打开的项目。
    /// @param cmd 新建谱面命令。
    /// @return 新建谱面的处理结果。
    CreateBeatmapResult createBeatmap(Project&                project,
                                      const CmdCreateBeatmap& cmd) const;

    /// @brief 使用调用方已冻结的默认作者创建谱面，供后台事务使用。
    /// @param project 已串行化的当前项目。
    /// @param cmd 新建谱面命令。
    /// @param defaultCreator 作者缺省时的值。空值允许保存未署名谱面。
    /// @return 与普通创建路径相同的持久化结果。
    CreateBeatmapResult createBeatmap(Project&                project,
                                      const CmdCreateBeatmap& cmd,
                                      std::string_view defaultCreator) const;

    /// @brief 导入音频文件并登记到项目资源列表。
    /// @param project 当前打开的项目。
    /// @param cmd 导入音频命令。
    /// @return 导入音频的处理结果。
    ImportAudioResult importAudio(Project&              project,
                                  const CmdImportAudio& cmd) const;

    /// @brief 登记已经复制或验证的工程内主音频；不探测媒体或访问文件系统。
    /// @param project 调用方在持有会话锁时独占编辑的工程。
    /// @param relative 文件池确认的真实工程相对路径。
    /// @return 主音频 ID；同路径已登记为其它类型时为空。
    /// @note 调用方在成功后发布和保存更新后的工程资源表。
    static std::string registerPreparedMainAudio(
        Project& project, const std::filesystem::path& relative);

    /// @brief 将单个谱面文件同步到项目谱面列表。
    /// @param project 当前打开的项目。
    /// @param mapPath 需要同步的谱面文件路径。
    /// @return 项目谱面列表是否发生变化。
    ProjectMutationResult syncProjectWithFile(
        Project& project, const std::filesystem::path& mapPath) const;

    /// @brief 更新项目内谱面条目的文件路径关联。
    /// @param project 当前打开的项目。
    /// @param oldPath 旧谱面路径。
    /// @param newPath 新谱面路径。
    /// @return 项目谱面列表是否发生变化。
    ProjectMutationResult updateBeatmapFilePath(
        Project& project, const std::filesystem::path& oldPath,
        const std::filesystem::path& newPath) const;

    /// @brief 更新音频资源类型。
    /// @param project 当前打开的项目。
    /// @param cmd 更新音频资源命令。
    /// @param openBeatmapReferences 已同步的打开会话内存谱面引用。
    /// @return 更新音频资源的处理结果。
    UpdateAudioResourceResult updateAudioResource(
        Project& project, const CmdUpdateAudioResource& cmd,
        const std::vector<BeatmapAudioReference>& openBeatmapReferences = {})
        const;

    /// @brief 从项目中删除音频资源并清理谱面引用。
    /// @param project 当前打开的项目。
    /// @param cmd 删除音频资源命令。
    /// @param openBeatmapReferences 已同步的打开会话内存谱面引用。
    /// @return 删除音频资源的处理结果。
    RemoveAudioResourceResult removeAudioResource(
        Project& project, const CmdRemoveAudioResource& cmd,
        const std::vector<BeatmapAudioReference>& openBeatmapReferences = {})
        const;

    /// @brief 从项目谱面列表中删除谱面。
    /// @param project 当前打开的项目。
    /// @param cmd 删除谱面命令。
    /// @return 项目谱面列表是否发生变化。
    ProjectMutationResult removeBeatmap(Project&                project,
                                        const CmdRemoveBeatmap& cmd) const;

private:
    /// @brief 规范化项目相对路径，用于稳定比较排除列表。
    /// @param path UTF-8 编码的项目相对路径。
    /// @return 规范化后的 UTF-8 项目相对路径。
    static std::string normalizeProjectRelativePath(const std::string& path);

    /// @brief 判断路径是否存在于排除列表中。
    /// @param excludedPaths 项目排除列表。
    /// @param path 需要检查的 UTF-8 项目相对路径。
    /// @return 路径已被排除时返回 true。
    static bool containsExcludedPath(
        const std::vector<std::string>& excludedPaths, const std::string& path);

    /// @brief 将路径加入排除列表。
    /// @param excludedPaths 项目排除列表。
    /// @param path 需要加入的 UTF-8 项目相对路径。
    /// @return 排除列表发生变化时返回 true。
    static bool addExcludedPath(std::vector<std::string>& excludedPaths,
                                const std::string&        path);

    /// @brief 从排除列表移除路径。
    /// @param excludedPaths 项目排除列表。
    /// @param path 需要移除的 UTF-8 项目相对路径。
    /// @return 排除列表发生变化时返回 true。
    static bool removeExcludedPath(std::vector<std::string>& excludedPaths,
                                   const std::string&        path);

    /// @brief 解析项目持久化路径为可访问的文件系统路径。
    /// @param project 路径所属项目。
    /// @param path 项目相对路径或绝对路径。
    /// @return 规范化后的文件系统路径。
    static std::filesystem::path resolveProjectPath(
        const Project& project, const std::filesystem::path& path);

    /// @brief 将文件系统路径转换为项目相对路径。
    /// @param project 路径所属项目。
    /// @param path 需要转换的文件系统路径。
    /// @return 项目相对路径；失败时退回文件名。
    static std::filesystem::path makeProjectRelativePath(
        const Project& project, const std::filesystem::path& path);

    /// @brief 在项目根目录和谱面目录之间解析元数据资源路径。
    /// @param project 路径所属项目。
    /// @param mapDirectory 谱面文件所在目录。
    /// @param path 元数据中记录的资源路径。
    /// @param preferProjectRoot 是否优先按项目根目录解析。
    /// @return 可访问优先的规范化资源路径。
    static std::filesystem::path resolveMetadataResourcePath(
        const Project& project, const std::filesystem::path& mapDirectory,
        const std::filesystem::path& path, bool preferProjectRoot);

    /// @brief 将谱面元数据中的长期资源路径规范化为项目相对路径。
    /// @param beatMap 需要规范化元数据路径的谱面。
    /// @param project 谱面所属项目。
    static void normalizeBeatmapMetadataPathsForProject(BeatMap&       beatMap,
                                                        const Project& project);

    /// @brief 创建默认音轨配置。
    /// @return 默认音轨配置。
    static AudioTrackConfig makeDefaultAudioConfig();
};

}  // namespace MMM::Logic
