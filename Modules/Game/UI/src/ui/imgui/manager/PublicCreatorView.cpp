#include "ui/imgui/manager/PublicCreatorView.h"

#include "EditorAccountAvatar.h"
#include "config/AppConfig.h"
#include "config/skin/translation/Translation.h"
#include "network/EditorActivityClient.h"
#include "network/GalleryClient.h"
#include "runtime/AppThreadPool.h"
#include "ui/UIManager.h"
#include "ui/imgui/DockNodeIds.h"
#include "ui/imgui/manager/CreatorFriendsView.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <future>
#include <string>
#include <string_view>
#include <utility>

namespace MMM::UI
{
/// @brief 当前标签的公开资料与单次后台事务。
/// @details 改换创作者会立刻清除上一人的画面及结果句柄。线程任务按值持有端点，
/// 不访问视图，迟到的结果无法覆盖已切换的页面。
class PublicCreatorView::Impl
{
public:
    /// @brief 从后台接管已经完成的资料，错误可由用户重新发起请求。
    /// @warning 每帧只探测有效句柄，零超时探测不等待任务结束。
    /// @details 姓名和像素由界面线程交付，纹理之后由渲染资源阶段消费脏位。
    /// 后台连接不访问 ImGui 和设备句柄。只从完成的结果中读取一次响应。
    void poll()
    {
        // 尚未派发或已经消费时，future 不再关联状态。
        // 探测必须在 get 前完成，网络失败也会交付一份可消费的 JSON。
        if ( !m_job.valid() || m_job.wait_for(std::chrono::seconds(0)) !=
                                   std::future_status::ready )
            return;
        auto       response = m_job.get();
        const auto creator  = response.find("creatorId");
        const auto name     = response.find("username");
        const auto image    = response.find("avatarBase64");
        // 响应必须指向原请求的账号。缺少头像数据不应误显示上一人的纹理。
        m_failed = creator == response.end() || *creator != m_creatorId ||
                   name == response.end() || !name->is_string() ||
                   image == response.end() || !image->is_string();
        if ( m_failed ) return;
        // 来源署名可能来自改名前的评论，详情使用响应中的当前名称。
        // 刷新详情不会改写原发布记录或该位置的历史署名。
        m_displayName = name->get<std::string>();
        // 长用户名按文本绘制，标题使用稳定 ID，不把远端名称解释成 ImGui 后缀。
        (void)m_avatar.receive(image->get_ref<const std::string&>());
    }

    /// @brief 当前查看地址，和暂时显示的发布署名分别保存。
    std::string m_creatorId;
    /// @brief 服务返回后切换成账号当前规范名，保留用户输入的大小写。
    std::string m_displayName;
    /// @brief 公开 PNG，复用创作者头像的安全解码及纹理生命周期。
    EditorAccountAvatar m_avatar;
    /// @brief 来自文件池的普通任务句柄，放弃结果不阻塞 UI。
    std::future<nlohmann::json> m_job;
    /// @brief 查询失败可以通过详情页重试。
    bool m_failed = false;
    /// @brief 第一次打开或再次点击时请求中心停靠。
    bool m_dock = true;
    /// @brief 在当前 DockSpace 有机会消费时聚焦标签。
    bool m_focus = true;
};

/// @brief 创建窗口身份，不在工作区启动时分配网络请求。
PublicCreatorView::PublicCreatorView()
    : IUIView(VIEW_NAME)
    , ITextureLoader(VIEW_NAME)
    , m_impl(std::make_unique<Impl>())
{
}

/// @brief 由管理器按正常纹理视图清理顺序释放。
PublicCreatorView::~PublicCreatorView() = default;

/// @brief 使用公开页来源同一个服务端点，访客与已登录作者都能查看。
/// @warning 仅由明确点击调用；不将本机令牌转交给后台。
/// @param manager 用于识别来源端点，兼容自建服务和签发当前账号的服务。
/// @param creatorId 已经由服务端发布的公开键。
/// @param displayName 读取期间显示的来源名称，不用它反查账号。
/// @details 资料和头像是独立的公开请求，关闭只撤回本地视图状态。
void PublicCreatorView::open(UIManager& manager, std::string_view creatorId,
                             std::string_view displayName)
{
    if ( creatorId.empty() ) return;
    // 同一作者重复点击只聚焦。关闭后重新打开会请求最新头像和用户名。
    // 出错时使用同一入口复用端点检查、请求重置及标签焦点。
    const bool unchanged = m_isOpen && m_impl->m_creatorId == creatorId;
    m_isOpen = m_impl->m_dock = m_impl->m_focus = true;
    if ( unchanged && !m_impl->m_failed ) return;

    // 参数可能借用本视图的文本（重试）。先复制再覆盖，避免使借用失效。
    std::string id(creatorId);
    m_impl->m_displayName = std::string(displayName);
    m_impl->m_creatorId   = id;
    // 任务仅持有端点和公开标识，释放普通线程池 future 不等待网络结束。
    m_impl->m_job = {};
    // 请求切换期间采用占位图，不能把上一个作者的图像显示给新名字。
    (void)m_impl->m_avatar.receive({});

    const auto session = manager.creatorGallerySession();
    auto*      pool    = Runtime::AppThreadPool::instance().getFileThreadPool();
    // 本机没有端点或文件池时维持可重试的详情，不要求访客先登录。
    m_impl->m_failed = !session || !pool;
    if ( m_impl->m_failed ) return;
    // 只捕获网络端点和公开标识。登录切换不会给已经派发的请求换凭据。
    m_impl->m_job = pool->enqueue([host = session->m_host,
                                   port = session->m_port,
                                   tls  = session->m_tls,
                                   id   = std::move(id)] {
        return Network::requestEditorActivity(
            host,
            port,
            tls,
            { { "type", "public_creator" }, { "creatorId", id } });
    });
}

/// @brief 可停靠详情与原先打开的项目、设置和展览各自保留滚动区域。
/// @warning 每帧只消费已完成的后台结果或处理新点击。
/// @details 独立停靠窗口不接管编辑会话，不触发项目关闭或保存确认。
/// @param manager 借给重试动作从当前工作区重新冻结端点。
void PublicCreatorView::update(UIManager* manager)
{
    if ( !m_isOpen ) return;
    // 标签暂时位于后台时也消费已结束请求，恢复前台不需要再次等待。
    m_impl->poll();
    if ( m_impl->m_dock ) {
        // 移动端和桌面共用中心节点，创建前保留请求供下帧消费。
        if ( const auto dock = DockNodeIds::getCenterDockId(); dock != 0 ) {
            ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
            m_impl->m_dock = false;
        }
    }
    // 焦点请求只持续到中心停靠有效，其他编辑窗口仍可正常接管导航。
    if ( m_impl->m_focus ) {
        ImGui::SetNextWindowFocus();
        m_impl->m_focus = m_impl->m_dock;
    }

    // 可见标题由本地化文本与固定后缀组成，资料变化不重建停靠节点。
    // 关闭反馈比较 Begin 前后的状态，仅在真正关闭时触发一次。
    const bool wasOpen = m_isOpen;
    const bool visible =
        ImGui::Begin(TR_CACHE("ui.creator.public_window").data(), &m_isOpen);
    FeedbackCurrentWindowCloseButton(wasOpen, &m_isOpen);
    if ( visible && m_isOpen ) {
        // 图片与占位共用头像大小，加载完成时不会把右边的重试位置推开。
        m_impl->m_avatar.draw(ImGui::GetFrameHeight() * 3.0F);
        ImGui::SameLine();
        ImGui::BeginGroup();
        ImGui::TextWrapped("%s", m_impl->m_displayName.c_str());
        if ( m_impl->m_job.valid() )
            ImGui::TextDisabled("%s",
                                TR_CACHE("ui.creator.public_loading").data());
        // 缺少账号资料与仍在等待是两种独立状态，只有前者可触发重试。
        if ( m_impl->m_failed ) {
            ImGui::TextWrapped("%s",
                               TR_CACHE("ui.creator.public_error").data());
            if ( FeedbackButton(TR_CACHE("ui.creator.public_retry").data()) )
                open(*manager, m_impl->m_creatorId, m_impl->m_displayName);
        }
        // 公开资料本身不含双方关系。认证信息由好友视图统一管理，
        // 既不把令牌附给公开请求，也不按可能变化的署名判断是否已添加。
        if ( manager->isCreatorSignedIn() && !m_impl->m_job.valid() &&
             !m_impl->m_failed &&
             m_impl->m_displayName !=
                 Config::AppConfig::instance().getAccountCreatorForUi() ) {
            // 资料标签也可以独立注册。没有好友视图时只提供公开信息，
            // 不创建缺失处理目的地的按钮，也不额外启动一个轮询任务。
            const auto* friends = manager->getView<CreatorFriendsView>(
                CreatorFriendsView::VIEW_NAME);
            if ( friends ) {
                // 已确认和已发送只显示状态，收到的申请则转到原有应答入口。
                // 关系文本借用当前帧快照，不能缓存在可跨登录保留的公开资料内。
                // 每次显示重新读取，因此在其他标签同意申请后无需重开资料页。
                const std::string_view state =
                    friends->contactState(m_impl->m_creatorId);
                // 状态说明在窄面板允许换行，不占用按钮的内边距。
                // 已加好友依然可以从原列表查看在线状态与邀请协作。
                if ( state == "accepted" )
                    ImGui::TextWrapped(
                        "%s", TR_CACHE("ui.friends.already_added").data());
                else if ( state == "outgoing" )
                    ImGui::TextWrapped("%s",
                                       TR_CACHE("ui.friends.requested").data());
                else {
                    // 快照尚未就绪或只返回了首页时，保留中性入口。
                    // 点击后仍需核对公开标识，绝不在资料页直接提交申请。
                    const auto* label =
                        state == "incoming"
                            ? TR_CACHE("ui.friends.requests").data()
                        : state == "none" ? TR_CACHE("ui.friends.add").data()
                                          : TR_CACHE("ui.friends.title").data();
                    // 仅在用户明确点击后转交当前公开标识与最新用户名。
                    // 返回好友页后若名称已变更，仍以原标识校验查找结果。
                    if ( FeedbackButton(label) )
                        manager->openCreatorFriends(m_impl->m_creatorId,
                                                    m_impl->m_displayName);
                }
            }
        }
        ImGui::EndGroup();
    }
    // 未选中的停靠页仍然与 Begin 配对，维持其他业务窗口的 ImGui 栈。
    ImGui::End();
}

/// @brief 头像准备检查不传递资源所有权。
/// @warning 渲染准备每帧读取界面线程已有的布尔状态。
bool PublicCreatorView::needReload()
{
    return m_impl->m_avatar.needsUpload();
}

/// @brief 与账户设置复用同一个纹理准备实现和资源释放边界。
/// @param physicalDevice 纹理格式和内存属性所属的物理设备。
/// @param logicalDevice 渲染器用于提交预览纹理的逻辑设备。
/// @param commands 渲染资源阶段提供的上传命令池。
/// @param queue 与命令池匹配的传输队列。
/// @warning 脏位为真时才创建或替换纹理。
void PublicCreatorView::reloadTextures(vk::PhysicalDevice& physicalDevice,
                                       vk::Device&         logicalDevice,
                                       vk::CommandPool&    commands,
                                       vk::Queue&          queue)
{
    m_impl->m_avatar.upload(physicalDevice, logicalDevice, commands, queue);
}
}  // namespace MMM::UI
