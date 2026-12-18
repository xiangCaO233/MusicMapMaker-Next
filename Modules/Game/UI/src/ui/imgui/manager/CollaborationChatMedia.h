#pragma once

#include "ui/imgui/manager/CollaborationView.h"

#include "graphic/imguivk/VKTexture.h"
#include "network/collaboration/CollaborationTypes.h"
#include "ui/imgui/ClipboardImage.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"

#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <optional>

namespace MMM::UI
{
/// @brief 当前房间独享的聊天媒体状态。
/// @details 工作线程只持有剪贴板内容或消息字节；离开房间后丢弃任务结果。
/// 纹理仅在资源准备阶段创建和销毁，绘制时沿用图集的动画 UV。
struct CollaborationView::ChatImages {
    /// @brief 有效纹理或已知失败占位。
    struct ImageTexture {
        /// @brief 本轮渲染资源准备阶段上传的图集。
        std::unique_ptr<Graphic::VKTexture> m_texture;
        /// @brief 像素上传后仅保留动画布局和计时信息。
        MarkdownImagePixels m_metadata;
        /// @brief 显存预算使用的 RGBA 字节数。
        std::size_t m_bytes = 0;
        /// @brief 最近一个可见帧，显存不足时从最旧缓存开始回收。
        int m_lastDrawn = 0;
        /// @brief 开始显示此动画的单调时间。
        double m_startedAt = 0.0;

        /// @brief 在可见占位区域绘制等比缩放的当前动画帧。
        /// @pre 纹理已上传，当前光标位于图片区域起点。
        /// @warning UI 热路径；只读取图集布局并推进最近可见帧计数。
        /// @return 缩放后的实际图像尺寸，可用于定位移除按钮。
        ImVec2 draw(const ImVec2& box);
    };
    /// @brief 一次受限解码同时交付网络负载和本地预览图集。
    struct DraftImage {
        /// @brief 原始编码，用于发送完整的静态图或动画。
        Network::Collaboration::ByteBuffer m_bytes;
        /// @brief 解码后的像素和帧布局，仅在上传完成前保留像素。
        MarkdownImagePixels m_pixels;
    };
    /// @brief 房间代次随聊天历史重置而改变，隔离重复的消息序号。
    std::uint64_t m_roomGeneration = 0;
    /// @brief 文件池中唯一在途的剪贴板读取和预检任务。
    std::future<DraftImage> m_draftJob;
    /// @brief 任务运行时只保留最新一次粘贴，避免连续展开多份图片。
    std::optional<ClipboardImage> m_queuedPaste;
    /// @brief 最新粘贴尚未就绪；被取消的在途任务不计入加载状态。
    bool m_draftLoading = false;
    /// @brief 编码通过后才启用发送；提交失败时保留原附件。
    Network::Collaboration::ByteBuffer m_draftImage;
    /// @brief 草稿预览图集等待统一资源阶段上传。
    std::optional<MarkdownImagePixels> m_pendingDraftPixels;
    /// @brief 草稿纹理独立于消息缓存，以免被历史序号淘汰。
    ImageTexture m_draftTexture;
    /// @brief 剪贴板读取失败、超过协议上限或无法解码时显示。
    bool m_draftFailed = false;
    /// @brief 解码队列只容纳一个可见聊天附件，避免集中展开多张 GIF。
    std::future<MarkdownImagePixels> m_decodeJob;
    /// @brief 解码和纹理准备之间共用的消息序号。
    std::uint64_t m_decodeSequence = 0;
    /// @brief 后台任务结果已到，下一次资源准备处理空或有效像素。
    std::optional<MarkdownImagePixels> m_pendingPixels;
    /// @brief 本房间已准备的纹理按消息序号索引。
    std::map<std::uint64_t, ImageTexture> m_textures;
    /// @brief 最旧可用记录的序号，纹理准备时淘汰已经移除的记录。
    std::uint64_t m_firstSequence = 0;
    /// @brief 只在资源准备阶段清除前一间房间的纹理。
    bool m_resetTextures = false;

    /// @brief 查询草稿图集是否需要上传或从 GPU 回收。
    /// @warning UI 热路径；只查询缓冲区状态。
    [[nodiscard]] bool needsDraftTextureReload() const;
    /// @brief 在草稿与聊天历史共用的显存预算内准备新图集。
    /// @warning 仅资源准备阶段调用；可能释放历史纹理或同步上传图集。
    ImageTexture uploadTexture(MarkdownImagePixels pixels, vk::PhysicalDevice&,
                               vk::Device&, vk::CommandPool&, vk::Queue&);
};
}  // namespace MMM::UI
