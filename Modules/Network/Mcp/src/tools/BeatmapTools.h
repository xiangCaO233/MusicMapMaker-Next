#pragma once

#include "mcp/Protocol.h"
#include "mcp/ToolRegistry.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ProjectMediaRead.h"

#include <memory>

namespace MMM::Mcp
{
/// @brief 装配桌面编辑器提供的谱面查询与编辑工具。
/// @details 声明顺序即发现顺序，服务和协议测试共用同一入口。
/// @param chart 用于元数据与物件分页的共用领域读取器。
/// @param project 用于查阅项目目录和焦点的独立读取器。
/// @param timeline 用于按类别查询时间轴的独立读取器。
ToolRegistry makeBeatmapToolRegistry(ChartReader                 chart,
                                     ProjectChartsReader         project,
                                     ChartTimelineReader         timeline,
                                     Editor::ProjectMediaReaders media  = {},
                                     Editor::ProjectStemActions  stems  = {},
                                     Editor::ChartNoteTools      notes  = {},
                                     Editor::ProjectMediaReader  create = {});

/// @brief 构造活动谱面上下文工具，同一次实例装配共享回调。
/// @pre reader 由装配器创建并保持非空，内部回调允许为空以报告不可用。
std::unique_ptr<const Tool> makeChartContextTool(
    std::shared_ptr<const ChartReader> reader);

/// @brief 构造谱面物件查询工具，使用与上下文工具相同的回调。
/// @pre 使用装配器提供的非空共享读取对象；执行期间不复制所有权。
std::unique_ptr<const Tool> makeChartQueryTool(
    std::shared_ptr<const ChartReader> reader);

/// @brief 构造只读项目目录工具，接管目录读取回调。
std::unique_ptr<const Tool> makeProjectChartsTool(ProjectChartsReader reader);

/// @brief 构造只读时间线工具，接管时间线读取回调。
std::unique_ptr<const Tool> makeChartTimelineTool(ChartTimelineReader reader);
/// @brief 构造 project_resources 的独立只读工具。
std::unique_ptr<const Tool> makeProjectResourcesTool(
    Editor::ProjectMediaReader reader);

/// @brief 构造 chart_settings 的独立只读工具。
std::unique_ptr<const Tool> makeChartSettingsTool(
    Editor::ProjectMediaReader reader);

/// @brief 构造 audio_list_stems 的独立只读工具。
std::unique_ptr<const Tool> makeAudioStemsTool(
    Editor::ProjectMediaReader reader);

/// @brief 构造 audio_slice 的独立只读工具。
std::unique_ptr<const Tool> makeAudioSliceTool(
    Editor::ProjectMediaReader reader);
/// @brief 构造 chart_export_long_image 的独立只读工具。
std::unique_ptr<const Tool> makeChartLongImageTool(
    Editor::ProjectMediaReader reader);

/// @brief 声部模型目录工具，查询能力独立于提交。
std::unique_ptr<const Tool> makeStemModelsTool(
    Editor::ProjectMediaReader reader);
/// @brief 声部分离提交工具，发现注解反映部署和缓存写入。
std::unique_ptr<const Tool> makeStemStartTool(
    Editor::ProjectMediaReader reader);
/// @brief 通过实例内任务 ID 查询部署或分离阶段。
std::unique_ptr<const Tool> makeStemStatusTool(
    Editor::ProjectMediaReader reader);
}  // namespace MMM::Mcp
