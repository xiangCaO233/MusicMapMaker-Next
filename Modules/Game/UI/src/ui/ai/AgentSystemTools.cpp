#include "AgentFileTools.h"

#include "AgentProcess.h"
#include "config/StagedFile.h"
#include "config/Utf8Path.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <system_error>
#include <vector>

#if defined(__linux__)
#    include <fcntl.h>
#elif defined(_WIN32)
#    include <windows.h>
#endif

namespace MMM::UI::Agent
{
namespace
{
using Json   = nlohmann::json;
namespace fs = std::filesystem;
using Config::pathToUtf8;

/// @brief 允许代码包含换行和缩进，但拒绝 NUL、回车覆盖和终端控制字符。
/// @details 审核卡片展示的字符串与进程实际收到的内容必须一致。
/// @param args 不可信的模型参数，非字符串不会按 JSON 表示隐式转换。
/// @param key 按工具类型选定的字段，不能由模型给出解释器参数名。
/// @param limit 以 UTF-8 字节为单位，检查后才复制到审批消息。
std::string parameter(const Json& args, const char* key, std::size_t limit)
{
    const auto it = args.find(key);
    if ( it == args.end() || !it->is_string() ) return {};
    const auto& text = it->get_ref<const std::string&>();
    // 只在字节层过滤 ASCII 控制字符，保留合法的多字节文件名与脚本。
    // 不主动替换脚本中的特殊字符，以免批准内容和执行内容不一致。
    // Unicode 双向覆盖会让审批界面中的命令顺序与解释器看到的顺序不同。
    // 拒绝显式方向控制符，保留普通多语言文字，脚本可改用转义形式。
    if ( text.find("\u202e") != std::string::npos ||
         text.find("\u202d") != std::string::npos )
        return {};
    if ( text.size() > limit || std::ranges::any_of(text, [](unsigned char c) {
             return c == 127 || (c < 32 && c != '\n' && c != '\t');
         }) )
        return {};
    return text;
}

/// @brief 在同一个系统操作中完成目标排他检查和重命名。
/// @details 标准 rename 在 POSIX 上会替换已有文件，先检查再重命名
/// 仍然存在并发覆盖窗口。缺少排他原语时返回失败而不回退到覆盖行为。
/// @param source 已批准的源文件或空/非空目录。
/// @param destination 完整目标路径，不自动追加文件名。
/// @param ec 输出本机错误，跨卷时保留源文件供用户选择如何处理。
void moveNew(const fs::path& source, const fs::path& destination,
             std::error_code& ec)
{
#if defined(_WIN32)
    // 不设置替换和跨卷复制标志，避免在重命名中隐式删除源文件。
    if ( !MoveFileExW(source.c_str(), destination.c_str(), 0) )
        ec = { static_cast<int>(GetLastError()), std::system_category() };
#elif defined(__linux__)
    // 与临时目录同卷的音频发布也复用这个入口，失败仍由临时目录析构回收。
    // 文件系统若不支持标志，必须保留错误而不是再次尝试普通 rename。
    if ( ::renameat2(AT_FDCWD,
                     source.c_str(),
                     AT_FDCWD,
                     destination.c_str(),
                     RENAME_NOREPLACE) != 0 )
        ec = { errno, std::generic_category() };
#elif defined(__APPLE__)
    // Apple 平台的排他标志同样要求目标尚不存在。
    if ( ::renamex_np(source.c_str(), destination.c_str(), RENAME_EXCL) != 0 )
        ec = { errno, std::generic_category() };
#else
    ec = std::make_error_code(std::errc::operation_not_supported);
#endif
}

/// @brief 使用本机工具链抽取音轨，URL 与路径只作为独立参数传递。
/// @param input 仅本地视频模式使用，不能同时提供链接。
/// @param url 已经批准的单条 HTTP 或 HTTPS 链接。
/// @param out 全新目标，拒绝覆盖已有音频。
/// @warning 网络下载和转码均在工作线程执行，用户停止时清理中间文件。
/// @param stop 贯穿下载、转码和发布前的取消信号。
/// @return 成功结果只包含最终位置。下载器失败时带回有限长度的诊断输出。
/// @details 两种入口使用相同的临时文件约定。工作目录位于输出目录内，
/// 即使模型连续调用多次提取，也不会复用上次的下载器中间状态。
Json extract(const fs::path& input, const std::string& url, const fs::path& out,
             std::stop_token stop)
{
    std::error_code ec;
    // 下载器可能写入分片、封面和各种后缀的源媒体。把中间物限制在
    // 本次独占目录内，失败时由目录所有者回收，不清理用户已有文件。
    // 使用链接本身的状态识别悬空链接，不能把它误判为一个可用文件名。
    if ( fs::exists(fs::symlink_status(out, ec)) )
        return { { "error", "Destination exists" } };
    Config::ScopedTemporaryDirectory temp(out.parent_path(), "mmm-audio");
    if ( temp.path().empty() )
        return { { "error", "Cannot prepare extraction folder" } };
    // 这些参数不使用通用命令入口。用户批准的是指定来源的提取操作，
    // 不能由链接中的空格或特殊符号追加解释器指令。
    std::vector<std::string> argv;
    if ( url.empty() ) {
        if ( !fs::is_regular_file(fs::symlink_status(input, ec)) || ec )
            return { { "error", "Expected local video" } };
        // 本地文件模式不允许播放列表再访问远程协议。
        // 显式取首个音轨并排除视频。没有音轨时应让 FFmpeg 报错，
        // 避免空输出继续进入后面的节拍分析和复制流程。
        argv = { "ffmpeg",    "-nostdin",   "-v",
                 "error",     "-n",         "-protocol_whitelist",
                 "file,pipe", "-i",         pathToUtf8(input),
                 "-map",      "0:a:0",      "-vn",
                 "-c:a",      "libmp3lame", "-q:a",
                 "2",         "track.mp3" };
    } else {
        // 不读取个人配置、站点登录凭据或播放列表。固定输出名防止远端标题
        // 变成本机路径，链接跟在参数终止符之后，不交给 shell 插值。
        // 最大文件大小由下载器根据媒体信息判定，流式来源可能无法预知长度。
        // 同时限制连接等待与失败重试次数，整条处理链另有总体运行时间预算。
        // 优先请求独立音频流，只有站点不提供时才回退到复合媒体。
        argv = { "yt-dlp",
                 "--ignore-config",
                 "--no-cache-dir",
                 "--no-playlist",
                 "--no-progress",
                 "--max-filesize",
                 "512M",
                 "--socket-timeout",
                 "20",
                 "--retries",
                 "2",
                 "-f",
                 "bestaudio/best",
                 "-x",
                 "--audio-format",
                 "mp3",
                 "--audio-quality",
                 "2",
                 "-o",
                 "track.%(ext)s",
                 "--",
                 url };
    }
    // 网络和本地处理都可能启动子进程，等待整个工具退出后再检查结果。
    // 任务被停止时不发布临时文件，即使转码进程恰好已写完。
    auto process = runAgentProcess(argv, temp.path(), stop, 600);
    if ( stop.stop_requested() ) return { { "error", "Cancelled" } };
    if ( process.contains("error") || process.value("exitCode", -1) != 0 ) {
        // 进程启动失败已有解释。仅在正常创建但退出码失败时追加工具链提示，
        // 保留原始 stderr 供调用者判断媒体不可用或编解码器问题。
        if ( !process.contains("error") )
            process["error"] =
                "Extraction failed. Check yt-dlp / FFmpeg and media "
                "availability.";
        return process;
    }
    // 进程成功退出仍可能因为超过体积限制而没有下载媒体。
    // 用同卷重命名排他发布，既不暴露部分文件，也不会替换并发创建的目标。
    const auto file = temp.path() / "track.mp3";
    // 临时结果必须是非空普通文件，不能把外部工具生成的链接发布到用户目录。
    if ( !fs::is_regular_file(fs::symlink_status(file, ec)) || ec ||
         fs::file_size(file, ec) == 0 || ec )
        return { { "error", "No audio produced" } };
    // 临时目录与输出同卷，移动不要求用户的磁盘支持硬链接。
    // 最后一次状态检查也可能耗时，提交前再次观察用户的停止信号。
    if ( stop.stop_requested() ) return { { "error", "Cancelled" } };
    ec.clear();
    moveNew(file, out, ec);
    if ( ec )
        return { { "error", "Cannot publish audio without overwriting" } };
    // 模型通常用 downloads 别名，不应仅因提取成功就收到完整家目录。
    // 文件名仅用于确认，下一步可以直接复用调用时的 destination。
    return { { "created", true }, { "file", pathToUtf8(out.filename()) } };
}
}  // namespace

/// @brief 与单纯查询谱面分离的通用宿主操作。
/// @details 无论外部文本来自哪家模型，脚本、文本写入、删除、移动和下载
/// 都不属于自动允许的操作。仅本次对话明确选中完全访问才免逐次询问。
/// @warning 可能阻塞等待批准或系统 I/O，只供工作线程调用。
/// @param name 在工具白名单中选出的宿主操作。
/// @param path 已解析的源文件或命令工作目录，网络提取时允许为空。
/// @param dest 独立解析的目标路径，只有提取、移动和复制需要它。
/// @param args 原始参数对象，所有动作相关字段仍须逐一检查。
/// @return 失败用 error 表示。命令执行完成后还需要检查退出码。
Json FileTools::systemCall(std::string_view name, const fs::path& path,
                           const fs::path& dest, const Json& args)
{
    // 区分参数无效和用户拒绝，后者不能通过换用其他工具来重试。
    // 两种错误均不需要探测用户的文件或解释器是否存在。
    const Json denied = { { "error", "Denied. Do not retry by other means." } };
    const Json invalid = { { "error",
                             "Invalid arguments or unsupported operation" } };
    const auto source  = pathToUtf8(path);
    const auto target  = pathToUtf8(dest);
    if ( (SHELL_AVAILABLE && name == "run_command") || name == "run_python" ) {
        const bool python = name == "run_python";
        // 脚本通过单个参数交给对应解释器，不拼接目录或使用二次命令转义。
        const auto script = parameter(args, python ? "code" : "command", 16384);
        if ( script.empty() ) return invalid;
        // 只接受整数秒并在窄化之前检查范围，避免错误配置把负时间变成无限等待。
        // 超时是子进程预算，不计入用户阅读审批请求所花的时间。
        int timeout = 90;
        if ( const auto i = args.find("timeoutSeconds"); i != args.end() ) {
            if ( !i->is_number_integer() || *i < 1 || *i > 600 ) return invalid;
            timeout = i->get<int>();
        }
        // 工作目录只决定相对路径的基准，不是系统沙盒。批准时需要同时看见
        // 解释器、完整脚本和工作目录，且不能把此前的文件批准沿用到执行。
        if ( !permit(false,
                     std::string(python ? "运行 Python" : "执行系统命令") +
                         "（当前用户权限，可读写文件、联网，输出发给模型）\n工"
                         "作目录 " +
                         source + "\n超时 " + std::to_string(timeout) +
                         " 秒\n\n" + script) )
            return denied;
#ifdef _WIN32
        // Windows 上强制 Python 采用 UTF-8，避免控制台代码页影响模型读回中文。
        // 隔离模式忽略用户的 Python 环境变量和用户包目录，但不限制系统权限。
        // Windows 只启动已批准的 Python 代码。退出失败时也不尝试其他解释器。
        return runAgentProcess(
            { "python.exe", "-I", "-X", "utf8", "-c", script },
            path,
            m_stop,
            timeout);
#else
        // 使用非交互解释器。是否运行 shell 完全取决于批准的工具类型，
        // 不能以缺少 Python 为理由把脚本切换到其他解释器执行。
        if ( python )
            return runAgentProcess(
                { "python3", "-I", "-c", script }, path, m_stop, timeout);
        return runAgentProcess(
            { "/bin/sh", "-c", script }, path, m_stop, timeout);
#endif
    }
    if ( name == "extract_audio" ) {
        const auto url = parameter(args, "url", 4096);
        // 一个请求只能选择一种输入，防止显示本地路径却实际请求网络。
        if ( args.contains("url") &&
             (args.contains("path") ||
              (!url.starts_with("https://") && !url.starts_with("http://")) ||
              url.find_first_of(" \n\t") != std::string::npos) )
            return invalid;
        // 统一输出格式让后续分析工具无需探测容器。非 MP3 目标必须重新选择，
        // 不能仅修改扩展名后向用户报告另一个未经确认的位置。
        if ( (url.empty() && source.empty()) || dest.extension() != ".mp3" )
            return invalid;
        // 本地提取同样需要新建文件。即使来源在自动批准的媒体目录内，
        // 也必须同时展示准确的来源和输出路径。
        if ( !permit(false,
                     "提取音频并写入新文件\n" + (url.empty() ? source : url) +
                         "\n→ " + target) )
            return denied;
        return extract(path, url, dest, m_stop);
    }
    // 目录根不作为单个可变对象处理，尤其避免把删除动作应用到卷根。
    // 其余管理动作必须显式提供名称，未知操作不能默认进入移动分支。
    if ( name != "manage_file" || !path.has_filename() ||
         path == path.root_path() )
        return invalid;
    const auto action   = parameter(args, "action", 16);
    const bool transfer = action == "move" || action == "copy";
    // 移动和复制都需要独立目标。末尾分隔符不能解释为隐式追加文件名。
    if ( transfer && (dest.empty() || !dest.has_filename()) ) return invalid;
    if ( !transfer && action != "mkdir" && action != "delete" &&
         action != "write" && action != "stat" )
        return invalid;
    // 源和目标必须在同一张审批卡中展示。移动会使原位置消失，
    // 不能由文件浏览或曾经批准的普通复制推断此次操作已获准。
    auto prompt = action + "  " + source;
    if ( transfer ) prompt += "\n→ " + target;
    const bool overwrite =
        args.contains("overwrite") && args["overwrite"] == true;
    // 只有布尔值 true 可以允许文本替换。空字符串是合法文件内容，
    // 但缺失 content 不能被解释成用户要清空文件。
    if ( action == "write" ) {
        const auto content = args.find("content");
        if ( content == args.end() || !content->is_string() ) return invalid;
        // 文本和命令分开检查。写文件允许保留原始换行，不按脚本规则重排内容。
        // 即便工作目录在自动授权范围内，也不能以媒体分析授权代替覆盖确认。
        const auto& data = content->get_ref<const std::string&>();
        if ( data.size() > 65536 || data.contains('\0') ) return invalid;
        // 覆盖语义必须在批准前展示，不能只显示文件名隐藏实际写入内容。
        prompt = (overwrite ? "写入并允许覆盖 " : "新建文本文件 ") + source +
                 "\n\n" + data;
    }
    // 完成纯参数校验后才请求授权。把文件状态检查放在用户决定之后，
    // 避免批准期间持有句柄，并且拒绝时不会向模型透露目标是否存在。
    if ( !permit(false, std::move(prompt)) ) return denied;
    std::error_code ec;
    const auto      status = fs::symlink_status(path, ec);
    const bool      exists = fs::exists(status);
    // 不跟随目标链接写入，也不操作设备、套接字或管道。
    if ( (ec && ec != std::errc::no_such_file_or_directory) ||
         (exists && !fs::is_regular_file(status) && !fs::is_directory(status)) )
        return invalid;
    // 不存在是新建文件的正常前提，不能把该错误码带入后续独立操作。
    ec.clear();
    if ( action == "stat" ) {
        // 查询缺失路径仍返回结构化结果，便于决定是否需要创建目录。
        // 目录大小没有递归求和的语义，只对普通文件报告字节数。
        Json result = { { "exists", exists },
                        { "directory", fs::is_directory(status) } };
        if ( fs::is_regular_file(status) ) {
            auto size = fs::file_size(path, ec);
            if ( !ec ) result["size"] = size;
        }
        return result;
    }
    if ( action == "write" ) {
        // 显式覆盖也不能把同名目录替换为普通文件。写入前不删除已有对象。
        if ( exists && (!overwrite || !fs::is_regular_file(status)) )
            return { { "error", "Destination exists" } };
        const auto& text = args["content"].get_ref<const std::string&>();
        if ( overwrite ) {
            // 显式替换采用项目现有的同卷暂存逻辑，写入失败保留旧文件。
            Config::StagedOutputFile out(path,
                                         std::ios::binary | std::ios::out);
            if ( !(out.stream() << text) || !out.commit() )
                return { { "error", "Cannot write text" } };
        } else {
            // 新建使用排他模式，同名文件在用户决定期间出现也不能覆盖。
            // 新建也先写入同卷临时文件。空间耗尽时自动清理临时副本，
            // 避免在最终位置留下半份文本，让用户无法直接重试新建。
            Config::ScopedTemporaryDirectory temp(path.parent_path(),
                                                  "mmm-write");
            if ( temp.path().empty() )
                return { { "error", "Cannot stage new file" } };
            const auto    staged = temp.path() / "text";
            std::ofstream out(
                staged, std::ios::binary | std::ios::out | std::ios::noreplace);
            // 检查关闭后的状态才能捕获缓冲区刷新失败，不能只看打开是否成功。
            out << text;
            out.close();
            if ( !out ) return { { "error", "Cannot create text file" } };
            // 临时文件和最终路径归属不同，必须在关闭流之后才能安全移动。
            if ( m_stop.stop_requested() ) return { { "error", "Cancelled" } };
            moveNew(staged, path, ec);
        }
    } else if ( action == "mkdir" ) {
        // 允许一次创建缺失的中间目录。重复创建同一目录可视为已满足请求。
        fs::create_directories(path, ec);
    } else if ( action == "delete" ) {
        // 不递归删除目录，目录在确认之后变为非空时也必须失败。
        if ( !fs::remove(path, ec) )
            return { { "error", "Cannot delete file or nonempty directory" } };
    } else if ( action == "copy" ) {
        // 复制只处理单个文件。禁止递归遍历，避免目录参数导致批量复制。
        // 由文件系统在创建时决定目标是否冲突，不预先删除旧文件。
        fs::copy_file(path, dest, fs::copy_options::none, ec);
    } else {
        // 移动不主动替换现有目标。跨卷失败时由用户决定是否复制后再删除。
        // 已有文件、目录和悬空链接都视为冲突，不要求调用者先执行 stat。
        moveNew(path, dest, ec);
    }
    // 操作系统错误号可区分磁盘空间不足、权限等故障。
    // 不回传附带本机用户信息的完整异常消息。
    if ( ec )
        return { { "error", "File operation failed" }, { "code", ec.value() } };
    return { { "success", true } };
}
}  // namespace MMM::UI::Agent
