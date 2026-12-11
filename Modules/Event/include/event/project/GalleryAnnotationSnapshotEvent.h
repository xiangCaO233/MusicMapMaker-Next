#pragma once

#include "event/ui/UIEvent.h"

#include <cstdint>
#include <string>
#include <vector>

namespace MMM::Event
{
/// @brief 服务端投影后的单条展览批注，按谱面时间锚定。
struct GalleryCanvasAnnotation {
    /// @brief 展览内的服务端条目编号，编辑时用于重新选择原批注。
    std::int64_t m_entryId{};
    /// @brief 谱面时间轴上的位置，单位为毫秒。
    std::int64_t m_timeMs{};
    /// @brief 服务端返回的公开身份，服从该批注的匿名设置。
    std::string m_author;
    /// @brief 已同步的批注正文。
    std::string m_body;
    /// @brief 服务端是否允许当前登录账号管理此条目。
    bool m_own{};
};

/// @brief 以服务端视图刷新当前展览的画布批注。
/// @note 视图只用于渲染，不写入谱面文件，也不占用本地撤销历史。
struct GalleryAnnotationSnapshotEvent : public UIEvent {
    /// @brief 展览帖子编号，防止异步返回覆盖另一张画布。
    std::int64_t m_postId{};
    /// @brief 最近一次成功获取的条目；空列表清除该画布的展览批注。
    std::vector<GalleryCanvasAnnotation> m_annotations;
};
}  // namespace MMM::Event

EVENT_REGISTER_PARENTS(MMM::Event::GalleryAnnotationSnapshotEvent,
                       MMM::Event::UIEvent);
