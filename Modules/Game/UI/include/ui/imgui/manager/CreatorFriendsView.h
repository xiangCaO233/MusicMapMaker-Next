#pragma once

#include "ui/IUIView.h"

#include <memory>
#include <string_view>

namespace MMM::UI
{
/// @brief 管理好友和待处理申请，资料标签也可通过它发起好友申请。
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
    /// @brief 打开好友标签。由资料页打开时附带一个待确认的公开身份。
    void open(std::string_view creatorId, std::string_view username);
    /// @brief 推进非阻塞好友同步，在可见标签绘制好友和申请。
    /// @warning 每帧调用，只在周期到期或点击后派发网络请求。
    void update(UIManager* manager) override;

private:
    class Impl;
    /// @brief 界面与后台请求状态保留在此实现，避免扩散网络依赖。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
