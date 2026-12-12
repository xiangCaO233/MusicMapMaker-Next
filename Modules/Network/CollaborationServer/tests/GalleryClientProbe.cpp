#include "network/GalleryClient.h"

#include <nlohmann/json.hpp>

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>

/// @brief 用真实客户端传输展览资源，供隔离服务集成测试调用。
/// @details 测试令牌从 stdin 读入，输出只保留待发表的资源编号或错误。
/// 路径以完整命令行参数传入，不调用 shell，不接触生产配置。
/// @param argv 入口名、服务端口、操作、文件路径与资源类别或对象键。
/// @return 成功交付返回零，主动取消和其他业务错误返回一，探针错误返回二。
int main(int argc, char** argv)
{
    if ( argc != 5 ) return 2;
    // 端口零只在服务启动前可用，探针需要实际的回环监听端口。
    // 使用 from_chars 避免区域设置和非法数值尾缀影响参数解析。
    const std::string_view portText = argv[1];
    std::uint16_t          port     = 0;
    const auto             result   = std::from_chars(
        portText.data(), portText.data() + portText.size(), port);
    if ( result.ec != std::errc{} ||
         result.ptr != portText.data() + portText.size() || port == 0 )
        return 2;

    // 只允许回环；从 stdin 接收的凭据不会出现在测试失败的命令行。
    std::string token;
    // 访客下载传空字符串，复用真实传输但不创建新的账户会话。
    std::getline(std::cin, token);
    const MMM::Network::GallerySession session{
        "127.0.0.1", port, false, token
    };
    // 单个子进程只发送一种事务，失败可由脚本定位到上传或下载。
    const auto operation = std::string_view(argv[2]);
    // 资源名由客户端从待上传路径提取，覆盖 UTF-8 文件名。
    const auto path = std::filesystem::path(argv[3]);
    // 上传最后一个参数是资源类别，下载则是已发布的对象键。
    // 下载输入使用真实数据库发表的引用，不通过替身绕过确认协议。
    nlohmann::json reply;
    // 取消用例与前台操作一样提供令牌。其余用例保留后台路径覆盖。
    // 按确认的字节位置触发，不依赖本机回环速度或线程调度时序。
    std::stop_source source;
    const bool       cancel = operation.starts_with("cancel-");
    const auto       stop   = cancel ? source.get_token() : std::stop_token{};
    const MMM::Network::GalleryAssetProgress observe = [&](auto done,
                                                           auto total,
                                                           auto stage) {
        // 缓存命中和准备事件不能伪装成传输中途取消。
        if ( cancel && done && done < total &&
             stage == MMM::Network::GalleryAssetTransferStage::Transferring )
            source.request_stop();
    };
    // 回调和传输在同一线程，取消信号必须保留到下一次交换，
    // 即便此刻尚未进入套接字等待也不能丢失。
    // 分片确认后立即取消，上传不能取得可发表的资产，下载不能交付前缀。
    if ( operation == "upload" || operation == "cancel-upload" )
        reply = MMM::Network::uploadGalleryAsset(
            session, path, argv[4], observe, stop);
    else if ( operation == "download" || operation == "cancel-download" )
        reply = MMM::Network::downloadGalleryAsset(
            session, argv[4], path, observe, stop);
    // 除两种已知传输方向外拒绝其他参数，防止脚本误执行空操作。
    else
        return 2;
    // 结果 JSON 由夹具验证。这里不输出任何凭据或文件数据。
    // 夹具同时校验进程退出码和磁盘字节，连接成功不代表传输成功。
    // 将单个 JSON 值写给夹具，stdout 上不混入服务日志或文件数据。
    const auto serialized = reply.dump();
    // 短写意味着管道失效，退出码必须与普通业务错误区分。
    if ( std::fwrite(serialized.data(), 1, serialized.size(), stdout) !=
         serialized.size() )
        return 2;
    return reply.contains("error") ? 1 : 0;
}
