#include "mmm/timing/Timing.h"
#include "mmm/SafeParse.h"
#include "mmm/timing/BpmNormalization.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

namespace MMM
{

/// @brief 将时间点效果枚举转换为 MMM 文本标识。
/// @param effect 待转换的内部效果类型。
/// @return 稳定的小写格式标识；未知枚举防御性回退为 `scroll`。
std::string timingEffectToString(TimingEffect effect)
{
    switch ( effect ) {
    case TimingEffect::BPM: return "bpm";
    case TimingEffect::SCROLL: return "scroll";
    case TimingEffect::JUMP: return "jump";
    case TimingEffect::HS: return "hs";
    case TimingEffect::STOP: return "stop";
    }
    return "scroll";
}

/// @brief 将 MMM 文本标识解析为时间点效果枚举。
/// @param effect 来源格式的小写效果名称。
/// @return 对应效果；未知名称按兼容规则回退为 SCROLL。
TimingEffect timingEffectFromString(const std::string& effect)
{
    if ( effect == "bpm" ) return TimingEffect::BPM;
    if ( effect == "jump" ) return TimingEffect::JUMP;
    if ( effect == "hs" ) return TimingEffect::HS;
    if ( effect == "stop" ) return TimingEffect::STOP;
    return TimingEffect::SCROLL;
}

/// @brief 将 osu! 继承时间点的负 beatLength 转换为内部 SV 倍率。
/// @param beatLength osu! TimingPoint 的 beatLength 字段。
/// @return 正常负值按 `-100 / beatLength` 换算；其他值按兼容规则收敛。
double osuInheritedBeatLengthToScrollMultiplier(double beatLength)
{
    constexpr double MIN_SCROLL_MULTIPLIER = 1e-9;
    if ( beatLength < -MIN_SCROLL_MULTIPLIER ) {
        // osu! 以负拍长的绝对值反比编码继承速度。
        return -100.0 / beatLength;
    }
    if ( beatLength > MIN_SCROLL_MULTIPLIER ) {
        // 保留历史正值输入，避免旧工程在读取阶段被强制改写。
        return beatLength;
    }
    return 1.0;
}

/// @brief 将内部 SV 倍率转换为 osu! 继承时间点的负 beatLength。
/// @param scrollMultiplier 内部正向滚速倍率。
/// @return 可写入 osu! 继承时间点的负 beatLength。
double scrollMultiplierToOsuInheritedBeatLength(double scrollMultiplier)
{
    constexpr double MIN_SCROLL_MULTIPLIER = 1e-9;
    return -100.0 / std::max(MIN_SCROLL_MULTIPLIER, scrollMultiplier);
}

/// @brief 从 osu! TimingPoint 字段读取内部时间点。
/// @details 红线转换为 BPM，绿线转换为 SCROLL；来源私有字段保留在元数据中。
void Timing::from_osu_description(std::vector<std::string>& description)
{
    using enum TimingMetadataType;
    auto& osutiming_prop = m_metadata.timing_properties[OSU];
    /*
     * 时间语法：时间,拍长,节拍,音效组,音效参数,音量,是否为非继承时间点（红线）,效果
     *时间（整型）：
     *时间轴区间的开始时间，以谱面音频开始为原点，单位是毫秒。
     *这个时间轴区间的结束时间即为下一个时间点的开始时间（如果这是最后一个时间点，则无结束时间）。
     *
     *拍长（精准小数）： 这个参数有两种含义：
     *对于非继承时间点（红线），这个参数即一拍的长度，单位是毫秒。
     *对于继承时间点（绿线），这个参数为负值，去掉符号后被 100
     *整除，即为这根绿线控制的滑条速度。例如，-50
     *代表这一时间段的滑条速度均为基础滑条速度的 2 倍。
     *
     *节拍（整型）： 一小节中的拍子数量。继承时间点（绿线）的这个值无效果。
     *
     *音效组（整型）： 物件使用的默认音效组（0 = Legacy 的 Normal（省略时继承
     * SampleSet），1 = normal，2 = soft，3 = drum）。
     *
     *音效参数（整型）： 物件使用的自定义音效参数。
     *0 表示使用 osu! 默认的音效。
     *
     *音量（整型）： 击打物件的音量（0 - 100）。
     *
     *是否为非继承时间点（红线）（布尔值）： 字面意思。
     *效果（整型）： 一位影响时间点特殊效果的参数。参见：效果部分。
     */
    m_timestamp =
        MMM::Internal::safeStod(MMM::Internal::safeAt(description, 0));

    // 上一个基准bpm
    double last_base_bpm = 0.0;

    // 第七字段为零表示继承时间点，决定第二字段采用 BPM 或 SV 语义。
    auto is_inherit_timing =
        MMM::Internal::safeStod(MMM::Internal::safeAt(description, 6)) == 0;

    // beat_length 字段。
    m_beat_length =
        MMM::Internal::safeStod(MMM::Internal::safeAt(description, 1));

    if ( is_inherit_timing ) {
        // 绿线不提供独立 BPM，内部参数保存由负拍长换算出的滚速倍率。
        double scrollMultiplier =
            osuInheritedBeatLengthToScrollMultiplier(m_beat_length);
        m_bpm                   = last_base_bpm;
        m_timingEffect          = TimingEffect::SCROLL;
        m_timingEffectParameter = scrollMultiplier;
        m_beat_length           = scrollMultiplier;
    } else {
        // 真实bpm
        m_bpm = 1.0 / m_beat_length * 1000.0 * 60.0;

        // 按原值方向收敛极端数值，防止后续拍线计算进入死循环或溢出。
        m_bpm = normalizeBpmValue(m_bpm);

        last_base_bpm           = m_bpm;
        m_timingEffectParameter = m_bpm;
        m_timingEffect          = TimingEffect::BPM;
    }

    // beat 字段。
    osutiming_prop["beat"] = std::to_string(
        MMM::Internal::safeStoi(MMM::Internal::safeAt(description, 2)));
    osutiming_prop["sampleset"] = std::to_string(
        MMM::Internal::safeStoi(MMM::Internal::safeAt(description, 3)));
    osutiming_prop["sampleparameter"] = std::to_string(
        MMM::Internal::safeStoi(MMM::Internal::safeAt(description, 4)));
    osutiming_prop["volume"] = std::to_string(
        MMM::Internal::safeStoi(MMM::Internal::safeAt(description, 5)));
    osutiming_prop["effect"] = std::to_string(static_cast<int8_t>(
        MMM::Internal::safeStoi(MMM::Internal::safeAt(description, 7))));
}

/// @brief 将内部时间点转换为 osu! TimingPoint 描述。
/// @return 可直接写入 `[TimingPoints]` 的逗号分隔单行。
std::string Timing::to_osu_description()
{
    using enum TimingMetadataType;
    auto& osutiming_prop = m_metadata.timing_properties[OSU];
    /*
     * 格式: 时间,拍长,节拍,音效组,音效参数,音量,是否为非继承时间点,效果
     * 对于非继承时间点(红线):
     *   拍长 = 60000 / BPM
     * 对于继承时间点(绿线):
     *   拍长 = -100 / 滑条速度倍数
     */
    std::ostringstream oss;
    // 时间
    oss << m_timestamp << ",";

    // 拍长
    switch ( m_timingEffect ) {
    case TimingEffect::BPM: {
        // 非继承时间点(红线): 拍长为正，表示毫秒每拍
        double ms_per_beat = 60000.0 / m_bpm;
        oss << std::fixed << std::setprecision(12) << ms_per_beat << ",";
        break;
    }
    case TimingEffect::SCROLL: {
        // 继承时间点(绿线): osu! 文件中拍长为负值，表示滑条速度倍数
        constexpr double MIN_SCROLL_MULTIPLIER = 1e-9;
        double           scrollMultiplier      = m_timingEffectParameter;
        if ( scrollMultiplier <= MIN_SCROLL_MULTIPLIER ) {
            // 兼容旧数据：参数无效时尝试历史上复用的 beat_length 字段。
            scrollMultiplier = m_beat_length;
        }
        if ( scrollMultiplier <= MIN_SCROLL_MULTIPLIER ) {
            // 两个来源都无效时回退一倍速，保证除法与输出有限。
            scrollMultiplier = 1.0;
        }
        oss << std::fixed << std::setprecision(12)
            << scrollMultiplierToOsuInheritedBeatLength(scrollMultiplier)
            << ",";
        break;
    }
    case TimingEffect::STOP:
        return {};  // osu 无法表达音频冻结，调用方须拒绝此类导出。
    case TimingEffect::JUMP:
    case TimingEffect::HS: {
        oss << std::fixed << std::setprecision(12) << m_beat_length << ",";
        break;
    }
    }

    // 节拍
    if ( auto it = osutiming_prop.find("beat"); it != osutiming_prop.end() ) {
        oss << it->second << ",";
    } else {
        oss << "4" << ",";
    }
    // 音效组
    if ( auto it = osutiming_prop.find("sampleset");
         it != osutiming_prop.end() ) {
        oss << it->second << ",";
    } else {
        oss << "0" << ",";
    }
    // 音效参数
    if ( auto it = osutiming_prop.find("sampleparameter");
         it != osutiming_prop.end() ) {
        oss << it->second << ",";
    } else {
        oss << "0" << ",";
    }
    // 音量
    if ( auto it = osutiming_prop.find("volume"); it != osutiming_prop.end() ) {
        oss << it->second << ",";
    } else {
        oss << "50" << ",";
    }
    // 是否为非继承时间点 (0=继承/绿线, 1=非继承/红线)
    oss << (m_timingEffect == TimingEffect::BPM ? "1" : "0") << ",";
    // 效果
    if ( auto it = osutiming_prop.find("effect"); it != osutiming_prop.end() ) {
        oss << it->second << ",";
    } else {
        oss << "0";
    }
    return oss.str();
}

}  // namespace MMM
