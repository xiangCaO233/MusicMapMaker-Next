#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <string>

namespace MMM::Editor
{
/// @brief 一个只读媒体查询的值结果，脱离项目和音频对象的生命周期。
struct ProjectMediaResult {
    /// @brief 结构化字段；失败时含 error，适配器据此报告工具错误。
    nlohmann::json m_data;
    /// @brief 音频查询成功时携带的完整 WAV；目录类查询留空。
    std::string m_wav;
};

/// @brief 跨入口共享的切片时长上限，避免单次请求占用整首歌的输出缓冲。
inline constexpr double MAX_AUDIO_SLICE_SECONDS = 30.0;

/// @brief 编辑器只读媒体入口。参数与结果以 API 字段为单位组织，二进制单独传递。
using ProjectMediaReader =
    std::function<ProjectMediaResult(const nlohmann::json&)>;

/// @brief 实例装配所需的四个独立读取入口，便于在协议测试中注入固定数据。
struct ProjectMediaReaders {
    /// @brief 项目资源目录。
    ProjectMediaReader m_resources;
    /// @brief 指定谱面的设置。
    ProjectMediaReader m_settings;
    /// @brief 指定主音轨的声部。
    ProjectMediaReader m_stems;
    /// @brief 指定主音轨的音频切片。
    ProjectMediaReader m_slice;
};
}  // namespace MMM::Editor
