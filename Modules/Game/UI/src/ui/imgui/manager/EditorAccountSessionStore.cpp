#include "EditorAccountSessionStore.h"

#include "config/CreatorIdentity.h"
#include "config/StagedFile.h"

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#    include <windows.h>
// DPAPI 在 MinGW 中依赖 Windows SDK 提供的 API 分区宏和基础类型。
#    include <dpapi.h>
#endif

#include <algorithm>
#include <fstream>
#include <memory>
#include <system_error>
#include <utility>

/// @file EditorAccountSessionStore.cpp
/// @brief 设备凭据存储，仅由账号生命周期调用。
/// @details
/// 服务器确认用户名后才可写入。退出、密码修改和闲置到期都可能撤销令牌，
/// 本机不用壁钟延长有效期。设备凭据与可导出的编辑器设置使用独立目录。
/// 账号改用其他服务地址时，旧令牌仍只送到原先签发它的服务器。
/// 同一用户同时运行多个实例时，新的成功认证可替换设备凭据。
/// 同卷替换保证读者只会取得完整的一份记录，系统中断不会暴露一半 JSON。
namespace MMM::UI
{
namespace
{
namespace Fs = std::filesystem;
/// @brief 文件名只在凭据目录下使用，不纳入通用配置快照。
constexpr auto FILE_NAME = "session";
/// @brief 同时覆盖 JSON 和 Windows DPAPI 封装的最大读取长度。
constexpr std::size_t MAX_FILE_BYTES = 4096;

/// @brief 验证持久化格式，避免损坏记录进入登录状态或向非预期服务器发信。
/// @param session 从服务器响应或本机文件得到的候选记录。
/// @return 格式合法时返回真，是否登录仍受远端有效期控制。
bool valid(const EditorAccountSession& session)
{
    // 用户名沿用 Creator 约束，令牌使用服务端 32 字节随机数的固定编码。
    return allowsEditorAccountServer(session.m_host, session.m_tls) &&
           session.m_port != 0 &&
           Config::isCreatorIdentityValid(session.m_username) &&
           (session.m_activityName.empty() ||
            Config::isCreatorIdentityValid(session.m_activityName)) &&
           session.m_token.size() == 64 &&
           std::ranges::all_of(session.m_token, [](char value) {
               return (value >= '0' && value <= '9') ||
                      (value >= 'a' && value <= 'f');
           });
}

/// @brief 在 Windows 采用系统用户绑定，POSIX 则依赖私有目录和文件权限。
/// @details 只处理定长上界内的小缓冲；不将失败或明文写到日志。
/// @param data 本次调用拥有的缓冲，满足系统接口的可写指针签名。
/// @param encrypt 真表示准备写入，假表示恢复时解封装。
/// @return 系统封装不可用时为空，Windows 调用方不得退回明文。
std::optional<std::string> protect(std::string data, bool encrypt)
{
#if defined(_WIN32)
    // Win32 旧签名接收可写 DATA_BLOB，传入本次调用独占的缓冲。
    DATA_BLOB input{ static_cast<DWORD>(data.size()),
                     reinterpret_cast<BYTE*>(data.data()) };
    DATA_BLOB output{};
    // 恢复可能早于主窗口，后台保存也不能触发系统对话框。
    constexpr DWORD FLAGS = CRYPTPROTECT_UI_FORBIDDEN;
    const bool      done =
        encrypt
            ? CryptProtectData(&input,
                               L"MusicMapMaker",
                               nullptr,
                               nullptr,
                               nullptr,
                               FLAGS,
                               &output)
            : CryptUnprotectData(
                  &input, nullptr, nullptr, nullptr, nullptr, FLAGS, &output);
    // DPAPI 结果由 LocalFree 回收，失败时不退回明文存储。
    const std::unique_ptr<BYTE, decltype(&LocalFree)> bytes(output.pbData,
                                                            &LocalFree);
    // 即使用户替换过凭据文件，也必须限制系统解封装后最终交给 JSON 的长度。
    // 空输出没有表示一个有效记录的方式，故不尝试解析。
    if ( !done || output.cbData == 0 || output.cbData > MAX_FILE_BYTES )
        return std::nullopt;
    // 先复制到独立缓冲，再由当前作用域释放系统输出。
    return std::string(reinterpret_cast<const char*>(bytes.get()),
                       output.cbData);
#else
    // POSIX 的权限检查位于读写入口，这里直接移交缓冲。
    static_cast<void>(encrypt);
    return data;
#endif
}
}  // namespace

/// @brief 令牌仅可发给 TLS 服务或本机开发端点。
/// @details 证书和主机的匹配由建立连接时的 TLS 校验负责。
/// @note 与交互式认证共用，首次登录和自动恢复遵守同一目标约束。
bool allowsEditorAccountServer(std::string_view host, bool tls)
{
    // 端点只记录主机部分，拒绝路径、用户信息、空白或 NUL。
    return !host.empty() && host.size() <= 253 &&
           host.find_first_of("/\\@?# \t\r\n") == std::string_view::npos &&
           !host.contains('\0') &&
           (tls || host == "127.0.0.1" || host == "::1" || host == "localhost");
}

/// @brief 读取、解封装并检查最近一次成功认证记录。
/// @note 服务端仍负责判断令牌是否已过期或撤销，读文件本身不会延长会话。
/// @param directory 配置根下的用户专用子目录，允许尚未创建。
/// @return 缺少文件或本地校验失败时为空，之后可走普通登录。
/// @warning 只在启动阶段读取；不在界面帧内检查文件。
std::optional<EditorAccountSession> loadEditorAccountSession(
    const Fs::path& directory)
{
    std::error_code error;
    const auto      dir = Fs::symlink_status(directory, error);
    if ( error || !Fs::is_directory(dir) ) return std::nullopt;
    // 路径只由配置根和固定文件名组成，用户名不能控制文件位置。
    const auto path = directory / FILE_NAME;
    const auto file = Fs::symlink_status(path, error);
    if ( error || !Fs::is_regular_file(file) ) return std::nullopt;
#if !defined(_WIN32)
    // 只接受自身私有目录和文件，避免在不合适的共享权限下读取令牌。
    // POSIX 权限中仅使用 group/other 位判断隔离，不依赖启动进程的 umask。
    constexpr auto OTHERS = Fs::perms::group_all | Fs::perms::others_all;
    if ( (dir.permissions() & OTHERS) != Fs::perms::none ||
         (file.permissions() & OTHERS) != Fs::perms::none )
        return std::nullopt;
#endif
    // 先限制长度再分配缓冲，实际读取字节数不符就废弃整份记录。
    // 如果恰好与另一个实例替换记录交错，宁可放弃恢复也不拼接两次读取。
    const auto size = Fs::file_size(path, error);
    if ( error || size == 0 || size > MAX_FILE_BYTES ) return std::nullopt;
    std::ifstream stream(path, std::ios::binary);
    std::string   data(static_cast<std::size_t>(size), '\0');
    if ( !stream.read(data.data(), static_cast<std::streamsize>(data.size())) ||
         stream.peek() != std::char_traits<char>::eof() )
        return std::nullopt;
    // 验证文件类型、权限和实际字节数后才调用系统解封装。
    const auto decoded = protect(std::move(data), false);
    if ( !decoded ) return std::nullopt;
    // 不信任本地 JSON 的结构，丢弃解析失败的记录，不自动删用户文件。
    // 遇到损坏文件不显示认证后的界面。先恢复输入流程，文件可在下一次成功登录时替换。
    // 读取不做格式迁移，两个实例交错启动也不会互相把旧凭据写回。
    const auto json = nlohmann::json::parse(*decoded, nullptr, false);
    // 先校验 JSON 类型再取值，禁止因本机文件破损抛出异常。
    if ( !json.is_object() || !json.contains("host") ||
         !json["host"].is_string() || !json.contains("port") ||
         !json["port"].is_number_unsigned() || !json.contains("tls") ||
         !json["tls"].is_boolean() || !json.contains("username") ||
         !json["username"].is_string() || !json.contains("token") ||
         !json["token"].is_string() )
        return std::nullopt;
    // 在缩窄转换前验证范围，防止数值截断改变签发地址。
    const auto port = json["port"].get<std::uint64_t>();
    if ( port == 0 || port > 65535 ) return std::nullopt;
    // 固定名也来自同一份受保护的会话数据，存在时须完成相同类型校验。
    const auto activityName = json.find("activityName");
    if ( activityName != json.end() && !activityName->is_string() )
        return std::nullopt;
    // 旧文件没有固定名字段，控制器用登录时已确认的名称恢复旧出站箱。
    EditorAccountSession session{ json["host"].get<std::string>(),
                                  static_cast<std::uint16_t>(port),
                                  json["tls"].get<bool>(),
                                  json["username"].get<std::string>(),
                                  json["token"].get<std::string>(),
                                  activityName == json.end()
                                      ? std::string{}
                                      : activityName->get<std::string>() };
    return valid(session) ? std::optional{ std::move(session) } : std::nullopt;
}

/// @brief 将凭据写到私有目录，并用同卷替换避免留下半份会话。
/// @param directory 用于暂存文件和最终记录的同一目录。
/// @param session 只接受调用方已经从成功认证应答中确认的身份。
/// @details 登录成功后在工作线程执行；加载端始终从正式路径读取。
/// @return 若无法发布完整记录，调用方仍可在当前进程使用内存中的会话。
bool saveEditorAccountSession(const Fs::path&             directory,
                              const EditorAccountSession& session)
{
    if ( !valid(session) ) return false;
    std::error_code error;
    Fs::create_directories(directory, error);
    if ( error ) return false;
    // 用 symlink_status 拒绝指向其他配置目录的链接。
    const auto dir = Fs::symlink_status(directory, error);
    if ( error || !Fs::is_directory(dir) ) return false;
#if !defined(_WIN32)
    // 暂存文件创建前先收紧目录，因而首次保存也不会短暂暴露暂存内容。
    Fs::permissions(directory, Fs::perms::owner_all, error);
    if ( error ) return false;
#endif
    const auto path = directory / FILE_NAME;
    // 通用写入器会保留符号链接，凭据必须在交给它之前拒绝链接。
    if ( Fs::is_symlink(Fs::symlink_status(path, error)) ||
         (error && error != std::errc::no_such_file_or_directory) )
        return false;
    error.clear();
    // 记录使用受约束的服务端字段即可恢复；密码和验证码完全不经过此处。
    // 字段名也由加载端固定解释，文件路径和令牌适用的目的地互不推导。
    // 当前名供连接前展示，固定名用于定位本地队列。改名确认后原子替换两者。
    // 旧服务器未提供固定名时写入空值，加载端仍可用当次登录名恢复原有数据。
    const nlohmann::json json{ { "host", session.m_host },
                               { "port", session.m_port },
                               { "tls", session.m_tls },
                               { "username", session.m_username },
                               { "activityName", session.m_activityName },
                               { "token", session.m_token } };
    const auto           encoded = protect(json.dump(), true);
    if ( !encoded ) return false;
    Config::StagedOutputFile output(path, std::ios::binary);
    // 写入或关闭失败由事务回收暂存文件，恢复流程看不到短文件。
    // 不在失败时重写正式路径，以免破坏上一次可恢复的会话。
    if ( !output.stream().write(
             encoded->data(), static_cast<std::streamsize>(encoded->size())) ||
         !output.commit() )
        return false;
#if !defined(_WIN32)
    // 父目录已私有，提交后再把普通文件限制为当前用户读写。
    Fs::permissions(
        path, Fs::perms::owner_read | Fs::perms::owner_write, error);
#endif
    return !error;
}

/// @brief 删除指定设备凭据；文件原本不存在也算退出完成。
/// @param directory 该设备保存会话时使用的专用目录。
/// @return 记录不存在或成功删除时为真，不删除目录内的其他文件。
/// @warning 只在退出或明确失效时调用，退避期间不重复删除。
bool forgetEditorAccountSession(const Fs::path& directory)
{
    std::error_code error;
    // 清理遵循与读取相同的目录边界，避免沿外部目录链接删除数据。
    const auto dir = Fs::symlink_status(directory, error);
    if ( error == std::errc::no_such_file_or_directory ) return true;
    if ( error || !Fs::is_directory(dir) ) return false;
    // 删除只针对固定文件名。若该名字已变成链接，remove 删除链接自身。
    // 不清除同目录的暂存数据，另一进程可能正在完成一次新认证。
    Fs::remove(directory / FILE_NAME, error);
    return !error;
}
}  // namespace MMM::UI
