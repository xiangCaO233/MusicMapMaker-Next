#pragma once

#include "ui/IUIView.h"

#include <memory>
#include <string_view>

namespace MMM::UI
{
/// @brief 管理关注列表及邀请。保留原始视图编号，沿用用户保存的停靠位置。
class CreatorFriendsView final : public IUIView
{
public:
    /// @brief 工作区注册和中心停靠使用的固定身份。
    static constexpr const char* VIEW_NAME = "CreatorFriends";

    /// @brief 创建尚未登录的空视图。
    CreatorFriendsView();
    /// @brief 释放 UI 快照；后台任务只持有自身的凭据与请求。
    ~CreatorFriendsView() override;
    /// @brief 保持已注册，使关闭窗口后仍可定期刷新本设备的在线状态。
    bool isOpen() const override { return true; }
    /// @brief 在中心停靠区打开关注列表，并提前刷新一次在线状态。
    void open();
    /// @brief 资料页直接操作当前登录者与指定创作者之间的关注关系。
    /// @param manager 当前工作区的凭据与任务队列入口。
    /// @param creatorId 公开资料的稳定编号，不能用可更改的用户名替代。
    /// @warning 资料可见时每帧读取本地快照，只有点击按钮才派发请求。
    void drawFollowAction(UIManager& manager, std::string_view creatorId);
    /// @brief 推进非阻塞的关注和邀请同步，在可见标签绘制关注列表。
    /// @warning 每帧调用，只在周期到期或点击后派发网络请求。
    void update(UIManager* manager) override;

private:
    class Impl;
    /// @brief 界面与后台请求状态保留在此实现，避免扩散网络依赖。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
