#pragma once

#include "audio/StemAudition.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace MMM::Audio
{
/// @brief 保存分离任务起点的源文件身份，以免结果关联到中途被替换的文件。
struct StemSourceIdentity {
    /// @brief 解析链接后的绝对 UTF-8 路径。
    std::string path;
    /// @brief 原音频文件大小。
    std::uintmax_t size{};
    /// @brief 以本机文件系统时钟表达的原音频修改时间。
    std::string modified;

    bool operator==(const StemSourceIdentity&) const = default;
};

/// @brief 单个主音轨的本机缓存状态，包含已发布和旧代次的文件。
struct StemPlaybackCacheInfo {
    /// @brief 稳定模型键。空键代表升级前未标记模型的缓存。
    std::string modelKey;
    /// @brief 分离时记录的模型显示名。
    std::string modelName;
    /// @brief 可在文件管理器中定位的 UTF-8 绝对路径。
    std::string directory;
    /// @brief 缓存内所有常规文件的字节数，不计算链接目标。
    std::uintmax_t bytes{};
    /// @brief 清单匹配当前原曲版本时允许尝试恢复。
    bool reusable{};
};

/// @brief 从模型路径和声部计划生成安全的目录键。
[[nodiscard]] std::string makeStemCacheModelKey(std::string_view modelIdentity);

/// @brief 查询指定主轨各模型的缓存路径和文件总大小。
/// @warning 后台目录遍历；源不可读或统计失败时返回空。
[[nodiscard]] std::optional<std::vector<StemPlaybackCacheInfo>>
readStemPlaybackCache(const std::string& filePath);

/// @brief 清除一个模型的所有代次，返回该模型是否原本被选中。
/// @warning 后台文件操作；旧格式使用空模型键。
[[nodiscard]] std::expected<bool, std::error_code> removeStemPlaybackCache(
    const std::string& filePath, std::string_view modelKey);

/// @brief 查询稳定路径及轻量文件版本，文件缺失时返回空。
/// @warning 后台文件操作；不得在渲染或音频回调调用。
[[nodiscard]] std::optional<StemSourceIdentity> readStemSourceIdentity(
    const std::string& filePath);

/// @brief 发布一组已解码验证的 WAV 和初始调音台，返回本代调音台配置路径。
/// @warning 后台全文件复制。当前指针最后提交，失败不会覆盖上一组完整产物。
[[nodiscard]] std::filesystem::path storeStemPlaybackResult(
    const StemSourceIdentity& identity, std::span<const std::string> files,
    const StemPlaybackMix& mix, std::stop_token stop = {});

/// @brief 从新一代已保存的 WAV 建立子来源，并恢复各层分离结果。
/// @warning 文件与解码操作。只在构造未发布的快照时调用，禁止实时访问磁盘。
void attachStemPlaybackBranches(StemPlaybackMix& mix,
                                ice::ThreadPool& decodePool);

/// @brief 已解析的原曲或某一代次的声部输入。
struct StemPlaybackTarget {
    /// @brief 实际源 WAV 或原曲，来自已授权的根或父快照。
    std::string path;
    /// @brief 持有对应源对象，允许后台读取、分离或切换缓存。
    std::shared_ptr<StemPlaybackSource> source;
    /// @brief 按根到直接父级排列，提交任务时冻结分支所依附的缓存。
    std::vector<std::shared_ptr<StemPlaybackSource>> parents;
};

/// @brief 从已校验的主音轨逐级匹配父代次发出的子键。
/// @warning 低频后台入口。可恢复磁盘缓存，解码池必须和调用线程分离。
[[nodiscard]] std::optional<StemPlaybackTarget> findStemPlaybackTarget(
    const std::string& root, std::span<const std::string> keys,
    ice::ThreadPool& decodePool);

/// @brief 锁住目标祖先并复核各指针仍为其活动子级；目标自身由具体事务锁定。
/// @warning 后台调用。锁定始终按根到叶的顺序，不等待竞争或被切换的祖先。
[[nodiscard]] std::optional<std::vector<std::unique_lock<std::mutex>>>
tryLockStemPlaybackAncestors(const StemPlaybackTarget& target);

/// @brief 加载同一源版本已保存的分轨与调音台，无有效产物则返回空。
/// @warning 后台文件与解码任务；decodePool 必须与执行本函数的池分离。
[[nodiscard]] std::optional<StemPlaybackMix> loadStoredStemPlayback(
    const std::string& filePath, ice::ThreadPool& decodePool,
    std::optional<std::string_view> modelKey = std::nullopt);

/// @brief 保存当前所选模型，重开时恢复其缓存及调音台。
/// @warning 后台文件操作；已经删除的代次不可被重新设为当前结果。
[[nodiscard]] bool selectStoredStemPlayback(const std::string&     filePath,
                                            const StemPlaybackMix& mix);

/// @brief 原子更新指定分轨代次的调音台配置。
/// @warning 仅后台文件任务调用；不存在的结果路径不会被重新创建。
[[nodiscard]] bool storeStemPlaybackSettings(const StemPlaybackMix& mix);
}  // namespace MMM::Audio
