#pragma once

#include "ui/ITextureLoader.h"
#include "ui/imgui/markdown/MarkdownRenderer.h"

#include <cstddef>
#include <imgui.h>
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
    /// @brief 查询草稿的当前帧，首次可见时才入队。raw 为假表示已有批注的
    /// Base64。
    /// @warning 帧内只做摘要查找，同一张草稿图只在首次登记时复制。
    MarkdownImage preview(std::string_view key, std::string_view payload,
                          bool raw);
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
    /// @brief 注册内容寻址的图片，正文与草稿共用队列及显存预算。
    void prepare(std::string_view key, std::string_view payload, bool raw);
    /// @brief 仅查询已登记的图集，不用拼接 Markdown 地址。
    MarkdownImage frame(std::string_view key) const;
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
    /// @brief 在同一个输入区上方预览附件，下方保留原正文控件与键盘语义。
    /// @param size 正文区域大小，负宽度沿用 ImGui 的右边距约定。
    /// @param editable 目标冲突或权限变化时不能接收新内容。
    /// @param keyboardSubmit 移动端关闭键盘确认，回车只换行。
    /// @return 本帧的提交意图，调用方仍须检查 pending 和目标权限。
    /// @warning 每帧仅轮询后台结果；系统读取仅在正文请求粘贴时发生。
    bool input(UIManager* manager, const char* label, char* text,
               std::size_t capacity, ImVec2 size, bool editable,
               bool submitWithShiftEnter, bool keyboardSubmit);
    /// @brief 已加载的附件使仅含图片的批注也能提交。
    bool hasImage() const;
    /// @brief 粘贴预处理未完成时不能提交部分草稿。
    bool pending() const;
    /// @brief 组合用户文本和经过验证的编码包。
    std::string build(std::string_view text) const;

private:
    struct Pending;                      ///< 后台预检的独立任务状态。
    std::shared_ptr<Pending> m_pending;  ///< 重开时使旧草稿结果失效。
    std::string m_packet;           ///< 已确认的摘要与 Base64，最多一个文件。
    bool        m_failed{ false };  ///< 最近一次粘贴未通过读取或预检。
};
}  // namespace MMM::UI
