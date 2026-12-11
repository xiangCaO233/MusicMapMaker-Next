#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace MMM::Network
{
/// @brief 一次展览操作固定使用的账号服务入口和凭据。
/// @details 从 UI 线程复制到后台任务。换账号不会让旧任务改用新令牌；
/// 无令牌的快照仍可浏览公开展览和下载已发布资源。
struct GallerySession {
    /// @brief 协作服务配置的主机名，传输层另行设置路径。
    std::string m_host;
    /// @brief 协作监听端口，展览使用独立 WebSocket 路由。
    std::uint16_t m_port = 0;
    /// @brief 公网连接使用平台默认 TLS 证书验证。
    bool m_tls = true;
    /// @brief 用户设备的会话令牌，空值表示公开浏览。
    std::string m_token;
};

/// @brief 请求展览列表、详情或写入一条帖子、批注或回复。
/// @warning 由后台任务调用，生产路径使用同一主机的 /mmm-gallery。
[[nodiscard]] nlohmann::json requestGallery(const GallerySession& session,
                                            nlohmann::json        request);

/// @brief 分块上传本地文件，以完整服务端确认返回 {asset:{id,name,kind,size}}。
/// @param kind chart、audio、cover 或 resource，对应服务端配置的存储后端。
/// @warning 文件和连接由后台任务独占，失败时由服务器回收未发布数据。
[[nodiscard]] nlohmann::json uploadGalleryAsset(
    const GallerySession& session, const std::filesystem::path& path,
    std::string_view kind);

/// @brief 将已发布的资源下载至用户选择的目的地。
/// @return 成功返回 {downloaded:true}；失败不替换已有文件。
/// @warning 后台 I/O；只消耗固定大小的分块和同卷暂存文件。
[[nodiscard]] nlohmann::json downloadGalleryAsset(
    const GallerySession& session, std::string_view assetId,
    const std::filesystem::path& destination);
}  // namespace MMM::Network
