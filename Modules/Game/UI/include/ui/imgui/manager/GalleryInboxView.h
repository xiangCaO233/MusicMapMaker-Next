#pragma once

#include "ui/IUIView.h"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <memory>

namespace MMM::UI
{
/// @brief 账号的展览消息页。窗口关闭时仍同步未读数与新提醒。
class GalleryInboxView final : public IUIView
{
public:
    /// @brief 从未登录状态启动，不在构造函数里读网络。
    GalleryInboxView();
    /// @brief 释放视图状态。已经发出的任务不借用本窗口。
    ~GalleryInboxView() override;
    /// @brief 登录时激活独立停靠标签，并请求最新消息。
    void open();
    /// @brief 消息服务在标签关闭后仍由视图注册表保留。
    bool isOpen() const override { return true; }
    /// @brief 只有真实显示的窗口用于打开反馈。
    [[nodiscard]] bool windowVisible() const { return m_isOpen; }
    /// @brief 展览入口上的未读数，从 UI 持有的快照读取。
    /// @warning 侧栏每帧读取，不发起网络请求。
    [[nodiscard]] std::int64_t unread() const;
    /// @brief 将后台合并分页后的最新关系列表移交给好友页。
    /// @param refresh 要求提前刷新，计时器接收意图后清零。
    /// @param reply 仅在成功取得新回执时更新，交接后由 UI 线程独占。
    /// @return 是否有新回执，业务错误也要交由好友页判断。
    /// @warning 每帧只尝试取一次，锁忙时保留刷新意图。
    bool takeContacts(bool& refresh, nlohmann::json& reply);
    /// @brief 推进独立的未读轮询，并在打开的标签中绘制分类列表。
    /// @warning 每帧非阻塞探测后台句柄。
    void update(UIManager* manager) override;

    /// @brief 工作区中的固定视图身份。
    static constexpr const char* VIEW_NAME = "GalleryInbox";

private:
    class Impl;
    /// @brief 当前账号、本页消息和后台任务只在实现中定义。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::UI
