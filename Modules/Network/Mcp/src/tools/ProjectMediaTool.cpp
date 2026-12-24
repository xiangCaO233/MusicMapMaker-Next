#include "ProjectMediaTool.h"

#include <cstddef>
#include <string>
#include <utility>

namespace MMM::Mcp
{
namespace
{
/// @brief 把媒体二进制转成 MCP 内容块使用的标准 Base64。
/// @details 输入可以包含任意字节，包括 WAV 中的零字节。
/// @param bytes 从领域读取器得到的完整媒体字节。
/// @return 标准字母表的 ASCII 字符串，含必要的结尾填充。
/// @note 这是传输编码，Lua 使用未编码的二进制。
std::string encodeBase64(std::string_view bytes)
{
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    // 每组三个输入字节固定产生四字符，末组用等号填满。
    encoded.reserve(4U * ((bytes.size() + 2U) / 3U));
    // 用无符号字节移位，避免 char 为有符号时 PCM 高位影响字母表索引。
    for ( std::size_t i = 0; i < bytes.size(); i += 3U ) {
        const auto first         = static_cast<unsigned char>(bytes[i]);
        const bool secondPresent = i + 1 < bytes.size();
        const bool thirdPresent  = i + 2 < bytes.size();
        // 不完整组的缺失位按零补齐，输出仍保留对应填充标记。
        const auto second =
            secondPresent ? static_cast<unsigned char>(bytes[i + 1]) : 0U;
        const auto third =
            thirdPresent ? static_cast<unsigned char>(bytes[i + 2]) : 0U;
        // 第一、二位必有内容；第三、四位分别取决于是否有第二、第三个字节。
        encoded.push_back(alphabet[first >> 2U]);
        encoded.push_back(alphabet[((first & 3U) << 4U) | (second >> 4U)]);
        encoded.push_back(secondPresent
                              ? alphabet[((second & 15U) << 2U) | (third >> 6U)]
                              : '=');
        encoded.push_back(thirdPresent ? alphabet[third & 63U] : '=');
    }
    // result 构造阶段仍负责 JSON 转义；编码器不依赖 SSE 或 HTTP 分段。
    return encoded;
}
}  // namespace

/// @brief 发现只声明层级键的形状；解析不能由客户端指定本机路径。
/// @return 数组中的每一项都来自父声部，省略或空数组即选择根音轨。
/// @note 层级实际是否可达和代次匹配由应用层检查。
nlohmann::json stemPathSchema()
{
    return { { "type", "array" },
             { "items", { { "type", "string" }, { "minLength", 1 } } },
             { "description",
               "Branch keys from audio_list_stems, in parent-to-child order. "
               "Omit for the main audio." } };
}

/// @brief 工具实例独占自己的读取入口，装配与协议测试可注入不同来源。
/// @details 参数发现由具体工具给出，适配基类不需要知道媒体查询种类。
ProjectMediaTool::ProjectMediaTool(std::string_view           name,
                                   std::string_view           description,
                                   Editor::ProjectMediaReader reader,
                                   bool                       readOnly)
    // 标识与描述来自具体实例的静态文本。独立数据源随同实例销毁。
    // 写入标注交给基础工具发现逻辑。具体副作用仍由注入能力实施。
    : Tool(name, description, readOnly), m_reader(std::move(reader))
{
}

/// @brief 只编码传输所需的内容；二进制不重复塞入结构化数据或文本。
/// @param arguments 请求参数，由共享读取器验证。
/// @return 普通读取保持原结果，媒体读取追加单个标准内容块。
/// @note WAV 单独编码，协议错误仍由外层 JSON-RPC 分派负责。
nlohmann::json ProjectMediaTool::invoke(const nlohmann::json& arguments) const
{
    if ( !m_reader )
        return toolResult({ { "error", "Project media is unavailable." } },
                          true);
    // 发现场景可以缺少真实编辑器。执行时才把缺少依赖报告为普通工具错误。
    auto       media  = m_reader(arguments);
    const bool failed = media.m_data.contains("error");
    // 统一工具结果构造器保证成功和失败遵循与其他谱面工具相同的布局。
    auto result = toolResult(std::move(media.m_data), failed);
    // 普通 JSON 客户端仍可读取结构化元数据；支持听音的客户端消费标准音频块。
    // 独立媒体字段让目录工具保持普通 JSON，避免错误回复泄露部分图片。
    // 选择数据是否有效以领域结果为准，不能通过非空 PCM 推断请求整体成功。
    if ( !failed && !media.m_wav.empty() )
        result["content"].push_back({ { "type", "audio" },
                                      { "mimeType", "audio/wav" },
                                      { "data", encodeBase64(media.m_wav) } });
    // 图片只在读取成功时编码，避免错误回包携带部分输出。
    if ( !failed && !media.m_png.empty() )
        result["content"].push_back({ { "type", "image" },
                                      { "mimeType", "image/png" },
                                      { "data", encodeBase64(media.m_png) } });
    // 读取器的二进制缓冲只保留到编码完成，不由注册表缓存。
    // 调用返回后，原始字节随局部结果释放。
    return result;
}
}  // namespace MMM::Mcp
