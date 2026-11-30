#include "mcp/ToolRegistry.h"

#include "Tool.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <utility>

namespace MMM::Mcp
{
/// @brief 工具层公开的 JSON 值。
using Json = nlohmann::json;

/// @brief 接收已经装配的只读工具，顺序按服务声明保留。
/// @param tools 本服务拥有的非空工具实例。
ToolRegistry::ToolRegistry(std::vector<std::unique_ptr<const Tool>> tools)
    // 移入所有权，不重排服务声明的发现顺序。
    : m_tools(std::move(tools))
{
}

/// @brief 在工具接口类型完整的位置销毁注册的全部实例。
ToolRegistry::~ToolRegistry() = default;

/// @brief 返回静态工具能力，无需锁定当前谱面。
Json ToolRegistry::list() const
{
    // 空目录同样使用数组形状，方便客户端统一处理。
    auto tools = Json::array();
    // 实例登记决定发现顺序，确保客户端缓存目录时顺序稳定。
    // 每个工具贡献自身描述，向注册表新增工具无需改动 SSE 编码。
    for ( const auto& tool : m_tools ) tools.push_back(tool->definition());
    return tools;
}

/// @brief 未知名称返回空 JSON，由协议层构造原 ID 对应的错误。
Json ToolRegistry::call(std::string_view name, const Json& arguments) const
{
    // 名称匹配无副作用，只有匹配成功的工具才会执行。
    const auto tool =
        std::ranges::find_if(m_tools, [name](const auto& candidate) {
            return candidate->name() == name;
        });
    // 只有目录中的工具可以使用读权限，非法名称不触发任何编辑器操作。
    if ( tool == m_tools.end() ) return nullptr;
    // 只借用已登记工具直至这次调用返回。
    return (*tool)->invoke(arguments);
}
}  // namespace MMM::Mcp
