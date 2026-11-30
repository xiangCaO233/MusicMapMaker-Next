#include "Tool.h"

#include <nlohmann/json.hpp>

#include <utility>

namespace MMM::Mcp
{
/// @brief 工具层公开的 JSON 值。
using Json = nlohmann::json;

/// @brief 没有覆写必填字段的工具保留可选参数约定。
Json Tool::requiredParameters() const
{
    // 空数组会在构造 schema 时省略，保持已有工具发现格式。
    return Json::array();
}

/// @brief 构造统一的发现元数据，各具体工具仅提供自身参数 schema。
Json Tool::definition() const
{
    // 所有工具拒绝额外属性；必填项由具体工具声明。
    Json schema = { { "type", "object" },
                    { "properties", parameters() },
                    { "additionalProperties", false } };
    // 没有必填字段的旧工具保留原有发现形状。
    auto required = requiredParameters();
    // JSON Schema 只在需要表达非空的必填集合时增加 required。
    if ( !required.empty() ) schema["required"] = std::move(required);
    // 注解来自各工具的声明，禁止把部署或分离等写任务广告为只读。
    return { { "name", m_name },
             { "description", m_description },
             { "inputSchema", std::move(schema) },
             { "annotations", { { "readOnlyHint", m_readOnly } } } };
}

/// @brief 同时支持结构化内容和只消费文本内容的客户端。
/// @param data 领域对象或可展示错误信息。
/// @param failed 参数错误或不可用快照时为真。
/// @return 含标准内容数组的工具结果。
Json Tool::toolResult(Json data, bool failed)
{
    // 编辑器内的旧谱面可能含异常编码，使用一致的替换规则输出两种表示。
    // 序列化替换不可编码字节。由于结构化和回退需要等价，二者共用同一编码。
    const auto text = data.dump(-1, ' ', false, Json::error_handler_t::replace);
    Json       result = { { "content",
                            Json::array(
                                { { { "type", "text" }, { "text", text } } }) },
                          { "isError", failed } };
    // 错误没有成功结果的字段，以免客户端误把空快照视为合法谱面。
    // 成功结构化结果从同一编码解出，确保 UTF-8 替换策略一致。
    if ( !failed )
        result["structuredContent"] = Json::parse(text, nullptr, false);
    return result;
}
}  // namespace MMM::Mcp
