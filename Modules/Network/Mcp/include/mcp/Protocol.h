#pragma once

#include "mmm/editor/ChartRead.h"
#include "mmm/editor/ChartTimeline.h"
#include "mmm/editor/ProjectChartCatalog.h"

#include <nlohmann/json_fwd.hpp>

#include <functional>
#include <optional>
#include <string_view>

namespace MMM::Mcp
{
/// @brief 当前服务实例按请求读取活动谱面。
/// @details 参数为物件偏移和上限。上限为零时只需要上下文。
/// 暂无谱面或逻辑线程正更新时可返回空，避免协议持有任何实体句柄。
/// 可见模式只使用当前焦点主画布，不读取后台谱面。
using ChartReader = std::function<std::optional<Editor::ChartSnapshot>(
    std::size_t, std::size_t, std::string_view, Editor::ChartQueryMode)>;

/// @brief 从当前授权实例读取完整项目目录和活动谱面信息。
using ProjectChartsReader =
    std::function<std::optional<Editor::ProjectChartCatalog>()>;

/// @brief 按工程目录键读取真实节奏或效果点；调用方必须显式选择类别。
using ChartTimelineReader =
    std::function<std::optional<Editor::ChartTimelineSnapshot>(
        std::string_view, Editor::ChartTimelineKind)>;

/// @brief HTTP 标准路由头。传输层提供值，直接协议测试可不提供。
struct RequestHeaders {
    /// @brief 对应 JSON-RPC method。
    std::string_view m_method;
    /// @brief 对应 tools/call 的 name。
    std::string_view m_name;
    /// @brief 对应请求元数据中的协议版本。
    std::string_view m_version;
};

class ToolRegistry;

/// @brief 解析和分派单个 MCP 请求；没有连接级状态。
/// @return 单向消息返回 JSON null，其余返回 JSON-RPC 包络。
/// @warning 供后台线程调用，传输层先限制请求字节数。
nlohmann::json dispatch(std::string_view message, const ToolRegistry& tools,
                        const RequestHeaders* headers = nullptr);
}  // namespace MMM::Mcp
