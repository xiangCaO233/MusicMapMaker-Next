#pragma once
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_timer.h>
#include <array>
#include <chrono>
#include <memory>
#include <nlohmann/json.hpp>
#include <stop_token>
#include <string>
#include <vector>
namespace MMM::AI
{
using Json = nlohmann::json;
/// @brief 单任务独占子进程，管道与销毁只发生在同一工作线程。
/// @details 不读取订阅 token；认证由未修改的官方 CLI 完成。
/// 管道按 JSON 行划分事件，不依赖某次 read 的块大小。
/// stderr 单独丢弃，防止一条诊断日志污染 JSON-RPC。
/// 参数数组传给 SDL，用户文本始终通过 stdin 发送。
/// 子进程没有 shell 包装，模型名称不能变成宿主命令。
/// 创建、读写、终止和销毁由同一后台任务串行调用。
/// UI 仅持有任务取消令牌，不能直接操作 SDL 句柄。
/// 模型调用结束即销毁，不复用其他应用的活跃线程。
class SubscriptionProcess
{
public:
    /// @brief 绑定当前任务的停止令牌，写大附件时也能取消。
    explicit SubscriptionProcess(std::stop_token stop) : m_stop(stop) {}
    /// @brief 失败时返回空句柄，不改写用户的全局 CLI 设置。
    /// @return 属性或启动失败时返回 false。
    /// @details 进程异步启动，调用者随后完成初始化握手。
    /// 使用 PATH 查找官方安装的 codex，不下载或替换二进制。
    /// 不给 CLI 传递 API Key，订阅认证留在官方登录流程内。
    /// 每个标准流都显式选择用途，不继承终端输入。
    /// 不合并错误流，避免把日志误认成模型响应。
    /// 属性对象只在启动期间存活，进程句柄独立管理。
    /// Windows 后台选项仅为防止 GUI 程序弹出控制台。
    bool start(const std::vector<std::string>& arguments)
    {
        std::vector<const char*> args;
        for ( const auto& argument : arguments )
            args.push_back(argument.c_str());
        args.push_back(nullptr);
        const auto props = SDL_CreateProperties();
        if ( !props ) return false;
        // stdout 只承载协议，stderr 丢弃避免诊断内容混入用户消息。
        // Windows 使用后台标志隐藏控制台，显式管道仍保持可读写。
        const bool configured =
            SDL_SetPointerProperty(
                props,
                SDL_PROP_PROCESS_CREATE_ARGS_POINTER,
                const_cast<void*>(static_cast<const void*>(args.data()))) &&
            SDL_SetNumberProperty(props,
                                  SDL_PROP_PROCESS_CREATE_STDIN_NUMBER,
                                  SDL_PROCESS_STDIO_APP) &&
            SDL_SetNumberProperty(props,
                                  SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER,
                                  SDL_PROCESS_STDIO_APP) &&
            SDL_SetNumberProperty(props,
                                  SDL_PROP_PROCESS_CREATE_STDERR_NUMBER,
                                  SDL_PROCESS_STDIO_NULL);
        if ( configured ) {
#ifdef _WIN32
            if ( SDL_SetBooleanProperty(
                     props, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true) )
#endif
                m_process.reset(SDL_CreateProcessWithProperties(props));
        }
        SDL_DestroyProperties(props);
        return static_cast<bool>(m_process);
    }
    /// 输出端是非阻塞管道，短写不表示服务器拒绝请求。
    /// 若等待超时，则关闭整个临时连接，不能重发造成重复工具执行。
    /// 此阶段没有其它线程持有编辑器上下文。
    /// 取消信号只停止当前专用进程。
    /// 单条发送的内存由序列化后的字符串完整拥有。
    /// @brief 发送单条 JSON-RPC，不调用 shell、不拼接命令行文本。
    /// @param message 已构造的请求或回复，不包含执行字符串。
    /// @return 整行写入并刷新成功才返回 true。
    /// JSON 输出替换无效 UTF-8，防止序列化抛出异常。
    /// 在行末添加换行，符合 App Server 的 stdio 帧边界。
    /// 刷新失败属于传输错误，不能当作已收到模型请求。
    /// 接口只借用序列化后的局部字符串，不保留消息指针。
    bool send(const Json& message)
    {
        const auto line =
            message.dump(-1, ' ', false, Json::error_handler_t::replace) + "\n";
        const auto input = SDL_GetProcessInput(m_process.get());
        if ( !input ) return false;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(30);
        std::size_t written = 0;
        // 管道容量小于图片请求，允许短写后继续发送剩余字节。
        // NOT_READY 只在后台任务短暂让出时间，每轮检查取消。
        // 不因一次短写发送半个 JSON 后再继续生成模型请求。
        while ( written < line.size() && !m_stop.stop_requested() &&
                std::chrono::steady_clock::now() < deadline ) {
            const auto count = SDL_WriteIO(
                input, line.data() + written, line.size() - written);
            written += count;
            if ( count ) continue;
            if ( SDL_GetIOStatus(input) != SDL_IO_STATUS_NOT_READY )
                return false;
            SDL_Delay(5);
        }
        return written == line.size() && SDL_FlushIO(input);
    }
    /// @brief 等待一行协议消息，取消由同一个线程处理。
    /// @details 仅在后台任务轮询非阻塞管道；不阻塞渲染或编辑器逻辑。
    /// @param stop 此次任务的取消状态。
    /// @param deadline 协议阶段的整体截止时间。
    /// @return 完整对象；EOF、坏格式、超限或取消返回 null。
    /// 已收到的半行保存在本对象中，下次 read 可以继续拼接。
    /// 单次系统读取使用固定容量，不按网络长度分配栈空间。
    /// 解析不允许异常，非对象行也不继续猜测其协议用途。
    /// NOT_READY 是暂时无数据，EOF 与 ERROR 则结束任务。
    /// 轮询不会等待主线程持有的会话锁。
    /// 每轮先处理完整缓存行，再读取更多字节，保证事件顺序。
    /// 截止时间限制断线后仍不关闭管道的客户端。
    Json receive(std::stop_token                       stop,
                 std::chrono::steady_clock::time_point deadline)
    {
        std::array<char, 8192> bytes{};
        const auto             output = SDL_GetProcessOutput(m_process.get());
        if ( !output ) return nullptr;
        while ( !stop.stop_requested() &&
                std::chrono::steady_clock::now() < deadline ) {
            const auto end = m_pending.find('\n');
            if ( end != std::string::npos ) {
                const auto line = m_pending.substr(0, end);
                m_pending.erase(0, end + 1);
                // 不可信输出使用无异常解析；坏协议立即结束此请求。
                auto parsed = Json::parse(line, nullptr, false);
                return parsed.is_object() ? parsed : Json(nullptr);
            }
            const auto count = SDL_ReadIO(output, bytes.data(), bytes.size());
            if ( count ) {
                m_pending.append(bytes.data(), count);
                // 流式通知可包含图片和工具数据，仍对单行设置明确上限。
                if ( m_pending.size() > 8 * 1024 * 1024 ) return nullptr;
                continue;
            }
            if ( SDL_GetIOStatus(output) != SDL_IO_STATUS_NOT_READY )
                return nullptr;
            // 短轮询只发生在独占的传输线程，取消无须等待模型回复。
            // 每次醒来复查 stop_token，不等待编辑器状态或交互完成。
            SDL_Delay(5);
        }
        return nullptr;
    }

    /// @brief 读取官方状态命令的单个 JSON 文档，允许缩进换行。
    /// @param stop 当前任务的取消状态。
    /// @param deadline 状态检查的整体截止时间。
    /// @return 完整对象；坏文档、超限、超时或取消返回 null。
    /// 状态命令不会触发推理，且必须先于包含用户数据的聊天进程。
    /// 不逐行解析，避免把格式化的 JSON 输出误判成坏协议。
    /// 使用固定接收块，文档总量限制为 64 KiB。
    /// 不读取或回显官方状态中与认证方式无关的个人信息。
    Json document(std::stop_token                       stop,
                  std::chrono::steady_clock::time_point deadline)
    {
        const auto output = SDL_GetProcessOutput(m_process.get());
        if ( !output ) return nullptr;
        std::string            document;
        std::array<char, 4096> bytes{};
        while ( !stop.stop_requested() &&
                std::chrono::steady_clock::now() < deadline ) {
            const auto count = SDL_ReadIO(output, bytes.data(), bytes.size());
            if ( count ) {
                document.append(bytes.data(), count);
                if ( document.size() > 64 * 1024 ) return nullptr;
                // 状态命令输出只有一个文档，完整对象即可完成检查。
                // 无异常解析允许跨多个读取块继续收集不完整 JSON。
                auto result = Json::parse(document, nullptr, false);
                if ( result.is_object() ) return result;
                continue;
            }
            if ( SDL_GetIOStatus(output) != SDL_IO_STATUS_NOT_READY )
                return nullptr;
            SDL_Delay(5);
        }
        return nullptr;
    }

private:
    /// @brief 后台退出路径回收此请求独占的 CLI，不影响系统其它 Codex 实例。
    /// @details 句柄没有跨任务共享，回收只影响本次专用实例。
    /// 此路径可能等待操作系统完成终止，不在 UI 帧执行。
    /// 强制终止只用于已经结束或取消的临时请求。
    /// 订阅程序若仍在生成，关闭它不会取消其他编辑器会话。
    struct ProcessDeleter {
        /// @brief 销毁前终止未完成请求；同一线程上无句柄并发访问。
        void operator()(SDL_Process* process) const
        {
            SDL_KillProcess(process, true);
            SDL_WaitProcess(process, true, nullptr);
            SDL_DestroyProcess(process);
        }
    };
    /// @brief 请求自己的取消令牌，进程读写都由当前线程检查。
    /// 令牌不拥有 UI 或编辑器，关闭窗口不会留下借用指针。
    std::stop_token m_stop;
    /// @brief RAII 保存句柄，生命周期覆盖管道借用。
    std::unique_ptr<SDL_Process, ProcessDeleter> m_process;
    /// @brief 只暂存尚未形成完整协议行的数据。
    std::string m_pending;
};

}  // namespace MMM::AI
