#pragma once

#include <nlohmann/json_fwd.hpp>

#include <memory>
#include <string_view>
#include <vector>

namespace MMM::Mcp
{
class Tool;
/// @brief 只读工具的实例目录，供一个服务持有。
/// @details 工具定义、发现与调用在目录中对应。请求分派和 HTTP
/// 不掌握任何领域参数。
class ToolRegistry
{
public:
    /// @brief 接管已装配的工具；调用方提供非空实例，按登记顺序发现。
    explicit ToolRegistry(std::vector<std::unique_ptr<const Tool>> tools);

    /// @brief 销毁登记的工具实例及其各自持有的依赖。
    ~ToolRegistry();

    /// @brief 返回所有当前工具的描述及输入 schema。
    [[nodiscard]] nlohmann::json list() const;

    /// @brief 执行指定工具，未登记名称返回空。
    /// @details 工具参数及业务错误独立于 JSON-RPC 包络。
    [[nodiscard]] nlohmann::json call(std::string_view      name,
                                      const nlohmann::json& arguments) const;

private:
    /// @brief 各工具在实例启动时登记，发出发现结果后保持目录稳定。
    std::vector<std::unique_ptr<const Tool>> m_tools;
};
}  // namespace MMM::Mcp
