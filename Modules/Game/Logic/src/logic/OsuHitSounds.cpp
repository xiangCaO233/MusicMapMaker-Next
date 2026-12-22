#include "logic/OsuHitSounds.h"

#include "config/OsuHitSoundNames.h"
#include "config/Utf8Path.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/metadata/MapMetadata.h"
#include "mmm/metadata/NoteMetadata.h"
#include "mmm/metadata/TimingMetadata.h"
#include "mmm/note/NoteType.h"
#include "mmm/project/AudioTrackType.h"
#include "mmm/project/Project.h"
#include "mmm/sample/AudioSample.h"
#include "mmm/timing/TimingEffect.h"
#include <algorithm>
#include <charconv>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace MMM::Logic
{
namespace
{
/// @brief 注册键只在启动阶段构造一次，不能在预约时拼接路径。
/// @details 数组下标同时表示组和类型。与导入文件名的顺序一致，
/// 因此文件缺失时无需重新推导基础组或附加组。
/// 仅持有逻辑名称，换肤替换的是音效池，不会使事件中的键失效。
const auto OSU_KEYS = [] {
    std::array<std::string, Config::OSU_HIT_NAMES.size()> keys;
    for ( std::size_t i = 0; i < keys.size(); ++i )
        keys[i] = "hiteffect.osu." + std::string(Config::OSU_HIT_NAMES[i]);
    // Normal 的默认打击与普通 MMM 物件共用一个池，不重复加载 note.wav。
    keys[0] = "hiteffect.note";
    return keys;
}();

/// @brief 只折叠协议中的 ASCII，保留操作系统路径的真实大小写。
/// @param value 文件名或 General 中的英文音效组名称副本。
/// @return 仅用于比较的名字；不能用它代替 Linux 上的真实文件名。
std::string osuLower(std::string value)
{
    for ( auto& c : value )
        if ( c >= 'A' && c <= 'Z' ) c += 'a' - 'A';
    return value;
}

/// @brief 空字段继承上层值，拒绝负数、溢出和只含数字前缀的非法编号。
/// @param text 由分隔符切出的单个十进制字段，不包含冒号。
/// @param fallback 缺失时采用的上层默认值，例如时间点音量默认满幅。
/// @return 完整的非负整数，错误输入不参与数组寻址。
int osuNumber(std::string_view text, int fallback = 0)
{
    if ( text.empty() ) return fallback;
    int        value{};
    const auto end = text.data() + text.size();
    // 文件名匹配也使用这个解析器，必须检查消费长度。
    // 否则错误后缀如 2-copy 会被截成合法的第二套采样。
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && value >= 0
               ? value
               : fallback;
}

/// @brief 只读访问来源字段，缺项时不改变后续导出的元数据。
/// @return 视图只在来源元数据存活且未修改时有效。
/// @note 使用异构查找，建立事件时不会为每个物件构造字段名副本。
std::string_view osuField(const auto& fields, std::string_view key)
{
    const auto it = fields.find(key);
    return it == fields.end() ? std::string_view{}
                              : std::string_view(it->second);
}

/// @brief 消费一段并保留后续原文，空字段同样占用一个位置。
/// @param tail 指向未解析部分；调用方必须保证来源字符串在消费期间有效。
/// @return 当前段不含分隔符。末段没有冒号时下次读取按缺失值处理。
/// @warning 选区摘要与事件解析共用，只移动借用视图，不分配临时字符串。
std::string_view takeField(std::string_view& tail)
{
    const auto end   = tail.find(':');
    const auto field = tail.substr(0, end);
    tail = end == tail.npos ? std::string_view{} : tail.substr(end + 1);
    return field;
}
}  // namespace

/// @brief 按最终物件类型编码画笔音色，避免把临时拖拽时的类型写入谱面。
/// @details 组号与位图沿用 osu! 扩展，原生保存、撤销和导出共用同一份数据。
/// 不写入时间点上的实际音量和文件编号，物件移动后仍可重新继承。
void OsuHitSounds::applyPlacement(NoteMetadata& metadata, NoteType type,
                                  int bank, int sound)
{
    // 画笔没有选择时不触碰物件的其它扩展属性。
    if ( bank || sound ) editSelection(metadata, type, bank, sound);
}

/// @brief 读取原始选择，不能将时间点继承结果显示成手动指定的音色。
/// @return 第一项是采样组序号，第二项是单选音色序号。两项分别判定混合状态。
/// @warning 属性窗口逐帧读取，限于当前物件的固定字段。
std::pair<int, int> OsuHitSounds::selection(const NoteMetadata& metadata,
                                            NoteType            type)
{
    const auto it = metadata.note_properties.find(NoteMetadataType::OSU);
    if ( it == metadata.note_properties.end() ) return {};
    auto tail = osuField(it->second, "samplegroup");
    // 长条首段是结束时间。即使其数值恰好等于合法组号也不能当作采样组。
    if ( type == NoteType::HOLD ) takeField(tail);
    const int normal   = osuNumber(takeField(tail));
    const int addition = osuNumber(takeField(tail));
    // 导入谱可能为附加音单独选组，或同时启用多个位。显示混合值，
    // 直到用户明确选择替换，避免打开属性窗口就压平原始配置。
    const int bank =
        normal > 3 || (addition && addition != normal) ? -1 : normal;
    const int mask = osuNumber(osuField(it->second, "sample")) & 15;
    // 零位图和显式 HitNormal 最终可能播放同一声音，但编辑时要能区分。
    // 只有与某个单独位完全相等时才能转成序号，不取组合中的第一位。
    if ( !mask ) return { bank, 0 };
    for ( int bit = 0; bit < 4; ++bit )
        if ( mask == (1 << bit) ) return { bank, bit + 1 };
    return { bank, -1 };
}

/// @brief 按列更新选区中一个物件的属性，新放置的音符也使用同一编码。
/// @details 在动作的副本上修改，原始元数据由撤销快照保留。
/// @param metadata 来源字段与 MMM 编辑器标记必须在同一副本上同步。
/// @param type 决定是否保留长条终点前缀，不通过字段数量推测类型。
void OsuHitSounds::editSelection(NoteMetadata& metadata, NoteType type,
                                 std::optional<int> bank,
                                 std::optional<int> sound)
{
    if ( type != NoteType::NOTE && type != NoteType::HOLD ) return;
    // 画笔也直接调用此入口，校验必须早于建表及位移运算。
    if ( (!bank && !sound) || (bank && (*bank < 0 || *bank > 3)) ||
         (sound && (*sound < 0 || *sound > 4)) )
        return;

    auto& props  = metadata.note_properties;
    auto& fields = props[NoteMetadataType::OSU];
    if ( bank ) {
        // 仅替换基础组和附加组。保持长条终点及后续编号、音量、文件名原文，
        // 即使文件名自身带有冒号也不能按固定段数截断。
        auto        tail = osuField(fields, "samplegroup");
        std::string prefix;
        if ( type == NoteType::HOLD ) {
            const auto end = takeField(tail);
            prefix         = end.empty() ? "0" : std::string(end);
            prefix += ':';
        }
        // 先消费旧的两个组号再拼接余下部分。写回后不能继续使用旧视图。
        takeField(tail);
        takeField(tail);
        // 附加组置零表示随基础组。编号和音量都未指定时可完全清除组字段，
        // 长条导出时会用当前时长重新生成结束时间。
        if ( !*bank && (tail.empty() || tail == "0:0:") )
            fields.erase("samplegroup");
        else
            fields["samplegroup"] = prefix + std::to_string(*bank) + ":0:" +
                                    (tail.empty() ? "0:0:" : std::string(tail));
    }
    if ( sound ) {
        // 手动选择只写一位。清除时移除显式音色，保留已有采样组与时间点继承。
        if ( *sound )
            fields["sample"] = std::to_string(1 << (*sound - 1));
        else
            fields.erase("sample");
        // 单选附加音禁止隐式补基础层，其它音色不再需要该标记。
        // 清除时只移除自己的键，不影响颜色、批注等其它扩展。
        // 原谱的普通模式仍按自身位图解码，此标记只属于编辑器指定的单选。
        // 只有移除标记导致来源表变空时才清表，避免修改无关空来源。
        if ( *sound > 1 ) {
            props[NoteMetadataType::MMM]["singleHitSound"] = "1";
        } else if ( const auto local = props.find(NoteMetadataType::MMM);
                    local != props.end() &&
                    local->second.erase("singleHitSound") &&
                    local->second.empty() ) {
            props.erase(local);
        }
    }
    // 空来源表会使普通 MMM Note 错误进入 osu! 分层路径。
    if ( fields.empty() ) props.erase(NoteMetadataType::OSU);
}

/// @brief 将原始位图与冒号字段压缩成可随事件复制的参数。
/// @details 文件名仍由通用绑定提供，编辑或重命名后不能再播放旧文件名。
/// @param metadata 原始键值由导入器同时保存在 Note 和 Hold 中。
/// @param type 区分两种字段排列，不能靠冒号总数猜测。
/// @return 零位图保留给不使用 osu! 选择规则的物件。
/// @warning 事件差分路径只读当前物件，不扫描所在谱面。
OsuHitSample OsuHitSounds::parse(const NoteMetadata& metadata,
                                 NoteType            type) const
{
    // 滑键和折线的命中由角色、运动方向和专用音效决定。
    // 即使跨格式粘贴时携带了额外字段，也不能替换这些事件。
    if ( type != NoteType::NOTE && type != NoteType::HOLD ) return {};
    const auto it = metadata.note_properties.find(NoteMetadataType::OSU);
    // 只有 osu! 谱面中新建的物件才获得默认基础音，不修改其他来源的绑定。
    if ( it == metadata.note_properties.end() )
        return m_osu ? OsuHitSample{ .m_mask = 1 } : OsuHitSample{};
    // normalSet:additionSet:index:volume:filename 的前四项均允许为零。
    // 只消费数值段，保留空段位置；末尾文件名交给通用绑定处理。
    // 即使文件名含子目录，也不会被拿去拼接标准采样名。
    auto       tail = osuField(it->second, "samplegroup");
    const auto next = [&] { return osuNumber(takeField(tail)); };
    // 长条的结束时间不属于 hitSample；只在头部触发一次。
    if ( type == NoteType::HOLD ) next();
    OsuHitSample result;
    // 原生 mania 仅在位图为零或明确指定 Normal 时触发基础音。
    // 其他模式沿用叠加规则，文件名替换基础音的情况由播放时的实际绑定决定。
    result.m_mask = osuNumber(osuField(it->second, "sample")) & 15;
    if ( !result.m_mask ) {
        result.m_mask = 1;
    } else if ( !m_mania && !(result.m_mask & 1) ) {
        // 只在隐式叠加可能生效时查找标记，旧谱面不带该字段。
        const auto local = metadata.note_properties.find(NoteMetadataType::MMM);
        if ( local == metadata.note_properties.end() ||
             osuField(local->second, "singleHitSound") != "1" )
            result.m_mask |= 1;
    }
    // 组编号在窄化前校验。非法值与未设置的值一样参与继承，
    // 保证损坏的来源字段不会在转换为字节时绕回另一个有效组。
    const auto normal = next(), addition = next();
    result.m_normal   = normal <= 3 ? normal : 0;
    result.m_addition = addition <= 3 ? addition : 0;
    // 使用完整整数保留较大的采样编号，音量才是百分比。
    // 原始字符串仍可用于无损回写，无需将归一化值写回模型。
    result.m_index  = next();
    result.m_volume = std::min(100, next());
    return result;
}

/// @brief 谱面级采样组兜底，时间点按时间覆盖而非按 BPM 类型过滤。
/// @param map 本次提交的时间轴；不持有其容器中的迭代器。
/// @note 同一物件移动到其他段落后应立即继承新段落的采样参数。
/// 这里只缓存时间点，不把继承结果烘焙为物件显式属性。
/// @warning 只在导入和时间轴写回时更新，不能逐帧执行。
void OsuHitSounds::updateTimings(const BeatMap& map)
{
    // 重用会话时必须清除上一张图的 SampleSet。
    // General 无音效组时，默认 Normal、皮肤编号零、满音量。
    m_default          = { 0, 1, 0, 100 };
    const auto& props  = map.m_metadata.map_properties;
    const auto  source = props.find(MapMetadataType::OSU);
    m_osu              = source != props.end();
    // 仅使用谱面保存的原始模式，不用当前轨道数量推断。
    // 从其他模式转换的谱面也可能具有相同的四轨布局。
    m_mania = m_osu && osuField(source->second, "General::Mode") == "3";
    if ( m_osu ) {
        const auto group = osuLower(
            std::string(osuField(source->second, "General::SampleSet")));
        if ( group == "soft" ) m_default.m_bank = 2;
        if ( group == "drum" ) m_default.m_bank = 3;
    }
    m_points.clear();
    for ( const auto& timing : map.m_timings ) {
        const auto& fields = timing.m_metadata.timing_properties;
        const auto  it     = fields.find(TimingMetadataType::OSU);
        // 普通 MMM 时间点未声明采样属性，不应重置此前继承值。
        if ( it == fields.end() ) continue;
        // 只有省略列才继承 General。Legacy 解码器将显式零组归一化到 Normal。
        const auto bank =
            osuNumber(osuField(it->second, "sampleset"), m_default.m_bank);
        // 这里存储每条时间点自身的完整状态，绿线只继承节奏，
        // 并不意味着要沿用红线的采样组、编号或音量。
        // 时间点零音量是有效静音，保留到最终增益计算。
        m_points.push_back(
            { timing.m_timestamp,
              bank >= 1 && bank <= 3 ? bank : 1,
              osuNumber(osuField(it->second, "sampleparameter")),
              std::min(100, osuNumber(osuField(it->second, "volume"), 100)),
              timing.m_timingEffect == TimingEffect::SCROLL });
    }
    // 红线排在同刻绿线前，两条绿线则以文件中最后一条为准。
    const auto order = [](const Point& point) {
        return std::pair{ point.m_time, point.m_inherited };
    };
    if ( !std::ranges::is_sorted(m_points, {}, order) )
        std::ranges::stable_sort(m_points, {}, order);
}

/// @brief 将规范文件名映射到固定槽位，拒绝前缀相似的非采样文件。
/// @param filename 真实文件名（不含父目录），用于匹配协议。
/// @param id 播放时为项目 ID，发布时为文件名。两者不必相等。
/// @note 目录只索引一次。按需保存编号，避免稀疏的大编号造成巨量分配。
void OsuHitSounds::addFile(const std::string& filename, const std::string& id)
{
    const auto lower = osuLower(filename);
    const auto dot   = lower.rfind('.');
    if ( dot == lower.npos || id.empty() ) return;
    // 最后一个点才是扩展名起点，不能接受多重后缀。
    // 先过滤媒体格式，再判断是否属于十二个已知槽位。
    const std::string_view stem(lower.data(), dot);
    const auto             ext      = std::string_view(lower).substr(dot);
    const int              priority = ext == ".wav"   ? 0
                                      : ext == ".ogg" ? 1
                                      : ext == ".mp3" ? 2
                                                      : -1;
    if ( priority < 0 ) return;
    for ( std::size_t i = 0; i < Config::OSU_HIT_NAMES.size(); ++i ) {
        // 先匹配完整的组和声音类型，剩余部分只能是十进制编号。
        const auto prefix = Config::OSU_HIT_NAMES[i];
        if ( !stem.starts_with(prefix) ) continue;
        const auto suffix = stem.substr(prefix.size());
        const int  index  = suffix.empty() ? 1 : osuNumber(suffix);
        // 编号 1 不写后缀，不能把 foo1、foo02 或 foo.bak 当作合法变体。
        if ( !suffix.empty() && (index < 2 || suffix.front() == '0') ) return;
        const auto key       = std::pair{ index, static_cast<int>(i) };
        const auto candidate = std::pair{ priority, id };
        // 目录枚举顺序不稳定，同优先级时也要确定性地保留同一资源。
        auto [it, inserted] = m_files.emplace(key, candidate);
        if ( !inserted && candidate < it->second ) it->second = candidate;
        return;
    }
}

/// @brief 播放端只借助已登记资源，不能使用其他子目录的同名采样。
/// @param project 当前项目的文件目录快照。为空时仍可正常解析皮肤音效。
/// @note 只缓存 ID 的副本，项目重新分配资源数组时不会留下悬空指针。
/// @warning 会话加载阶段遍历资源表，不能在单个音符的命中路径调用。
void OsuHitSounds::load(const BeatMap& map, const Project* project)
{
    updateTimings(map);
    m_files.clear();
    if ( !project ) return;
    // 输入可能是项目相对路径，也可能是外部导入器记录的绝对路径。
    // 词法归一化即可对齐目录层级，不在逻辑线程执行磁盘规范化查询。
    const auto root   = project->m_projectRoot;
    const auto parent = (root / map.m_baseMapMetadata.map_path)
                            .lexically_normal()
                            .parent_path();
    for ( const auto& resource : project->m_audioResources ) {
        // 播放器只对 Effect 登记键音池，主音轨不可作为按键声。
        if ( resource.m_type != AudioTrackType::Effect ) continue;
        const auto path =
            (root / Config::utf8ToPath(resource.m_path)).lexically_normal();
        if ( path.parent_path() == parent )
            addFile(Config::pathToUtf8(path.filename()), resource.m_id);
    }
}

/// @brief 逐层选择谱面文件，不存在的层独立回退到当前皮肤。
/// @warning 预约与预读均可调用，结果只借用已建立的键，不分配字符串。
/// @param sample 事件中与时间无关的原始位图和覆盖值。
/// @param seconds 本次触发的时间，不使用提前预约时的播放游标。
/// @param binding 显式文件的当前绑定，可能由音频管理器重新命名。
/// @return 未启用的槽位为空，启用项总是携带未编号的回退键。
/// @note 结果不能跨事件表重建或跨会话保存。
std::array<OsuHitLayer, 4> OsuHitSounds::resolve(
    OsuHitSample sample, double seconds,
    const AudioSampleBinding* binding) const
{
    std::array<OsuHitLayer, 4> layers{};
    if ( !sample.m_mask || sample.m_normal > 3 || sample.m_addition > 3 )
        return layers;
    // 绑定的用户键音始终占基础槽位，即便 mania 位图只有附加音。
    if ( binding && !binding->m_audioResourceId.empty() ) sample.m_mask |= 1;
    // 与 osu! 旧谱解码保持 5 ms 控制点容差，不改变实际播放时间。
    const auto next = std::ranges::upper_bound(
        m_points, seconds * 1000.0 + 5.0, {}, &Point::m_time);
    // 首个采样点也覆盖前导区，空时间轴才完全使用谱面级默认值。
    const auto& point =
        m_points.empty()
            ? m_default
            : (next == m_points.begin() ? m_points.front() : *std::prev(next));
    // additionSet 为零时跟随已经覆盖过的 normalSet。
    // 即便 mania 没有播放基础音，附加音依然按此规则选组。
    const int normal   = sample.m_normal ? sample.m_normal : point.m_bank;
    const int addition = sample.m_addition ? sample.m_addition : normal;
    // 物件零值先继承时间点；最终编号零跳过谱面文件。
    // m_files 只收录正编号，编号一唯一对应没有数字后缀的文件。
    const int index = sample.m_index ? sample.m_index : point.m_index;
    // 物件上的 0 表示继承。选定段落的音量后只换算一次百分比，
    // 最终由播放器结合轨道增益、声像和静音状态混音。
    const float gain =
        (sample.m_volume ? sample.m_volume : point.m_volume) / 100.f;
    for ( int bit = 0; bit < 4; ++bit ) {
        if ( !(sample.m_mask & (1 << bit)) ) continue;
        // 槽位顺序即位序，组号从一开始，而数组从零开始。
        // 皮肤键不附加编号，缺少编号二时不能降级到谱面编号一。
        const int slot  = ((bit ? addition : normal) - 1) * 4 + bit;
        auto&     layer = layers[bit];
        layer.m_builtin = &OSU_KEYS[slot];
        layer.m_gain    = gain;
        // 自定义键音取代基础采样；其他层各自查找，不跟随绑定音量倍率。
        if ( !bit && binding && !binding->m_audioResourceId.empty() ) {
            layer.m_resource = &binding->m_audioResourceId;
            layer.m_gain *= binding->m_volume;
        } else if ( const auto it = m_files.find({ index, slot });
                    it != m_files.end() ) {
            layer.m_resource = &it->second.second;
        }
    }
    return layers;
}

/// @brief 只枚举当前谱面所在目录，避免为了附加音效上传整套皮肤。
/// @warning 仅用于用户发起的文件收集任务，禁止在会话更新中调用。
/// @param chart 实际选中的源文件，不使用当前编辑器另一个项目的资源根。
/// @return 去重后的相邻文件名，保留文件系统大小写。
/// @details 打包和展览都依赖该结果，不能取决于本机已加载的声音池，
/// 也不能在上传预检中切换全局皮肤或打开音频设备。
std::vector<std::string> OsuHitSounds::collectFiles(
    const BeatMap& map, const std::filesystem::path& chart)
{
    OsuHitSounds    sounds;
    std::error_code ec;
    const auto      parent = chart.parent_path();
    if ( parent.empty() ) return {};
    // 项目扫描也经过此入口。对非 osu! 谱面避免逐个难度重复枚举资源目录。
    // 匿名展览或混合格式可能只保留物件字段，不能仅依据文件后缀跳过。
    if ( !map.m_metadata.map_properties.contains(MapMetadataType::OSU) ) {
        const auto hasSample = [](const auto& note) {
            return note.m_metadata.note_properties.contains(
                NoteMetadataType::OSU);
        };
        if ( std::ranges::none_of(map.m_noteData.notes, hasSample) &&
             std::ranges::none_of(map.m_noteData.holds, hasSample) )
            return {};
    }
    // 不追随软链接。文件消失或无权访问时不把不存在的皮肤回退项列为缺件。
    for ( std::filesystem::directory_iterator it(parent, ec), end;
          !ec && it != end;
          it.increment(ec) ) {
        std::error_code status;
        if ( !std::filesystem::is_regular_file(it->symlink_status(status)) )
            continue;
        const auto name = Config::pathToUtf8(it->path().filename());
        sounds.addFile(name, name);
    }
    // 没有合法候选时跳过后续物件扫描，尤其避免为其他格式构建时间表。
    if ( sounds.m_files.empty() ) return {};
    sounds.updateTimings(map);
    std::set<std::string> used;
    // 用与播放一致的毫秒到秒转换，避免边界处选错编号。
    // 解析结果借用当前音符绑定，必须在本次访问结束前复制所需文件名。
    const auto collect = [&](const auto& note) {
        const auto& binding = note.getSampleBinding();
        const auto  sample  = sounds.parse(note.m_metadata, note.m_type);
        const auto  layers  = sounds.resolve(
            sample, note.m_timestamp / 1000., binding ? &*binding : nullptr);
        for ( const auto& layer : layers ) {
            // 显式文件已由通用绑定收集，隐式采样只加入一次。
            if ( layer.m_resource &&
                 (!binding || layer.m_resource != &binding->m_audioResourceId) )
                used.insert(*layer.m_resource);
        }
    };
    // 长条只检查头部一次，滑键与折线不使用这套标准文件名。
    for ( const auto& note : map.m_noteData.notes ) collect(note);
    for ( const auto& hold : map.m_noteData.holds ) collect(hold);
    return { used.begin(), used.end() };
}
}  // namespace MMM::Logic
