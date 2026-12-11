#pragma once

#include "mmm/annotation/BeatmapAnnotation.h"
#include <cstdint>
#include <entt/entity/entity.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::Common::Render
{

/// @brief 主画布单个时间戳标记内的一条批注展示数据。
struct AnnotationRenderItem {
    /// @brief 批注稳定标识。
    std::string id;
    /// @brief 批注目标类型。
    ::MMM::BeatmapAnnotationTargetKind targetKind{
        ::MMM::BeatmapAnnotationTargetKind::TIMESTAMP
    };
    /// @brief 目标物件轨道；独立时间戳或目标丢失时为 -1。
    std::int32_t track{ -1 };
    /// @brief 目标物件在当前逻辑会话中的实体。
    entt::entity targetEntity{ entt::null };
    /// @brief Polyline 子物件索引；负值表示整个物件。
    std::int32_t targetSubIndex{ -1 };
    /// @brief 目标物件是否已经不存在。
    bool targetMissing{ false };
    /// @brief 批注作者。
    std::string author;
    /// @brief Markdown 正文。
    std::string content;
    /// @brief 含图片附件时保留可编辑的完整序列化正文。
    /// @warning 保存刷新时建立不可变副本。可见标记每帧复制时只共享这份压缩
    /// 数据，不能借用随会话关闭或批注提交失效的字符串，也不能逐相机复制大图。
    std::shared_ptr<const std::string> attachmentDocument;
    /// @brief 只借用当前标记或其拥有的附件正文，各调用在当前帧内使用。
    [[nodiscard]] std::string_view document() const
    {
        return attachmentDocument ? std::string_view(*attachmentDocument)
                                  : content;
    }
    /// @brief 远端展览条目编号；本地谱面批注为零。
    std::int64_t m_galleryEntryId{};
    /// @brief 当前用户可从画布请求编辑这条远端展览批注。
    bool m_galleryOwned{};
};

/// @brief 同一时间戳上合并显示的一组批注。
struct AnnotationRenderMarker {
    /// @brief 当前目标解析出的展示时间，单位秒。
    double timestamp{ 0.0 };
    /// @brief 使用主画布滚动缓存投影后的局部 Y 坐标。
    float canvasY{ 0.0F };
    /// @brief 该时间戳上的全部批注。
    std::vector<AnnotationRenderItem> items;
};

}  // namespace MMM::Common::Render
