#include "AgentProcess.h"

#include "config/Utf8Path.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
#    define NOMINMAX
#    include <windows.h>
#else
#    include <cerrno>
#    include <csignal>
#    include <fcntl.h>
#    include <poll.h>
#    include <spawn.h>
#    include <sys/wait.h>
#    include <unistd.h>
#endif

namespace MMM::UI::Agent
{
namespace
{
using Json  = nlohmann::json;
using Clock = std::chrono::steady_clock;
/// @brief 输出预算针对两个流独立生效，避免错误日志占用正文额度。
constexpr std::size_t OUTPUT_LIMIT = 16 * 1024;

/// @brief 对可执行参数中的嵌入零字符显式拒绝，防止实际执行与批准内容不一致。
/// @param argv 输入必须包含可执行名称，后续项按原始字节保持分离。
/// @param cwd 要求调用方已经解析为绝对路径。
/// @param seconds 禁止无限期任务，也拒绝会溢出截止时间的异常输入。
/// @return 参数满足平台执行前置条件时为真。
bool valid(const std::vector<std::string>& argv,
           const std::filesystem::path& cwd, int seconds)
{
    // 这些限制同时约束系统参数块和宿主临时内存。
    // 内核仍可能因平台更小的命令行限制拒绝启动，由返回值处理。
    if ( argv.empty() || argv.size() > 256 || argv.front().empty() ||
         !cwd.is_absolute() || seconds < 1 || seconds > 3600 )
        return false;
    // 累积字节而不是字符数，与操作系统收到的 UTF-8 数据量一致。
    // 即便单项合法，超长参数集合也不能绕过总预算。
    std::size_t bytes = 0;
    for ( const auto& item : argv ) {
        bytes += item.size();
        if ( item.contains('\0') || bytes > 128 * 1024 ) return false;
    }
    // 工作目录还没有访问磁盘，嵌入零字符必须先于系统调用拒绝。
    // 否则批准界面显示的目标可能与实际 chdir 的目录不同。
    return !Config::pathToUtf8(cwd).contains('\0');
}

/// @brief 仅继承常用运行环境，禁止将宿主 AI 凭据隐式转交给脚本。
/// @details 新增环境项须明确用途；本函数不会枚举进程完整环境。
/// @return 每项均是独立的名称等号值，不借用 getenv 返回指针。
/// @note 身份验证环境不在白名单中，任务自身仍具有用户批准的文件访问权。
std::vector<std::string> environment()
{
    // 保留虚拟环境路径，使用户已经部署的 Python 与 FFmpeg 能按 PATH 找到。
    // HTTP 代理只传地址，不读取浏览器、订阅客户端或配置文件里的令牌。
    constexpr std::array names{ "PATH",         "HOME",        "USERPROFILE",
                                "SystemRoot",   "WINDIR",      "TEMP",
                                "TMP",          "TMPDIR",      "LANG",
                                "LC_ALL",       "LC_CTYPE",    "TZ",
                                "COMSPEC",      "PATHEXT",     "APPDATA",
                                "LOCALAPPDATA", "VIRTUAL_ENV", "CONDA_PREFIX",
                                "http_proxy",   "https_proxy", "all_proxy",
                                "no_proxy",     "HTTP_PROXY",  "HTTPS_PROXY",
                                "ALL_PROXY",    "NO_PROXY" };
    // 环境副本覆盖整个进程创建调用。
    // 不能在取出指针后继续扩容字符串容器，否则会破坏传给内核的指针。
    std::vector<std::string> result;
    // 保留原有值，包括空字符串，不读取其他名称推导备用凭据。
    // 用户未配置代理时不会替其安装或启动代理服务。
    for ( const auto* name : names )
        if ( const auto* value = std::getenv(name) )
            result.emplace_back(std::string(name) + "=" + value);
    return result;
}

/// @brief 预算之外的数据仍消费但不存储，防止管道写端等待已满的缓冲区。
/// @param output 当前流已经保留的前缀，长度始终不超过预算。
/// @param bytes 本次系统读取块，可能包含零字符和不完整的 UTF-8。
/// @param count 实际读取长度，不能由文本终结符推断。
/// @param truncated 一旦置位保持到调用结束，不因随后输出变短而复位。
/// @details 这里按原始字节限制输出，编码修复可能增加少量替代字符。
/// 上层的 JSON 文本可略大于原始限制，但内存不会随命令输出持续增长。
/// stdout 与 stderr 各自保留前缀，诊断尾部不会覆盖更早的结果。
/// 无损传输二进制应由工具把内容保存成文件并返回路径。
void append(std::string& output, const char* bytes, std::size_t count,
            bool& truncated)
{
    // 剩余额度从已保存前缀扣除，满额后的追加长度为零。
    // 短块没有越界时仍可能恰好用完额度，应等待下一块再标记截断。
    const auto length = std::min(count, OUTPUT_LIMIT - output.size());
    output.append(bytes, length);
    truncated |= length != count;
}

/// @brief 将二进制或截断的 UTF-8 输出转换成可安全再序列化的字符串。
/// @details 通过无异常的替换编码清理，保留换行及普通控制字符的语义。
std::string utf8(std::string text)
{
    return Json::parse(
               Json(text).dump(-1, ' ', false, Json::error_handler_t::replace),
               nullptr,
               false)
        .get<std::string>();
}

/// @brief 输出在所有退出路径共享，失败也保留已采集的诊断。
/// @details 主流程独占这个对象，没有跨线程共享写入。
/// 它只保存运行结果，系统句柄使用另一组作用域资源管理。
/// 正常退出且非零状态仍是一个完整的命令结果，交由上层解释。
struct Output {
    std::string m_out;          ///< 标准输出的有界前缀。
    std::string m_err;          ///< 标准错误的有界前缀。
    bool        m_truncated{};  ///< 任意输出超过预算时置位。
    int         m_code{ -1 };   ///< 没有正常退出状态时保持负数。
    std::string m_error;        ///< 取消、超时或平台调用失败原因。
    /// @brief 返回值不依赖原始文件编码，调用方可直接发送 JSON。
    Json result()
    // 结果始终含退出码和两个输出流，便于调用方统一展示。
    // 错误消息附加在同一对象，取消也不会掩盖已产生的诊断。
    {
        Json value{ { "exitCode", m_code },
                    { "stdout", utf8(std::move(m_out)) },
                    { "stderr", utf8(std::move(m_err)) },
                    { "truncated", m_truncated } };
        if ( !m_error.empty() ) value["error"] = std::move(m_error);
        return value;
    }
};

#ifdef _WIN32
/// @brief Windows 句柄按值独占，任何提前返回都释放创建过的资源。
/// @details 句柄只在本函数栈内使用，不复制给 UI 或模型回调。
/// 进程、线程、作业、空设备和管道均遵循同一释放规则。
/// @note Windows 返回的 INVALID_HANDLE_VALUE 与空指针都表示无所有权。
/// CloseHandle 只处理本次启动取得的句柄，不枚举或关闭宿主资源。
/// 资源回收顺序由局部变量构造顺序控制，进程先于输出管道销毁。
struct Handle {
    HANDLE m_value{ nullptr };  ///< 空值表示尚未取得资源。
    ~Handle()
    {
        if ( m_value && m_value != INVALID_HANDLE_VALUE ) CloseHandle(m_value);
    }
};

/// @brief 使用严格 UTF-8 转换，不按系统 ANSI 页解释模型文件名。
/// @param text 调用方已经限制长度的 UTF-8 字符串。
/// @return 转换失败返回空串，调用者区分合法空参数。
/// @note 两次调用必须使用同样的严格标志，不能先替换后再次严格转换。
std::wstring wide(const std::string& text)
{
    // 先测量宽字符数，避免按输入字节数分配后丢掉非 ASCII 文件名。
    // Windows 的命令行和工作目录均使用宽字符接口。
    const int count = MultiByteToWideChar(CP_UTF8,
                                          MB_ERR_INVALID_CHARS,
                                          text.data(),
                                          int(text.size()),
                                          nullptr,
                                          0);
    if ( count <= 0 ) return {};
    std::wstring result(count, L'\0');
    MultiByteToWideChar(CP_UTF8,
                        MB_ERR_INVALID_CHARS,
                        text.data(),
                        int(text.size()),
                        result.data(),
                        count);
    return result;
}

/// @brief Windows CRT 参数规则转义引号和末尾反斜线，不引入 cmd.exe。
/// @details 每个参数始终加引号，空字符串也作为一个完整参数保留。
/// @param text 已转换的单个参数，不包含外部命令语法。
/// @return 完整的带引号参数，可与其他参数用一个空格连接。
/// @note 只按原生程序参数转义，不提供 shell 语法或二次解释。
std::wstring quote(const std::wstring& text)
{
    std::wstring result  = L"\"";
    unsigned     slashes = 0;
    // 连续反斜线延后输出，只有遇到引号才需要将其翻倍。
    // 其他字符之前的反斜线保持原义，普通 Windows 路径无需特别编码。
    for ( const auto c : text ) {
        if ( c == L'\\' ) {
            ++slashes;
            continue;
        }
        result.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        result.push_back(c);
        slashes = 0;
    }
    // 闭合引号前的反斜线也必须翻倍，否则会把终结引号变成参数内容。
    // 空参数在循环未执行时仍会保留两端引号。
    result.append(slashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

/// @brief 创建可继承写端，父端只读且不允许被后代继承。
/// @param read 父进程专用读取端，创建成功后立即禁止继承。
/// @param write 子进程标准流的写入端，创建失败也由栈对象回收。
/// @return 两项设置均成功才允许后续创建子进程。
bool pipe(Handle& read, Handle& write)
{
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    return CreatePipe(&read.m_value, &write.m_value, &sa, 0) &&
           SetHandleInformation(read.m_value, HANDLE_FLAG_INHERIT, 0);
}

/// @brief 只消费当前可读字节，不等待子进程产生完整的一行。
/// @param handle 父进程读取端，不能与已关闭的写端混用。
/// @param output 该流的有界文本前缀。
/// @param truncated 与另一流共享的溢出标志。
/// @warning 工作线程调用；PeekNamedPipe 成功且有数据后才进行读取。
void drain(HANDLE handle, std::string& output, bool& truncated)
{
    std::array<char, 8192> bytes;
    // 单轮限制读取次数，洪水输出也要及时检查取消及超时。
    for ( int i = 0; i < 32; ++i ) {
        DWORD ready = 0, count = 0;
        // Peek 失败通常表示对端已经关闭；最终退出状态由进程句柄确认。
        // 不能把空读当作整条命令完成，因为两个输出流到达顺序不同。
        if ( !PeekNamedPipe(handle, nullptr, 0, nullptr, &ready, nullptr) ||
             ready == 0 )
            return;
        if ( !ReadFile(handle,
                       bytes.data(),
                       std::min<DWORD>(ready, bytes.size()),
                       &count,
                       nullptr) ||
             count == 0 )
            return;
        append(output, bytes.data(), count, truncated);
    }
}
#else
/// @brief 文件描述符在启动和失败阶段由栈作用域管理。
/// @details 空描述符和已关闭描述符都用负数表达。
/// 栈对象不能被复制；函数没有将描述符转移给其他生命周期。
/// @note 本函数始终按引用传给管道 helper，不会复制关闭责任。
/// 子进程只接收 dup2 得到的标准描述符，父端资源仍由栈回收。
/// 关闭写端后马上置负数，保证析构不会误关被系统复用的新描述符。
struct Fd {
    int m_value{ -1 };  ///< 未创建及已转移时为负数。
    ~Fd()
    {
        if ( m_value >= 0 ) ::close(m_value);
    }
};

/// @brief 管道默认禁止继承，只让 spawn 的标准流 dup2 显式移交。
/// @param read 保存父端，非阻塞策略只作用于这一端。
/// @param write 保存子端，关闭标志由 dup2 的标准流动作替换。
/// @return 管道及读取模式设置全部完成时为真。
bool pipe(Fd& read, Fd& write)
{
    int ends[2];
#    ifdef __linux__
    // 原子设置关闭标记，避免另一线程并发创建子进程时泄漏描述符。
    if ( ::pipe2(ends, O_CLOEXEC) != 0 ) return false;
#    else
    if ( ::pipe(ends) != 0 ) return false;
#    endif
    // 先记录两端再配置属性，后续任意失败都会由析构关闭它们。
    // 子进程创建前父端已经完成所有非阻塞设置。
    read.m_value  = ends[0];
    write.m_value = ends[1];
    if ( fcntl(read.m_value, F_SETFD, FD_CLOEXEC) == -1 ||
         fcntl(write.m_value, F_SETFD, FD_CLOEXEC) == -1 )
        return false;
    // 仅父进程读取端非阻塞，子进程写端保持普通文件流行为。
    return fcntl(read.m_value, F_SETFL, O_NONBLOCK) != -1;
}

/// @brief 每次最多消费一批数据，不因连续写入而饿死停止条件。
/// @param fd 从本任务独占的输出管道读取。
/// @param output 保存该流已有前缀，超预算仍持续消费。
/// @param truncated 将丢弃任何字节的事实传回最终结果。
/// @warning 只在后台对非阻塞描述符调用，不等待换行或固定文本长度。
void drain(int& fd, std::string& output, bool& truncated)
{
    if ( fd < 0 ) return;
    std::array<char, 8192> bytes;
    for ( int i = 0; i < 32; ++i ) {
        const auto count = ::read(fd, bytes.data(), bytes.size());
        // 中断信号不代表管道失败，允许在本批预算内重试。
        // EOF 和暂时无数据都返回外层，由子进程状态决定是否继续。
        if ( count > 0 )
            append(output, bytes.data(), count, truncated);
        else if ( count < 0 && errno == EINTR )
            continue;
        else {
            // EOF 后从 poll 集合移除，防止命令提前关闭输出后进入忙循环。
            // EAGAIN 只表示暂时没有数据，必须保留描述符用于下一轮。
            if ( count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK) ) {
                ::close(fd);
                fd = -1;
            }
            return;
        }
    }
}
#endif
}  // namespace

/// @brief 使用原生进程 API，工作目录和参数只影响本次调用。
/// @details 退出状态与输出采集独立处理，主进程退出后清理仍存活的后代。
/// @warning 在工具线程等待操作系统进程及输出管道，禁止在逐帧更新中执行。
/// @param argv 启动前已经由宿主展示和批准的原始参数。
/// @param cwd 所有相对文件访问的根，不会修改编辑器当前项目。
/// @param stop 可跨线程触发，但资源回收只发生在本函数线程。
/// @param timeoutSeconds 采用单调时钟计算，不受用户修改系统时间影响。
/// @return 保留退出码和输出，启动前失败则只返回错误。
/// @note 这些进程边界用于生命周期管理，不构成操作系统沙盒。
/// 用户脚本可访问的文件范围由其进程身份决定，须由宿主权限流程约束。
/// 任意脚本主动创建新会话可能脱离 POSIX
/// 进程组，上层不得把此接口描述为安全隔离。
Json runAgentProcess(const std::vector<std::string>& argv,
                     const std::filesystem::path& cwd, std::stop_token stop,
                     int timeoutSeconds)
{
    if ( !valid(argv, cwd, timeoutSeconds) )
        return { { "error", "Invalid process arguments" } };
    if ( stop.stop_requested() ) return { { "error", "Cancelled" } };
    // 目录检查使用 error_code，权限不足或文件消失都以值表示失败。
    // 此时尚未分配进程资源，不能运行任何备用命令作为探测。
    std::error_code ec;
    if ( !std::filesystem::is_directory(cwd, ec) || ec )
        return { { "error", "Working directory does not exist" } };
    Output output;
    // 启动和输出消费同属一个截止窗口，不给每次短读重置超时。
    // 进程卡在初始化阶段也会由相同的取消逻辑回收。
    const auto deadline = Clock::now() + std::chrono::seconds(timeoutSeconds);
    // 环境在启动前复制，后台任务运行期间不再访问可变化的宿主环境。
    // 这里只建立本次任务状态，没有全局进程表或与其它任务共用的句柄。
    auto env = environment();
#ifdef _WIN32
    Handle outRead, outWrite, errRead, errWrite;
    if ( !pipe(outRead, outWrite) || !pipe(errRead, errWrite) )
        return { { "error", "Cannot create process pipes" } };
    // stdin 取空设备，脚本意外读输入时得到 EOF，不会阻塞宿主终端。
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    Handle              input{ CreateFileW(L"NUL",
                                           GENERIC_READ,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                                           &sa,
                                           OPEN_EXISTING,
                                           0,
                                           nullptr) };
    Handle              job{ CreateJobObjectW(nullptr, nullptr) };
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags =
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    // 空设备和作业均在启动前建立，防止创建进程后才发现无法管理。
    // 作业关闭是最后的清理保障，正常路径还会显式终止并等待。
    if ( input.m_value == INVALID_HANDLE_VALUE || !job.m_value ||
         !SetInformationJobObject(job.m_value,
                                  JobObjectExtendedLimitInformation,
                                  &limits,
                                  sizeof(limits)) )
        return { { "error", "Cannot create isolated process job" } };
    std::wstring command;
    // 每项独立转换和转义，不借用可变化的字符串缓冲。
    // 参数中空格、引号或 shell 元字符仍属于该参数的字面内容。
    for ( const auto& arg : argv ) {
        const auto value = wide(arg);
        if ( value.empty() && !arg.empty() )
            return { { "error", "Invalid UTF-8 argument" } };
        if ( !command.empty() ) command.push_back(L' ');
        command += quote(value);
    }
    // Windows 工具只向原生程序传递独立参数，不提供命令解释器尾串拼接。
    // 即使正则或 Python 源码包含管道、重定向等字符，也使用同一套参数转义。
    // Windows 环境块按不区分大小写的名称排序，以双零字符终结。
    std::ranges::sort(env, [](const auto& a, const auto& b) {
        return Config::lowercaseAscii(a) < Config::lowercaseAscii(b);
    });
    // 环境块与命令行在 CreateProcess 期间保持有效。
    // 每项的零字符和整个块的第二个零字符承担不同的终结职责。
    std::wstring block;
    for ( const auto& entry : env ) {
        block += wide(entry);
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    STARTUPINFOEXW extended{};
    // 显式标准句柄避免继承 GUI 宿主的控制台或控制终端。
    // 窗口显示标志与无控制台标志共同覆盖控制台型子程序。
    auto& startup       = extended.StartupInfo;
    startup.cb          = sizeof(extended);
    startup.dwFlags     = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    startup.hStdInput   = input.m_value;
    startup.hStdOutput  = outWrite.m_value;
    startup.hStdError   = errWrite.m_value;
    // 显式限定可继承句柄，避免把应用其他线程正在使用的文件交给脚本。
    // 属性列表依赖启动期间的句柄数组，CreateProcess 返回后即可销毁。
    // 第一次初始化查询所需容量，不提供虚假的固定大小。
    // 存储由 vector 拥有，属性列表成功初始化后必须调用专用销毁接口。
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    std::vector<unsigned char> attributes(attributeBytes);
    extended.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if ( !InitializeProcThreadAttributeList(
             extended.lpAttributeList, 1, 0, &attributeBytes) )
        return { { "error", "Cannot initialize process handle list" } };
    // 句柄集合只包含三个标准流，应用的其他可继承句柄也不会交付。
    // stdin 为空设备，不把用户在其他窗口键入的内容交给脚本。
    const std::array handles{ input.m_value,
                              outWrite.m_value,
                              errWrite.m_value };
    const bool       inherited =
        UpdateProcThreadAttribute(extended.lpAttributeList,
                                  0,
                                  PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  const_cast<HANDLE*>(handles.data()),
                                  sizeof(handles),
                                  nullptr,
                                  nullptr);
    PROCESS_INFORMATION info{};
    // 暂停创建后先加入作业，确保启动的脚本不能抢先派生脱管后代。
    const bool created =
        inherited && CreateProcessW(nullptr,
                                    command.data(),
                                    nullptr,
                                    nullptr,
                                    TRUE,
                                    CREATE_NO_WINDOW | CREATE_SUSPENDED |
                                        CREATE_UNICODE_ENVIRONMENT |
                                        EXTENDED_STARTUPINFO_PRESENT,
                                    block.data(),
                                    cwd.c_str(),
                                    &startup,
                                    &info);
    DeleteProcThreadAttributeList(extended.lpAttributeList);
    if ( !created ) return { { "error", "Cannot start process" } };
    // 启动返回的线程与进程句柄分别持有，后续绑定失败也能强制结束。
    // 子线程仍是暂停状态，此时不会开始执行命令正文。
    Handle process{ info.hProcess }, thread{ info.hThread };
    if ( !AssignProcessToJobObject(job.m_value, process.m_value) ) {
        TerminateProcess(process.m_value, 1);
        WaitForSingleObject(process.m_value, INFINITE);
        return { { "error", "Cannot bind process job" } };
    }
    // 子进程已经取得写端副本，父端立即关闭以便读取端最终收到 EOF。
    // 两个流保持分离，错误诊断不会插入到正文中。
    CloseHandle(outWrite.m_value);
    outWrite.m_value = nullptr;
    CloseHandle(errWrite.m_value);
    errWrite.m_value = nullptr;
    // 恢复线程是第一次允许命令产生外部行为。
    // 若恢复失败先终止作业，再等待进程退出以保证句柄清理完整。
    if ( ResumeThread(thread.m_value) == DWORD(-1) ) {
        TerminateJobObject(job.m_value, 1);
        WaitForSingleObject(process.m_value, INFINITE);
        return { { "error", "Cannot resume process" } };
    }
    // 先排空当前输出，再检查退出，捕获进程结束前的最后一批字节。
    // 没有等待输出量达到预算才检查取消，长时间静默命令也能停止。
    for ( ;; ) {
        drain(outRead.m_value, output.m_out, output.m_truncated);
        drain(errRead.m_value, output.m_err, output.m_truncated);
        if ( WaitForSingleObject(process.m_value, 0) == WAIT_OBJECT_0 ) break;
        if ( stop.stop_requested() || Clock::now() >= deadline ) {
            output.m_error =
                stop.stop_requested() ? "Cancelled" : "Process timed out";
            break;
        }
        // 等待仅针对本次外部命令，二十毫秒内重新检查取消。
        WaitForSingleObject(process.m_value, 20);
    }
    // 主进程正常结束也不允许遗留后台下载器或脚本后代。
    TerminateJobObject(job.m_value, 1);
    WaitForSingleObject(process.m_value, INFINITE);
    // 进程状态必须在等待结束后读取，STILL_ACTIVE 不能作为退出码返回。
    // 终止作业不会删除已产生的文件，上层应按任务语义展示结果。
    DWORD status = 0;
    if ( GetExitCodeProcess(process.m_value, &status) )
        output.m_code = static_cast<int>(status);
    drain(outRead.m_value, output.m_out, output.m_truncated);
    drain(errRead.m_value, output.m_err, output.m_truncated);
#else
    Fd outRead, outWrite, errRead, errWrite;
    if ( !pipe(outRead, outWrite) || !pipe(errRead, errWrite) )
        return { { "error", "Cannot create process pipes" } };
    // 传给 spawn 的指针只借用这些本地容器。
    // 所有字符串都已构造完成，启动过程中不再追加和移动它们。
    std::vector<char*> arguments, environmentBlock;
    for ( const auto& value : argv )
        arguments.push_back(const_cast<char*>(value.c_str()));
    arguments.push_back(nullptr);
    for ( auto& value : env ) environmentBlock.push_back(value.data());
    environmentBlock.push_back(nullptr);
    // 两个原生属性对象分别初始化和销毁，不用异常承担失败回收。
    // 第一项成功而第二项失败时只销毁实际初始化成功的对象。
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t          attributes;
    if ( posix_spawn_file_actions_init(&actions) != 0 )
        return { { "error", "Cannot initialize spawn actions" } };
    if ( posix_spawnattr_init(&attributes) != 0 ) {
        posix_spawn_file_actions_destroy(&actions);
        return { { "error", "Cannot initialize spawn attributes" } };
    }
    // 初始化成功后统一销毁两组属性，任何一个配置失败都不启动进程。
    // SETPGROUP=0 让内核按新 PID 建立进程组，避免启动后的分组竞争。
    // 以短路方式传播每个配置步骤的错误。
    // 未成功配置工作目录和标准流时绝不降级为使用父进程环境。
    const bool configured =
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP) == 0 &&
        posix_spawnattr_setpgroup(&attributes, 0) == 0 &&
        posix_spawn_file_actions_addchdir_np(&actions, cwd.c_str()) == 0 &&
        posix_spawn_file_actions_addopen(
            &actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
        posix_spawn_file_actions_adddup2(
            &actions, outWrite.m_value, STDOUT_FILENO) == 0 &&
        posix_spawn_file_actions_adddup2(
            &actions, errWrite.m_value, STDERR_FILENO) == 0;
    pid_t pid = -1;
    // 使用 spawn 规避多线程宿主中 fork 后执行非异步安全函数的问题。
    // PATH 搜索只选择执行文件，不把剩余参数交给隐式解释器。
    const int started = configured ? posix_spawnp(&pid,
                                                  arguments.front(),
                                                  &actions,
                                                  &attributes,
                                                  arguments.data(),
                                                  environmentBlock.data())
                                   : EINVAL;
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    if ( started != 0 ) return { { "error", "Cannot start process" } };
    // 父线程不保留写端，否则子进程退出后读端永远收不到 EOF。
    ::close(outWrite.m_value);
    outWrite.m_value = -1;
    ::close(errWrite.m_value);
    errWrite.m_value = -1;
    // 退出信号使用 waitid 的观察模式，暂时保留僵尸 PID。
    // 这样清理进程组时 PID 尚未被内核复用，随后再统一 waitpid 回收。
    int status = 0;
    for ( ;; ) {
        drain(outRead.m_value, output.m_out, output.m_truncated);
        drain(errRead.m_value, output.m_err, output.m_truncated);
        siginfo_t  child{};
        const auto result =
            waitid(P_PID, pid, &child, WEXITED | WNOHANG | WNOWAIT);
        if ( result == 0 && child.si_pid == pid ) break;
        if ( result < 0 && errno != EINTR ) {
            output.m_error = "Cannot observe process";
            break;
        }
        if ( stop.stop_requested() || Clock::now() >= deadline ) {
            output.m_error =
                stop.stop_requested() ? "Cancelled" : "Process timed out";
            break;
        }
        // poll 只等待本任务的输出与退出，UI 线程继续运行。
        // 被信号打断时下一轮重新检查停止信号，不使用全局睡眠或会话锁。
        std::array<pollfd, 2> descriptors{ { { outRead.m_value, POLLIN, 0 },
                                             { errRead.m_value, POLLIN, 0 } } };
        ::poll(descriptors.data(), descriptors.size(), 20);
    }
    // 先清理整个组，随后回收直接子进程，不保留无人管理的脚本任务。
    // 忽略 ESRCH，因为正常命令在这里已经没有任何存活进程。
    ::kill(-pid, SIGKILL);
    // 回收可能被信号中断，重试只等待这一条直接子进程。
    // 进程组后代由内核按各自父子关系回收，不调用任意 PID 的 wait。
    while ( waitpid(pid, &status, 0) < 0 && errno == EINTR ) {}
    // 正常退出与信号退出采用常见的 128 加信号编号表示。
    // 超时和取消同时保留 error，调用者无需仅根据退出码猜测原因。
    if ( WIFEXITED(status) )
        output.m_code = WEXITSTATUS(status);
    else if ( WIFSIGNALED(status) )
        output.m_code = 128 + WTERMSIG(status);
    drain(outRead.m_value, output.m_out, output.m_truncated);
    drain(errRead.m_value, output.m_err, output.m_truncated);
#endif
    // 最终转换在所有平台句柄仍处于受控作用域内完成。
    // 字符串清理不会重新执行命令，也不会把输出解释为工具调用。
    // 输出即使命令失败也完整返回，方便模型根据错误修正参数。
    // 本层只报告执行结果，不主动重试，以免重复修改磁盘或重复下载。
    // 外部调用的批准仅对应一次启动，失败后仍需走下一次工具调度。
    // 进程退出不意味着生成文件可用，媒体和工程的校验由领域工具负责。
    // 不在此处将命令输出追加到本机配置，临时诊断随本轮结果移交。
    // 所有调用状态都按值返回，后续模型轮不会借用已结束的输出对象。
    return output.result();
}
}  // namespace MMM::UI::Agent
