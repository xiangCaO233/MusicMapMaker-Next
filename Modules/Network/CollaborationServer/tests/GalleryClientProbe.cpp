#include "network/GalleryClient.h"

#include <nlohmann/json.hpp>

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

/// @brief 用真实客户端传输展览资源，供隔离服务集成测试调用。
/// @details 测试令牌从 stdin 读入，输出只保留待发表的资源编号或错误。
/// 路径以完整命令行参数传入，不调用 shell，不接触生产配置。
/// @param argv 入口名、服务端口、操作、文件路径与资源类别或对象键。
/// @details 图片用例在同一配置下反复创建探针进程，强制经过持久层。
/// 楼层模式从标准输入读取帖子与楼层编号，公开资料模式读取创作者标识。
/// 这两种读取使用访客会话，标准输入中的定位数据不属于身份凭据。
/// @note 仅查封面时不需要可用的服务器，零长度是合法的缓存未命中结果。
/// 旧的输出文件可能仍在，夹具以返回长度判定未命中，不检查文件是否存在。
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
    // 只有上传操作需要账户令牌，不能将图片定位参数当成鉴权字段。
    const auto                         operation = std::string_view(argv[2]);
    const MMM::Network::GallerySession session{ "127.0.0.1",
                                                port,
                                                false,
                                                operation.ends_with("upload")
                                                    ? token
                                                    : std::string{} };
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
    else if ( operation == "stale-cover" ) {
        // 目录摘要和稍后取得的清单不一致时，禁止在旧版本下交付新图片。
        // 错误必须来自清单校验，网络连接失败不能算通过。
        const auto result = MMM::Network::downloadGalleryAsset(
            session, argv[4], path, {}, {}, token);
        if ( result.value("error", "") != "invalid_response" ) return 2;
        reply = { { "rejected", true } };
    } else if ( operation == "entry-avatar" || operation == "creator-avatar" ||
                operation == "cached-cover" ) {
        // 复用临时目录和二进制比对，避免把测试头像编码或账号信息写到日志。
        // 楼层定位只在本地探针中解析，不能当作令牌发给账户服务。
        std::vector<unsigned char> bytes;
        if ( operation == "entry-avatar" ) {
            // 允许零楼层表示帖主，使用和评论相同的读取入口。
            // 明确禁用抛出式解析，夹具错误必须和生产缓存未命中分开报告。
            const auto ids = nlohmann::json::parse(token, nullptr, false);
            if ( !ids.is_array() || ids.size() != 2 ||
                 !ids[0].is_number_integer() || !ids[1].is_number_integer() )
                return 2;
            bytes =
                MMM::Network::readGalleryEntryAvatar(session,
                                                     ids[0].get<std::int64_t>(),
                                                     ids[1].get<std::int64_t>(),
                                                     argv[4]);
        } else if ( operation == "creator-avatar" ) {
            // 空摘要覆盖好友列表只知道公开身份的首次查询，已知摘要则可以断网复用。
            std::string version;
            bytes = MMM::Network::readPublicCreatorAvatar(
                session, token, argv[4], &version);
            reply["digest"] = version;
        } else {
            // 文件由正常资产下载填充。此分支不允许通过重新下载掩盖损坏。
            bytes = MMM::Network::readCachedGalleryCover(argv[4]);
        }
        // 空结果用于验证损坏和不可见版本不会交付旧图。仅成功时写入文件。
        reply["size"] = bytes.size();
        if ( !bytes.empty() ) {
            // 验证二进制交付内容，不能只凭文件长度判断两次读取完全一致。
            // 检查关闭结果以免缓冲区尚未落盘就把空文件交给 Python。
            std::ofstream output(path, std::ios::binary);
            output.write(reinterpret_cast<const char*>(bytes.data()),
                         static_cast<std::streamsize>(bytes.size()));
            output.close();
            if ( !output ) return 2;
        }
    }
    // 拒绝其他参数，防止脚本误执行空操作。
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
