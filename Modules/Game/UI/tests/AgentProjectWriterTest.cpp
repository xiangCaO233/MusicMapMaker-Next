#include "../src/ui/ai/AgentProjectWriter.h"

#include "config/Utf8Path.h"
#include "log/colorful-log.h"
#include "logic/ProjectStorage.h"
#include "mmm/beatmap/BeatMap.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <system_error>

/// @file AgentProjectWriterTest.cpp
/// @brief 检查智能体独立项目写入和重新加载的领域结果。
/// @details 所有文件由测试在 CTest 提供的构建输出目录生成。
/// 不读取个人下载目录，不调用模型，不改变活动工作区。
namespace
{
/// @brief 原生项目写入和加载共同使用的参数值。
using Json = nlohmann::json;
/// @param value 已完成的实际断言结果，不在日志函数里再次执行测试操作。
/// @param message 定位此次失败的稳定标签。
/// @return 与输入保持一致，以便测试入口立即返回非零。
/// @brief 失败条件使用项目日志输出，便于 CTest 定位具体断言。
bool check(bool value, const char* message)
{
    if ( !value ) XERROR("AgentProjectWriterTest: {}", message);
    return value;
}

/// @brief 构造四轨固定 BPM 的可复现候选请求。
/// @details 正向覆盖单点、长条、滑键与连续折线，秒数不对齐四分网格。
/// @return 单次写入的全部参数，调用方可复制并修改指定错误字段。
/// @note 折线先沿零号轨持续，再向二号轨滑动；起终点严格连续。
/// 请求不依赖输入文件名解析元数据；中文标题验证原生 UTF-8 持久化。
Json request()
{
    return { { "title", "离线生成测试" },
             { "artist", "Artist" },
             { "creator", "Creator" },
             { "version", "Draft" },
             { "bpm", 150 },
             { "offsetMs", -25 },
             { "lanes", 4 },
             { "operations",
               Json::array(
                   { { { "op", "note.create" },
                       { "lane", 0 },
                       { "timeSeconds", 1.125 } },
                     { { "op", "hold.create" },
                       { "lane", 1 },
                       { "timeSeconds", 2 },
                       { "endSeconds", 3 } },
                     { { "op", "flick.create" },
                       { "lane", 3 },
                       { "timeSeconds", 4 },
                       { "endLane", 2 } },
                     { { "op", "polyline.create" },
                       { "segments",
                         Json::array({ { { "type", "hold" },
                                         { "lane", 0 },
                                         { "timeSeconds", 5 },
                                         { "endSeconds", 6 } },
                                       { { "type", "flick" },
                                         { "lane", 0 },
                                         { "timeSeconds", 6 },
                                         { "endLane", 2 } } }) } } }) } };
}
}  // namespace

/// @brief 在独立构建目录里创建并重新加载项目，然后测试拒绝覆盖与取消。
/// @param argc 参数必须恰好包含一个输出目录。
/// @param argv 输出路径由测试注册传入，不允许在资源目录运行。
/// @return 全部往返与失败边界通过时为零。
/// @details 输出路径必须指向 test_output，避免测试误写源码或用户目录。
int main(int argc, char** argv)
{
    if ( argc != 2 ) return 2;
    // CTest 为本测试分配独立输出根，每次运行仅替换其下的固定夹具。
    // 该路径不来自项目数据或远程模型，测试输入不会触及源码资源。
    const auto root = MMM::Config::utf8ToPath(argv[1]);
    // 只清理由本测试此前产生的固定子目录，不清理调用者传入的根。
    // 路径检查也拒绝相对路径，免受测试工作目录变化影响。
    if ( !root.is_absolute() || MMM::Config::pathToUtf8(root).find(
                                    "test_output") == std::string::npos )
        return 2;
    // error_code 接收建目录失败，避免测试以异常机制处理权限和空间问题。
    // 父目录准备失败需要立即退出，后续断言不应误判为写入器失败。
    std::error_code ec;
    std::filesystem::create_directories(root, ec);
    if ( ec ) return 2;
    // 固定子目录便于重复运行，原生项目的目录不能与源音频放在一起。
    // 音频在夹具顶层，项目创建失败回收时不能把它连带删除。
    const auto output = root / "writer-fixture";
    std::filesystem::remove_all(output, ec);
    std::filesystem::create_directory(output, ec);
    if ( ec ) return 2;
    // 文件内容只用于验证复制保持一致，音频解码由独立输入服务负责。
    // 不能使用个人媒体资源来判断项目存储正确与否。
    const auto audio = output / "source.wav";
    {
        std::ofstream out(audio, std::ios::binary);
        out << "RIFF-test-data";
    }
    const auto projectPath = output / "result";
    // 创建前没有任何 ProjectController 或会话，覆盖无项目状态的核心用途。
    // 所有输出由工具返回的路径与正式加载器交叉检查。
    auto       args = request();
    const auto result =
        MMM::UI::Agent::createAgentProject(audio, projectPath, args, {});
    if ( !check(!result.contains("error") && result.value("notes", 0) == 4,
                "create") )
        return 3;
    // 通过正式的项目读取器重组分片，不能仅检查几个输出文件存在。
    // 检查相对资源路径及 ID 同步，以覆盖打开项目后的播放关联。
    // 项目配置由多个文件重组，错误字段可能只在 load 时暴露。
    // 不手工构造已加载的领域对象来绕开序列化契约。
    const auto loaded = MMM::Logic::ProjectStorage{}.load(projectPath);
    if ( !check(
             loaded.m_success && loaded.m_project.m_beatmaps.size() == 1 &&
                 loaded.m_project.m_audioResources.size() == 1 &&
                 loaded.m_project.m_metadata.m_mapper == "Creator" &&
                 loaded.m_project.m_audioResources.front().m_path == "main.wav",
             "project reload") )
        return 3;
    // 谱面也经正式加载器，确保子段引用和毫秒单位可以往返。
    // 长条与滑键容器分别包含一个顶层实体和一个折线子段。
    // 检查真实生成文件，而非 buildObjects 的中间值。
    // 零基玩家轨和首条 BGM 的绝对轨道索引应保持区分。
    auto map = MMM::BeatMap::loadFromFile(projectPath / "chart.mmm");
    if ( !check(
             map.m_baseMapMetadata.title == "离线生成测试" &&
                 map.m_baseMapMetadata.track_count == 4 &&
                 map.m_noteData.notes.size() == 1 &&
                 map.m_noteData.notes.front().m_timestamp == 1125 &&
                 map.m_noteData.holds.size() == 2 &&
                 map.m_noteData.flicks.size() == 2 &&
                 map.m_noteData.polylines.size() == 1 &&
                 map.m_noteData.polylines.front().m_subNotes.size() == 2 &&
                 map.m_audioSamples.size() == 1 &&
                 map.m_audioSamples.front().m_track == 4 &&
                 map.m_audioSamples.front().m_audioResourceId == "agent-main" &&
                 map.m_timings.front().m_bpm == 150 &&
                 map.m_timings.front().m_timestamp == -25,
             "chart reload") )
        return 3;
    // 重复请求必须保留第一次创建的全部文件，不能接管已有的空或非空目录。
    // 这也验证拒绝路径没有错误设置目录清理所有权。
    // 把已有项目目录作为第二次创建目标模拟用户重复点击。
    // 失败后必须还能读到原先的文件，才能证明未覆盖和未误清理。
    const auto twice =
        MMM::UI::Agent::createAgentProject(audio, projectPath, args, {});
    if ( !check(twice.contains("error") &&
                    std::filesystem::exists(projectPath / "chart.mmm"),
                "no overwrite") )
        return 3;
    // 错误几何应在磁盘写入之前终止，目标目录不能留下空壳。
    // 负轨道、小数轨道和越界轨道需要相同的拒绝行为。
    // 每次只改变一个输入，便于确认失败来自轨道语义检查。
    // 若改成整体损坏 JSON，这些边界可能被更早的字段检查遮盖。
    for ( const Json bad : { Json(-1), Json(1.5), Json(4) } ) {
        // 使用新的固定目标名观察失败是否产生任何目录副作用。
        // 上一次无效尝试不应给下一次测试留下已有目录。
        args["operations"][0]["lane"] = bad;
        const auto fail               = MMM::UI::Agent::createAgentProject(
            audio, output / "invalid", args, {});
        if ( !check(fail.contains("error") &&
                        !std::filesystem::exists(output / "invalid"),
                    "invalid lane") )
            return 3;
    }
    // 空谱也是合法的创建用途，后续可通过工具继续填写。
    // 取消令牌在第一步观察，源文件与已有项目都应保持完整。
    // 空操作数组保留项目与音轨创建，后续生成可以从空谱继续。
    // 不把缺少 operations 字段和显式空数组视为同一输入。
    args["operations"] = Json::array();
    const auto empty =
        MMM::UI::Agent::createAgentProject(audio, output / "empty", args, {});
    std::stop_source cancelled;
    // 取消源在调用前就停止，断言检查早期取消分支。
    // 后续全量测试也不需要麦克风或模型凭据。
    cancelled.request_stop();
    // 提前取消必须比文件写入先发生，不能用创建后再删来伪造无副作用。
    // 源音频长度与原项目存在性单独检查，避免只验证返回文本。
    const auto stopped = MMM::UI::Agent::createAgentProject(
        audio, output / "cancelled", args, cancelled.get_token());
    if ( !check(!empty.contains("error") && stopped.contains("error") &&
                    !std::filesystem::exists(output / "cancelled") &&
                    std::filesystem::file_size(audio) == 14,
                "empty and cancel") )
        // 返回前没有任何后台任务或活动工作区需要停止。
        // 夹具留在构建输出目录，可在失败时复查原生文件格式。
        return 3;
    return 0;
}
