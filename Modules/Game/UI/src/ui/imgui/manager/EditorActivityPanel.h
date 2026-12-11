#pragma once

#include "graphic/imguivk/VulkanHandleFwd.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace MMM::Network
{
struct GallerySession;
}

namespace MMM::UI
{
struct ImagePixels;

/// @brief 创作者会话、创作时间采集及设置内嵌的统计视图。
class EditorActivityPanel
{
public:
    /// @brief 启动时恢复已保存的创作者会话和本机采集偏好。
    EditorActivityPanel();
    /// @brief 释放客户端会话与短期缓冲；在应用退出时回收网络任务。
    ~EditorActivityPanel();
    /// @brief 当前是否已有创作者会话。
    /// @warning UI 每帧调用，只读当前会话，无磁盘或网络访问。
    [[nodiscard]] bool isSignedIn() const;
    /// @brief 冻结已登录会话及其签发入口，供后台展览请求使用。
    /// @return 未登录时为空，调用方可使用公开浏览配置。
    [[nodiscard]] std::optional<Network::GallerySession> gallerySession() const;
    /// @brief 返回本地今天的确认时长，未登录、未加载或已跨日时为空。
    /// @warning 状态栏每帧调用，只读已解析的秒数。
    [[nodiscard]] std::optional<int> todaySeconds() const;
    /// @brief 判断当前进程已登录并允许记录活动。
    /// @warning 画布每帧调用，只读取 UI 线程独占的内存。
    [[nodiscard]] bool isTracking() const;
    /// @brief 结算收到有效写谱操作的帧。
    /// @warning UI 操作帧调用，读取时钟并更新轻量区间队列。
    void recordOperation();
    /// @brief 非阻塞接收后台结果并推进账号与统计同步。
    /// @warning UI 每帧调用；后台任务必须只捕获值且不引用 UI 或会话。
    void update();
    /// @brief 在设置内容区域绘制未登录表单或账号资料与完整统计。
    /// @warning 每帧只绘制内存状态，手动刷新和选择器只由用户触发。
    void drawAccountSettings();
    /// @brief 在工作区绘制头像按钮，并为激活后的创作者资料导航做准备。
    /// @return 本帧用户请求打开资料时为真。
    /// @warning 每帧只绘制现有头像，导航标记仅在激活时更新。
    [[nodiscard]] bool drawAvatar(float side);
    /// @brief 供导出冻结与谱面作者同名的已确认头像。
    /// @warning 仅在打开导出时调用，不请求远端资料。
    [[nodiscard]] std::shared_ptr<const ImagePixels> avatarFor(
        std::string_view author) const;
    /// @brief 查询待上传或待清除的预览。
    /// @warning 资源准备每帧仅检查脏位，不读取文件。
    [[nodiscard]] bool needsAvatarUpload() const;
    /// @brief 提交头像预览到 Vulkan。
    /// @warning 仅在头像变化时调用，可能等待旧纹理结束使用。
    void uploadAvatar(vk::PhysicalDevice&, vk::Device&, vk::CommandPool&,
                      vk::Queue&);

private:
    class Impl;
    /// @brief 隔离协议、计时和绘图依赖，避免传播到画布或菜单头文件。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
