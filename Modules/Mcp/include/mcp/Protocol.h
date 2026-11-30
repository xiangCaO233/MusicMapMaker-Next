#pragma once

#include "mcp/ChartContext.h"

#include <nlohmann/json_fwd.hpp>

#include <functional>
#include <optional>
#include <string_view>

namespace MMM::Mcp
{
/// @brief 服务入口传入本次请求可访问的只读快照读取器。
/// @details 返回空值时不暴露谱面身份，授权和快照发布归编辑器处理。
using ChartContextReader = std::function<std::optional<ChartContext>()>;

/// @brief 处理单个 MCP 2026-07-28 请求，生成 JSON-RPC 响应。
/// @param message 传输层已设定字节上限的 UTF-8 请求体。
/// @param readChart 此次请求的只读权限所对应的谱面读取器。
/// @return JSON 响应对象。收到单向消息时返回 JSON null，传输层无需发送响应体。
/// @warning 在后台调用。解析和回调均不应发生在 UI 或逻辑更新热路径。
nlohmann::json dispatch(std::string_view          message,
                        const ChartContextReader& readChart);
}  // namespace MMM::Mcp
