#pragma once

#include "graphic/imguivk/VulkanHandleFwd.h"

#include <cstdint>
#include <memory>
#include <optional>

namespace MMM::UI
{
/// @brief 登录、创作时间采集和周报视图。通过独立后台任务与服务器连接。
class EditorActivityPanel
{
public:
    /// @brief 启动时恢复已保存的创作者会话和本机采集偏好。
    EditorActivityPanel();
    /// @brief 释放客户端会话与短期缓冲；在应用退出时回收网络任务。
    ~EditorActivityPanel();
    /// @brief 已登录时请求显示统计窗口，保持当前谱面标签。
    void open();
    /// @brief 当前是否已有创作者会话。
    /// @warning UI 每帧调用，只读当前会话，无磁盘或网络访问。
    [[nodiscard]] bool isSignedIn() const;
    /// @brief 返回本地今天的确认时长，未登录、未加载或已跨日时为空。
    /// @warning 状态栏每帧调用，只读已解析的秒数。
    [[nodiscard]] std::optional<int> todaySeconds() const;
    /// @brief 判断当前进程已登录并允许记录活动。
    /// @warning 画布每帧调用，只读取 UI 线程独占的内存。
    [[nodiscard]] bool isTracking() const;
    /// @brief 结算收到有效写谱操作的帧。
    /// @warning UI 操作帧调用，读取时钟并更新轻量区间队列。
    void recordOperation();
    /// @brief 非阻塞接收后台结果并绘制账户和写谱报告。
    /// @warning UI 每帧调用；后台任务必须只捕获值且不引用 UI 或会话。
    void update();
    /// @brief 在设置内容区域绘制当前会话或未登录表单。
    /// @warning 每帧只绘制内存状态，选择器和网络只由用户动作派发。
    void drawAccountSettings();
    /// @brief 在工作区绘制与设置页共用的头像。
    /// @warning 每帧只提交已有预览，不改变头像状态。
    void drawAvatar(float side);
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
