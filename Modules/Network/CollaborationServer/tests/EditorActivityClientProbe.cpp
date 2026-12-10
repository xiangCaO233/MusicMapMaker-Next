#include "network/CurlHandle.h"
#include "network/EditorActivityClient.h"

#include <nlohmann/json.hpp>

#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

/// @brief 由 Python SMTP 夹具调用的生产客户端探针。
/// @param argv 参数依次是端口、CA 文件和期望的已知业务响应类型。
/// @details 请求从 stdin 读取，避免会话凭据进入进程命令行或日志。
/// avatar 模式对照原始上传内容或仅供夹具使用的 expectedAvatarBase64。
/// @return 业务结果匹配时返回零。错误码分别指向参数、CA、输入和两项断言。
/// @note 每次探针由测试脚本启动为独立进程，系统信任初始化不会污染其他 CTest。
int main(int argc, char** argv)
{
    // 仅接受夹具提供的端口和 CA，不把生产域名写进离线用例。
    if ( argc != 4 ) return 1;
    // 通过 16 位整数解析端口，超出 TCP 范围时直接失败。
    const std::string_view portText = argv[1];
    std::uint16_t          port     = 0;
    const auto             result   = std::from_chars(
        portText.data(), portText.data() + portText.size(), port);
    if ( result.ec != std::errc{} ||
         result.ptr != portText.data() + portText.size() )
        return 2;
    // 通过对照同一服务端生成的测试证书检验 WSS 握手与主机名。
    std::ifstream ca(argv[2], std::ios::binary);
    // 注入一次性的测试 CA，生产客户端的证书与主机名检查保持开启。
    const std::string certificate{ std::istreambuf_iterator<char>(ca), {} };
    // 空或未读取的证书不能使探针进入系统信任回退路径。
    if ( !MMM::Network::initializeCurlTrust(certificate) ) return 3;
    // stdin 包含夹具临时会话；错误时只返回退出码，不打印收到的数据。
    auto arguments = nlohmann::json::parse(std::cin, nullptr, false);
    if ( !arguments.is_object() ) return 4;
    const std::string_view expectation = argv[3];
    nlohmann::json         avatar;
    if ( expectation == "avatar" ) {
        // 资料读取时才附带夹具对照值；该字段不应透传给被测服务端。
        const auto expected = arguments.find("expectedAvatarBase64");
        if ( expected != arguments.end() ) {
            avatar = std::move(*expected);
            arguments.erase(expected);
        } else {
            avatar = arguments.value("avatarBase64", nlohmann::json{});
        }
        // 非空对照值防止两个字段同时漏传时误判成功。
        if ( !avatar.is_string() ||
             avatar.get_ref<const std::string&>().empty() )
            return 7;
    }
    // 在真实接口上建立新连接，验证凭据没有绑定到 Python 的 WebSocket。
    const auto reply = MMM::Network::requestEditorActivity(
        "localhost", port, true, std::move(arguments));
    // Python 夹具分别启动登录前及登录后的探针。
    // 业务结果和传输失效必须区分，避免把 TLS 握手失败当成缺少会话。
    // 登录前的拒绝应来自业务协议，不能用连接故障代替。
    if ( expectation == "unauthorized" ) {
        return reply.value("error", nlohmann::json{}) == "unauthorized" ? 0 : 5;
    }
    if ( expectation == "avatar" ) {
        // 比较完整原图而非第一个分片，覆盖真实 TLS 连接上的顺序组装。
        // 该检查只通过退出码传递结果。失败时保留夹具自己的诊断，
        // 不将图片、账户资料或未经校验的服务器响应写到终端。
        return reply.value("avatarBase64", nlohmann::json{}) == avatar ? 0 : 7;
    }
    // 周时长应对各平台重叠区间取并集，探针保持与端到端夹具同一期望。
    return reply.value("totalSeconds", nlohmann::json{}) == 21 ? 0 : 6;
}
