#pragma once

#include "ui/ITextureLoader.h"

#include <memory>
#include <string_view>

namespace MMM::UI
{
/// @brief 工作区内可独立关闭的公开创作者标签。
/// @details 与账户设置分开持有请求和头像，不读取本机创作者的私有资料。
class PublicCreatorView final : public ITextureLoader
{
public:
    /// @brief 构造尚未选择公开身份的中心停靠窗口。
    PublicCreatorView();
    /// @brief 释放公开头像，已派发的后台工作不持有视图。
    ~PublicCreatorView() override;

    /// @brief 关闭标签后保留最后一张已确认的公开头像，显示状态仍由 m_isOpen
    /// 控制。
    bool isOpen() const override { return true; }
    /// @brief 打开指定的创作者。再次点击同一身份时聚焦并复用正在读取的内容。
    /// @param creatorId 由服务端签发的公开标识。
    /// @param displayName 来源页面的署名，仅在等待规范资料时使用。
    /// @warning 点击后的低频路径，在文件线程执行网络操作。
    void open(UIManager& manager, std::string_view creatorId,
              std::string_view displayName);
    /// @brief 消费已完成的资料并绘制标签。
    /// @warning 每帧调用，不等待套接字或文件线程。
    void update(UIManager* manager) override;
    /// @brief 检查是否有待上传的头像。
    /// @warning 渲染准备每帧仅查询脏位。
    bool needReload() override;
    /// @brief 将公开头像交给既有安全纹理阶段。
    /// @warning 条件性的低频 GPU 资源上传。
    void reloadTextures(vk::PhysicalDevice& physicalDevice,
                        vk::Device& logicalDevice, vk::CommandPool& commands,
                        vk::Queue& queue) override;
    /// @brief 无 RTTI 构建用于获取确切类型。
    void* getActualInstance() override { return this; }

    /// @brief 稳定注册名与停靠 ID，显示名称随服务器资料变化。
    static constexpr const char* VIEW_NAME = "PublicCreator";

private:
    class Impl;
    /// @brief 仅实现侧持有线程结果和设备资源。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
