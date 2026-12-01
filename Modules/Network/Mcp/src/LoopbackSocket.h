#pragma once

/// @details 此头只在本机传输实现使用，公开接口不传播 Winsock 或 POSIX
/// 系统类型。
#if defined(_WIN32)
#    include <winsock2.h>
#    include <ws2tcpip.h>
// Winsock2 必须排在 Windows 头之前，防止旧版接口先被导入。
#    include <windows.h>
#else
#    include <arpa/inet.h>
#    include <fcntl.h>
#    include <netinet/in.h>
#    include <sys/select.h>
#    include <sys/socket.h>
#    include <unistd.h>
#endif

#include <utility>

namespace MMM::Mcp
{
/// @brief 仅由本机 TCP 传输使用的原生套接字适配。
#if defined(_WIN32)
/// @brief Windows 句柄可能宽于 int，保持原平台类型。
/// @details 仅传输知道底层资源形式，协议层使用独立写端。
using NativeSocket = SOCKET;
/// @brief 地址长度参数必须符合 Winsock 原型。
using SocketLength = int;
/// @brief Windows 使用 INVALID_SOCKET 区分空句柄。
inline constexpr NativeSocket INVALID_NATIVE_SOCKET = INVALID_SOCKET;
#else
using NativeSocket                                  = int;
using SocketLength                                  = socklen_t;
inline constexpr NativeSocket INVALID_NATIVE_SOCKET = -1;
#endif

/// @brief 按作用域关闭连接或监听句柄，所有平台使用同一所有权规则。
/// @details 同一原生句柄只由一个实例拥有，监听和客户端有独立作用域。
class LoopbackSocket
{
public:
    /// @brief 接管一个既有 socket；缺省为空。
    /// @param socket 待接管的有效句柄，或者平台定义的空值。
    explicit LoopbackSocket(NativeSocket socket = INVALID_NATIVE_SOCKET)
        : m_socket(socket)
    {
    }
    /// @brief 关闭本对象唯一拥有的句柄。
    ~LoopbackSocket() { reset(); }
    /// @brief 禁止复制，避免早于工作线程关闭同一底层资源。
    LoopbackSocket(const LoopbackSocket&) = delete;
    /// @brief 不通过赋值改变资源拥有者，有需要时显式关闭或重置。
    LoopbackSocket& operator=(const LoopbackSocket&) = delete;

    /// @brief 防止后续启动的 Python 等子进程继承监听或数据连接。
    /// @details 编辑器退出时端口归还必须只取决于本实例的生命周期。
    bool excludeFromChildren() const
    {
        // 只在新句柄尚未公开给服务线程时调用。
#if defined(_WIN32)
        // 清除继承位，不改变原句柄的其他标记。
        return SetHandleInformation(reinterpret_cast<HANDLE>(m_socket),
                                    HANDLE_FLAG_INHERIT,
                                    0) != 0;
#else
        // 设置 FD_CLOEXEC 时保留原有描述符标志。
        const int flags = fcntl(m_socket, F_GETFD);
        return flags >= 0 && fcntl(m_socket, F_SETFD, flags | FD_CLOEXEC) == 0;
#endif
    }

    /// @brief 允许关闭后立即以原固定端口重新监听，仅在 bind 之前调用。
    /// @details 旧请求留下的 TCP 状态不能阻止用户重新开启本机服务。
    bool allowListenerRestart() const
    {
#if defined(_WIN32)
        // Winsock 的 SO_REUSEADDR 可抢占正在监听的端口，使用默认绑定语义。
        return true;
#else
        // POSIX 允许复用处于 TIME_WAIT 的本地地址，仍拒绝占用同地址的活动监听。
        const int enabled = 1;
        return setsockopt(m_socket,
                          SOL_SOCKET,
                          SO_REUSEADDR,
                          &enabled,
                          sizeof(enabled)) == 0;
#endif
    }

    /// @brief 访问当前句柄，不转移所有权。
    /// @return 平台原始句柄或无效标记，返回值不得单独关闭。
    NativeSocket get() const { return m_socket; }

    /// @brief 先关闭旧句柄再换入新句柄。
    /// @param socket 新取得的唯一句柄；缺省表示释放且不继续拥有。
    void reset(NativeSocket socket = INVALID_NATIVE_SOCKET)
    {
        // 在关闭前移走旧值，析构不会再次碰已归还的句柄。
        const auto previous = std::exchange(m_socket, socket);
        if ( previous == INVALID_NATIVE_SOCKET ) return;
#if defined(_WIN32)
        // Winsock 句柄必须由套接字 API 而不是 CRT 文件关闭。
        closesocket(previous);
#else
        // POSIX 关闭后该值立即失效，系统可将它复用于其他文件。
        close(previous);
#endif
    }

private:
    /// @brief 不向应用或协议公开的句柄。
    NativeSocket m_socket;
};
}  // namespace MMM::Mcp
