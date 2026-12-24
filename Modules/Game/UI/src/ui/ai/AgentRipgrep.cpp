#include "AgentFileTools.h"

#include "AgentProcess.h"
#include "config/Utf8Path.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace MMM::UI::Agent
{
namespace
{
using Json   = nlohmann::json;
namespace fs = std::filesystem;

/// @brief 校验搜索参数，防止把拼错的字段当成放宽检索条件。
/// @param args 由工具调度器验证为对象，尚未访问搜索路径。
/// @return 缺少必填项或参数类型与本机工具定义不符时拒绝。
/// @details 只暴露只读筛选选项，禁止预处理器、配置文件和原始 argv。
/// @note path 已经由调度入口处理别名和跳转检查。这里只验证其余参数，
/// 不重新推导路径，保证审批和执行使用同一份解析结果。
bool validQuery(const Json& args)
{
    // 额外字段直接拒绝，不转交命令行。即使请求来自未启用严格模式的模型，
    // 也不能使用参数名注入 --pre 或 --follow 等超出接口的能力。
    for ( const auto& [key, value] : args.items() ) {
        // 布尔选项使用严格类型，不把 "false" 这样的字符串解释为真。
        if ( key == "hidden" || key == "fixedStrings" || key == "ignoreCase" ) {
            if ( !value.is_boolean() ) return false;
        } else if ( key == "limit" ) {
            // 先在 JSON 数值域内比较上限，再转换成宿主的无符号条数。
            if ( !value.is_number_integer() || value < 1 || value > 200 )
                return false;
        } else if ( key == "mode" || key == "pattern" || key == "glob" ) {
            // 搜索词、文件通配符和模式都不做宽松的数字或布尔转换。
            // 字段缺失时采用声明的默认值，显式空串不能意外变成全目录匹配。
            if ( !value.is_string() ) return false;
            const auto& text = value.get_ref<const std::string&>();
            // 批准卡片按行展示，换行和终端控制符不能模拟另一段授权说明。
            // 正则本身仍可使用转义形式，实际参数不经过 shell 展开。
            if ( text.empty() || text.size() > 2048 ||
                 text.contains("\u202e") || text.contains("\u202d") ||
                 std::ranges::any_of(
                     text, [](unsigned char c) { return c < 32 || c == 127; }) )
                return false;
        } else if ( key != "path" )
            return false;
    }
    // --files 仅列路径。若用户明确给了内容条件，禁止无声忽略后返回所有文件。
    // 相反，其他模式必须有搜索表达式，否则 rg 可能等待标准输入。
    const auto mode = args.value("mode", "content");
    // 路径筛选始终由 glob 表达，内容的大小写和字面量开关不作用于文件名。
    if ( mode == "files" )
        return !args.contains("pattern") &&
               !args.value("fixedStrings", false) &&
               !args.value("ignoreCase", false);
    return (mode == "content" || mode == "files_with_matches" ||
            mode == "count") &&
           args.contains("pattern");
}

/// @brief 读取由冒号或行尾结束的十进制数，截断数字不能当成完整坐标。
/// @param row 只移动已解析部分，匹配正文里的冒号原样保留。
/// @param separator 计数模式最后一个数字后没有冒号。
/// @return 位置为一基，零代表意外格式。
/// @details 使用无异常的整数解析，同时核对消费长度，不能接受带尾缀的数值。
/// 只有字段完全有效时才推进视图，失败后上层直接停止本批解析。
std::size_t number(std::string_view& row, bool separator)
{
    const auto n = separator ? row.find(':') : row.size();
    if ( n == std::string_view::npos || !n ) return 0;
    std::size_t value{};
    const auto  end    = row.data() + n;
    auto        parsed = std::from_chars(row.data(), end, value);
    // 内容中出现冒号不影响边界，因为这里只消费前两个数字字段。
    if ( parsed.ec != std::errc{} || parsed.ptr != end ) return 0;
    row.remove_prefix(n + (separator ? 1 : 0));
    return value;
}

/// @brief 解析 rg 的空字符分隔路径格式，不按冒号或换行拆分文件名。
/// @param bytes 进程捕获的有限输出，末条记录可能不完整。
/// @param mode 决定路径之后是否还有行号、字节列及正文或命中行数。
/// @param limit 对最终返回给模型的总条目数限流，区别于 rg 的逐文件上限。
/// @param truncated 进程管道超限或结果超过条数时标明不完整。
/// @return results 中仅保留完整记录，模型可缩小根目录或调整 glob 重试。
/// @details 捕获缓冲由调用栈持有。所有字符串视图在返回前都转换成独立值，
/// 后续子进程输出和模型回调不引用本次临时对象。
Json results(std::string_view bytes, const std::string& mode, std::size_t limit,
             bool truncated)
{
    auto rows = Json::array();
    // 原始输出已有字节预算。条数预算额外控制大量短路径序列化后的大小。
    // 保留输入的自然顺序，不对仅收到一部分的数据声称已全局排序。
    while ( !bytes.empty() && rows.size() < limit ) {
        // 路径之后的 NUL 在四种输出模式下都存在，Windows 盘符不会与坐标混淆。
        const auto boundary = bytes.find('\0');
        if ( boundary == std::string_view::npos ) break;
        auto name = bytes.substr(0, boundary);
        bytes.remove_prefix(boundary + 1);
        // 只去掉当前工作目录标记，保留其后子目录层级以区分同名文件。
        if ( name.starts_with("./") || (fs::path::preferred_separator == '\\' &&
                                        name.starts_with(".\\")) )
            name.remove_prefix(2);
        Json item = { { "path", std::string(name) } };
        if ( mode == "content" || mode == "count" ) {
            // 正文或计数必须有终止换行。只剩路径时也可能刚好到达进程输出预算。
            const auto end = bytes.find('\n');
            if ( end == std::string_view::npos ) {
                truncated = true;
                break;
            }
            auto row = bytes.substr(0, end);
            bytes.remove_prefix(end + 1);
            // Windows 换行可多出一个回车，移除后计数仍能执行严格的整数解析。
            if ( row.ends_with('\r') ) row.remove_suffix(1);
            if ( mode == "count" ) {
                // --count 统计匹配行数，不是正则在一行内出现的次数。
                auto count = number(row, false);
                if ( !count ) {
                    truncated = true;
                    break;
                }
                item["count"] = count;
            } else {
                // 正文以首个匹配的位置标识。一行有多个匹配时只生成一条记录。
                // 坐标无法解析可能是二进制文件提示，不能返回伪造的默认行号。
                const auto line   = number(row, true);
                const auto column = number(row, true);
                if ( !line || !column ) {
                    truncated = true;
                    break;
                }
                // 列号是 rg 返回的字节列，不能视为中文字符的显示宽度。
                item["line"]       = line;
                item["byteColumn"] = column;
                item["text"]       = std::string(row);
            }
        }
        rows.push_back(std::move(item));
    }
    // 满足条数限制后还有剩余字节，同样意味着存在未交付的内容。
    // 如果末条被管道截断，前面的完整结果必须仍然可用。
    return { { "results", std::move(rows) },
             { "truncated", truncated || !bytes.empty() } };
}
}  // namespace

/// @brief 搜索独立于通用命令工具。Windows 也直接运行 rg，无须命令解释器。
/// @param path 经过别名解析的指定文件或目录，不允许自动访问当前项目。
/// @param args 不可信的搜索条件，模型不能提供原生命令行标志。
/// @warning 仅在工具工作线程执行。等待用户决定和进程退出时都响应本轮取消。
/// @return 搜索命中或错误。无匹配返回空数组，调用方可据此调整条件。
/// @details 同一调用只查一个明确根目录，工作目录不会在多次调用间延续。
/// 路径和搜索词通过不同的参数位置交付，批准文字不用于构造命令行。
Json FileTools::search(const fs::path& path, const Json& args) const
{
    // 拒绝不合约的模式组合，避免用户批准不可能按描述执行的请求。
    if ( !validQuery(args) )
        return { { "error",
                   "Invalid rg query. Specify path and pattern, or mode=files "
                   "without a pattern." } };
    const auto mode  = args.value("mode", "content");
    const auto limit = args.value("limit", 50U);
    // 授权展示真实范围、内容类型及所有生效的筛选条件。
    // 不把它当作下载目录中的音频枚举，即使只取文件名也要按递归访问处理。
    // 将路径置于筛选条件之外以显示解析后的绝对路径。
    // 其余字段用 JSON 编码，正则中的反斜线与普通换行能可靠区分。
    auto filters = args;
    filters.erase("path");
    filters["mode"]  = mode;
    filters["limit"] = limit;
    if ( !permit(false,
                 "使用 rg 搜索本机文件，结果将发送给模型\n" +
                     Config::pathToUtf8(path) + "\n" + filters.dump(2)) )
        return { { "error", "Search denied. Do not retry by other means." } };
    // 取得授权后才判断是否存在，并拒绝用户没有明确指定的链接目标和设备。
    // 路径作为目录或单文件二选一，子进程只需输出相对路径。
    std::error_code ec;
    const auto      status    = fs::symlink_status(path, ec);
    const bool      directory = fs::is_directory(status);
    if ( ec || (!directory && !fs::is_regular_file(status)) )
        return { { "error", "Expected a directory or regular file" } };
    // 显式指定路径时 rg 会忽略根文件上的 glob，因此仅允许对目录传入 glob。
    if ( !directory && args.contains("glob") )
        return { { "error", "Use glob only with a directory" } };
    // 不读取用户配置，不跟随目录中的符号链接，不接收任何可执行扩展参数。
    // 单独限制搜索线程数，避免全盘搜索耗尽音频播放和编辑器所需的处理器资源。
    std::vector<std::string> argv{
        "rg",     "--no-config",  "--no-follow",     "--color=never",
        "--null", "--no-heading", "--with-filename", "--threads=2"
    };
    // 隐藏文件必须明确启用，不能通过通用的原始参数关闭所有过滤规则。
    if ( args.value("hidden", false) ) argv.emplace_back("--hidden");
    // 通配符作为单个赋值选项传入。即使以连字符开头，也只是 glob 值。
    // 只允许一项，多个扩展名可直接使用花括号组合。
    if ( args.contains("glob") )
        argv.emplace_back("--glob=" + args["glob"].get<std::string>());
    // 文件枚举没有内容条件，也不需要让搜索引擎解析用户正则。
    // 文件名列表使用 NUL 终止，路径中的换行不能产生虚假的下一项。
    if ( mode == "files" )
        argv.emplace_back("--files");
    else {
        // 命中文件模式在首个匹配后即可结束该文件的检索。
        // 计数模式需要遍历所有行，因此不能用逐文件最大匹配数代替输出预算。
        if ( mode == "files_with_matches" )
            argv.emplace_back("--files-with-matches");
        else if ( mode == "count" )
            argv.emplace_back("--count");
        else {
            // 单行谱面文件可能达数 MiB。只回传有界预览，避免一行占满管道预算。
            argv.insert(argv.end(),
                        { "--line-number",
                          "--column",
                          "--max-columns=512",
                          "--max-columns-preview" });
        }
        // 字面量与大小写选择相互独立，带元字符的歌词或函数名也可按原样查找。
        if ( args.value("fixedStrings", false) )
            argv.emplace_back("--fixed-strings");
        if ( args.value("ignoreCase", false) )
            argv.emplace_back("--ignore-case");
        // 显式 -e 接收以减号开头的字面量，-- 后的单文件名也不会变成选项。
        argv.insert(argv.end(), { "-e", args["pattern"].get<std::string>() });
    }
    // 显式传入当前目录，避免进程的空标准输入被当作唯一搜索来源。
    // 单文件名带相对前缀，名为短横线的文件也不会被解释为标准输入。
    argv.insert(
        argv.end(),
        { "--", directory ? "." : "./" + Config::pathToUtf8(path.filename()) });
    // 所有模式共享进程层的取消、超时和输出字节限制。
    // 调用者不会因普通脚本工具被关闭而失去这个固定程序的只读入口。
    auto run = runAgentProcess(
        argv, directory ? path : path.parent_path(), m_stop, 30);
    if ( run.contains("error") ) {
        // 保留超时与取消的真实原因，启动失败时额外提示用户检查依赖。
        if ( run["error"] == "Cannot start process" )
            run["error"] = "Cannot launch ripgrep. Install rg and check PATH.";
        return run;
    }
    const auto code = run.value("exitCode", -1);
    // 退出码 1 是无匹配的成功查询，不能触发脚本重试。
    // 语法错误和权限问题则明确报错，不把部分结果误当成完整查询。
    if ( code != 0 && code != 1 )
        return { { "error", "rg search failed" },
                 { "stderr", run.value("stderr", "") } };
    // 诊断流的内容不混入匹配正文，匹配结果只从标准输出解析。
    return results(run["stdout"].get_ref<const std::string&>(),
                   mode,
                   limit,
                   run.value("truncated", false));
}
}  // namespace MMM::UI::Agent
