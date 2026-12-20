#include "GalleryPublishResources.h"

#include "config/Utf8Path.h"
#include "logic/OsuHitSounds.h"
#include "logic/ProjectDirectoryScanner.h"
#include "logic/ProjectResourceService.h"
#include "logic/ProjectResourceTypes.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/project/AudioResource.h"
#include "mmm/project/Project.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <string_view>
#include <system_error>
#include <utility>

namespace MMM::UI
{
namespace
{
namespace Fs = std::filesystem;
using Logic::BeatmapAudioReferenceKind;
using Logic::ProjectDirectoryScanner;
using Logic::ProjectResourceService;

/// @brief 判断能否在展览临时项目内安全还原该相对名称。
/// @note 检查发生在归一化以后，所以合法的同项目跨目录引用仍可上传。
/// @param name 包根下方的候选路径，允许存在多级子目录。
/// @return 能在接收端独立定位一个文件时返回真。
/// @details 根和父段的禁止条件与接收器一致。绝对盘符和 UNC 根不能参与协议。
/// 文件后缀仍由调用方按用途校验；本函数不访问磁盘。
bool isRelativeName(const Fs::path& name)
{
    return !name.empty() && !name.has_root_path() &&
           std::ranges::none_of(name, [](const auto& part) {
               return part.empty() || part == "." || part == "..";
           });
}

/// @brief 源文件必须仍然存在且有内容；目录和空占位文件不能充当主音轨。
bool usable(const Fs::path& path)
{
    if ( path.empty() ) return false;
    // 文件可能在选中后被移动。文件状态和大小都按本轮结果处理；
    // IO 查询错误不作为可发表的有效源，后续显式补选可以重新验证。
    // 只确认是普通非空文件，此处避免为了预览清单遍历音频内容。
    std::error_code ec;
    return Fs::is_regular_file(path, ec) && !ec &&
           Fs::file_size(path, ec) > 0 && !ec;
}

/// @brief 统一资源清单的文件名比较，兼容 Windows 和服务端的忽略大小写索引。
/// @param path 将写入清单的路径或需要比较的文件名。
/// @return 通用分隔符和 ASCII 小写比较键，原始展示名称仍由调用方保留。
/// @note SQLite 的 NOCASE 不折叠非 ASCII
/// 字符，不能使用系统语言环境改变匹配结果。
std::string pathKey(const Fs::path& path)
{
    return Config::lowercaseAscii(Config::pathToUtf8Generic(path));
}

/// @brief 自动收集仅限当前包根下的文件。用户单独选择的源文件可以来自别处。
/// @note 核对实际路径可防止项目里的符号链接把无关目录带入公开清单。
/// @param source 从谱面字段或项目登记解析的本机路径。
/// @param canonicalRoot 本批次统一求值的规范根，调用方保证它没有解析错误。
/// @return 资源的物理位置确实属于包根时返回真，就算其词法路径是相对路径。
/// @warning 文件线程调用；规范化会解析目录中的符号链接。
bool isLocalAsset(const Fs::path& source, const Fs::path& canonicalRoot)
{
    std::error_code ec;
    // 对比规范位置，不依赖词法拼接的字符串前缀，避免将同前缀的相邻项目纳入。
    // 路径组件无法生成合法相对名称时，拒绝自动收集，手工选择走单独授权。
    const auto canonical = Fs::weakly_canonical(source, ec);
    return !ec && isRelativeName(canonical.lexically_relative(canonicalRoot));
}

/// @brief 同一目标只上传一次；若同时是玩家音效和主音轨，保留主音轨标记。
/// @return 成功关联资产时返回其展览内名称。冲突文件不覆盖已有项。
/// @param result 与该谱面共享的清单及主音轨检查状态。
/// @param source 本机可读路径，补选文件的实际名称可以与目标名称不同。
/// @param name 浏览端还原资源布局时使用的相对地址。
/// @param main 若来源属于必须存在的主音轨引用，本项计入发布门槛。
/// @param optional 仅由标准采样名推导出的覆盖音效允许缺失。
/// @note 上传前仍会重新执行预检，因此此处成功只对应本轮文件状态。
bool addAsset(GalleryPublishResources& result, const Fs::path& source,
              const Fs::path& name, bool main, bool optional = false)
{
    // 加入前再次验证文件。多条引用可能长时间探测同一个目录，过程中的删除
    // 需要表现为失败，不能复用此前的存在性检查。
    if ( !isRelativeName(name) || !usable(source) ) return false;
    const auto key = pathKey(name);
    // 谱面自身有单独上传槽。相同的目标名称无法在同一临时项目展开。
    if ( key == pathKey(result.m_chartName) ) {
        result.m_conflictingPaths = true;
        return false;
    }
    // 比较的是接收端的目标位置。单一源若被两个不同相对路径引用，仍保留
    // 两个可还原的别名，不能因为源文件字节相同而只落地一份。
    const auto existing =
        std::ranges::find_if(result.m_assets, [&key](const auto& item) {
            return pathKey(item.m_name) == key;
        });
    if ( existing != result.m_assets.end() ) {
        // 路径大小写取决于源平台，不能只按目标折叠后比较源文件。
        if ( existing->m_source.lexically_normal() !=
             source.lexically_normal() ) {
            result.m_conflictingPaths = true;
            return false;
        }
        // 首次只识别为普通配套时允许升级，不能让后续音效引用撤销已经验证的主音轨。
        existing->m_main = existing->m_main || main;
        // 显式引用或手工添加的附件不因恰好同名而降级成软引用。
        existing->m_optional = existing->m_optional && optional;
    } else {
        result.m_assets.push_back(
            { source,
              name,
              ProjectDirectoryScanner::isAudioFile(source),
              main,
              optional });
    }
    // 只聚合成功加入的资产。声明文件名的谱面或存在无关音效的目录不满足发布条件。
    result.m_hasMain = result.m_hasMain || main;
    return true;
}

/// @brief 解析旧格式的路径分隔符，供本机查找和展览布局使用。
/// @param value 谱面内的旧资源路径或不带目录的项目 ID。
/// @details 统一分隔符是解析步骤，不修改上传的原谱，也不会将旧 Windows 盘符
/// 当成本机的项目根。无法定位的绑定仍可以由用户补选。
Fs::path referencePath(std::string value)
{
    std::ranges::replace(value, '\\', '/');
    return Config::utf8ToPath(value);
}

/// @brief 判断已收集图像是否属于展览列表允许显示的封面格式。
/// @note 这里只识别后缀。实际显示仍需检查图像尺寸并解码文件。
bool isCoverImage(const Fs::path& path)
{
    const auto ext = pathKey(path.extension());
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg";
}
}  // namespace

/// @brief 检查封面上传类型支持的文件格式、存在性和大小。
/// @details
/// 普通背景资源允许比封面更大。不能因自动封面推断阻止原本可发表的谱面。
/// @warning 仅用于后台的配套资源预检和发布前复查，不在绘制函数内探测文件。
bool canUploadGalleryCover(const Fs::path& path)
{
    // 资产服务对 cover 类型使用独立的 8 MiB 协议上限。
    constexpr std::uintmax_t UPLOAD_LIMIT = 8 * 1024 * 1024;
    if ( !isCoverImage(path) ) return false;
    std::error_code error;
    // 原生文件选择可能返回已删除的文件或同名目录，大小检查前排除这些来源。
    if ( !Fs::is_regular_file(path, error) || error ) return false;
    const auto size = Fs::file_size(path, error);
    return !error && size > 0 && size <= UPLOAD_LIMIT;
}

/// @brief 汇总已保存谱面的配套资源，保留文件格式对相邻路径的查找规则。
/// @details 歌曲提示和已登记的 Main 采样是必需项。外部谱面缺少项目类型时，
/// 自动播放的有效音频可以充当主音轨。单独选择的文件用实际源路径上传，
/// 但仍可按谱面原来的文件名和相对路径安装。
/// @param map 从已保存文件读取的谱面，方法不修改它的对象及元数据。
/// @param chart 原始谱面绝对路径，保留文件名以支持 IMD 等隐式引用。
/// @param project 当前项目的不可变目录快照。独立文件只在自己的目录自动探测。
/// @param selected 用户另外授权的附件，不要求已经登记在项目中。
/// @param replacement
/// 用户补选的主音轨。没有确定关联时不会用它代替其它缺失引用。
/// @return 将会上传的精确清单、无法满足的主音轨与匿名副本使用的映射。
/// @warning 用户选谱或实际提交时在文件线程执行。禁止在绘制期间同步调用。
GalleryPublishResources resolveGalleryPublishResources(
    const BeatMap& map, const Fs::path& chart, const Project* project,
    const std::vector<Fs::path>& selected, const Fs::path& replacement)
{
    GalleryPublishResources result;
    // 项目选谱保留项目根与谱面子目录。单文件入口不继承另一个已打开项目的
    // 同名资源，否则试图发布的文件会静默引用不相关的资产。
    const auto root = project ? project->m_projectRoot : chart.parent_path();
    result.m_chartName =
        chart.lexically_normal().lexically_relative(root.lexically_normal());
    std::error_code ec;
    const auto      canonicalRoot = Fs::weakly_canonical(root, ec);
    if ( ec || !isRelativeName(result.m_chartName) ) return result;
    // 未能映射谱面路径时保留不可发布状态。相对根与探测失败不会回退到系统当前目录。
    const auto& meta = map.m_baseMapMetadata;
    // 原生格式的字段由播放器按项目根解释，导入格式保留来源目录下的文件名语义。
    const bool preferRoot = pathKey(chart.extension()) == ".mmm";
    const bool imd        = pathKey(chart.extension()) == ".imd";

    // 先去重，再借助项目的兼容索引同时识别资源 ID、相对路径和旧格式文件名。
    // 同一资源的歌曲提示优先于自动采样，自动采样优先于普通命中音效。
    std::map<std::string, int> references;
    for ( const auto& ref :
          ProjectResourceService::collectBeatmapAudioReferences(
              map, Config::pathToUtf8Generic(result.m_chartName)) ) {
        const int role =
            ref.m_kind == BeatmapAudioReferenceKind::SongFileHint
                ? (meta.song_file_hint_cleared ? 0 : 2)
            : ref.m_kind == BeatmapAudioReferenceKind::AudioSampleEvent ? 1
                                                                        : 0;
        auto& existing = references[ref.m_audioReference];
        existing       = std::max(existing, role);
    }
    // RM 的曲名来自谱面文件前缀，只有已定位曲子时导入器才创建 BGM 事件。
    // 对缺少相邻音轨的 RM，手工补选仍要还原同名相邻音轨，原文件才能正常读取。
    // 不直接修改原 IMD 二进制。将补选的字节放到它本来会查找的位置，旧格式
    // 仍能从谱面文件名重建标题、轨数、难度和曲首放置。
    if ( imd && references.empty() && !meta.title_unicode.empty() &&
         ProjectDirectoryScanner::isAudioFile(replacement) ) {
        const auto name =
            result.m_chartName.parent_path() /
            Config::utf8ToPath(meta.title_unicode +
                               Config::pathToUtf8(replacement.extension()));
        if ( addAsset(result, replacement, name, true) )
            // 空键保留给没有显式资源引用的 IMD
            // 曲首事件，普通引用收集会跳过空值。
            result.m_references.emplace("", Config::pathToUtf8Generic(name));
    }

    // 共享参考索引给出与输入等长的结果，包括未识别项。以同一顺序遍历
    // references 与结果，再用已登记的类型区分主音轨与效果音采样。
    std::vector<std::string_view> keys;
    keys.reserve(references.size());
    for ( const auto& [reference, role] : references )
        keys.emplace_back(reference);
    // 外部谱面没有管理器类型信息。此时仍按固定规则探测相邻文件，不能
    // 取已打开的另一个工程的资源作为后备。
    const auto resolved =
        project ? ProjectResourceService::resolveAudioResourceReferences(
                      *project, chart, keys)
                : std::vector<const AudioResource*>{};

    // 缺少歌曲字段的旧谱面会把 BGM 当作候选。已登记为 Effect 的采样不能以
    // 此兜底通过发布校验，避免用一个打击音代替主音轨。
    // 当没有项目分类时采取保守口径，普通玩家命中绑定从不作为主音轨，
    // BGM 的音频文件候选则必须存在，以免把第二首歌曲当作可选效果忽略。
    const auto mainReference = [](const std::string&   reference,
                                  int                  role,
                                  const AudioResource* registered) {
        return role == 2 ||
               (role == 1 &&
                (registered ? registered->m_type == AudioTrackType::Main
                            : ProjectDirectoryScanner::isAudioFile(
                                  referencePath(reference))));
    };
    // 外部单文件选中的替换音轨只能自动分配给一条唯一主音轨引用。
    // 有多条主音轨时以文件名匹配，既有笔触采样不参与这一判断。
    // 只按明确可作为主音轨的引用计数，玩家轨的采样名称不影响补选规则。
    // 多首曲目共存时不能把用户选中的同一首音乐复制到多个不相关位置。
    auto        mainCount  = 0U;
    std::size_t countIndex = 0;
    for ( const auto& [reference, role] : references ) {
        if ( mainReference(
                 reference, role, project ? resolved[countIndex] : nullptr) )
            ++mainCount;
        ++countIndex;
    }
    std::size_t           index = 0;
    std::vector<Fs::path> usedSelections;
    for ( const auto& [reference, role] : references ) {
        const auto  relative   = referencePath(reference);
        const auto* registered = project ? resolved[index] : nullptr;
        ++index;
        const bool main = mainReference(reference, role, registered);

        // MMM 优先按项目根查找，导入格式优先按谱面所在目录查找。
        // 找到项目登记项时使用真实资源的路径，参与发布的是文件而非 ID 文本。
        auto source =
            registered ? root / referencePath(registered->m_path)
                       : (preferRoot ? root : chart.parent_path()) / relative;
        // 第二搜索基准只在确实找到文件时覆盖；两处都缺失需保留首选路径，
        // 这样从别的目录补选后，浏览端仍会按原谱所在目录找到附件。
        if ( !registered && !usable(source) && !relative.is_absolute() ) {
            const auto alternate =
                (preferRoot ? chart.parent_path() : root) / relative;
            if ( usable(alternate) ) source = alternate;
        }
        // 源路径与落地路径分别保存，用户补选时只更新源路径。绝对路径不进入清单。
        auto name = source.lexically_normal().lexically_relative(
            root.lexically_normal());
        bool explicitSelection = false;
        if ( !usable(source) || !isLocalAsset(source, canonicalRoot) ) {
            // 没有找到文件时，允许把用户单独选择的同名资源放回原引用路径。
            const auto matching =
                std::ranges::find_if(selected, [&](const auto& item) {
                    return pathKey(item.filename()) ==
                           pathKey(relative.filename());
                });
            // 普通附件必须按原引用名匹配。专用选择器只能在目标明确且音频
            // 扩展名一致时替代，这里没有进行转码，不能把字节写成原本不支持的格式。
            if ( matching != selected.end() ) {
                source            = *matching;
                explicitSelection = true;
            } else if ( main && replacement != Fs::path{} &&
                        pathKey(replacement.extension()) ==
                            pathKey(relative.extension()) &&
                        (mainCount == 1 || pathKey(replacement.filename()) ==
                                               pathKey(relative.filename())) ) {
                source            = replacement;
                explicitSelection = true;
            }
            // 旧引用也可能保存绝对路径。接收端只能还原文件名，项目索引按
            // 资源 ID 或 basename 继续匹配旧引用。
            if ( !isRelativeName(name) && explicitSelection )
                name = relative.filename();
        }
        if ( (explicitSelection || isLocalAsset(source, canonicalRoot)) &&
             ProjectDirectoryScanner::isAudioFile(source) &&
             addAsset(result, source, name, main) ) {
            result.m_references.emplace(reference,
                                        Config::pathToUtf8Generic(name));
            if ( explicitSelection ) usedSelections.push_back(source);
            // 必需项不能仅凭候选文件名计入通过结果。上传前仍走同一路径校验。
        } else if ( main ) {
            result.m_missingMain.push_back(
                Config::pathToUtf8(relative.filename()));
        }
    }

    // 隐式音效只按谱面同目录的实际文件收集，不能误传皮肤内置回退音。
    // 应用已有的去重和根目录校验，保留同时被显式引用的歌曲或自动采样身份。
    for ( const auto& name : Logic::OsuHitSounds::collectFiles(map, chart) ) {
        // 标准采样名的作用域是当前难度所在目录。项目中其他目录可能
        // 也有同名音效，不能再经由全项目的资源别名反查。
        const auto leaf     = Config::utf8ToPath(name);
        const auto source   = chart.parent_path() / leaf;
        const auto relative = result.m_chartName.parent_path() / leaf;
        if ( isLocalAsset(source, canonicalRoot) &&
             addAsset(result, source, relative, false, true) )
            result.m_references.try_emplace(
                name, Config::pathToUtf8Generic(relative));
    }
    // 背景、视频及封面沿用谱面自己的路径，不扫描未引用的项目目录。
    // 这两项通常是同一张图，但也可能分别指向视频和封面。各自遵循原字段，
    // 使用清单位置去重，无法访问时不影响主音轨存在性的单独判断。
    // 静态封面优先于背景图。后者若引用视频，还会像原谱一样保留在配套清单。
    for ( const auto* ref : { &meta.cover_path, &meta.main_cover_path } ) {
        if ( ref->empty() ) continue;
        auto source = (preferRoot ? root : chart.parent_path()) / *ref;
        if ( !usable(source) )
            source = (preferRoot ? chart.parent_path() : root) / *ref;
        const auto name = source.lexically_normal().lexically_relative(
            root.lexically_normal());
        if ( isLocalAsset(source, canonicalRoot) &&
             addAsset(result, source, name, false) ) {
            result.m_references.emplace(Config::pathToUtf8(*ref),
                                        Config::pathToUtf8Generic(name));
            // 只提升已经验证可收集的图像，避免把项目外的旧路径当成隐式授权。
            if ( result.m_cover.empty() && canUploadGalleryCover(source) )
                result.m_cover = source;
        }
    }

    // 用户补选的无引用附件也可以上传。已用于恢复引用的文件无需再次发送。
    // 用户明确选中文件才允许加入包根以外的源。协议只收到叶名称，不应
    // 让绝对来源位置或上级项目目录名称随清单公开。
    for ( const auto& source : selected ) {
        if ( std::ranges::find(usedSelections, source) != usedSelections.end() )
            continue;
        // 仍位于包内的文件保留独立子目录，避免同名封面或音效误相互覆盖。
        auto name = source.lexically_normal().lexically_relative(
            root.lexically_normal());
        if ( !isRelativeName(name) ) name = source.filename();
        addAsset(result, source, name, false);
    }
    // 外部谱面可能没有封面字段。只有一张附带图片时可以明确作为封面，
    // 多张图片则交由用户指定，避免将任意配套图片当作封面。
    if ( result.m_cover.empty() ) {
        // 按展览相对名称判断唯一性，避免同一图像的两个别名被任意选中其一。
        const auto image =
            std::ranges::find_if(result.m_assets, [](const auto& asset) {
                return isCoverImage(asset.m_name);
            });
        if ( image != result.m_assets.end() &&
             std::none_of(std::next(image),
                          result.m_assets.end(),
                          [](const auto& asset) {
                              return isCoverImage(asset.m_name);
                          }) &&
             canUploadGalleryCover(image->m_source) )
            result.m_cover = image->m_source;
    }
    return result;
}

/// @brief 将派生谱面的资源引用转为展览路径，消除来源项目 ID 和绝对路径依赖。
/// @param map 允许改写的匿名导出副本。
/// @param resources 已验证清单及与源谱面关联的引用映射。
/// @details 按原引用查找一次，避免一个资源的输出名称又命中另一个源引用。
/// 歌曲元数据、玩家采样、BGM 和视觉资源同用清单命名规则，展览临时项目不必
/// 依赖发布者机器上的路径或项目管理器配置。
void bindGalleryProjectionResources(BeatMap&                       map,
                                    const GalleryPublishResources& resources)
{
    // MMM 派生稿按项目根解析资源，因此直接保存清单用的完整相对路径。
    auto remap = [&](std::string& reference) {
        if ( const auto found = resources.m_references.find(reference);
             found != resources.m_references.end() )
            reference = found->second;
    };
    // m_allNotes 持有原有物件的引用，改写绑定无需替换物件，也不改变物件顺序。
    // 不操作本机编辑历史。匿名转换发生在文件线程持有的独立谱面上。
    for ( auto& note : map.m_allNotes ) {
        if ( auto binding = note.get().getSampleBinding() ) {
            remap(binding->m_audioResourceId);
            note.get().setSampleBinding(std::move(*binding));
        }
    }
    for ( auto& sample : map.m_audioSamples ) remap(sample.m_audioResourceId);
    // 自动采样仍保留时间、增益和偏移。只把资源 ID 改为接收端能解析的路径。
    auto& meta = map.m_baseMapMetadata;
    for ( auto* field : { &meta.song_file_hint,
                          &meta.main_audio_path,
                          &meta.main_cover_path,
                          &meta.cover_path } ) {
        if ( field->empty() ) continue;
        auto reference = Config::pathToUtf8(*field);
        // 源格式写入元数据时可能未采用通用分隔符。使用原值查映射，
        // 并只把存储时已经验证过的路径交给后端序列化。
        remap(reference);
        *field = Config::utf8ToPath(reference);
    }
    if ( const auto fallback = resources.m_references.find("");
         fallback != resources.m_references.end() ) {
        // IMD 的隐式曲首播放在转换后变为显式 BGM，保持原格式的锚点和轨道。
        meta.song_file_hint  = Config::utf8ToPath(fallback->second);
        meta.bgm_track_count = std::max(1, meta.bgm_track_count);
        auto& sample         = map.m_audioSamples.emplace_back();
        sample.m_track =
            static_cast<std::uint32_t>(std::max(0, meta.track_count));
        sample.m_audioResourceId = fallback->second;
    }
}
}  // namespace MMM::UI
