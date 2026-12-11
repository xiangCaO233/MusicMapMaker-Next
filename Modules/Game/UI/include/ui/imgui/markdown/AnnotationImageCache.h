#pragma once

#include "ui/ITextureLoader.h"
#include "ui/imgui/markdown/MarkdownRenderer.h"

#include <memory>
#include <string>
#include <string_view>

namespace MMM::UI
{
/// @brief 本地批注与联机谱面内嵌附件的有界纹理缓存。
/// @details 图片只来自谱面字符串，不下载外链、不打开 Markdown 内的路径。
/// 解码失败只影响该附件的视觉占位，原批注正文和谱面继续可读。
class AnnotationImageCache final : public ITextureLoader, public IMarkdownImages
{
public:
    /// @brief 建立空缓存，由 UIManager 接管视图和 GPU 生命周期。
    AnnotationImageCache();
    /// @brief GPU 完成后释放所有纹理；后台任务不借用缓存对象。
    ~AnnotationImageCache() override;
    /// @brief 将可见批注中尚未准备的附件排队。
    /// @warning 每帧只检查有界标题，首次看到附件时复制有限长度的编码包。
    void prepareDocument(std::string_view serialized);
    /// @brief 返回已上传的纹理及静态或动态帧的 UV。
    MarkdownImage findImage(std::string_view destination) const override;
    /// @brief 此视图只提供纹理，不持有专用窗口。
    void update(UIManager*) override {}
    /// @brief 返回完整对象地址，避免能力接口的基类偏移。
    void* getActualInstance() override { return this; }
    /// @brief 非阻塞查询后台解码与纹理驱逐是否可推进。
    bool needReload() override;
    /// @brief 上传已解码图集并安全回收旧条目。
    void reloadTextures(vk::PhysicalDevice&, vk::Device&, vk::CommandPool&,
                        vk::Queue&) override;

private:
    struct Impl;                   ///< 去重队列、任务与纹理状态。
    std::unique_ptr<Impl> m_impl;  ///< 不传播后台任务和纹理的完整定义。
};

/// @brief 当前编辑器可见批注的图片加载选项。
/// @param manager 当前 UI 生命周期宿主，可为空。
/// @param document 谱面本地字段或服务端投影出来的 Markdown。
/// @param options 调用方的布局和链接偏好。
/// @return 图片解析仅使用内嵌或展览缓存的布局选项。
MarkdownRenderOptions annotationMarkdownOptions(
    UIManager* manager, std::string_view document,
    MarkdownRenderOptions options = {});

/// @brief 批注图片编辑草稿，图片负载始终独立于文本输入框。
class AnnotationImageDraft
{
public:
    /// @brief 恢复已有附件并返回适合输入框的普通文本。
    /// @return 所返回视图借用调用方原字符串。
    std::string_view open(std::string_view stored = {});
    /// @brief 绘制选择、移除和等待状态。
    /// @warning 每帧仅检查后台任务状态；文件读取与像素预检在线程池执行。
    void render();
    /// @brief 已加载的附件使仅含图片的批注也能提交。
    bool hasImage() const;
    /// @brief 文件选择或预处理未完成时不能提交部分草稿。
    bool pending() const;
    /// @brief 组合用户文本和经过验证的编码包。
    std::string build(std::string_view text) const;

private:
    struct Pending;                      ///< 弱持有原生选择器状态。
    std::shared_ptr<Pending> m_pending;  ///< 重开时使旧选择结果失效。
    std::string m_packet;           ///< 已确认的摘要与 Base64，最多一个文件。
    bool        m_failed{ false };  ///< 最近一次选择未通过读取或预检。
};
}  // namespace MMM::UI
