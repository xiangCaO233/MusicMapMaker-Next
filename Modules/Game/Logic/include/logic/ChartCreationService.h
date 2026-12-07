#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MMM
{
class Timing;
}

namespace MMM::Logic
{
struct ChartSettingsSnapshot;
struct ProjectUiState;

/// @brief 自动检测生成的首条 BPM 红线，时间位于原声坐标。
/// @details 值来自源音频坐标，不包含播放器、设备或 UI 状态。
struct ChartDetectedTempo {
    double        m_bpm{};       ///< 自动估算的 BPM。
    double        m_offsetMs{};  ///< 原声首拍偏移，可小于零。
    std::uint32_t m_meter{};     ///< 可用时保存每小节拍数。
};

/// @brief 宿主注入的独立音频分析器，不访问或切换当前播放器。
/// @return 不能确定节奏时为空，宿主应保留失败而不是填入缺省 BPM。
using ChartTempoDetector =
    std::optional<ChartDetectedTempo> (*)(const std::filesystem::path&);

/// @brief 在不打开标签的情况下按请求创建并登记谱面。
/// @warning 只供后台工具调用。路径验证和 BPM 分析在会话锁外完成。
/// @param arguments 选择键、覆盖字段以及时间线来源。
/// @param detectTempo 仅在缺少时间线和显式 BPM 时被调用。
/// @return 直接可序列化的创建结果，域失败给出 error 字段。
nlohmann::json createProjectChart(const nlohmann::json& arguments,
                                  ChartTempoDetector    detectTempo);

/// @brief 同一观测获取源谱面基础属性、实际 BGM 和可选的原始 Timing。
/// @warning 可能读取关闭谱面的文件，不能从绘制域调用。
bool readChartCreationSource(std::string_view key, ChartSettingsSnapshot& out,
                             std::vector<Timing>* timings);

/// @brief 从同代目录查找新建谱面在 project_charts 中使用的键。
/// @pre path 由已有创建事务生成，不接受外部调用传入的文件名。
std::string chartCreationProjectKey(const ProjectUiState&        project,
                                    const std::filesystem::path& path);
}  // namespace MMM::Logic
