#pragma once

#include "graphic/imguivk/VulkanHandleFwd.h"

#include <cstdint>
#include <memory>

namespace MMM::UI
{
class UIManager;
/// @brief 登录、写谱统计授权和周报视图。通过独立后台任务与服务器连接。
class EditorActivityPanel
{
public:
    /// @brief 仅在用户第一次打开统计窗口或账号设置时初始化。
    EditorActivityPanel();
    /// @brief 释放客户端会话与短期缓冲；在应用退出时回收网络任务。
    ~EditorActivityPanel();
    /// @brief 请求显示统计窗口，保持当前谱面标签。
    void open();
    /// @brief 判断当前进程已登录并允许记录活动。
    /// @warning 画布每帧调用，只读取 UI 线程独占的内存。
    [[nodiscard]] bool isTracking() const;
    /// @brief 为取得原生焦点的真实谱面画布上报一次观察。
    /// @warning 每帧至多一个画布调用；无输入或修订边沿时不读时钟、不访问后台。
    void observeChart(std::uintptr_t identity, std::uint64_t revision,
                      bool input);
    /// @brief 非阻塞接收后台结果并绘制账户和写谱报告。
    /// @warning UI 每帧调用；后台任务必须只捕获值且不引用 UI 或会话。
    void update(UIManager& manager);
    /// @brief 在设置内容区域绘制当前会话或未登录表单。
    /// @warning 每帧只绘制内存状态，选择器和网络只由用户动作派发。
    void drawAccountSettings();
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
