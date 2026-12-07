#pragma once

#include "mmm/editor/ChartRead.h"
#include "mmm/editor/ChartTimeline.h"
#include "mmm/editor/ProjectChartCatalog.h"

#include <optional>

namespace MMM
{
enum class NoteType;
}

namespace MMM::Logic
{
class BeatmapSession;
class EditorEngine;

/// @brief 查找此代打开的目标会话，复用读取 API 的代次定义。
/// @pre 调用者持有 engine 的会话锁；返回指针只可在该锁内用于提交命令。
BeatmapSession* openChartNoteTarget(const EditorEngine& engine,
                                    std::string_view    chartId,
                                    std::string_view    generation);

/// @brief 捕获当前编辑器中的合法活动谱面及有界物件页。
/// @param offset 物件索引偏移，按当前时间排序视图取值。
/// @param limit 最多读取的物件数，零表示仅取基本信息。
/// @return 返回完全拥有的数据，编辑器忙碌或没有活动谱面时为空。
/// @warning 只用于显式插件动作或后台只读请求；使用尝试锁，不等待逻辑更新。
std::optional<Editor::ChartSnapshot> readActiveChart(std::size_t offset,
                                                     std::size_t limit);
/// @brief MCP 与 Lua 共用的分页入口，可见模式仅用于焦点谱面主画布。
/// @warning 可见模式读取既有发布，锁外分页排序；全谱模式允许按目录键读文件。
std::optional<Editor::ChartSnapshot> readChartQuery(
    std::size_t offset, std::size_t limit, std::string_view projectKey,
    Editor::ChartQueryMode mode);

/// @brief 复制当前项目的全量谱面目录及焦点指示。
/// @return 未打开项目、正在切换或编辑器持锁时返回空。
/// @warning 仅供显式用户动作或后台调用，不读取未打开的谱面文件。
std::optional<Editor::ProjectChartCatalog> readProjectCharts();
/// @brief 按目录键读取指定谱面；空键继续读取当前焦点谱面。
/// @warning 已打开项用会话快照，未打开项在锁外按需解析文件。
std::optional<Editor::ChartSnapshot> readProjectChart(
    std::size_t offset, std::size_t limit, std::string_view projectKey);

/// @brief 读取指定已打开会话，不改变当前焦点也不回退到文件。
std::optional<Editor::ChartSnapshot> readOpenChart(std::string_view chartId,
                                                   std::size_t      offset,
                                                   std::size_t      limit);

/// @brief 查询指定目录键对应的完整节奏线或效果线。
/// @warning 已打开谱面读当前 ECS；未打开项沿用同一只读项目文件范围。
std::optional<Editor::ChartTimelineSnapshot> readProjectTimeline(
    std::string_view projectKey, Editor::ChartTimelineKind kind);

/// @brief 按画布标识读取实时的已写时间线。
/// @warning 在尝试锁内只复制所需领域值，排序和节奏积分在锁外执行。
std::optional<Editor::ChartTimelineSnapshot> readOpenTimeline(
    std::string_view chartId, Editor::ChartTimelineKind kind);

/// @brief 将内部物件类型转为公共工具字段。
std::string_view chartObjectTypeName(NoteType type);
}  // namespace MMM::Logic
