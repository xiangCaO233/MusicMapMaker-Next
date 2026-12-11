#pragma once

#include "ui/ITextureLoader.h"
#include "ui/imgui/markdown/MarkdownRenderer.h"

#include <cstdint>
#include <memory>

namespace MMM::UI
{
/// @brief 可停靠的展览窗口，展示谱面帖子、公开批注和讨论。
/// @details 视图注册为纹理加载器，以便只在渲染资源阶段上传已解码的封面。
/// 后台结果不持有窗口地址，因此关闭窗口不需要等待下载或发布。
class GalleryView final : public ITextureLoader, public IMarkdownImages
{
public:
    /// @brief 构造尚未加载目录的窗口。
    GalleryView();
    /// @brief 释放窗口独占纹理并放弃仍在后台执行的结果。
    ~GalleryView() override;
    /// @brief 请求中心停靠并激活已有展览标签。
    void open();
    /// @brief 绘制当前页面并处理完成的后台结果。
    /// @warning UI 每帧调用，无文件读写或阻塞等待。
    void update(UIManager* sourceManager) override;
    /// @brief 在侧栏绘制当前展览的评论和回复输入区。
    /// @warning 每帧只消费已发布的 UI 状态。
    void drawDiscussion();
    /// @brief 在批注表中绘制当前展览一条批注的公开署名。
    /// @return 数据仍属当前展览并绘制了控件时为真。
    /// @warning 每个可见单元格只做有序查找，头像加载由后台完成。
    bool drawAnnotationCreator(std::int64_t post, std::int64_t entry,
                               float side);
    /// @brief 只为活动展览已发布的批注查找缩略图；首次可见时调度后台加载。
    /// @warning 绘制帧路径，未命中的合法附件最多触发一次异步读取。
    MarkdownImage findImage(std::string_view destination) const override;
    /// @brief 接受画布或批注表请求，打开独立的展览批注编辑器。
    /// @param entryId 零表示从位置新建，其他值对应既有的服务端批注编号。
    void beginAnnotation(std::int64_t postId, std::int64_t timeMs,
                         std::int64_t entryId);
    /// @brief 是否已准备好至少一份待上传的可见封面。
    /// @warning 渲染准备每帧只检查轻量状态。
    bool needReload() override;
    /// @brief 将后台解码的 RGBA 缩略图上传到 GPU。
    /// @warning 仅在渲染资源阶段上传，普通界面帧不创建纹理。
    void reloadTextures(vk::PhysicalDevice& physicalDevice,
                        vk::Device& logicalDevice, vk::CommandPool& commands,
                        vk::Queue& queue) override;
    /// @brief 返回具备纹理加载能力的实际派生对象地址。
    void* getActualInstance() override { return this; }

private:
    class Impl;
    /// @brief 将窗口状态、网络响应和图像实现留在私有编译单元。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
