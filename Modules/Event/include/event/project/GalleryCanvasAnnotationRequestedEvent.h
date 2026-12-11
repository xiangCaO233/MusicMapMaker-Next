#pragma once

#include "event/ui/UIEvent.h"

#include <cstdint>

namespace MMM::Event
{
/// @brief 请求打开对应展览的批注输入区。
/// @details 携带已选中的时间点或远端条目编号，实际提交由远端会话处理。
/// @note 局部画布注册表 ID 不跨客户端同步。
struct GalleryCanvasAnnotationRequestedEvent : public UIEvent {
    /// @brief 画布对应的展览帖子编号；界面收到后必须复核当前项目。
    std::int64_t m_postId{};
    /// @brief 谱面时间轴上的位置，单位为毫秒。
    std::int64_t m_timeMs{};
    /// @brief 远端条目编号，零表示新增批注。
    std::int64_t m_entryId{};
};
}  // namespace MMM::Event

// 通知仅在界面侧接收，不修改正在浏览的谱面。
EVENT_REGISTER_PARENTS(MMM::Event::GalleryCanvasAnnotationRequestedEvent,
                       MMM::Event::UIEvent);
