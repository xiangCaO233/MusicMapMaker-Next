#pragma once

#include "mmm/annotation/BeatmapAnnotation.h"
#include "mmm/editor/ProjectMediaRead.h"
#include "mmm/metadata/BaseMapMeta.h"
#include "mmm/metadata/MapMetadata.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::Logic
{
/// @brief BGM 音轨和自动采样共用的最小读模型。
/// @details 在会话锁内只复制可按值使用的字段。扩展元数据由写入动作保留。
struct ChartAudioPlacement {
    /// @brief 资源 ID 或旧格式保存的文件引用。
    std::string m_reference;
    /// @brief 谱面锚点秒数。
    double m_timeSeconds{};
    /// @brief 相对锚点的有符号毫秒偏移。
    std::int64_t m_offsetMs{};
    /// @brief 与编辑器一致的从零开始的统一轨道索引。
    std::uint32_t m_track{};
    /// @brief 物件的线性播放增益。
    float m_gain{};
    /// @brief 可编辑会话的稳定采样 ID；关闭谱面时为空。
    std::string m_sampleId{};
};

/// @brief 已脱离谱面会话的设置和音频绑定。
struct ChartSettingsSnapshot {
    /// @brief 项目目录发出的当前代次键。
    std::string m_projectKey;
    /// @brief 打开时从活动会话读取，否则来自保存文件。
    std::string_view m_source;
    /// @brief 打开的谱面身份与修订；与下方采样来自同一持锁快照。
    std::string m_chartId;
    /// @brief 同一编辑器进程内的谱面打开代次，用于废弃旧编辑计划。
    std::string m_generation;
    /// @brief 关闭谱面只读文件，不提供可提交的基线修订。
    std::optional<std::uint64_t> m_revision;
    /// @brief 实时会话的项目草稿轨数，不从原生谱面文件推断。
    std::optional<int> m_draftLaneCount;
    /// @brief 通用设置。
    BaseMapMeta m_base;
    /// @brief 来源专有字段。
    MapMetadata m_extra;
    /// @brief 自动采样的位置与引用，调用方在锁外解析项目资源。
    std::vector<ChartAudioPlacement> m_audio;
    /// @brief 原生谱面级批注，和音符组件自己的批注分开管理。
    /// @note 持锁复制完整值，释放会话后才能序列化 Markdown 正文。
    std::vector<BeatmapAnnotation> m_annotations;
};

/// @brief 按项目目录键读取打开或关闭谱面的元数据。
std::optional<ChartSettingsSnapshot> readSelectedChartSettings(
    std::string_view key);

/// @brief 在尝试锁下取得指定已打开谱面的实时设置；加载中或忙碌时为空。
std::optional<ChartSettingsSnapshot> readOpenChartSettings(
    std::string_view chartId);

/// @brief 在后台读取当前项目的登记音频和项目文件。
Editor::ProjectMediaResult readProjectResources(
    const nlohmann::json& arguments);

/// @brief 合并谱面设置与当前项目主音轨登记，返回稳定引用。
Editor::ProjectMediaResult readChartSettings(const nlohmann::json& arguments);

struct ProjectUiState;
struct MainAudioResourceIdentity {
    std::string m_id;    ///< 收录的主音轨 ID。
    std::string m_path;  ///< 收录时的相对路径。
};

/// @brief 还原本次目录键所代表的唯一主音轨登记项。
std::optional<MainAudioResourceIdentity> readMainAudioResourceIdentity(
    const ProjectUiState& project, std::string_view key);

/// @brief 从指定工程中解析可读取的主音轨，键只能匹配当前代次的登记项。
std::filesystem::path resolveProjectMainAudio(const ProjectUiState& project,
                                              std::string_view      key);

/// @brief 解析工具传入的层级键数组。省略时选择主音轨，格式错误时为空。
std::optional<std::vector<std::string>> parseProjectStemPath(
    const nlohmann::json& arguments);

/// @brief 查询当前节点可用的历史模型缓存，不公开本机路径。
Editor::ProjectMediaResult readAudioStemCaches(const nlohmann::json& arguments);

/// @brief 在当前节点重新载入所选缓存及其子树，启用分轨播放。
Editor::ProjectMediaResult selectAudioStemCache(
    const nlohmann::json& arguments);

/// @brief 读取指定主音轨在音频管理器中的当前分离结果。
Editor::ProjectMediaResult readAudioStems(const nlohmann::json& arguments);

/// @brief 以原音频时间轴读取原声或声部组合，返回有界 WAV。
Editor::ProjectMediaResult readAudioSlice(const nlohmann::json& arguments);
}  // namespace MMM::Logic
