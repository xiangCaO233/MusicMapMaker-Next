#include "mmm/editor/ChartNoteTools.h"

#include "mmm/timing/BpmNormalization.h"

#include <nlohmann/json.hpp>

#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace MMM::Editor
{
namespace
{
/// @brief JSON 和 Lua 数字统一检查整数性与转换范围。
/// @details JSON 整数和 Lua 的整值 double 均可调用，不允许截断小数。
/// @param args 已解析的请求，不允许数字字符串隐式转成拍号。
/// @param key 当前整数坐标的固定字段。
/// @return 正整数，超过范围或不可精确转换时给出空值。
std::optional<std::uint32_t> positiveIndex(const nlohmann::json& args,
                                           const char*           key)
{
    const auto part = args.find(key);
    if ( part == args.end() || !part->is_number() ) return std::nullopt;
    const auto value = part->get<double>();
    // 有界整数还使小节到拍号的乘法不会丢失 double 的整数精度。
    if ( !(value >= 1 && value <= 1'000'000 && std::trunc(value) == value) )
        return std::nullopt;
    return static_cast<std::uint32_t>(value);
}

/// @brief 精确读取十进制分子或分母，拒绝部分匹配。
/// @param text 分隔符一侧的十进制文本，允许 0 表示拍首。
/// @param value 接收非负整数；调用者只在成功后使用。
/// @return 解析整个词元且在接口精度内时为真。
bool parsePart(std::string_view text, std::uint32_t& value)
{
    const auto end   = text.data() + text.size();
    const auto match = std::from_chars(text.data(), end, value);
    // 限制网格精度和分母范围，保持显式的整数坐标契约。
    return match.ec == std::errc{} && match.ptr == end && value <= 65'536;
}
}  // namespace

/// @brief 对无红线的谱面，约定零秒为第一拍，使用有效首选 BPM。
/// @param preference 模型可能携带负值哨兵或未验证的旧格式元数据。
/// @return 可以用于有限除法的正 BPM，不改写原谱面。
double chartBeatFallbackBpm(double preference) noexcept
{
    // 原元数据用负值区分未设置；此时不能把缺省量夹到最低 BPM。
    return std::isfinite(preference) && preference > 0
               ? normalizeBpmValue(preference)
               : DEFAULT_NORMALIZED_BPM;
}

/// @brief 复制并验证拍号坐标，不从字符串读取浮点值。
/// @param arguments MCP 对象或 Lua 复制的普通键值对象。
/// @return 有界整数坐标；任何缺项、类型不匹配或非法偏移均返回空。
std::optional<ChartBeatPosition> parseChartBeatPosition(
    const nlohmann::json& arguments)
{
    // 小节和拍号分别校验，零值不表示当前视图或默认焦点。
    const auto measure = positiveIndex(arguments, "measure");
    const auto beat    = positiveIndex(arguments, "beat");
    if ( !measure || !beat ) return std::nullopt;
    ChartBeatPosition position{ *measure, *beat };
    const auto        part = arguments.find("subdivision");
    // 缺省停在拍首。显式分拍即使是零也须符合分数字符串语法。
    if ( part == arguments.end() ) return position;
    if ( !part->is_string() ) return std::nullopt;
    // 在当前请求中借用字符串，只保留解析后的有理数参数。
    const std::string_view fraction = part->get_ref<const std::string&>();
    const auto             delim    = fraction.find('/');
    // 分母为零时无法满足分子小于分母，和非法分数字符统一拒绝。
    // 分拍永远在当前拍内，跨拍必须改写 beat 或 measure。
    // 分母为零时不会通过分子小于分母的检查。
    // 额外分隔符、带符号文本和空分量都由全词元解析判为无效。
    if ( delim == fraction.npos ||
         !parsePart(fraction.substr(0, delim), position.m_numerator) ||
         !parsePart(fraction.substr(delim + 1), position.m_denominator) ||
         position.m_numerator >= position.m_denominator )
        return std::nullopt;
    return position;
}
}  // namespace MMM::Editor
