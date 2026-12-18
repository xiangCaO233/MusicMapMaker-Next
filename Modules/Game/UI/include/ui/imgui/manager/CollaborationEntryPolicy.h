#pragma once

#include <cstdint>

namespace MMM::UI
{
/// @brief 判断房间能否绑定当前本机谱面及其项目资源。
/// @param isHost 访客必须等待远端快照，不能直接绑定本机画布。
/// @param galleryPostId 当前项目的展览编号，零表示非展览项目。
/// @return 只有房主可以共享非展览项目，展览内的临时对比谱面同样排除。
/// @warning 每帧仅检查项目身份，不依赖当前焦点或谱面是否可编辑。
[[nodiscard]] constexpr bool mayBindExistingSessionForCollaboration(
    bool isHost, std::int64_t galleryPostId)
{
    return isHost && galleryPostId == 0;
}

/// @brief 判断协作入口是否满足项目打开要求。
/// @param isHost 是否准备开启房间。
/// @param hasProject 当前是否已经打开项目。
/// @param galleryPostId 本轮检查时重新读取的展览编号，不沿用开房点击时的值。
/// @return 访客可以浏览并申请加入，房主必须有可共享的本机项目。
[[nodiscard]] constexpr bool isCollaborationProjectRequirementSatisfied(
    bool isHost, bool hasProject, std::int64_t galleryPostId)
{
    // 访客走关闭本机项目的独立流程，不能把展览误报为没有打开项目。
    if ( !isHost ) return true;
    return hasProject &&
           mayBindExistingSessionForCollaboration(isHost, galleryPostId);
}

/// @brief 判断访客入房前是否必须先关闭本机项目和谱面画布。
/// @param hasProject 当前是否打开本机项目。
/// @param hasBeatmapCanvas 当前是否存在非欢迎页谱面画布。
/// @return 任一本机编辑状态存在时返回 true。
[[nodiscard]] constexpr bool needsLocalStateCloseBeforeGuestJoin(
    bool hasProject, bool hasBeatmapCanvas)
{
    return hasProject || hasBeatmapCanvas;
}

/// @brief 判断协作谱面会话是否应进入离线只读状态。
/// @param isGuest 当前会话是否绑定为访客会话。
/// @param isConnected 当前协作房间是否已经连接。
/// @return 访客尚未连接时返回 true；房主始终保留本机编辑权限。
[[nodiscard]] constexpr bool shouldCollaborationSessionBeReadOnly(
    bool isGuest, bool isConnected)
{
    return isGuest && !isConnected;
}
}  // namespace MMM::UI
