#pragma once

namespace MMM::Logic
{
class BeatmapSession;

/// @brief 展览对既有编辑权限施加的额外限制，不授予协作或临时谱包写权限。
/// 以项目身份判断文件输出，以接收命令的会话判断内存编辑。
enum class GalleryRole { Ordinary, Original, Comparison };

/// @brief 只保存角色，不延长会话或项目生命周期。
struct GalleryAccess {
    /// @brief 只有从目标会话读取时，才可能取得临时对比角色。
    GalleryRole m_role;

    /// @brief 原谱的批注必须通过展览服务提交，不能写入本地谱面。
    [[nodiscard]] constexpr bool isOriginal() const
    {
        return m_role == GalleryRole::Original;
    }

    /// @brief 允许修改本机对比副本，原谱不允许直接修改模型或组件。
    [[nodiscard]] constexpr bool canEditChart() const { return !isOriginal(); }

    /// @brief 文件写出、项目结构变更与对外共享均不能借用临时副本的编辑权。
    [[nodiscard]] constexpr bool canPersist() const
    {
        return m_role == GalleryRole::Ordinary;
    }
};

/// @brief 定向操作不能借用当前活动画布的权限。
/// @warning 命令及绘制热路径只读已发布标志，不等待会话更新。
[[nodiscard]] GalleryAccess galleryAccess(const BeatmapSession& session);

/// @brief 工程级操作始终按原谱处理，即使用户已经切换到对比标签。
/// @warning UI 热路径仅读取独立的展览编号，不访问活动会话或磁盘。
[[nodiscard]] GalleryAccess currentGalleryAccess();

}  // namespace MMM::Logic
