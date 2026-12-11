#pragma once

#include "ui/imgui/manager/CollaborationView.h"

#include "graphic/imguivk/VKTexture.h"
#include "network/collaboration/CollaborationTypes.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"

#include <cstddef>
#include <cstdint>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace MMM::UI
{
/// @brief 当前房间独享的聊天媒体状态。
/// @details 文件线程只持有不可变的字节或文件路径；离开房间后丢弃任务结果。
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
    };
    /// @brief 房间代次随聊天历史重置而改变，隔离重复的消息序号。
    std::uint64_t m_roomGeneration = 0;
    /// @brief 原生异步窗尚未交付结果时只允许一次选择。
    bool m_pickerPending = false;
    /// @brief 文件线程校验并读取用户明确选择的本地附件。
    std::future<Network::Collaboration::ByteBuffer> m_draftJob;
    /// @brief 编码通过后才启用发送；提交失败时保留原附件。
    Network::Collaboration::ByteBuffer m_draftImage;
    /// @brief 文件名只随本机草稿显示，发送时只交付原始编码数据。
    std::string m_draftName;
    /// @brief 文件过大、无法解码或用户选择器失败时显示。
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
};
}  // namespace MMM::UI
