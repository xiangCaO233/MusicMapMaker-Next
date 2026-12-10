#pragma once

namespace MMM::Config
{
/// @brief 本机工作区中头像的单一展示位置，与账号资料和项目布局分离。
/// @note 数值写入本机配置，后续添加位置时保留既有数值的含义。
/// @details 隐藏只影响工作区，账号设置仍可查看和上传头像。
/// 侧栏位置固定在主视口，工具栏位置沿各自排布的长轴两端。
/// 客户端同时只使用其中一个值，不为多处头像分配独立资源。
enum class CreatorAvatarPlacement {
    Hidden        = 0,  ///< 默认不在工作区额外显示头像。
    SidebarTop    = 1,  ///< 左侧管理器栏顶部。
    SidebarBottom = 2,  ///< 左侧管理器栏底部。
    ToolbarTop    = 3,  ///< 工具栏的起始端，默认在右上。
    ToolbarBottom = 4   ///< 工具栏的末尾端，默认在右下。
};
}  // namespace MMM::Config
