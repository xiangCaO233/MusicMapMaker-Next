#include "logic/OsuHitSounds.h"
#include "../src/ui/imgui/manager/GalleryChartMetadata.h"
#include "../src/ui/imgui/manager/GalleryPublishResources.h"
#include "../src/ui/imgui/manager/GalleryTransferProgress.h"
#include "audio/AudioManager.h"
#include "common/LogicCommands.h"
#include "config/AppConfig.h"
#include "config/EditorConfig.h"
#include "config/EditorSettings.h"
#include "config/OsuHitSoundNames.h"
#include "config/Utf8Path.h"
#include "config/skin/SkinConfig.h"
#include "config/skin/SkinData.h"
#include "config/skin/SkinPackageService.h"
#include "log/colorful-log.h"
#include "logic/BeatmapSession.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectController.h"
#include "logic/ProjectResourceService.h"
#include "logic/ProjectResourceTypes.h"
#include "logic/ecs/system/HitFXSystem.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/metadata/NoteMetadata.h"
#include "mmm/note/Hold.h"
#include "mmm/note/Note.h"
#include "mmm/note/NoteType.h"
#include "mmm/project/AudioResource.h"
#include "mmm/project/AudioTrackType.h"
#include "mmm/project/PackageFileTypes.h"
#include "mmm/project/Project.h"
#include "mmm/sample/AudioSample.h"
#include "runtime/AppThreadPool.h"
#include "ui/imgui/menu/package/PackageDialogState.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <miniz.h>
#include <set>
#include <string>
#include <system_error>
#include <vector>

namespace
{
using namespace MMM;
namespace fs = std::filesystem;

/// @brief 验证画笔选择经原生谱面保存后仍只播放所选槽位。
/// @param root 独立测试输出目录，文件不进入源资源树。
/// @return 全部组合、默认值和长条字段均能正常解析时通过。
/// @details MMM 需要记录手动单选的语义，mania 谱则由格式自身定义单选。
/// 两个文件从同一模型独立写出，以免第一次导入的附加信息影响第二条路径。
bool verifyPlacement(const fs::path& root)
{
    BeatMap map;
    map.m_baseMapMetadata.track_count = 4;
    // 每组四个物件，时间按槽位递增，避免依赖同刻物件的容器顺序。
    // 测试没有 osu! 来源元数据，必须覆盖普通 MMM 谱的基础音补层规则。
    for ( int slot = 0; slot < 12; ++slot ) {
        auto& note       = map.m_noteData.notes.emplace_back();
        note.m_timestamp = 100.0 * (slot + 1);
        Logic::OsuHitSounds::applyPlacement(
            note.m_metadata, note.m_type, 1 + slot / 4, 1 + slot % 4);
    }
    // 只选组时按该组基础音播放，Hold 的终点字段不能挤占组号。
    // 设定非零持续时间，使导入器能区分长条和退化为点击的物件。
    auto& hold       = map.m_noteData.holds.emplace_back();
    hold.m_timestamp = 1500;
    hold.m_duration  = 500;
    Logic::OsuHitSounds::applyPlacement(hold.m_metadata, hold.m_type, 3, 0);
    // 合成谱直接填充了拥有容器。模拟正式提交，在导出前更新跨类型引用表。
    // osu! 导出遍历该表，原生保存则直接读取各类型的物件。
    map.sync();
    // 未设置与滑键均不应生成 osu! 字段，保留旧的分派路径。
    NoteMetadata untouched;
    Logic::OsuHitSounds::applyPlacement(untouched, NoteType::NOTE, 0, 0);
    Logic::OsuHitSounds::applyPlacement(untouched, NoteType::FLICK, 2, 2);
    if ( !untouched.note_properties.empty() ) return false;

    // 两种格式均需保留组号和位图。导出 osu!mania 后只能依赖标准字段。
    for ( const auto* name : { "placed.mmm", "placed.osu" } ) {
        const auto path = root / name;
        if ( !map.saveToFile(path) ) return false;
        const auto restored = BeatMap::loadFromFile(path);
        // 必须先核对容器长度，防止解析器跳过损坏物件后循环空跑。
        // 普通音符和长条各自排序，不假定两种类型共享下标。
        if ( restored.m_noteData.notes.size() != 12 ||
             restored.m_noteData.holds.size() != 1 )
            return false;
        // 不沿用前一个文件的模式，确保单选标记能独立生效。
        Logic::OsuHitSounds sounds;
        sounds.load(restored, nullptr);
        int slot = 0;
        for ( const auto& note : restored.m_noteData.notes ) {
            const auto sample = sounds.parse(note.m_metadata, note.m_type);
            // 位图必须精确等于单个目标位，防止拍手又叠上一层基础音。
            if ( sample.m_mask != (1 << (slot % 4)) ||
                 sample.m_normal != 1 + slot / 4 )
                return false;
            ++slot;
        }
        // 若未跳过终点，组号将被错误解析成绝对毫秒值并退回继承。
        const auto& head   = restored.m_noteData.holds.front();
        const auto  sample = sounds.parse(head.m_metadata, head.m_type);
        if ( sample.m_normal != 3 || sample.m_mask != 1 ) return false;
    }
    return true;
}

/// @brief 生成只包含音效判定所需内容的四轨谱，文件只写入测试输出目录。
/// @details 小文件用于验证名称优先级，音频解码由真实皮肤样本单独覆盖。
/// @param root CTest 分配的夹具目录，不允许引用真实项目的资源表。
/// @return 只有播放索引与发布清单同时满足预期时才通过。
/// @note 固定行号由下方断言使用，普通物件和长条由导入器分容器保存。
bool verifySelection(const fs::path& root)
{
    const auto path = root / "test.osu";
    // 第一段刻意省略组和音量，第二段同刻红绿线顺序相反，第三段显式零组。
    // 同时验证 5 ms 的取样宽容区不会改动物件的实际时间。
    // 100 ms 和 300 ms 两个物件区分最终编号零与显式编号一。
    // 995 ms 是控制点容差的边界，不能通过把所有物件时间取整来模拟。
    // 1300 ms 的结束时间与采样六段字段共用同一列。
    // 最后一条检验存在显式键音时附加位仍按原始标志解释。
    std::ofstream(path) << R"(osu file format v14

[General]
AudioFilename: main.mp3
SampleSet: Soft
Mode: 3

[Difficulty]
CircleSize:4

[TimingPoints]
0,500,4
1000,-100,4,3,2,65,0,0
1000,500,4,1,1,30,1,0
2000,500,4,0,1,80,1,0

[HitObjects]
64,192,100,1,0,0:0:0:0:
64,192,300,1,8,0:0:1:0:
64,192,995,1,15,0:2:0:0:
64,192,1300,128,9,1900:2:0:1:30:
64,192,2100,1,0,0:0:0:0:
64,192,2200,1,2,0:0:1:45:custom.wav
)";
    // 生产播放器消费登记的 ID，上传器处理外部文件时只有相邻目录可查。
    // 两条路径必须选择同一个文件，不能依靠小写化后的文件名碰巧等于 ID。
    Project project;
    project.m_projectRoot = root;
    // 模拟项目资源 ID 与文件名不同，且目录中存在竞争格式与未用的文件。
    for ( const auto* name : { "Soft-HitNormal.WAV",
                               "soft-hitnormal.ogg",
                               "soft-hitclap.wav",
                               "soft-hitclap2.wav",
                               "soft-hitfinish2.wav",
                               "soft-hitwhistle.wav",
                               "soft-hitwhistle1.wav",
                               "drum-hitnormal2.wav",
                               "drum-hitfinish.wav",
                               "custom.wav",
                               "main.mp3" } ) {
        // 使用非空占位文件通过发布器的可读性检查。
        // 这些占位字节不进入声音池，以免混淆命名测试和解码测试。
        std::ofstream(root / name) << "sample";
        auto& resource  = project.m_audioResources.emplace_back();
        resource.m_type = AudioTrackType::Effect;
        resource.m_id   = std::string("id-") + name;
        resource.m_path = name;
    }
    // 从磁盘加载才能覆盖短时间点补全和长条字段拆分。
    // 若导入阶段丢掉任意物件，不能让后面的下标读取越界。
    const auto  map   = BeatMap::loadFromFile(path);
    const auto& notes = map.m_noteData.notes;
    if ( notes.size() != 5 || map.m_noteData.holds.size() != 1 ) return false;
    Logic::OsuHitSounds sounds;
    sounds.load(map, &project);
    // 与会话相同，物件时间以秒传入。显式键音按引用借用，
    // 若复制可选绑定再返回层视图，字符串在断言前就已失效。
    const auto resolve = [&](const auto& note) {
        const auto& binding = note.getSampleBinding();
        return sounds.resolve(sounds.parse(note.m_metadata, note.m_type),
                              note.m_timestamp / 1000.,
                              binding ? &*binding : nullptr);
    };
    // 首段没有样本编号。即使有同名文件也必须使用皮肤。
    // 这里还覆盖旧版短时间点的两个默认值，即 General 中的 Soft 和满音量。
    const auto first = resolve(notes[0]);
    if ( first[0].m_resource || !first[0].m_builtin ||
         *first[0].m_builtin != "hiteffect.osu.soft-hitnormal" ||
         first[0].m_gain != 1.f )
        return false;
    // mania 的 8 只打拍手；9 才会同时打基础音。长条头部跳过结束时间。
    const auto clap = resolve(notes[1]);
    // 无数字后缀的 WAV 和 OGG 同时存在，优先 WAV。
    // 即使在区分大小写的文件系统上也必须原样保留其真实身份。
    const auto hold = resolve(map.m_noteData.holds.front());
    if ( clap[0].m_builtin || !clap[3].m_resource || !hold[0].m_resource ||
         *hold[0].m_resource != "id-Soft-HitNormal.WAV" ||
         !hold[3].m_resource || std::abs(hold[3].m_gain - .30f) > .001f )
        return false;
    // 绿线指定 Drum2，附加音单独指定 Soft2。缺失的口哨只回退自身。
    // 只有无编号口哨及非法的 whistle1，两者都不能补位缺少的第二组。
    // 即使基础音已经在谱面中命中，也要为缺失层保留独立的皮肤键。
    // 如果错误地按红线重置音量会得到 30%，按绿线则应为 65%。
    // 错选附加组为 Drum 会使本该命中的 finish2 和 clap2 落到皮肤。
    const auto multi = resolve(notes[2]);
    if ( !multi[0].m_resource ||
         *multi[0].m_resource != "id-drum-hitnormal2.wav" ||
         multi[1].m_resource || !multi[1].m_builtin ||
         *multi[1].m_builtin != "hiteffect.osu.soft-hitwhistle" ||
         !multi[2].m_resource || !multi[3].m_resource ||
         std::abs(multi[2].m_gain - .65f) > .001f )
        return false;
    // 显式零组回到 Normal。自定义音替换基础音，不压掉口哨。
    // 第一条基础音来自 Soft，显式零组必须打破这层继承。
    // 两个物件都在同一时间点之后，后者的键音不能污染前者。
    const auto zero   = resolve(notes[3]);
    const auto custom = resolve(notes[4]);
    if ( !zero[0].m_builtin || *zero[0].m_builtin != "hiteffect.note" ||
         !custom[0].m_resource || *custom[0].m_resource != "custom.wav" ||
         !custom[1].m_builtin )
        return false;
    // 文件发布沿用真实扫描入口，预览偏好和皮肤文件都不能泄漏到上传清单。
    const auto result =
        UI::resolveGalleryPublishResources(map, path, nullptr, {}, {});
    // 精确比较整个文件集合，同时排除多传未引用的 drum-hitfinish、
    // 带非法后缀的 whistle1、未选中的 OGG 和重复上传同一文件。
    const std::vector<std::string> expected{
        "Soft-HitNormal.WAV", "custom.wav",       "drum-hitnormal2.wav",
        "main.mp3",           "soft-hitclap.wav", "soft-hitclap2.wav",
        "soft-hitfinish2.wav"
    };
    std::vector<std::string> actual;
    for ( const auto& entry : result.m_assets )
        actual.push_back(Config::pathToUtf8(entry.m_name));
    // 生产目录枚举次序由平台决定，排序只用于比较集合。
    // 还需确认新增采样没有把原歌曲降格为普通附加音。
    std::ranges::sort(actual);
    return actual == expected && result.m_hasMain && !result.m_conflictingPaths;
}

/// @brief 检查已提交的 OSZ 目录，区分软引用缺件与整个事务失败。
/// @param path 刚生成的独立测试包。
/// @param withOverride 是否应包含覆盖声，主音轨与谱面始终必须存在。
/// @note 不依赖读取顺序，压缩包可按照候选列表顺序写入文件。
bool verifyArchive(const fs::path& path, bool withOverride)
{
    // 每次从磁盘重新打开已经关闭的输出，检查落盘中央目录。
    // 不能复用写入端保存的成员列表，否则无法发现未完成的写包事务。
    mz_zip_archive zip{};
    if ( !mz_zip_reader_init_file(&zip, Config::pathToUtf8(path).c_str(), 0) )
        return false;
    // 完整检查成员身份，防止旧输出、漏传主音轨或夹带皮肤回退声蒙混过关。
    const auto has = [&](const char* name) {
        return mz_zip_reader_locate_file(&zip, name, nullptr, 0) >= 0;
    };
    const bool ok =
        has("map.osu") && has("main.mp3") &&
        has("soft-hitclap.wav") == withOverride &&
        mz_zip_reader_get_num_files(&zip) == (withOverride ? 3U : 2U);
    // 即使目录不符合预期也要释放读句柄，避免阻止测试目录清理。
    mz_zip_reader_end(&zip);
    return ok;
}

/// @brief 模拟上传主音轨后，等待队列末尾的可选附件已被删除。
/// @return 进度应仅包含服务端确认的主音轨，且没有挂起文件。
/// @note 不连接公网。手工建立接收过上传确认的进度，
/// 可区分移除计划和调用 finishFile 伪造一次成功这两种行为。
bool verifySkippedUpload()
{
    // 跳过尚未上传的附件要同时减少总件数和总字节，不能当作已传。
    UI::GalleryTransferProgress progress(
        UI::GalleryTransferStage::PreparingUpload);
    progress.start(UI::GalleryTransferStage::Uploading, 2, 150);
    // 第一项已经得到上传确认，代表耗时足以让后面的附件被移动的主音轨。
    // 使用不等长的两个文件，可检测错误地减去前一个文件长度的实现。
    progress.beginFile("main.mp3", 100);
    progress.finishFile();
    progress.beginFile("soft-hitclap.wav", 50);
    progress.skipMissingFile();
    UI::GalleryTransferView  view;
    UI::GalleryChartMetadata metadata;
    // 读取界面实际消费的快照；队列末尾没有下一次 beginFile 帮忙清空文件名。
    progress.read(view, metadata);
    return view.m_completedFiles == 1 && view.m_fileCount == 1 &&
           view.m_totalBytes == 100 && view.m_completedBytes == 100 &&
           view.m_file.empty();
}

/// @brief 准备一份用户确认后的打包清单，同时验证软引用可以单独取消。
/// @param state 初始为空的对话框状态，成功后保留冻结路径用于实际写包。
/// @param map 从项目磁盘文件重新加载的谱面，不依赖编辑器当前选择。
/// @param chart 采样收集的路径基准，夹具的谱面位于项目根目录。
/// @pre 覆盖文件仍在原处。删除步骤必须发生在清单冻结之后。
/// @return 只有自动勾选、手动取消和重新选择都符合预期才通过。
/// @note 使用相同对象重算依赖，以覆盖多次选择之间的状态继承。
bool preparePackage(UI::PackageDialogState& state, const BeatMap& map,
                    const fs::path& chart)
{
    // 直接操纵打包对话框使用的选择状态，避免依赖窗口焦点。
    // 夹具只保留一个主音轨和一份覆盖声。路径来源已在真实项目中验证。
    // 这里聚焦必选和建议选中同时出现时的操作行为。
    state.candidateFiles = { { .relativePath            = "map.osu",
                               .selected                = true,
                               .dependencyRelativePaths = { "main.mp3" },
                               .optionalDependencyRelativePaths =
                                   Logic::OsuHitSounds::collectFiles(map,
                                                                     chart) },
                             { .relativePath = "main.mp3",
                               .resourceType = PackageResourceType::Audio },
                             { .relativePath = "soft-hitclap.wav",
                               .resourceType = PackageResourceType::Audio } };
    state.syncDependencies();
    // 必需音轨与覆盖音效同为 Audio，不能通过文件类型区分锁定状态。
    auto& sound = state.candidateFiles.back();
    if ( !sound.selected || sound.requiredBySelectedBeatmaps ) return false;
    // 软引用可以单独取消，后续依赖重算不得重新覆盖用户操作。
    sound.selected = false;
    state.syncDependencies();
    if ( sound.selected ) return false;
    // 即使用户先取消再选回，软引用身份也由谱面关系决定。
    // 冻结的子集将穿过文件对话框，不能仅依赖选择时的复选状态。
    sound.selected = true;
    state.freezeSelection();

    return state.pendingOptionalPaths.size() == 1 &&
           state.pendingOptionalPaths.front() == sound.relativePath;
}

/// @brief 用实际项目、打包命令和展览预检覆盖文件在确认后消失的情况。
/// @param root 本轮独占的空目录，避免前一轮生成的压缩包掩盖失败。
/// @return 文件存在与删除两种状态的上传清单、包内内容和引用强度均符合预期。
/// @pre 已初始化线程池与音频设备，当前无其他用户工程。
bool verifyOptionalFiles(const fs::path& root)
{
    const auto chart = root / "map.osu";
    const auto clap  = root / "soft-hitclap.wav";
    // 编号一选择无后缀拍手。保留一条显式歌曲提示作为独立的强依赖对照。
    std::ofstream(chart)
        << "osu file format v14\n[General]\nAudioFilename: main.mp3\nMode: 3\n"
           "[Difficulty]\nCircleSize:4\n[TimingPoints]\n0,500,4,2,1,100,1,0\n"
           "[HitObjects]\n64,192,300,1,8,0:0:0:0:\n";
    // 直接打包原格式，不执行音频转换。这里的非空文件只检查引用和归档，
    // 解码测试使用另外的真实 WAV，避免依赖测试机器额外安装的编码器。
    std::ofstream(root / "main.mp3") << "main";
    std::ofstream(clap) << "optional";
    // 真实命令从编辑器全局控制器取当前工程，先完成服务注册，
    // 保证保存脏谱与选择代次的检查没有被替身绕开。
    Logic::EditorEngine::instance();
    auto& controller = Logic::ProjectController::instance();
    if ( !controller.openProject(root).m_opened ) return false;
    // 所有断言共用同一个工程，避免重新打开目录刷新掉要测试的过期登记。
    // 通过局部作用域统一关闭项目，失败时也不会遗留打开的临时工程。
    const bool ok = [&] {
        // 取值快照与展览后台任务一致；写包期间工程可能自行刷新目录。
        // 询问旧资源的引用时必须能稳定访问它原有的身份和相对路径。
        const auto project = *controller.currentProject();
        const auto found   = std::ranges::find(project.m_audioResources,
                                               "soft-hitclap.wav",
                                               &AudioResource::m_path);
        if ( found == project.m_audioResources.end() ||
             found->m_type != AudioTrackType::Effect )
            return false;
        // 这张谱没有显式键音，若识别为普通绑定，就会错误阻止移除文件。
        // 确认只有一条引用还能防止多个消费者分别登记导致计数翻倍。
        using Service   = Logic::ProjectResourceService;
        const auto refs = Service::findAudioResourceReferences(project, *found);
        if ( refs.size() != 1 ||
             refs.front().m_kind !=
                 Logic::BeatmapAudioReferenceKind::OsuHitSoundOverride )
            return false;
        // 资源 ID 恰巧相同也不能把其他目录的同名音效误算为本谱面依赖。
        auto other   = *found;
        other.m_path = "other/soft-hitclap.wav";
        if ( Service::audioReferenceMatchesResource(
                 project, refs.front(), other) )
            return false;
        const auto map = BeatMap::loadFromFile(chart);
        // 预检和发表重新读取同一个工程快照，中途只改变文件系统。
        // 原来的资源登记仍然存在，不能把登记当作强制上传承诺。
        const auto gallery = [&] {
            return UI::resolveGalleryPublishResources(
                map, chart, &project, {}, {});
        };
        // 这里只模拟后台的配套资源准备，绝不实际发表测试帖。
        // 检查软引用标志可捕获文件齐全时仅凭附件数量无法发现的错误。
        const auto before = gallery();
        if ( !before.m_hasMain || before.m_assets.size() != 2 ||
             std::ranges::count(before.m_assets,
                                true,
                                &UI::GalleryCompanion::m_optional) != 1 )
            return false;
        // 反向验证同一个文件被手动指定为配套资源时的合并行为。
        // 仍然只传一次，但用户显式选择的版本不能被静默丢弃。
        // 两条路径同名这一事实不足以推断最终的依赖强度。
        const auto manual = UI::resolveGalleryPublishResources(
            map, chart, &project, { clap }, {});
        if ( manual.m_assets.size() != 2 ||
             std::ranges::any_of(manual.m_assets,
                                 &UI::GalleryCompanion::m_optional) )
            return false;
        UI::PackageDialogState state;
        if ( !preparePackage(state, map, chart) ) return false;
        // 在项目控制器关闭前释放会话，避免异步回调借用已销毁的工程。
        Logic::BeatmapSession session;
        const auto            pack = [&](const char* filename) {
            // 不重新查询磁盘生成选择，模拟路径选择器返回时文件才丢失。
            session.pushCommand(Logic::LogicCommand{ Logic::CmdPackBeatmap{
                .exportPath = Config::pathToUtf8(root / filename),
                .selectedProjectRelativePaths = state.pendingRelativePaths,
                .optionalProjectRelativePaths = state.pendingOptionalPaths } });
            // 命令在更新入口消费。零增量不推进播放，因而无须等待设备回调。
            session.update(0, Config::EditorConfig{}, false);
        };
        // 先证明相同清单能携带确实存在的覆盖音，避免始终忽略覆盖层也通过。
        pack("present.osz");
        if ( !verifyArchive(root / "present.osz", true) ) return false;
        std::error_code ec;
        // 必须真正删除这一个文件，不改清单、不重载项目；
        // 如果删除失败，不能把后一轮仍读到音效误判成依赖逻辑错误。
        if ( !fs::remove(clap, ec) ) return false;
        // 即使项目快照里仍登记该路径，扫描也应解除旧引用，展览只带歌曲。
        // 首次打开打包窗口时若已缺失，应连建议项都不生成。
        // 与下方仍然携带旧选择的命令分别验证两种检查时机。
        if ( !Logic::OsuHitSounds::collectFiles(map, chart).empty() )
            return false;
        const auto after = gallery();
        if ( !after.m_hasMain || !after.m_missingMain.empty() ||
             after.m_assets.size() != 1 ||
             !Service::findAudioResourceReferences(project, *found).empty() )
            return false;
        // 第二次使用第一次冻结的路径。此时只有最终写包入口有机会过滤。
        pack("absent.osz");
        if ( !verifyArchive(root / "absent.osz", false) ) return false;
        auto& sound = state.candidateFiles.back();
        // 加入显式键音后，同一路径重新成为必需项。清单必须撤销旧的豁免。
        state.candidateFiles.front().dependencyRelativePaths.push_back(
            sound.relativePath);
        state.syncDependencies();
        state.freezeSelection();
        if ( !sound.requiredBySelectedBeatmaps ||
             !state.pendingOptionalPaths.empty() )
            return false;
        // 负例使用全新输出路径，旧包仍然存在不能证明事务通过或被拒绝。
        // 预期命令输出缺件错误；文件系统查询失败则不能视作验证通过。
        pack("required.osz");
        return !fs::exists(root / "required.osz", ec) && !ec;
    }();
    (void)controller.closeProject();
    return ok;
}

/// @brief 用真实的特效调度入口检查同一按键的分层播放。
/// @param audio 已使用本轮皮肤预载全部采样的音频管理器。
/// @pre 后端已启动，且没有占用中的用户时间线。
/// @return 每组四个声音在同一时刻都已排入播放队列才通过。
/// @details 通过声音池的预约状态观测混音器提交结果，
/// 不依赖音频回调与测试线程的相对速度，也无需等待整首歌播放。
/// 这项断言无法评估主观音色，单个采样的可解码性由调用方保证。
bool verifyScheduling(Audio::AudioManager& audio)
{
    // 仅成功解码还不能说明调度器接收了四个独立声部。
    // 空时间线提供与生产相同的调度时钟，又不会引入背景音乐。
    // 保持暂停并预约远期事件，避免短促采样在查询状态前已经结束。
    if ( !audio.loadAudioTimeline({}, 65.0, "osu-hit-test").success )
        return false;
    Logic::System::HitFXSystem           fx;
    Logic::System::HitFXSystem::HitEvent event{};
    event.type      = NoteType::NOTE;
    event.timestamp = 60.0;
    event.trackSpan = 1;
    Config::EditorConfig config;
    Logic::OsuHitSounds  sounds;
    // 事件来自玩家区，使用普通键排除滑键宽度增益与草稿静音的影响。
    // 不注册任何项目资源，明确覆盖完全依赖皮肤的声音选择路径。
    // 逐组清理预约，使上一组残留的通道不能满足本组断言。
    // 普通 MMM 物件不进入分层路径。加载完整十二音色后仍只能预约旧键，
    // 并且池基础增益和物件倍率都必须为一，不能随皮肤音色数量变化。
    fx.triggerAudio(event, 4, 0, config);
    // 空时间线停在零秒，远期预约依旧占据通道，短采样也不会在断言前结束。
    // 这里只验证声音来源与线性增益，不以驱动端的响度代替创作选择。
    bool scheduled = audio.isSFXPlaying("hiteffect.note") &&
                     audio.getSFXPoolVolume("hiteffect.note") == 1.0F &&
                     fx.sampleVolumeForEvent(event) == 1.0F;
    for ( const auto name : Config::OSU_HIT_NAMES ) {
        // 同时检查普通组别名没有独立发声，其余十一项也应保持空闲。
        if ( audio.isSFXPlaying("hiteffect.osu." + std::string(name)) )
            scheduled = false;
    }
    audio.clearAllScheduledSoundEffects();
    for ( std::uint8_t bank = 1; bank <= 3; ++bank ) {
        // 四位全开，基础音与三种附加音必须同时存在。
        // 用同一事件调度，检查叠加时后一次调用不会取消前一个声音。
        const auto layers = sounds.resolve(
            { .m_mask = 15, .m_normal = bank }, event.timestamp, nullptr);
        for ( const auto& layer : layers ) {
            if ( layer.m_builtin ) fx.triggerAudio(event, 4, 0, config, &layer);
        }
        // 在最后一层提交之后统一检查，避免只验证某个瞬间的单独状态。
        scheduled =
            scheduled && std::ranges::all_of(layers, [&](const auto& layer) {
                return layer.m_builtin && audio.isSFXPlaying(*layer.m_builtin);
            });
        audio.clearAllScheduledSoundEffects();
    }
    // 在下一套皮肤清空音效池之前，先卸载持有声音引用的时间线。
    audio.unloadAudioTimeline();
    return scheduled;
}

/// @brief
/// 使用实际皮肤脚本与声音池验证文件可用性，避免把只有路径的声明当作资源。
/// @note 可选皮肤导入独立测试根，不修改用户的皮肤选择与安装目录。
/// @param skin 实际加载的皮肤目录，要求十二个采样均来自该目录。
/// @param assets 翻译表的只读根目录，与当前用户的持久化配置无关。
/// @return 只在全部槽位均成功登记并解码时通过。
bool verifySkin(const fs::path& skin, const fs::path& assets)
{
    // 必须执行 Lua 才能检查最终展开后的点分键和相对路径。
    // 直接枚举音频文件无法发现一个槽位覆盖另一个槽位的错误。
    auto& manager = Config::SkinManager::instance();
    if ( !manager.loadSkin(Config::pathToUtf8(skin / "skin.lua"),
                           assets / "translations") )
        return false;
    auto& audio = Audio::AudioManager::instance();
    // 每次调用都可能加载不同皮肤，先清池以排除上一次成功解码的影响。
    audio.clearSoundEffects();
    const auto& paths = manager.getData().audioPaths;
    for ( const auto name : Config::OSU_HIT_NAMES ) {
        // 基础音复用已有键，其他十一项必须各自命中独立有效文件。
        const auto key = name == "normal-hitnormal"
                             ? "hiteffect.note"
                             : "hiteffect.osu." + std::string(name);
        // 测试的两套皮肤都是完整音效组。若漏写某个键，
        // SkinLoader 会回退到用户目录，必须在这里发现越界路径。
        const auto it = paths.find(key);
        if ( it == paths.end() ) return false;
        // 目录名可能含非 ASCII 字符，按路径分量检查而非按字节前缀。
        // 例如同级的同名前缀目录不属于这次安装的皮肤。
        const auto relative = it->second.lexically_relative(skin);
        if ( relative.empty() || *relative.begin() == ".." ) return false;
        // 时长来自已经接入的实际音效池，不以文件存在代替解码成功。
        const auto path = Config::pathToUtf8(it->second);
        if ( !audio.preloadSoundEffect(key, path) ||
             audio.getSFXDuration(key) <= 0 )
            return false;
    }
    // 路径、格式与池初始化都通过后，才有条件验证最终按键事件。
    return verifyScheduling(audio);
}

/// @brief 可选的本地实谱验证，不在测试中下载或重写第三方谱面。
/// @note 只读传入文件；至少一个隐式采样必须出现在上传清单并能解码。
/// @param chart 外部指定的绝对路径，必须是带有标准采样附件的谱面。
/// @details 不假定文件数量、谱面名称或轨数，便于复用不同难度。
/// 真实谱面中显式键音与隐式附加音可并存，必须同时保留。
bool verifyRealChart(const fs::path& chart)
{
    const auto map = BeatMap::loadFromFile(chart);
    // 两个调用分别代表打包依赖和最终上传结果。
    // 路径安全策略仍由发布器执行，因此仅匹配到文件并不保证能发布。
    const auto names = Logic::OsuHitSounds::collectFiles(map, chart);
    const auto result =
        UI::resolveGalleryPublishResources(map, chart, nullptr, {}, {});
    // 按真实谱面的相邻目录构造项目资源表，验证播放分支能找回所有隐式层。
    // 这里刻意使用原始文件名作资源键，便于直接比较两种收集结果。
    // 项目 ID 与文件名不同时的映射另由固定夹具验证。
    Project project;
    project.m_projectRoot = chart.parent_path();
    // 独立枚举目录，不能用收集器的结果初始化项目，否则漏采会同时
    // 影响实际值和期望值。交给播放索引本身过滤无关后缀和未使用的音色。
    // 测试目录允许出现其他难度或子目录，但只登记直接相邻的普通文件。
    std::error_code ec;
    for ( fs::directory_iterator it(chart.parent_path(), ec), end;
          !ec && it != end;
          it.increment(ec) ) {
        if ( !fs::is_regular_file(it->symlink_status(ec)) ) continue;
        const auto name = Config::pathToUtf8(it->path().filename());
        // 这里只需要候选文件的路径和身份，实际解码推迟到最终集合确定后。
        // 不对整个曲包执行预载，避免主音轨占用按键声音池。
        auto& resource  = project.m_audioResources.emplace_back();
        resource.m_type = AudioTrackType::Effect;
        resource.m_id   = name;
        resource.m_path = name;
    }
    // 目录读取中断时，即使已枚举的文件足以满足清单，也不接受部分结果。
    if ( ec ) return false;
    Logic::OsuHitSounds sounds;
    sounds.load(map, &project);
    std::set<std::string> played;
    // 直接加载的 osu! 文件没有项目重映射，绑定保留原始文件名。
    // 自定义键音仍由通用绑定上传，不能计入隐式文件集合。
    const auto checkNote = [&](const auto& note) {
        const auto& binding = note.getSampleBinding();
        if ( binding &&
             !result.m_references.contains(binding->m_audioResourceId) )
            return false;
        // 按每个键的实际起始时间取样，不能用预读窗口的起点代替。
        // 跨越多个时间点的长条也只使用头部时刻的音效组。
        const auto layers =
            sounds.resolve(sounds.parse(note.m_metadata, note.m_type),
                           note.m_timestamp / 1000.,
                           binding ? &*binding : nullptr);
        for ( const auto& layer : layers ) {
            // 同一按键可同时使用显式键音和隐式附加音。
            // 用借用地址区分层来源，两个不同物件可能恰好指向同名文件。
            // 只排除绑定层本身，不能跳过整个物件。
            if ( layer.m_resource &&
                 (!binding || layer.m_resource != &binding->m_audioResourceId) )
                played.insert(*layer.m_resource);
        }
        return true;
    };
    // 逐个访问源容器，避免依赖编辑会话后续才建立的物件引用索引。
    // 收集器与有序集合都按原名排序，因此可以检测缺层及重复项。
    if ( !std::ranges::all_of(map.m_noteData.notes, checkNote) ||
         !std::ranges::all_of(map.m_noteData.holds, checkNote) ||
         !std::ranges::equal(played, names) )
        return false;
    for ( const auto& name : names ) {
        const auto file = chart.parent_path() / Config::utf8ToPath(name);
        // 保留实际命中的文件名，便于与原包逐层核对。
        // 解码使用源目录真实字节，不能误用皮肤的同名音效。
        XINFO("实谱隐式采样 {}", name);
        if ( !result.m_references.contains(name) ||
             !Audio::AudioManager::instance().preloadSoundEffect(
                 name, Config::pathToUtf8(file)) )
            return false;
    }
    // 此处不对不同难度的采样数量作固定假设。
    // 同一压缩包允许某个难度只使用其他难度所需文件的一部分。
    // 全部选用皮肤音效的谱面不足以验证附件识别，应明确失败。
    return !names.empty();
}
}  // namespace

/// @brief CTest 传入只读资产目录与独立测试输出目录。
/// @details 启动生产解码路径，使用虚拟设备，不依赖用户的实际声卡。
/// @param argc 仅接受 CTest 注册的两条目录路径。
/// @param argv 自带皮肤与翻译目录、生成临时谱面的目录。
/// @return 2 表示谱面选择或清单错误，3 表示音频或可选探针失败。
/// @note 不指定环境变量时无需下载原版音频或第三方谱面。
int main(int argc, char** argv)
{
    if ( argc != 3 ) return 1;
    // 加载器和音频后端都有独立诊断日志，需在运行它们之前完成初始化。
    XLogger::init("OsuHitSoundsTest");
    const auto      assets = MMM::Config::utf8ToPath(argv[1]);
    const auto      root   = MMM::Config::utf8ToPath(argv[2]);
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    // 文件匹配可完全脱离音频设备验证，失败时不创建工作线程。
    if ( ec || !verifySelection(root) ) return 2;
    if ( !verifyPlacement(root) ) {
        XERROR("画笔音色未能按单选规则保存并重新载入");
        return 2;
    }
    // 强制 SDL 并清空用户设备名，配合 CTest 的虚拟驱动。
    // 这项检查只确认解码与音效池，不能代替实体声卡听感验证。
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    settings.audioPlaybackBackend = MMM::Config::AudioPlaybackBackend::SDL;
    settings.sdlAudioOutputDeviceName.clear();
    // 音频管理器借用全局解码线程池，启动与退出必须互为逆序。
    MMM::Runtime::AppThreadPool::instance().init();
    auto& audio = MMM::Audio::AudioManager::instance();
    audio.init();
    bool ok = verifySkin(assets / "skins/mmm-default", assets);
    // 内置 Legacy 必须直接从资产树加载，不能依赖用户预先导入独立包。
    // 两套皮肤分别解码，确保默认回退没有掩盖原版采样缺失。
    ok = ok && verifySkin(assets / "skins/osu-legacy", assets);
    // 外部包的安装流程独立于内置目录，保留按需验证入口。
    // 显式指定后必须执行 MSK 导入，不能只测试解压出来的目录。
    if ( const char* package = std::getenv("MMM_OSU_TEST_SKIN") ) {
        // 导入器会拒绝覆盖同名皮肤。每轮只在新建的空目录内导入，
        // 并且仅在成功取得该目录所有权后执行递归清理。
        const auto temp =
            root /
            std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count());
        if ( !std::filesystem::create_directory(temp, ec) )
            ok = false;
        else {
            const auto result = MMM::Config::SkinPackageService::importPackage(
                MMM::Config::utf8ToPath(package), temp / "skins");
            // 可选包必须自带许可文本，不能把源码仓库内的外部文件当作许可附件。
            if ( !result.success )
                XERROR("皮肤导入失败 {}", result.errorMessage);
            ok = ok && result.success &&
                 std::filesystem::is_regular_file(
                     result.installedDirectory / "LICENCE.md", ec) &&
                 // 独立安装时仍须能够找到每份音频对应的上游来源。
                 std::filesystem::is_regular_file(
                     result.installedDirectory / "NOTICE.txt", ec) &&
                 verifySkin(result.installedDirectory, assets);
            // 每个声音已同步预载完毕，后续实谱探针不再借用皮肤文件。
            std::filesystem::remove_all(temp, ec);
        }
    }
    // 实谱路径显式传入；不扫描用户谱面库，也不写回任何格式转换结果。
    if ( const char* chart = std::getenv("MMM_OSU_TEST_CHART") )
        ok = ok && verifyRealChart(MMM::Config::utf8ToPath(chart));
    // 每轮独占目录，使重复运行不借用旧的包，也不会打开真实用户的工程。
    // 测试输出根已有解析夹具，不可直接充当项目目录；
    // 否则同名的覆盖音效可能来自另一套夹具，删除断言将失去意义。
    const auto temp =
        root /
        ("soft-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    if ( !std::filesystem::create_directory(temp, ec) ||
         !verifyOptionalFiles(temp) ) {
        XERROR("覆盖音效软引用检查失败");
        ok = false;
    } else {
        // 失败时保留目录，以便直接解压两个包定位差异。
        std::filesystem::remove_all(temp, ec);
    }
    ok = ok && verifySkippedUpload();
    // 初始化后即使某个探针失败，也必须让后端释放音效池与混音节点。
    audio.shutdown();
    MMM::Runtime::AppThreadPool::instance().shutdown();
    return ok ? 0 : 3;
}
