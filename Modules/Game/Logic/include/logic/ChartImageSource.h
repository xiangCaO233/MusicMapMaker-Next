#pragma once

#include "config/EditorConfig.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/ecs/components/TimelineComponent.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::Logic
{
/// @brief 长图绘制所需的独立值快照，不拥有会话、模型或 ECS 实体。
/// @details 时间统一为秒；折线只保存根组件及其完整内嵌节点。
/// 取得快照后可在会话锁外计算边界、准备画布和编码图像。
struct ChartImageSource {
    /// @brief 正式玩家轨数，不包含草稿区与 BGM 轨。
    int m_lanes{ 0 };
    /// @brief 没有有效 BPM 锚点时使用的谱面首选 BPM。
    double m_defaultBpm{ 120.0 };
    /// @brief 正式根物件，包含尚未保存的长条与完整折线路径。
    std::vector<NoteComponent> m_notes;
    /// @brief 同次捕获的 BPM 组件，保留元数据与原生插值定义。
    std::vector<TimelineComponent> m_tempos;
    /// @brief 实时来源采用会话生效配置，关闭谱面采用编辑器配置快照。
    Config::EditorConfig m_config;
    /// @brief 显式选择时原样返回项目目录键，焦点读取时为空。
    std::string m_projectKey;
    /// @brief 来源类别，仅为 session 或 file。
    std::string m_source;
    /// @brief 实时来源为画布标识，关闭谱面为项目目录键。
    std::string m_chartId;
};

/// @brief 读取焦点或项目目录指定谱面的整谱长图输入，不改变焦点或保存文件。
/// @param projectKey 空值表示焦点；非空值必须来自当前项目谱面目录。
/// @return 无可读谱面、来源禁止导出或编辑器忙碌时返回空。
/// @details 已打开谱面始终读取内存；读取失败不能回退到旧磁盘副本。
/// 展览原谱、临时对比和协作离线只读会话不能作为导出来源。
/// @warning 显式低频导出调用，尝试会话锁失败立即返回；完整物件复制有整谱成本。
std::optional<ChartImageSource> readChartImageSource(
    std::string_view projectKey);
}  // namespace MMM::Logic
