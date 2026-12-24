#include "BeatmapTools.h"

#include "ChartNoteTool.h"

#include "ProjectMediaTool.h"
#include "Tool.h"

#include <memory>
#include <utility>
#include <vector>

namespace MMM::Mcp
{
/// @brief 构造本服务的多态工具集合，并交给通用注册表。
/// @param chart 提供活动或指定谱面快照；两个谱面工具共用同一个回调对象。
/// @param project 提供授权工程中可见的谱面目录。
/// @param timeline 提供指定谱面的完整节奏或效果数据。
/// @param media 提供资源目录、谱面设置、音频片段和长图导出的领域入口。
/// @param stems 可选的声部工作流，独立于谱面写入。
/// @param notes 可选的定位和 Note 写入能力，宿主不提供时保持旧发现目录。
ToolRegistry makeBeatmapToolRegistry(ChartReader                 chart,
                                     ProjectChartsReader         project,
                                     ChartTimelineReader         timeline,
                                     Editor::ProjectMediaReaders media,
                                     Editor::ProjectStemActions  stems,
                                     Editor::ChartNoteTools      notes,
                                     Editor::ProjectMediaReader  create)
{
    // 共享只发生在实例装配时，请求执行只借用回调，不复制引用计数。
    // 元数据查询和物件查询观察同一个回调状态，包括有状态的测试来源。
    auto chartReader = std::make_shared<const ChartReader>(std::move(chart));
    std::vector<std::unique_ptr<const Tool>> tools;
    // 发现顺序对已有客户端保持稳定，与底层 HTTP 或响应流无关。
    tools.push_back(makeChartContextTool(chartReader));
    tools.push_back(makeChartQueryTool(std::move(chartReader)));
    // 目录与时间线使用独立回调，不通过谱面分页服务间接读取。
    tools.push_back(makeProjectChartsTool(std::move(project)));
    tools.push_back(makeChartTimelineTool(std::move(timeline)));
    // 媒体工具各自持有读取器，与谱面分页和传输状态无关。
    tools.push_back(makeProjectResourcesTool(std::move(media.m_resources)));
    tools.push_back(makeChartSettingsTool(std::move(media.m_settings)));
    tools.push_back(makeAudioStemsTool(std::move(media.m_stems)));
    tools.push_back(makeAudioSliceTool(std::move(media.m_slice)));
    // 未实现导出的宿主保持原有发现目录，不暴露必然不可用的工具。
    if ( media.m_longImage )
        tools.push_back(makeChartLongImageTool(std::move(media.m_longImage)));
    // 任务能力由桌面宿主独立注入。只读协议实例仍保有原有发现集合。
    // 整组能力同时注入后才公开，避免客户端接纳任务后无法查询完成状态。
    // 通过不同实例观察目录，提交和读请求可拥有各自独立的依赖。
    if ( stems.m_models && stems.m_start && stems.m_status ) {
        tools.push_back(makeStemModelsTool(std::move(stems.m_models)));
        tools.push_back(makeStemStartTool(std::move(stems.m_start)));
        tools.push_back(makeStemStatusTool(std::move(stems.m_status)));
    }
    // 缓存能力单独装配，发现时切换工具声明会改变活动分离结果。
    // 同时提供读取与切换，客户端可以先发现可用键，再做有明确目标的变更。
    if ( stems.m_caches && stems.m_selectCache ) {
        tools.push_back(makeStemCacheTool(std::move(stems.m_caches), false));
        tools.push_back(
            makeStemCacheTool(std::move(stems.m_selectCache), true));
    }
    appendChartNoteTools(tools, notes);
    // 仅当编辑器宿主显式接入后台项目事务后才对外公开创建工具。
    if ( create ) tools.push_back(makeChartCreateTool(std::move(create)));
    // 装配后注册表只接收抽象实例，无须理解注入的读模型。
    return ToolRegistry(std::move(tools));
}
}  // namespace MMM::Mcp
