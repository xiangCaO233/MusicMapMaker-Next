#pragma once

#include "graphic/imguivk/VulkanHandleFwd.h"

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace MMM::UI
{
struct ImagePixels;

/// @brief 处理账户头像的文件转换和界面预览。
/// @details
/// 文件编码是无状态的后台任务。待上传像素和已提交纹理均由界面线程独占，
/// 不跨线程共享资源句柄，也不需要等待网络请求才可绘制上一张有效截图。
class EditorAccountAvatar
{
public:
    /// @brief 创建空预览；登录后才接收服务端头像。
    EditorAccountAvatar();
    /// @brief 释放预览资源；调用方在销毁 UI 前保证设备已空闲。
    ~EditorAccountAvatar();

    /// @brief 读取选中的图片、中心裁切并编码为协议接受的 Base64 PNG。
    /// @param path 由文件选择器提供的本机路径，调用期间由后台任务持有。
    /// @return 失败时返回空字符串，不使用用户原始文件作为上传内容。
    /// @warning 会访问文件系统和解码大图，仅由后台任务调用。
    [[nodiscard]] static std::string encodeFile(
        const std::filesystem::path& path);

    /// @brief 在头像响应成功时解码小图，后续资源准备阶段再提交 GPU。
    /// @param encoded 服务端提供的头像，空串表示清除。
    /// @return 非法图片返回 false，保留已经确认的预览。
    [[nodiscard]] bool receive(std::string_view encoded);
    /// @brief 冻结已确认的头像像素，离线导出时无需访问纹理或账户服务。
    /// @warning 仅在明确开始导出时复制引用；后台任务可只读使用。
    [[nodiscard]] std::shared_ptr<const ImagePixels> snapshot() const;
    /// @brief 仅在收到新的预览状态时为真。
    /// @warning 渲染准备每帧检查，只读取 UI 所有的脏位。
    [[nodiscard]] bool needsUpload() const;
    /// @brief 消费已解码的像素或清除上次预览。
    /// @pre 在渲染器资源准备阶段调用，当前帧尚未录制使用头像的绘制命令。
    /// @warning 仅在头像改变时调用。替换旧纹理前可能等待 GPU。
    void upload(vk::PhysicalDevice&, vk::Device&, vk::CommandPool&, vk::Queue&);
    /// @brief 绘制方形头像预览或一个无图占位。
    /// @param side 设置页布局计算出的边长，单位是 ImGui 的逻辑像素。
    /// @warning 仅绘制当前纹理，不进行文件读取、解码或创建纹理。
    void draw(float side);
    /// @brief 绘制能跳到创作者资料页的工作区头像按钮。
    /// @return 通过鼠标或导航激活按钮时为真。
    /// @details 复用普通头像的纹理与形状，导航由调用方执行。
    /// @warning 每帧仅使用当前纹理和 ImGui 项目状态。
    [[nodiscard]] bool drawButton(float side);

private:
    /// @brief 在刚提交的布局项矩形内绘制当前头像。
    /// @pre 已用普通占位或按钮确定可裁剪的正方形区域。
    /// @warning 只输出绘制指令，不改变项目布局和坐标。
    void drawImage(float side);
    class Impl;
    /// @brief 隔离 CPU 像素、GPU 纹理与账号事务的实现依赖。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
