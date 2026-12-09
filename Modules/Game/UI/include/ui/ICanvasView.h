#pragma once

#include <imgui.h>

namespace MMM::UI
{

/// @brief UI 层访问画布窗口所需的最小能力接口。
/// @warning UI 热路径接口：实现只允许读写画布本地状态，不得执行文件系统访问、
/// 阻塞等待或共享所有权复制。
class ICanvasView
{
public:
    virtual ~ICanvasView() = default;

    /// @brief 获取画布所在 Dock 节点。
    [[nodiscard]] virtual ImGuiID getDockId() const = 0;

    /// @brief 在布局工具附着窗口绘制当前画布的模式及相机控件。
    /// @return 正在编辑相机时返回 true，以隐藏互斥的元素布局控件。
    /// @warning 每帧调用，仅访问 UI 本地状态；默认无此能力。
    virtual bool drawCameraLayoutControls() { return false; }
    /// @brief 在布局工具绘制当前画布的拾取包围框编辑页。
    /// @return 正在调整拾取框时为真，默认无此编辑能力。
    /// @warning 每帧只读写画布本地状态，模式切换时才结束旧编辑手势。
    virtual bool drawPickingBoundsLayoutControls() { return false; }

    /// @brief 获取当前画布已发布布局快照对应的键数，未载谱时为零。
    /// @return 当前实际显示谱面的玩家轨道数，不包含草稿或 BGM 轨道。
    /// @warning UI 每帧调用，只借用本地已准备快照，不取得会话锁。
    /// @note 用于标明布局编辑范围，不直接访问可变 SessionContext。
    [[nodiscard]] virtual int layoutKeyCount() const { return 0; }

    /// @brief 请求从该画布进入移动游玩，只有已载谱的主画布支持。
    virtual bool beginMobilePlay() { return false; }
    /// @brief 更新并绘制游玩画布；已经回到编辑器时返回 false。
    /// @warning 仅移动游玩帧调用。
    virtual bool drawMobilePlay() { return false; }

    /// @brief 请求下一次 UI 更新时聚焦画布。
    virtual void requestFocus() {}

    /// @brief 请求关闭可关闭的主画布。
    virtual void requestClose() {}

    /// @brief 消费用户取消关闭的状态。
    [[nodiscard]] virtual bool consumeCloseCancelled() { return false; }

    /// @brief 请求把主画布停靠到编辑区中心。
    virtual void requestDockToCenter() {}

    /// @brief 查询停靠标签的内容是否可见，供共享会话归并更新预算。
    /// @warning 每帧只读取 UI 本地可见性，不访问逻辑会话。
    [[nodiscard]] virtual bool isCanvasContentVisible() const { return false; }

    /// @brief 查询时间线上一帧是否持有交互焦点。
    [[nodiscard]] virtual bool wasFocusedLastFrame() const { return false; }

    /// @brief 查询时间线是否正在框选 Timing。
    [[nodiscard]] virtual bool isTimingMarqueeSelecting() const
    {
        return false;
    }

    /// @brief 查询时间线是否正在拖动 Timing。
    [[nodiscard]] virtual bool isTimingDragging() const { return false; }

    /// @brief 查询 Timing 表格是否打开。
    [[nodiscard]] virtual bool isTimingPointsTableOpen() const { return false; }

    /// @brief 设置 Timing 表格打开状态。
    virtual void setTimingPointsTableOpen(bool) {}

    /// @brief 请求在画布更新时打开时间点模板工具。
    /// @note 仅发布本地请求；库读取与选区捕获由工具响应用户事件。
    virtual void requestTimingTemplateEditor() {}

    /// @brief 激活 Timing 表格菜单项，并按当前可见与聚焦状态切换窗口。
    virtual void activateTimingPointsTable() {}
};

}  // namespace MMM::UI
