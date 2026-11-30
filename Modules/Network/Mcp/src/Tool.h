#pragma once

#include <nlohmann/json_fwd.hpp>

#include <string_view>

namespace MMM::Mcp
{
/// @brief 一项工具的实例接口，负责自身描述、参数与执行。
/// @details 传输只路由名称。未来工具可持有自己的服务依赖与参数策略。
class Tool
{
public:
    /// @brief 设置工具的外部名称、描述及是否具有持久化副作用。
    /// @param name 目录和调用共用的稳定标识。
    /// @param description 面向客户端的工具摘要。
    /// @param readOnly 是否只查询数据；作业提交需要在发现时准确声明副作用。
    Tool(std::string_view name, std::string_view description,
         bool readOnly = true)
        : m_name(name), m_description(description), m_readOnly(readOnly)
    {
    }

    /// @brief 允许注册表通过公共接口拥有工具实例。
    virtual ~Tool() = default;

    /// @brief 发现与执行都经由同一实例名称。
    std::string_view name() const { return m_name; }

    /// @brief 贡献该工具的 JSON Schema 属性表。
    /// @return 当前工具公开的字段映射，属性上限与执行时共用领域范围。
    virtual nlohmann::json parameters() const = 0;

    /// @brief 工具可额外声明参数必填；已有工具默认允许省略。
    virtual nlohmann::json requiredParameters() const;

    /// @brief 在注册表已选定的授权作用域内执行。
    /// @details 各实例可使用自己的依赖和参数验证。
    /// 调用仅返回值结果，不保留请求参数或传输连接。
    virtual nlohmann::json invoke(const nlohmann::json& arguments) const = 0;

    /// @brief 合成描述和只读注解，客户端经此声明确定参数形状。
    /// @return 支持 tools/list 的独立描述对象。
    nlohmann::json definition() const;

protected:
    /// @brief 返回客户端可消费的工具结果，成功时附同源的结构化数据。
    static nlohmann::json toolResult(nlohmann::json data, bool failed = false);

private:
    /// @brief 外部稳定工具 ID。
    std::string_view m_name;
    /// @brief 展示给调用方的功能描述。
    std::string_view m_description;
    /// @brief 工具是否只读，调用时不依据注解实施访问控制。
    bool m_readOnly;
};
}  // namespace MMM::Mcp
