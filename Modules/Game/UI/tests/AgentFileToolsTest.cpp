/// @file AgentFileToolsTest.cpp
/// @brief 通过生产工具和任务桥验证外部文件访问的权限边界。
/// @details CTest 默认只依赖独占临时目录，不需要模型账户、网络或媒体程序。
/// 批准回归使用托管搜索的请求前询问，并用缺失附件在网络之前终止。
/// 文件回归对每次调用独立批准，检查允许单次操作不产生永久授权。
/// 目录回归验证非递归删除，链接回归确保不能按音频后缀绕过文件类型。
/// 非法节奏回归检查创建请求在批准与落盘之前失败。
/// --rg 在检测到本机工具时独立验证真实搜索，不调用 shell。
/// 手动第三参数仍保留下载、分析、创建和重载的完整真实媒体流程。
/// 该地址必须是本机回环 HTTP 服务，默认测试不会访问公网素材。
/// 本文件中的短轮询只驱动测试中的后台任务，不属于应用同步策略。
#include "../src/ui/ai/AgentFileTools.h"
#include "../src/ui/ai/EditorAgentTask.h"
#include "config/StagedFile.h"
#include "config/Utf8Path.h"
#include "log/colorful-log.h"
#include "logic/ProjectStorage.h"
#include "mmm/beatmap/BeatMap.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace
{
using namespace MMM::UI;
namespace fs = std::filesystem;
using Json   = nlohmann::json;

/// @brief 直接使用聊天工作线程的批准槽，不需要模型账号或窗口。
/// @details 完整交付一次决定后再发第二次，验证同轮授权不会泄漏给后续操作。
/// @param root 独占的测试目录，用于构造必定不存在的媒体路径。
/// @return 允许、拒绝、取消及提前停止都得到完整回执时为真。
bool decisions(const fs::path& root)
{
    // 相同 Task 复用于三次请求，覆盖上轮决定残留到下一轮的风险。
    // 不能通过每次重建 Task 绕开批准槽的清空逻辑。
    Agent::Task task;
    // 预先到达的决定也不能成为后续一轮的默认授权。
    // 搜索确认在附件检查前发生，坏附件保证测试绝不会执行网络请求。
    // 这次没有任何待批准请求，提前交付的允许不能成为默认答案。
    // 后续必须仍能观察到真实的 approval 增量才说明没有自动放行。
    task.respond(true);
    for ( int decision : { 1, 0, -1 } ) {
        // 每轮提供独立的消息快照，生产 poll 只向当前助手消息合并增量。
        // 不引用实际账号、会话存档或编辑器窗口。
        AgentState state;
        state.m_messages.push_back({ "assistant", {}, {}, {} });
        MMM::AI::Request request;
        // 开启搜索使请求必定进入批准槽，且发生在任何网络发送之前。
        // 不使用真实提供方，不能依赖认证失败来证明权限询问成立。
        request.m_search = true;
        request.m_messages.push_back(
            { { "role", "user" }, { "text", "test" } });
        Agent::FileOptions options;
        // 每轮文字都不同，检查任务发布的就是本轮提示。
        // 如果读到了上一轮延迟到达的批准消息，测试必须失败。
        options.m_webPrompt = "test approval " + std::to_string(decision);
        // 测试专用的缺失文件不能从用户环境意外解析出来。
        // 附件名为普通绝对路径，错误由生产媒体准备入口反馈。
        task.start(std::move(request),
                   { MMM::Config::pathToUtf8(root / "missing-approval.wav") },
                   {},
                   Agent::Tools({}),
                   options);
        // 时间边界只用于测试失败检测，不能在超时后默认授权。
        // 到期统一 stop 回收工作线程，避免 future 析构永久等待。
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        bool sawApproval = false, completed = false;
        while ( std::chrono::steady_clock::now() < deadline ) {
            // poll 本身不能等待后台，测试循环代替 UI 帧持续交换增量。
            // 先取批准再决定，避免靠线程调度偶然赶上 respond。
            auto done = task.poll(state);
            if ( !sawApproval && !state.m_approval.empty() ) {
                // 不匹配意味着旧请求污染，结束后台任务再离开作用域。
                // 所有失败出口都必须取消等待，否则测试会卡在 future 析构。
                if ( state.m_approval != options.m_webPrompt ) {
                    // 即便超时也主动发出停止令牌，让条件变量从等待中退出。
                    // 已完成并被 poll 消费的 future 再 stop 也应安全。
                    task.stop();
                    return false;
                }
                sawApproval = true;
                // 三轮共用实例，确认答复槽会在下一次提示前清空。
                // 取消通过 stop_token 唤醒，不给后台伪造拒绝消息。
                // 拒绝只是本次搜索禁用，后续附件检查仍会完整执行。
                // 允许同样不能跳过附件错误并把普通聊天误发到远端。
                if ( decision < 0 )
                    task.cancel();
                else
                    task.respond(decision != 0);
            }
            // 媒体输入错误或取消都必须转成显式完成结果。
            // 同时核对批准文字已清空，避免 UI 在请求结束后仍显示卡片。
            if ( done ) {
                completed = !done->m_error.empty() && state.m_approval.empty();
                break;
            }
            // 这是测试驱动的有界轮询，不属于 UI 或工具生产同步路径。
            // deadline 保证审批卡片没有发布时也能回收并明确失败。
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        task.stop();
        if ( !sawApproval || !completed ) return false;
    }
    // 已停止的外部令牌覆盖退出先于等待启动的情况，不需要构造 UI。
    std::stop_source stop;
    stop.request_stop();
    // 此调用完全同步，已停止令牌不能进入条件变量等待。
    // 不把取消解释为批准，也不要求再有一次 UI 响应。
    return !task.approve("already stopped", stop.get_token());
}

/// @brief 访问范围由桌面用户选择的权限和实际路径决定，不能由 JSON 提升。
/// @param options 测试用的虚拟下载和音乐目录，绝不指向用户的家目录。
/// @return 权限拒绝次数与实际无副作用都满足预期时为真。
/// @details 此阶段没有创建输入文件，拒绝不能被文件不存在掩盖。
bool permissions(Agent::FileOptions options)
{
    int prompts = 0;
    // 回调只计数有实质说明的提示，空描述不能算一次有效授权请求。
    // 每个操作都明确拒绝，因此下方不得产生哨兵输出。
    auto deny = [&](std::string details) {
        if ( !details.empty() ) ++prompts;
        return false;
    };
    // 没有活动谱面也应能发现完整的外部工具，未知工具不能兜底执行。
    // 工具目录与调度白名单必须一一对应。
    // 不能通过一个未知名称落入默认写入分支。
    auto definitions = Json::array();
    Agent::appendFileTools(definitions);
    // 测试侧独立判断平台。即使声明和白名单同时错误开放 Shell 也要失败。
#if defined(_WIN32)
    constexpr bool shell = false;
#else
    constexpr bool shell = true;
#endif
    // 桌面三平台共享八个工具，只有 Linux 和 macOS 额外登记命令解释器。
    // Python、视频提取和搜索应不受 Shell 开关影响。
    if ( definitions.size() != (shell ? 9 : 8) ||
         Agent::FileTools::accepts("edit_commit") ||
         Agent::FileTools::accepts("run_command") != shell ||
         !Agent::FileTools::accepts("rg") ||
         !Agent::FileTools::accepts("run_python") )
        return false;
    // 逐项比对白名单，避免数量相同但实际包含不支持的工具。
    for ( const auto& tool : definitions )
        if ( !Agent::FileTools::accepts(tool["name"].get<std::string>()) )
            return false;
    // Ask 是默认权限。即使列系统下载目录，也必须先交付用户决定。
    // 访问失败应来自授权拒绝，而非读取目录以后的附带错误。
    Agent::FileTools ask(options, {}, deny);
    if ( !ask.call("list_files", Json::object()).contains("error") ||
         prompts != 1 )
        return false;
    // 自动模式不继承前一个实例已经请求但被拒绝的权限。
    // 其低风险放行仅基于宿主提供的目录和操作类型。
    options.m_mode = AgentAccess::Auto;
    // Auto 的低风险范围由实际系统目录决定，模型不能修改该策略。
    // 目录列举成功不代表文本读取或脚本执行也自动获得授权。
    Agent::FileTools automatic(options, {}, deny);
    // 自动模式只列预设目录中的音频。请求其他文件和显式读取文本均需要批准。
    // 若权限丢失，执行器将尝试实际写入哨兵文件，下面同时验证磁盘状态。
    if ( automatic.call("list_files", Json::object()).contains("error") ||
         prompts != 1 )
        return false;
    if ( !automatic.call("list_files", { { "audioOnly", false } })
              .contains("error") ||
         !automatic.call("read_text", { { "path", "downloads/info.txt" } })
              .contains("error") ||
         !automatic.call("run_python", { { "code", "print(42)" } })
              .contains("error") ||
         !automatic.call("run_command", { { "command", "echo 42" } })
              .contains("error") ||
         !automatic
              .call("manage_file",
                    { { "path", "downloads/no.txt" },
                      { "content", "x" },
                      { "action", "write" } })
              .contains("error") ||
         !automatic
              .call("extract_audio",
                    { { "url", "https://example.invalid/test" },
                      { "destination", "downloads/no.mp3" } })
              .contains("error") )
        return false;
    // 自动模式可以列最近的音乐，但递归文件搜索即使路径相同也必须询问。
    // Windows 拒绝未登记的 run_command 不应产生任何确认卡片。
    if ( !automatic
              .call("rg", { { "path", "downloads" }, { "pattern", "secret" } })
              .contains("error") )
        return false;
    // 无内容条件的枚举必须显式选择 files。额外选项不应透传到原生命令行。
    // 错误参数不应靠现场批准才能被拒绝，故同时验证提示数未增加。
    if ( !automatic.call("rg", { { "path", "downloads" } }).contains("error") ||
         !automatic
              .call("rg",
                    { { "path", "downloads" },
                      { "pattern", "x" },
                      { "pre", "bad" } })
              .contains("error") ||
         !automatic
              .call("rg",
                    { { "path", "downloads" },
                      { "mode", "files" },
                      { "limit", 201 } })
              .contains("error") )
        return false;
    // 非法跳转不应触发批准提示，更不能进入本地工具执行器。
    // 同时检查磁盘状态，防止返回错误但工具已经完成部分写入。
    // 跳转路径在授权前被拒绝，不能再增加提示计数。
    return prompts == (shell ? 8 : 7) &&
           !fs::exists(options.m_downloads / "no.txt") &&
           automatic.call("read_text", { { "path", "downloads/../x" } })
               .contains("error");
}

/// @brief 使用真实的 rg 验证四种输出、特殊文件名和检索错误。
/// @param options 经测试入口显式重定向的下载目录。
/// @return 工具结果按路径、行号和字节列完整返回时为真。
/// @details 不依赖源树中的文件，也不依赖开发机的音乐目录或用户配置。
bool searchFixture(Agent::FileOptions options)
{
    // 子目录中的中文和空格都必须作为单独 argv 的一部分原样传递。
    // 内容中的冒号和重复匹配用于区分按行计数与正则匹配总数。
    auto folder = options.m_downloads / MMM::Config::utf8ToPath("搜索 目录");
    std::error_code ec;
    // 夹具目录位于 CTest 提供的独占子树内。
    // 使用空格验证文件名不会被拆为两个参数，减号验证不会被当成选项。
    if ( !fs::create_directories(folder, ec) ) return false;
    const auto file = folder / "-demo file.txt";
    std::ofstream(file, std::ios::binary)
        << "intro\n谱:Beat:Beat\nBeat 42\n--pre=bad\n";
    std::ofstream(folder / "other.md") << "Beat";
    // 排除集合中的链接不能泄漏目标正文。部分 Windows 机器不允许创建链接，
    // 这种情况下仍然验证目录、计数、文件筛选和平台路径分隔规则。
    fs::create_symlink(file, folder / "link.txt", ec);
    options.m_mode = AgentAccess::Full;
    Agent::FileTools tools(options, {}, [](std::string) { return false; });
    // 即使本机选择了完全访问，搜索仍须遵守结构化参数限制。
    // 断言无需人工批准即可完成，确保执行走的是专用工具入口。
    Json       q      = { { "path", "downloads" },
                          { "pattern", "beat" },
                          { "ignoreCase", true },
                          { "glob", "*.txt" } };
    const auto run    = [&] { return tools.call("rg", q); };
    auto       output = run();
    // 一个汉字和冒号占四个字节，紧接的第一个命中应为第 5 字节。
    // 输出路径必须相对于搜索根目录，不能包含测试进程的绝对目录。
    // 以原生路径比较，避免平台分隔符差异引发假失败。
    // 使用有界的对象比较避免输出格式不符时访问不存在的数组项。
    if ( output.contains("error") || output["truncated"] != false ||
         output["results"].size() != 2 ) {
        XERROR("rg: {}", output.dump());
        return false;
    }
    auto row = output["results"][0];
    if ( row["line"] != 2 || row["byteColumn"] != 5 ||
         row["text"] != "谱:Beat:Beat" ||
         row["path"] != MMM::Config::pathToUtf8(
                            file.lexically_relative(options.m_downloads)) )
        return false;
    // 限制按整个输出生效，存在未返回的记录时必须明确标记截断。
    q["limit"] = 1;
    output     = run();
    if ( output["truncated"] != true || output["results"].size() != 1 )
        return false;
    // 排除同名模式的其他扩展名，确认计数对象只含匹配行数。
    // 命中一行内重复的 Beat 只计一行，下一行另计一次。
    // 前一个用例的 limit=1 只限制返回的文件数，不限制文件内部搜索。
    q["mode"] = "count";
    output    = run();
    if ( output["results"].size() != 1 || output["results"][0]["count"] != 2 )
        return false;
    // 只列命中文件时精确检查对象结构，不能包含意外泄露的正文和坐标。
    q["mode"] = "files_with_matches";
    if ( run()["results"] != Json::array({ Json{ { "path", row["path"] } } }) )
        return false;
    // 文件枚举无需表达式，不能把目录中的同类链接当成第二个普通文件。
    q = { { "path", "downloads" }, { "mode", "files" }, { "glob", "*.txt" } };
    if ( run()["results"] != Json::array({ Json{ { "path", row["path"] } } }) )
        return false;
    // 这里改为直接传绝对文件路径。即使工作目录有其他匹配文件，
    // 单文件模式也不能递归读取父目录的其他内容。
    // 以选项前缀开头的搜索词和文件名均只能按字面处理。
    // 显式正则可匹配数字，但同一表达式在字面模式下应返回空数组。
    q = { { "path", MMM::Config::pathToUtf8(file) },
          { "pattern", "--pre=bad" },
          { "fixedStrings", true } };
    if ( run()["results"].size() != 1 ) return false;
    q["pattern"] = "Beat [0-9]+";
    // 同时检查空数组而非仅判断结果条数，避免把工具执行失败当作无匹配。
    if ( run()["results"] != Json::array() ) return false;
    q["fixedStrings"] = false;
    if ( run()["results"].size() != 1 ) return false;
    // 语法错误应保留独立诊断，不能等同于无匹配。
    // 损坏正则应在 rg 解析时返回明确错误，不允许自动切换为字面匹配。
    q["pattern"] = "[";
    return run().contains("error");
}

/// @brief 通过生产工具操作隔离目录，不能将单次允许解释为对目录的永久授权。
/// @param options 根目录和权限均为测试进程显式准备。
/// @return 每次访问独立询问，并且复制、移动、删除都保持约定时为真。
bool files(Agent::FileOptions options)
{
    unsigned approvals = 0;
    // 这里允许每次单独操作，但不把批准缓存到下一次调用。
    // 计数验证每个高风险动作都经过同一个权限入口。
    Agent::FileTools local(options, {}, [&](std::string) {
        ++approvals;
        return true;
    });
    // 文本包含非 ASCII 字节，验证写入和读取不依赖当前 shell 编码。
    // 显式的 overwrite 开关只影响当前写入请求。
    Json write = { { "action", "write" },
                   { "content", "节奏 123" },
                   { "path", "downloads/info.txt" } };
    if ( local.call("manage_file", write).contains("error") ) return false;
    // 默认写入必须排他，先确认无法覆盖，再显式替换并检查内容。
    write["content"] = "updated";
    if ( !local.call("manage_file", write).contains("error") ) return false;
    write["overwrite"] = true;
    if ( local.call("manage_file", write).contains("error") ||
         local.call("read_text",
                    { { "path", "downloads/info.txt" } })["text"] != "updated" )
        return false;
    // 路径中含空格时也必须按单个文件名处理，移动后旧路径不再存在。
    // 同一条请求只针对一个源和一个目标，不允许文本中的空格拆成路径。
    // 复制和移动都使用生产工具而非测试直接操作文件。
    Json transfer = { { "action", "copy" },
                      { "path", "downloads/info.txt" },
                      { "destination", "downloads/a b.txt" } };
    if ( local.call("manage_file", transfer).contains("error") ) return false;
    transfer["action"]      = "move";
    transfer["path"]        = "downloads/a b.txt";
    transfer["destination"] = "downloads/new.txt";
    if ( local.call("manage_file", transfer).contains("error") ||
         fs::exists(options.m_downloads / "a b.txt") )
        return false;
    // 删除之后没有新请求需要复用这个实例，核对最终批准计数即可。
    // 源音轨和手动媒体流程需要的 info.txt 都继续保留。
    return !local
                .call(
                    "manage_file",
                    { { "action", "delete" }, { "path", "downloads/new.txt" } })
                .contains("error") &&
           approvals == 7;
}

/// @brief 不合法节奏和路径必须在显示批准卡片以前被拒绝。
/// @details 使用带音频扩展名的独立夹具，失败分支不依赖解码器或外部命令。
/// @param options 未授权本轮的请求策略和隔离根目录。
/// @return 全部错误都在授权和磁盘写入之前返回时为真。
/// @note 每个节奏输入使用新的工具实例，失败预算不会覆盖待测分支。
bool earlyFailures(Agent::FileOptions options)
{
    // 回调如果被调用说明错误验证发生得太晚。
    // 即使它返回允许，也不应让任何非法节奏创建目录。
    unsigned prompts = 0;
    auto     approve = [&](std::string) {
        ++prompts;
        return true;
    };
    const Json base = { { "path", "downloads/fake.wav" },
                        { "title", "No output" },
                        { "bpm", 120 },
                        { "destination", "downloads/invalid-project" } };
    // 使用新工具实例隔离调用次数，覆盖输入本身的语义。
    // 错误结果还应保留空项目回执，不能留下可点击的审核路径。
    const auto check = [&](Json args) {
        Agent::FileTools tools(options, {}, approve);
        return tools.call("create_project", args).contains("error") &&
               prompts == 0 && tools.m_createdProject.empty() &&
               !fs::exists(options.m_downloads / "invalid-project");
    };
    // 每种错误仅改一个字段，确保覆盖实际片段校验而非无关路径失败。
    // repeat 的整型语义、步骤预算、起点和间隔都参与创建前验证。
    for ( const Json pattern : { Json{ { "startBeat", 0 },
                                       { "stepBeats", 0 },
                                       { "repeat", 1 },
                                       { "lanes", { 0 } } },
                                 Json{ { "startBeat", -1 },
                                       { "stepBeats", 1 },
                                       { "repeat", 1 },
                                       { "lanes", { 0 } } },
                                 Json{ { "startBeat", 0 },
                                       { "stepBeats", 1 },
                                       { "repeat", 0 },
                                       { "lanes", { 0 } } },
                                 Json{ { "startBeat", 0 },
                                       { "stepBeats", 1 },
                                       { "repeat", 1.5 },
                                       { "lanes", { 0 } } },
                                 Json{ { "startBeat", 0 },
                                       { "stepBeats", 1 },
                                       { "repeat", 65536 },
                                       { "lanes", { 0, 1 } } },
                                 Json{ { "startBeat", 0 },
                                       { "stepBeats", 1 },
                                       { "repeat", 1 },
                                       { "lanes", { -2 } } } } ) {
        auto args        = base;
        args["patterns"] = Json::array({ pattern });
        if ( !check(args) ) return false;
    }
    // 编码数组的语法错误和错误顶层类型同样不能被静默当作空谱。
    for ( const Json bad : { Json("["), Json::object(), Json(true) } ) {
        auto args        = base;
        args["patterns"] = bad;
        if ( !check(args) ) return false;
    }
    auto args   = base;
    args["bpm"] = "120";
    if ( !check(args) ) return false;
    Agent::FileTools tools(options, {}, approve);
    // 路径别名只匹配整个分量，父级跳转不能被规范化成另一授权位置。
    // 显式错误类型的参数不允许落回 downloads 缺省路径。
    if ( !tools.call("list_files", { { "path", "downloads/../elsewhere" } })
              .contains("error") ||
         !tools.call("list_files", { { "path", "downloads-other" } })
              .contains("error") ||
         !tools.call("list_files", { { "path", 42 } }).contains("error") ||
         prompts )
        return false;
    // 取消覆盖工具分派入口，必须先于文件和权限处理。
    // 不依赖某个具体工具内部有没有检测停止标记。
    std::stop_source stopped;
    stopped.request_stop();
    Agent::FileTools cancelled(options, stopped.get_token(), approve);
    // 提前取消应覆盖读取、目录、创建与系统写入所有入口，不向用户再请求权限。
    // 原有文件的具体内容另在 files 回归验证，这里检查没有任何新产物。
    for ( const auto* name :
          { "list_files", "read_text", "create_project", "manage_file" } )
        if ( !cancelled.call(name, base).contains("error") ) return false;
    // 列表读取没有写入副作用，项目创建和文件管理还需检查目标未生成。
    // 取消回归不读取实际用户项目或音频。
    return prompts == 0 && !fs::exists(options.m_downloads / "invalid-project");
}

/// @brief 通过公开工具验证目录操作、链接处理和非递归删除语义。
/// @details 链接夹具只指向本测试的文件，Windows 无链接权限时跳过链接部分。
/// @param options 单个测试进程拥有的临时目录。
/// @return 目录操作和链接拒绝不损坏已创建的普通文本时为真。
bool directories(Agent::FileOptions options)
{
    Agent::FileTools tools(options, {}, [](std::string) { return true; });
    const auto       invoke = [&](std::string action, std::string path) {
        return tools.call("manage_file",
                          { { "action", action }, { "path", path } });
    };
    // 创建父子目录后列出全部类型，目录标识须能与普通文件区分。
    // 自动音频列表不会列目录，必须显式选择完整目录模式。
    if ( invoke("mkdir", "downloads/folder/child").contains("error") )
        return false;
    // 列表条目只借用这一份 JSON 结果，之后的目录修改不回写它。
    // 检查使用结果内容，不能用文件系统存在性替代前端可见列表。
    auto listing = tools.call("list_files", { { "audioOnly", false } });
    bool found   = false;
    if ( !listing.contains("entries") ) return false;
    for ( const auto& entry : listing["entries"] )
        if ( entry["name"] == "folder" && entry["directory"] == true )
            found = true;
    if ( !found || !invoke("delete", "downloads/folder").contains("error") ||
         !fs::exists(options.m_downloads / "folder/child") )
        return false;
    // stat 只报告当前目标的类型，不需要读取目录内部文件。
    // 已存在的父目录不能因一次失败删除变为不存在。
    auto stat = invoke("stat", "downloads/folder");
    if ( stat.value("exists", false) != true ||
         stat.value("directory", false) != true )
        return false;
    // 目录移动保留子项，删除非空目录的失败不能移除已有结构。
    if ( tools
             .call("manage_file",
                   { { "action", "move" },
                     { "path", "downloads/folder" },
                     { "destination", "downloads/moved" } })
             .contains("error") ||
         !fs::exists(options.m_downloads / "moved/child") ||
         fs::exists(options.m_downloads / "folder") )
        return false;
    if ( invoke("delete", "downloads/moved/child").contains("error") ||
         invoke("delete", "downloads/moved").contains("error") )
        return false;
    // 符号链接夹具由当前用户在独占目录创建，不能借用系统文件。
    // 使用 error_code 记录平台权限限制，不通过异常控制测试分支。
    std::error_code ec;
    const auto      link = options.m_downloads / "linked.wav";
    fs::create_symlink(options.m_downloads / "info.txt", link, ec);
    if ( ec ) {
#ifndef _WIN32
        // Unix 测试环境应可创建本用户目录内的符号链接，失败不可静默忽略。
        return false;
#else
        return true;
#endif
    }
    // 已批准单次访问仍不能把链接当作普通音频或文本。
    // 目标哨兵内容必须保持不变，尤其是带 overwrite 的写入。
    // 读取与覆盖都是明确允许的操作，失败应来自链接类型校验。
    // 若只测拒绝授权，就无法覆盖跟随链接造成的文件修改风险。
    auto linked =
        tools.call("read_text", { { "path", "downloads/linked.wav" } });
    auto write = tools.call("manage_file",
                            { { "action", "write" },
                              { "path", "downloads/linked.wav" },
                              { "overwrite", true },
                              { "content", "broken" } });
    auto audio =
        tools.call("analyze_audio", { { "path", "downloads/linked.wav" } });
    auto regular =
        tools.call("read_text", { { "path", "downloads/info.txt" } });
    if ( !linked.contains("error") || !write.contains("error") ||
         !audio.contains("error") || regular.value("text", "") != "updated" )
        return false;
    // 音频筛选也需要依据 symlink_status，不能仅按 wav 扩展名泄露链接条目。
    // 列表只筛选 linked 名称，其他原有文本和目录不影响该断言。
    // 若音频后缀被当作唯一类型依据，这里就会暴露链接条目。
    auto filtered = tools.call("list_files", { { "filter", "linked" } });
    return filtered.contains("entries") && filtered["entries"].empty();
}

/// @brief 可选的真实媒体探针，只针对手工提供的本地测试视频地址。
/// @details CTest 默认不下载任何内容，也不要求测试机提供 Python 或 FFmpeg。
/// @return 成功意味着命令、提取、解码、创作、原生项目重载全链路通过。
/// @param options 本机测试夹具，手动流程在这里显式切换完全访问。
/// @param url 人工提供的回环 HTTP 地址，不能指向公网媒体。
/// @note 第三个命令行参数省略时，普通回归不执行本函数。
bool media(Agent::FileOptions options, const std::string& url)
{
    options.m_mode = AgentAccess::Full;
    Agent::FileTools tools(options, {}, [](std::string) { return false; });
    // 本地脚本结果来自 stdout，工作目录存在空格或中文时不允许被分词。
    // 手动探针复用前面的 info.txt，验证脚本进程的工作目录传递。
    // 只有用户显式提供回环媒体时才允许运行本地 Python。
    auto python =
        tools.call("run_python",
                   { { "code",
                       "from pathlib import "
                       "Path\nprint(Path('info.txt').read_text())" } });
    if ( python["exitCode"] != 0 || python["stdout"] != "updated\n" ) {
        XERROR("Python: {}", python.dump());
        return false;
    }
    if constexpr ( Agent::SHELL_AVAILABLE ) {
        // shell 和 Python 分开验证，避免某一工具可用掩盖另一个启动失败。
        // 输出仅用于断言，测试不会把进程环境或凭据写入报告。
        auto shell =
            tools.call("run_command", { { "command", "echo agent-shell" } });
        if ( shell["exitCode"] != 0 ||
             !shell["stdout"].get<std::string>().contains("agent-shell") )
            return false;
    }
    // 严格使用回环测试地址与合成素材，验证下载器没有依赖浏览器 Cookie。
    if ( !url.starts_with("http://127.0.0.1:") ) return false;
    const auto track = "downloads/新歌.mp3";
    // 下载目标属于同一夹具，不接受浏览器会话或平台登录数据。
    // 命令失败时保留可定位的结构化结果，避免继续分析缺失媒体。
    auto extracted = tools.call("extract_audio",
                                { { "url", url }, { "destination", track } });
    if ( extracted.contains("error") ) {
        XERROR("Extraction: {}", extracted.dump());
        return false;
    }
    // 模拟用户只说刚下载的音乐，由目录工具选出最新的一首。
    auto recent = tools.call("list_files", Json::object());
    if ( recent["entries"].empty() ||
         recent["entries"][0]["name"] != "新歌.mp3" )
        return false;
    // 音频实际长度与音头来自解码器和节奏分析，而非模型声明。
    // 测试素材预先含足够的脉冲，空音头意味着分析链路未完成。
    auto analysis = tools.call("analyze_audio", { { "path", track } });
    if ( analysis.contains("error") || analysis["durationSeconds"] < 8 ||
         analysis["onsetSeconds"].empty() ) {
        XERROR("Analysis: {}", analysis.dump());
        return false;
    }
    // 按拍位模式展开三次四步片段，其中一个休止，另加一个显式长条。
    // 项目是否能打开以实际重读原生数据判断，不只看返回的 created。
    // 创建使用分析过的本地音轨，返回项目还必须可以重新打开。
    // 展开步骤中的休止符消耗拍数，但不能生成负轨道物件。
    auto created = tools.call(
        "create_project",
        { { "path", track },
          { "title", "Review" },
          { "bpm", 120 },
          { "patterns",
            R"([{"startBeat":1,"stepBeats":0.5,"repeat":3,"lanes":[0,1,-1,3]}])" },
          { "operations",
            R"([{"op":"hold.create","lane":2,"timeSeconds":4,"endSeconds":5}])" } });
    if ( created["notes"] != 10 ) {
        XERROR("Creation: {}", created.dump());
        return false;
    }
    // 使用生产工具发布给宿主的路径，不接受模型自行拼接的成功目录。
    // 本机路径仅用于打开审核，不从云端响应恢复项目状态。
    const auto project = MMM::Config::utf8ToPath(tools.m_createdProject);
    const auto loaded  = MMM::Logic::ProjectStorage{}.load(project);
    auto       chart   = MMM::BeatMap::loadFromFile(project / "chart.mmm");
    return loaded.m_success && chart.m_noteData.notes.size() == 9 &&
           chart.m_noteData.holds.size() == 1 &&
           chart.m_noteData.notes.front().m_timestamp == 500;
}
}  // namespace

/// @brief 测试根由 CTest 给出，独占目录负责清理合成资产。
/// @param argc 接受构建输出目录，以及可选的回环媒体 URL。
/// @param argv 生产 CTest 默认只传输出目录，不传外部模型或真实媒体。
/// @return 不同非零值区分审批、权限、文件、节奏、目录和手动媒体失败。
int main(int argc, char** argv)
{
    if ( argc < 2 || argc > 3 ) return 2;
    // 固定的输出目录名称是入口保护的一部分，阻止误传源码根目录。
    // 子夹具使用 ScopedTemporaryDirectory，退出时由创建者统一回收。
    auto base = MMM::Config::utf8ToPath(argv[1]);
    if ( !base.is_absolute() || base.filename() != "test_output" ) return 2;
    std::error_code ec;
    fs::create_directories(base, ec);
    MMM::Config::ScopedTemporaryDirectory tmp(base, "agent-fixture");
    if ( tmp.path().empty() ) return 2;
    Agent::FileOptions opts;
    // 把系统目录别名显式绑定到夹具，不探测测试机真实的下载目录。
    // 音乐目录留空，未绑定别名不能回退到当前工作目录。
    opts.m_downloads = tmp.path();
    // 单独的搜索入口只能处理夹具数据，不与下方常规文件回归混用文件清单。
    if ( argc == 3 && std::string_view(argv[2]) == "--rg" )
        return searchFixture(opts) ? 0 : 9;
    // 普通 CTest 先验证离线权限和文件系统边界。
    // 可选媒体探针最后执行，避免依赖它才能覆盖审批取消。
    if ( !decisions(tmp.path()) ) return 3;
    if ( !permissions(opts) ) return 4;
    if ( !files(opts) ) return 5;
    if ( !earlyFailures(opts) ) return 7;
    if ( !directories(opts) ) return 8;
    if ( argc == 3 && !media(opts, argv[2]) ) return 6;
    return 0;
}
