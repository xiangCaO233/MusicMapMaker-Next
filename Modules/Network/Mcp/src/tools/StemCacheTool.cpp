#include "ProjectMediaTool.h"

#include <memory>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief 根与任意声部层的缓存操作，发现形状与所执行的能力一致。
class StemCacheTool final : public ProjectMediaTool
{
public:
    /// @brief 读取和切换使用各自装配的回调，切换声明为有副作用。
    /// @param reader 桌面按能力注入的读取或切换入口。
    /// @param select 是否选择活动缓存；该操作可能更新播放状态和本机选择文件。
    /// @note 同一抽象基类可独立发布这两项工具，传输层无须知道缓存模式。
    StemCacheTool(Editor::ProjectMediaReader reader, bool select)
        : ProjectMediaTool(
              select ? "audio_select_stem_cache" : "audio_list_stem_caches",
              select ? "Activate a cached separation on the main audio or a "
                       "stem branch."
                     : "List available separation caches for the main audio or "
                       "a stem branch.",
              std::move(reader), !select)
        , m_select(select)
    {
    }

    /// @brief 源由项目资源键及可选层级键选择。
    /// @details cacheKey 可以为空字符串，以保留升级前的缓存格式。
    /// @return 根和深层使用同一选择形状，额外字段不属于契约。
    nlohmann::json parameters() const override
    {
        // 工具参数永远输入稳定键，而不使用本地文件路径或搜索条件。
        nlohmann::json schema{ { "resourceKey",
                                 { { "type", "string" }, { "minLength", 1 } } },
                               { "stemPath", stemPathSchema() } };
        // 查询没有缓存选择参数，避免调用者误解为查某个文件。
        // 未命名的旧缓存也能通过空字符串准确选中。
        if ( m_select ) schema["cacheKey"] = { { "type", "string" } };
        return schema;
    }

    /// @brief 切换时使用同一层查询返回的 cacheKey。
    /// @return 原曲总是必填；层级可从根开始，只有切换时才需要缓存键。
    nlohmann::json requiredParameters() const override
    {
        // 用独立数组表达，两者的缺省参数不会在装配时相互影响。
        auto required = nlohmann::json::array({ "resourceKey" });
        if ( m_select ) required.push_back("cacheKey");
        return required;
    }

private:
    /// @brief 同时确定发现参数和是否写入本地选择。
    bool m_select;
};
}  // namespace

/// @brief 构造不依赖底层缓存格式的多态工具。
/// @param reader 已绑定给当前实例的应用入口。
/// @param select 是否装配改变播放来源的工具。
/// @return 通用注册表只看到参数、注解和执行三项职责。
std::unique_ptr<const Tool> makeStemCacheTool(Editor::ProjectMediaReader reader,
                                              bool                       select)
{
    // 注册表负责按名称分派；读取与切换不会借用对方的回调或连接。
    return std::make_unique<StemCacheTool>(std::move(reader), select);
}
}  // namespace MMM::Mcp
