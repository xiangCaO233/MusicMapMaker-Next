#include "BeatmapTools.h"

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
/// @param media 提供资源目录、谱面设置与音频片段的共享领域入口。
ToolRegistry makeBeatmapToolRegistry(ChartReader                 chart,
                                     ProjectChartsReader         project,
                                     ChartTimelineReader         timeline,
                                     Editor::ProjectMediaReaders media)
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
    // 装配后注册表只接收抽象实例，无须理解注入的读模型。
    return ToolRegistry(std::move(tools));
}
}  // namespace MMM::Mcp
