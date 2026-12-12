#include "common/ComparisonCanvas.h"
#include "common/EditTool.h"
#include "common/LogicCommands.h"
#include "config/AppConfig.h"
#include "config/EditorSettings.h"
#include "config/MobileWorkspaceSettings.h"
#include "config/skin/SkinConfig.h"
#include "config/skin/translation/Translation.h"
#include "event/core/EventBus.h"
#include "event/ui/GLFWNativeEvent.h"
#include "event/ui/UISettingsTabEvent.h"
#include "graphic/mobile/MobileKeyboard.h"
#include "graphic/window/InputDevices.h"
#include "logic/EditorEngine.h"
#include "ui/IEditorApplicationService.h"
#include "ui/Icons.h"
#include "ui/UIManager.h"
#include "ui/image/ImageViewer.h"
#include "ui/imgui/CanvasTabManager.h"
#include "ui/imgui/FloatingManagerUI.h"
#include "ui/imgui/MainDockSpaceUI.h"
#include "ui/imgui/ShortcutUtils.h"
#include "ui/imgui/SideBarUI.h"
#include "ui/imgui/manager/ToolbarView.h"
#include "ui/imgui/menu/utils/MenuUtil.h"
#include "ui/interaction/EditorInteraction.h"
#include "ui/utils/MobileFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/workspace/IWorkspacePresentation.h"
#include "ui/workspace/MobileButton.h"
#include "ui/workspace/MobileDockLayout.h"
#include "ui/workspace/MobileDrawerMenus.h"
#include "ui/workspace/MobileInputEditor.h"
#include "ui/workspace/MobileInputPolicy.h"
#include "ui/workspace/MobilePlaybackControls.h"
#include "ui/workspace/MobileTimelineLabels.h"
#include "ui/workspace/MobileTouchScroll.h"
#include "ui/workspace/MobileWorkbench.h"
#include "ui/workspace/MobileWorkspaceModel.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <imgui_internal.h>
#include <tuple>
#include <utility>

namespace MMM::UI
{
namespace
{
/// @brief 移动端独立组合根，业务窗口只提供内容，不参与桌面停靠规则。
class MobileWorkspacePresentation final : public IWorkspacePresentation
{
public:
    /// @brief 平台返回通知在 SDL/UI 线程消费，不从 Java 线程修改 ImGui。
    MobileWorkspacePresentation()
    {
        // 订阅回调只在原生事件泵消费时执行，不在 Java 回调线程访问 UI。
        // 返回请求合并为单个布尔意图，连续帧不会积压多个确认窗口。
        m_backSubscription =
            Event::EventBus::instance().subscribe<Event::GLFWNativeEvent>(
                [this](const Event::GLFWNativeEvent& event) {
                    if ( event.type ==
                         Event::NativeEventType::MOBILE_BACK_REQUEST )
                        m_backRequested = true;
                });
    }
    /// @brief 先解除观察回调，再销毁 UI 线程独占的手势状态。
    ~MobileWorkspacePresentation() override
    {
        Event::EventBus::instance().unsubscribe<Event::GLFWNativeEvent>(
            m_backSubscription);
    }
    /// @brief 布局和手势先于原始画布输入，拖动过程中不使用定时阻塞。
    void beginFrame(UIManager& manager) override;
    /// @brief 控件显隐使用本帧已发布能力，不能按最后一次鼠标移动猜测。
    bool showsPointerSettings() const override
    {
        return m_inputPolicy.hasMouse();
    }
    /// @brief 数值组件显式声明横向拖动，纵向手势仍可滚动所在内容。
    void registerHorizontalDragItem() override
    {
        m_touchScroll.registerHorizontalDragItem();
    }
    /// @brief EQ 等竖滑条沿自身方向调值，横向仍交给频段列表滚动。
    void registerVerticalDragItem() override
    {
        m_touchScroll.registerVerticalDragItem();
    }
    /// @brief 只创建移动主画布宿主，不绘制桌面菜单栏和状态栏。
    void renderWorkspace(MainDockSpaceUI&, UIManager& manager) override;
    /// @brief 管理器由抽屉组合，窗口开关由移动端入口管理。
    bool updatesView(std::string_view name) const override;
    /// @brief 业务绘制完成后叠加把手、遮罩、抽屉和专用退出确认。
    void endFrame(UIManager& manager) override;
    /// @brief 消息打开讨论后使该抽屉真正可见，无需用户再轻点资源标签。
    void revealResources() override { m_model.revealResources(); }
    /// @brief 集中调整公共窗口入口，不在每个业务窗口插入平台宏。
    bool beginWindow(std::string_view id, const std::string& title, bool* open,
                     ImGuiWindowFlags flags) override;
    /// @brief 抽屉与关闭手势释放保护统一阻挡画布原始输入。
    bool blocksCanvasInput() const override
    {
        return m_model.blocksCanvasInput() || m_touchScroll.ownsPointer() ||
               m_playbackControls.blocksCanvasInput() ||
               m_dock.tabMenuOwnsPointer();
    }
    /// @brief 辅助窗口避开常驻工具栏，关闭按钮不能被后画的工具栏遮住。
    /// @warning 每帧读取外壳本地几何，不访问主画布或用户配置。
    WorkspaceWindowArea floatingWindowArea() const override
    {
        // 保留宽度与实际工具栏使用同一标量，隐藏工具栏时自动回到全宽。
        // 浮动窗可以覆盖工作台，不能覆盖常驻工具栏的独立输入区域。
        return { m_origin,
                 { std::max(1.0f, m_size.x - m_toolbarWidth), m_size.y } };
    }
    /// @brief 文本表单避开键盘；背景浮动窗不因编辑输入而改写大小。
    /// @warning 仅使用本帧已缓存比例，不逐个窗口跨 JNI 查询。
    WorkspaceWindowArea textInputWindowArea() const override
    {
        auto area = floatingWindowArea();
        area.m_size.y =
            std::max(1.0f, area.m_size.y * (1.0f - m_keyboardBottom));
        return area;
    }
    /// @brief 手指没有悬浮状态，外壳采用按下与选中反馈。
    bool allowsHoverFeedback() const override { return false; }
    /// @brief 窄栏文字由移动布局独立绘制，避免裁掉类型名称。
    bool renderTimelineLaneLabels(ImVec2 origin, ImVec2 size) override
    {
        drawMobileTimelineLaneLabels(origin, size);
        return true;
    }
    /// @brief 手机旋转和抽屉不消费桌面停靠树，也不覆盖其持久化内容。
    bool usesDesktopLayout() const override { return false; }
    /// @brief 移动端不显示桌面输出设备组合框，继续使用现有音量控制。
    bool showsAudioOutputDeviceSelector() const override { return false; }
    /// @brief 公共模态采用与抽屉相同的触摸图文按钮及短按反馈。
    /// @warning 每帧只提交一个按钮，业务动作仍由共享弹窗消费返回值。
    bool actionButton(const char* label, const char* icon, ImVec2 size) override
    {
        return MobileActionButton(label, icon, label, size);
    }
    /// @brief 文件对话框始终保留设备工作区边距。
    ImVec2 fileDialogSize(float scale, ImVec2) const override
    {
        // 不能把完整视口尺寸再作为 Display 最小值覆盖当前键盘安全区。
        // 几何与导出选择器统一，收键盘恢复浏览时不保存临时窗口尺寸。
        return mobileFileDialogSize(scale);
    }

private:
    /// @brief 固定位置的移动外壳窗口，不写入桌面 imgui.ini。
    bool beginPanel(const char* id, MobileRect rect, bool background = true);
    /// @brief 标签长按菜单只提出关闭意图，保存确认和视图回收继续由业务负责。
    /// @warning 每个停靠窗口每帧调用，仅查询已注册画布集合大小。
    void processTabMenu(std::string_view id, bool* open, bool mainCanvas);
    /// @brief 绘制常驻资源或工具标签，点击与纵向移动由纯状态机独占。
    void drawHandle(const char* id, MobileRect rect, bool opened = false);
    /// @brief 左侧第一级提供常用分类，第二级保留现有业务管理器。
    void drawLeftDrawer(UIManager& manager, MobileRect rect);
    /// @brief 右侧以明确的选中状态提供三个窗口开关。
    void drawRightDrawer(UIManager& manager, MobileRect rect);
    /// @brief 独立的触摸工具条，工具命令复用原业务入口。
    void drawToolbar(UIManager& manager);
    /// @brief 主画布专属的触摸编辑区，调用既有语义动作而不模拟键盘。
    /// @warning 每帧固定按钮布局；动作仅在明确点击时执行。
    void drawWorkbench(UIManager& manager);
    /// @brief 退出确认是独立移动端窗口，不复用桌面菜单退出弹窗。
    void drawExitConfirmation();
    /// @brief 交互结束时冻结移动布局并交给配置层异步保存。
    /// @warning 只在释放或返回边沿调用，不在连续拖动或空闲帧生成快照。
    void saveLayout(UIManager& manager);

    /// @brief 纯手势状态只属于 UI 线程，关闭抽屉不影响文件选择状态。
    MobileWorkspaceModel m_model;
    /// @brief 全局内容拖动滚动，只接管触屏，业务画布仍保留自己的绘制手势。
    MobileTouchScroll m_touchScroll;
    /// @brief 主画布与辅助窗口共用水平停靠树，标签与内容高度同步。
    MobileDockLayout m_dock;
    /// @brief 下一帧收到的原生返回请求，由 SDL 事件泵写入。
    bool m_backRequested{}, m_initialized{}, m_drawingDrawer{};
    /// @brief 首帧从独立移动配置恢复显隐，这些临时值不参与首次启动布局选择。
    bool m_showToolbar{}, m_showTiming{}, m_showPreview{};
    /// @brief 用户开关独立于临时页签显隐，切到设置不覆盖工作台恢复偏好。
    bool m_showWorkbench{ true };
    /// @brief 返回操作可没有触屏释放，用独立边沿提交设置关闭状态。
    bool m_commitLayout{};
    /// @brief 工具抽屉的还原请求在下一帧提交宿主前消费。
    bool m_layoutResetPending{};
    /// @brief 等公共首次工作区初始化完成后，再恢复客户端资源类别。
    int m_restoreResourceTab{};
    /// @brief 当前帧几何不跨线程共享，旋转后立即重新计算。
    ImVec2 m_origin{}, m_size{};
    float  m_scale{ 1 }, m_padding{}, m_gap{}, m_toolbarWidth{};
    /// @brief 参数弹层只持有 UI 意图和轨数标量，不拥有编辑会话。
    MobilePlaybackControls m_playbackControls;
    /// @brief 中央宿主接收画布、欢迎和独立设置标签，不接收资源管理器停靠。
    ImGuiID m_centerDock{};
    /// @brief 绘制管理器时的固定内容矩形，退出作用域后不再使用。
    MobileRect m_contentRect;
    /// @brief 返回事件订阅由组合根生命周期管理。
    Event::SubscriptionID m_backSubscription{};
    /// @brief 仅在当前 UI 帧借用管理器，帧末清空，不传给后台任务。
    UIManager* m_frameManager{};
    /// @brief 本帧键盘遮挡快照；弹窗间使用一致的可见区域，不移动主画布。
    float m_keyboardBottom{};
    /// @brief 设备边沿策略只属于当前移动外壳，不修改桌面方案选择。
    MobileInputPolicy m_inputPolicy;
};

/// @brief 在业务视图读取输入之前建立本帧移动工作区快照。
/// @details 只读取显示区域和应用配置，不查询项目会话或文件系统。
/// 显示开关与当前几何分开保存，旋转不会重新创建文件管理器。
/// 字号使用绝对倍率写入，不在皮肤的上一帧缩放结果上继续累乘。
/// @warning UI 每帧执行；只有固定规模数学、局部状态与输入采样。
void MobileWorkspacePresentation::beginFrame(UIManager& manager)
{
    m_frameManager = &manager;
    // 仅本帧入口读取平台值，业务窗口不逐个跨 JNI 查询输入法。
    const float keyboardBottom = Graphic::mobileKeyboardBottomFraction();
    // 系统返回只结束输入请求，不让活动字段再次弹起键盘，也不隐式保存草稿。
    releaseMobileTextFocusAfterKeyboardDismiss(m_keyboardBottom > 0,
                                               keyboardBottom > 0);
    m_keyboardBottom = keyboardBottom;
    // 工作区使用平台已经扣除安全区后的矩形，不硬编码状态栏高度。
    const auto* viewport = ImGui::GetMainViewport();
    m_origin             = viewport->WorkPos;
    m_size               = viewport->WorkSize;
    auto& config         = Config::AppConfig::instance();
    auto& settings       = config.getEditorSettings();
    // 仅设备边沿应用默认值，连接期间保留用户主动选择的其他操作方案。
    // 实际切换仍由 UIManager 的安全帧协议执行，不移交半次编辑手势。
    m_inputPolicy.update(Graphic::hasExternalMouse(),
                         settings.m_interactionProfileId);
    m_scale = config.getWindowContentScale();
    // 留白来自用户审美配置，按钮增大时不会挤占这部分边界。
    // 间距设置下限避免高密度屏幕上的相邻命中区视觉粘连。
    m_padding =
        std::max(0.0f, std::floor(settings.aesthetics.windowPadding * m_scale));
    m_gap = std::max(0.0f, std::floor(settings.aesthetics.windowGap * m_scale));
    // 字号在平台外壳中适度提高，既保证触屏清晰度，又避免过度放大导致短屏换行拥挤。
    ImGui::GetStyle().FontScaleMain =
        std::clamp(settings.fontSizeMultiplier * 1.10f, 1.0f, 2.5f);
    // 所有业务表格共用触屏留白；帧末恢复，不能污染桌面或持久化美化设置。
    // 只扩大表格单元格，普通输入框与中央画布不受影响。
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding,
                        workspaceTableCellPadding(m_scale));
    // 首次安装采用两中心页签默认；再次启动读取独立客户端布局。
    // 不从桌面停靠 ini 推断显隐，也不把移动树写回桌面布局预设。
    if ( !m_initialized ) {
        const auto& saved = config.getMobileWorkspaceSettings();
        m_showToolbar     = saved.m_toolbar;
        m_showTiming      = saved.m_timing;
        m_showPreview     = saved.m_preview;
        m_showWorkbench   = saved.m_workbench;
        m_model.restoreHandleCenters(saved.m_leftCenter, saved.m_rightCenter);
        // 旧版缩边字段仍可解析，但入口现在始终展示完整图文标签。
        m_dock.restore(saved.m_timingRatio,
                       saved.m_previewRatio,
                       saved.m_selectedTab,
                       saved.m_workbenchRatio);
        if ( saved.m_settingsOpen )
            manager.openSettingsWindow(Event::SettingsTab::Software);
        // 公共无项目初始化会在本帧稍后选择文件页，资源类别必须延后到帧末恢复。
        m_restoreResourceTab = saved.m_resourceTab;
        m_initialized        = true;
    }
    if ( std::exchange(m_layoutResetPending, false) ) {
        // 放在共享显隐状态发布之前，避免本帧的窗口提交读取旧开关。
        const Config::MobileWorkspaceSettings defaults;
        // 复用首次启动默认值，不修改资源抽屉选中的页签或设置页的开关。
        m_showToolbar   = defaults.m_toolbar;
        m_showTiming    = defaults.m_timing;
        m_showPreview   = defaults.m_preview;
        m_showWorkbench = defaults.m_workbench;
        // 把手也回到默认安全区，避免下次需要还原时找不到抽屉入口。
        m_model.restoreHandleCenters(defaults.m_leftCenter,
                                     defaults.m_rightCenter);
        // 停靠树随后按本帧实际视口尺寸计算，旋转后的窗口不会沿用旧像素坐标。
        m_dock.reset(defaults.m_timingRatio,
                     defaults.m_previewRatio,
                     defaults.m_workbenchRatio);
        // 帧末保存新建树的比例和显隐，即使当前没有触点释放事件。
        m_commitLayout = true;
    }
    // 共享窗口仍通过原有显示字段判断是否准备内容。
    // 移动状态只发布最新值，不为未变化的开关执行保存。
    settings.showTimelineWindow = m_showTiming;
    settings.showPreviewWindow  = m_showPreview;
    // 按当前语言和字号预留最宽标签，数值变化不会改变工具栏宽度。
    // 矮屏只增加滚动条槽位，不把按钮压到低于触摸尺寸。
    const float buttonHeight =
        std::max(52.0f * m_scale, ImGui::GetFontSize() * 2 + 12.0f * m_scale);
    const float contentHeight =
        buttonHeight * 8 +
        std::floor(settings.aesthetics.itemSpacing * m_scale) * 7 +
        buttonHeight * .5f + 2 * m_padding;
    m_toolbarWidth =
        m_showToolbar
            ? MobilePlaybackControls::buttonWidth(m_scale) + 2 * m_padding +
                  (contentHeight > m_size.y ? ImGui::GetStyle().ScrollbarSize
                                            : 0.0f)
            : 0.0f;
    m_playbackControls.beginFrame();
    // 工具栏和把手不能共享同一命中区，纵向拖到任意位置也必须能选择工具。
    // 保留宽度传入纯模型，绘制与按下沿判定使用同一个移位后的矩形。
    // 本地化文字和用户字号参与标签尺寸测量，不能只扩大图形而保留旧命中区。
    // 两侧采用同一宽高，打开抽屉后外沿标签也复用这一规格。
    const float labelWidth =
        std::max(ImGui::CalcTextSize(TR("ui.mobile.resources").data()).x,
                 ImGui::CalcTextSize(TR("ui.mobile.tools").data()).x);
    m_model.resize(m_size.x,
                   m_size.y,
                   m_scale,
                   m_toolbarWidth,
                   std::max(64.0f, labelWidth / m_scale + 38.0f),
                   std::max(48.0f, ImGui::GetFontSize() / m_scale + 16.0f));
    // 原生返回可能来自业务弹窗，不能越过它额外弹出退出确认。
    // 本外壳自己的退出确认仍允许再次返回取消，保持返回层级一致。
    const bool modalOpen = ImGui::GetTopMostPopupModal() != nullptr;
    const bool popupOpen = ImGui::IsPopupOpen(
        nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if ( std::exchange(m_backRequested, false) ) {
        // 普通弹层可以越过抽屉边界；返回先关闭最上层弹层，不连带关闭父抽屉。
        if ( popupOpen && !modalOpen )
            ImGui::ClosePopupToLevel(
                ImGui::GetCurrentContext()->OpenPopupStack.Size - 1, true);
        else if ( !modalOpen || m_model.exitConfirmation() ) {
            const auto* window = ImGui::FindWindowByName("###SettingsWindow");
            // 返回先离开当前设置标签，不把关闭设置当作退出整个软件。
            if ( !modalOpen && m_model.drawer() == MobileDrawer::None &&
                 window && window->WasActive && window->DockTabIsVisible ) {
                if ( auto* settings =
                         manager.getView<IUIView>("SettingsWindow") )
                    settings->setOpen(false);
                // 视图即将移除，结束可能仍在进行的快捷键录制状态。
                ShortcutUtils::setShortcutRecordingActive(false);
                m_commitLayout = true;
            } else
                m_model.requestBack();
        }
    }
    // 同一帧采样一份触摸坐标，避免两个窗口分别建立不同手势起点。
    // 高层模态独占输入时，模型保持状态而不是抢占其点击。
    const auto& io = ImGui::GetIO();
    // 更高层模态窗口保留输入所有权，不用抽屉抢走文件选择或业务确认。
    m_model.update({ io.MousePos.x - m_origin.x,
                     io.MousePos.y - m_origin.y,
                     ImGui::IsMouseClicked(0),
                     ImGui::IsMouseDown(0),
                     ImGui::IsMouseReleased(0) },
                   io.DeltaTime,
                   popupOpen);
    m_touchScroll.beginFrame(m_scale);
    // 可滚动内容先仲裁方向；组件只在确认轻点或横向调值后收到按下。
}

/// @brief 从公共更新序列中移出由抽屉承载的管理器窗口。
/// @param name UIManager 注册时的稳定名称，不使用本地化标题匹配。
/// @details 返回 false 不代表关闭视图，也不会释放纹理或重置选择。
/// 项目向导等独立业务模态继续走公共流程，不能因移动布局而丢失。
/// @warning 每帧固定数量字符串比较，不扫描视图容器。
bool MobileWorkspacePresentation::updatesView(std::string_view name) const
{
    // 新增业务面板默认仍走公共循环，只有明确由外壳接管的类型才跳过。
    // 视图仍归 UIManager 持有；隐藏抽屉只暂停其 UI 提交，不销毁业务状态。
    return name != "SideBarUI" && name != "SideBarManager" &&
           name != "ToolPluginView";
}

/// @brief 开始移动外壳自管的非停靠面板，调用方始终配对 End。
/// @param rect 工作区相对矩形，可因抽屉动画而部分位于屏幕外。
/// @param background 透明握柄不绘制普通窗口底色。
/// @details 显示层级与导航焦点分离，避免每帧打断输入框编辑。
/// @warning 不调用平台窗口 API，只提交当前 ImGui 视口内的窗口。
bool MobileWorkspacePresentation::beginPanel(const char* id, MobileRect rect,
                                             bool background)
{
    // 固定内部名字隔离各抽屉状态，可见文案变化不会创建新的窗口身份。
    // 先把相对坐标转换为当前视口坐标，支持系统安全区发生变化。
    // 面板尺寸始终保持非负，狭窄屏幕与动画起点都不能生成无效窗口。
    ImGui::SetNextWindowPos({ m_origin.x + rect.m_x, m_origin.y + rect.m_y });
    ImGui::SetNextWindowSize(
        { std::max(1.0f, rect.m_width), std::max(1.0f, rect.m_height) });
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowDockID(0);
    // 移动面板不是可拖拽的桌面浮窗，不允许被用户停靠到画布标签中。
    // 位置与尺寸由外壳管理，因此不写入通用 imgui.ini。
    auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                 ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoSavedSettings;
    // 八个直接入口在矮屏上允许滚动；空白拖动继续交给统一触屏滚动器。
    if ( std::string_view(id) == "MobileTouchToolbar" )
        flags &= ~ImGuiWindowFlags_NoScrollbar;
    if ( !background ) flags |= ImGuiWindowFlags_NoBackground;
    // Begin 即使不可见也必须由调用方 End，保留 ImGui 栈平衡。
    // 普通弹出菜单已经打开时不重排窗口，避免遮罩盖住其菜单项。
    const bool visible = ImGui::Begin(id, nullptr, flags);
    // 只调整显示层级，不重新聚焦，输入框和下拉菜单继续保留自己的焦点。
    if ( !ImGui::IsPopupOpen(
             nullptr,
             ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) )
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    return visible;
}

/// @brief 建立容纳画布、欢迎与独立设置标签的中央宿主。
/// @param manager 提供既有工具服务，外壳不持有编辑会话所有权。
/// @details 移动宿主拥有独立 Dock ID，桌面 ini 中的侧栏分割不参与恢复。
/// 时间线、预览和触摸工具条使用自己的边缘区域，不占中央页签。
/// 窗口显隐只改变本帧区域，不销毁已经建立的编辑会话。
/// @warning 每帧只操作固定节点，不遍历谱面或等待逻辑线程。
void MobileWorkspacePresentation::renderWorkspace(MainDockSpaceUI&,
                                                  UIManager& manager)
{
    auto& style = ImGui::GetStyle();
    // 与桌面一样由美化设置给出最终圆角和间距，不用移动端常量覆盖皮肤。
    // 触摸最小命中尺寸属于交互规则，不能通过放大全局内边距实现。
    const auto& aesthetics =
        Config::AppConfig::instance().getEditorSettings().aesthetics;
    style.WindowRounding    = std::floor(aesthetics.windowRounding * m_scale);
    style.ChildRounding     = style.WindowRounding;
    style.FrameRounding     = std::floor(aesthetics.frameRounding * m_scale);
    style.PopupRounding     = style.FrameRounding;
    style.TabRounding       = style.FrameRounding;
    style.GrabRounding      = style.FrameRounding;
    style.ScrollbarRounding = style.FrameRounding;
    style.WindowPadding     = { m_padding, m_padding };
    const float spacing     = std::floor(aesthetics.itemSpacing * m_scale);
    style.ItemSpacing       = { spacing, spacing };
    // 可见分区缝隙直接采用美化配置，触屏只扩大透明命中范围。
    style.DockingSeparatorSize = m_gap;
    // 根宿主直接铺满系统可用区，不把内部窗口间距再次加到屏幕四周。
    // 工具条只扣除自身宽度；安全区已经包含在 m_origin 与 m_size 中。
    // 停靠分隔条仍使用上面的美化间距，内容内边距仍由各业务窗口处理。
    const ImVec2 size{ std::max(1.0f, m_size.x - m_toolbarWidth),
                       std::max(1.0f, m_size.y) };
    // 实际选中的主区标签决定工作台显隐，不能仅以后台仍有活动谱面判断。
    // 拓扑变更由同一停靠对象保存宽度和焦点，欢迎与设置可以使用释放的空间。
    // 后台仍有谱面不代表当前选中它，音频页也必须释放工具区空间。
    const bool workbench = m_showWorkbench && m_dock.isMainCanvasSelected();
    m_dock.render(
        m_origin, size, m_scale, m_showTiming, m_showPreview, workbench);
    m_centerDock = m_dock.center();
    MainDockSpaceUI::setCenterDockId(m_centerDock);
    MainDockSpaceUI::setToolDockId(0);
    if ( m_showToolbar ) drawToolbar(manager);
    if ( workbench ) drawWorkbench(manager);
}

/// @brief 将共享业务窗口接入移动外壳的当前绘制作用域。
/// @param id 视图稳定身份，负责区分画布、欢迎页和边缘编辑窗口。
/// @param title 保留业务提供的标题及内部 ID，不据可见文字推断窗口类型。
/// @details 原生标签不显示 X，长按菜单把关闭意图交回业务打开指针。
/// 抽屉内容与中央画布共用业务对象，但采用不同的几何和输入归属。
/// @warning 仅在 UI 窗口 Begin 前执行，禁止从并行准备任务调用。
bool MobileWorkspacePresentation::beginWindow(std::string_view   id,
                                              const std::string& title,
                                              bool*              open,
                                              ImGuiWindowFlags   flags)
{
    // 不把关闭指针交给原生标签，避免 X 与长按菜单形成两套关闭入口。
    flags |=
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus;
    // 分类使用注册名，不依赖皮肤语言或当前谱面名称。
    // 画布改显示标题仍保留 ### 后的 ID，切换项目不会建立另一套窗口状态。
    const bool mainCanvas = id.starts_with("Canvas_") || id == "Basic2DCanvas";
    // 中央宿主承载画布和工具页，资源管理器保留在抽屉内。
    // 抽屉打开时窗口输入与原始画布命令必须同时阻挡。
    // 设置构造名随翻译变化，窗口标题的 ### 后缀才是稳定身份。
    const bool settingsWindow = title.ends_with("###SettingsWindow");
    const bool analysisWindow = MobileDockLayout::isAudioAnalysisWindow(title);
    // 控制器不是谱面画布，独立关闭不能受最后一个主画布的数量保护限制。
    const bool audioController = id.starts_with("TrackController_");
    // 项目图片属于中央文档标签，通过同一长按菜单关闭。
    const bool imageTab  = id == FILE_IMAGE_TAB_ID;
    const bool workbench = id == "MobileWorkbench";
    const bool docked    = mainCanvas || id == "Welcome" || settingsWindow ||
                           analysisWindow || audioController || imageTab ||
                           id == "TimelineWindow" || id == "Timeline" ||
                           id == "PreviewWindow" || workbench;
    // Begin 同样计算标题区域高度，必须与宿主标签计算使用相同内边距。
    // Begin 后立即恢复，不把触摸标签的高度传播给内容中的输入和按钮。
    if ( docked )
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                            MobileDockLayout::tabPadding(m_scale));
    if ( mainCanvas || id == "Welcome" || settingsWindow || analysisWindow ||
         audioController || imageTab ) {
        // 分析页首次出现聚焦一次；后续允许用户自由切换，不逐帧抢回标签。
        const auto* previous = ImGui::FindWindowByName(title.c_str());
        if ( analysisWindow && (!previous || !previous->WasActive) )
            ImGui::SetNextWindowFocus();
        // 使用整个中心区域，不把桌面最小宽度约束带入移动端标签。
        if ( settingsWindow || audioController || imageTab )
            ImGui::SetNextWindowSizeConstraints({ 1, 1 }, m_size);
        // 原生标题和标签承接触摸拖动；内容区仍由画布或滚动器独占。
        flags &= ~(ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking);
        if ( m_model.blocksCanvasInput() ) flags |= ImGuiWindowFlags_NoInputs;
        if ( mainCanvas ) {
            const std::string name =
                open ? title
                     : TR_CACHE("ui.mobile.main_canvas").toString() + "###" +
                           std::string(id);
            // 真实谱面直接沿用业务标题中的谱名、脏标记和协作状态。
            // 空占位画布没有关闭指针，保留简洁名称；### 后身份不发生变化。
            m_dock.target(MobileDockPanel::Main, name.c_str());
            const bool visible = ImGui::Begin(name.c_str(), nullptr, flags);
            ImGui::PopStyleVar();
            processTabMenu(id, open, true);
            return visible;
        }
        // 每个 Begin 只提交一次最终标题，避免覆盖主画布尚未消费的首次停靠。
        m_dock.target(MobileDockPanel::Main, title.c_str());
        // 内容层沿用原有配置与数据，外壳只替换显示位置和关闭方式。
        // 这个标记只在同步绘制作用域有效，不能传给后台数据准备任务。
    } else if ( m_drawingDrawer ) {
        // 同一内容窗口复用原本的视图对象，只有移动外壳决定其位置和边界。
        ImGui::SetNextWindowDockID(0);
        ImGui::SetNextWindowPos(
            { m_origin.x + m_contentRect.m_x, m_origin.y + m_contentRect.m_y });
        ImGui::SetNextWindowSize({ std::max(1.0f, m_contentRect.m_width),
                                   std::max(1.0f, m_contentRect.m_height) });
        // 桌面视图可能预先写入较大的最小宽度，抽屉必须覆盖该约束。
        // 固定内容矩形同时限制上下界，防止设置面板越过关闭遮罩。
        const ImVec2 contentSize{ std::max(1.0f, m_contentRect.m_width),
                                  std::max(1.0f, m_contentRect.m_height) };
        ImGui::SetNextWindowSizeConstraints(contentSize, contentSize);
        flags |= ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking |
                 ImGuiWindowFlags_NoSavedSettings;
        // 时间线和预览各自保留独立区域，显示开关不会创建重复编辑器。
        // 其宽度计算与中央宿主扣除值一致，避免窗口相互覆盖。
    } else if ( id == "TimelineWindow" || id == "Timeline" ||
                id == "PreviewWindow" || workbench ) {
        // 辅助面板进入自己的叶节点，不再用无标签的绝对定位窗口模拟列布局。
        m_dock.target(workbench               ? MobileDockPanel::Workbench
                      : id == "PreviewWindow" ? MobileDockPanel::Preview
                                              : MobileDockPanel::Timing,
                      title.c_str());
        ImGui::SetNextWindowSizeConstraints({ 1, 1 }, m_size);
        flags &= ~(ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoDocking);
        // 原生标题和标签承接触摸拖动；内容区仍由画布或滚动器独占。
        flags &= ~(ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking);
        if ( m_model.blocksCanvasInput() ) flags |= ImGuiWindowFlags_NoInputs;
    } else {
        // 设置等临时业务窗口不允许落入中央 Dock，避免挤走两个主要页签。
        ImGui::SetNextWindowDockID(0);
        flags |= ImGuiWindowFlags_NoDocking;
    }
    // 所有分支在同一个位置开始窗口，保证返回值和 Begin/End 契约一致。
    // 只提升当前抽屉内容的显示层级，不主动夺走文本编辑焦点。
    const bool visible = ImGui::Begin(title.c_str(), nullptr, flags);
    if ( docked ) ImGui::PopStyleVar();
    // 工作台与文档使用同一标签交互；最后一个主画布的关闭保护仍单独检查。
    // 触摸拖动沿用原生停靠，长按菜单仅在停留且具有关闭权限时出现。
    if ( docked ) processTabMenu(id, open, false);
    if ( m_drawingDrawer &&
         !ImGui::IsPopupOpen(
             nullptr,
             ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) )
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
    return visible;
}

/// @brief 处理移动标签菜单，创建对比及关闭权限由窗口的谱面身份决定。
/// @details 不注销画布或直接关闭会话，未保存确认继续经过原有视图生命周期。
/// @param id 稳定视图身份，辅助窗口显隐不依赖可见标题。
/// @param open 本次 Begin 作用域的关闭状态，不保存指针或延长其生命周期。
/// @param mainCanvas 主画布额外检查数量，欢迎和设置不参加该保护条件。
/// @warning UI 热路径不查询逻辑会话；画布数取 UI 线程已注册集合。
void MobileWorkspacePresentation::processTabMenu(std::string_view id,
                                                 bool* open, bool mainCanvas)
{
    // 辅助视图可能没有提供业务关闭指针，仍允许通过外壳显隐状态关闭。
    // 只在本次调用借用成员地址，不把临时指针交给异步任务或持久化保存。
    if ( !open ) {
        if ( id == "TimelineWindow" || id == "Timeline" ) open = &m_showTiming;
        if ( id == "PreviewWindow" ) open = &m_showPreview;
        if ( id == "MobileWorkbench" ) open = &m_showWorkbench;
    }
    auto* tabs =
        m_frameManager
            ? m_frameManager->getView<CanvasTabManager>("CanvasTabManager")
            : nullptr;
    // 最后一个主画布即使打开了欢迎或设置页，也不能被当作多画布关闭。
    // 对比标签拥有自己的关闭状态，关闭它无需判定还有几张原始谱面。
    const bool canClose = open && *open &&
                          (!mainCanvas || Common::isComparisonCanvas(id) ||
                           (tabs && tabs->hasMultipleCanvases()));
    // 真实谱面才向 Begin 提供打开指针；Logo 占位和工具页不提供对比入口。
    const bool canCompare = mainCanvas && tabs && open && *open;
    // 已安装的旧资源可能缺少对比入口的译文。保持菜单可读，
    // 并继续使用现有语种及同一个谱面的稳定身份。
    // 长按动作仍由当前 Dock 节点消费，防止一次触摸打开多个对比窗口。
    const bool chinese =
        Config::AppConfig::instance().getEditorSettings().language == "zh_cn";
    // 展览标签和已打开的副本都使用同一入口从原谱面再建临时对比。
    // 触摸端只编码当前标签的所有者，原展览由会话层解析。
    // 这允许长按后台标签时与桌面得到相同基线，不必先切换焦点。
    // 新标签使用正常移动画布登记流程，原标签仍能随时切回。
    const auto& engine = Logic::EditorEngine::instance();
    const bool  galleryComparison =
        canCompare && engine.currentGalleryPostId() > 0;
    const auto action = m_dock.tabMenuAction(
        canClose ? TR_CACHE("ui.window.close").data() : nullptr,
        canCompare
            ? MMM::Translation::getActiveTranslator()
                  .translate(
                      MMM::Hash::hashString(
                          galleryComparison ? "canvas.comparison.gallery_open"
                                            : "canvas.comparison.open"),
                      galleryComparison
                          ? (chinese ? "新建临时对比谱面"
                                     : "New temporary comparison chart")
                          : (chinese ? "新建对比视图" : "New comparison view"))
                  .data()
            : nullptr,
        m_scale,
        (canCompare || Interaction::activeProfile().touchGestures()) &&
            !m_model.blocksCanvasInput() &&
            !m_playbackControls.blocksCanvasInput());
    if ( action == MobileDockLayout::TabMenuAction::OpenComparison ) {
        // 选择后台标签也沿用被长按窗口的谱面身份，不读取当前活动会话。
        tabs->requestComparisonCanvas(Common::canvasSessionCameraId(id));
        return;
    }
    if ( action != MobileDockLayout::TabMenuAction::Close ) return;
    // open 可能是辅助窗口的栈变量，必须在这次同步 Begin 作用域内写回。
    // 业务画布下一帧再处理保存确认，不能在此直接注销正在绘制的视图。
    *open = false;
    // 辅助窗口保留注册对象，仅收起显示；下一帧建树会移除对应叶节点。
    if ( id == "TimelineWindow" || id == "Timeline" ) m_showTiming = false;
    if ( id == "PreviewWindow" ) m_showPreview = false;
    if ( id == "MobileWorkbench" ) m_showWorkbench = false;
    // 设置可能正处于录制状态；关闭后不能留下吞键的全局录制标志。
    if ( std::string_view(ImGui::GetCurrentWindow()->Name)
             .ends_with("###SettingsWindow") )
        ShortcutUtils::setShortcutRecordingActive(false);
    // 设置、辅助窗口和中央标签都在明确关闭边沿捕获布局，而非逐帧保存。
    m_commitLayout = true;
}

/// @brief 侧边页耳连接到所属边界，避免形成遮挡画布的悬浮卡片。
/// @param id 页耳的稳定窗口身份，不随翻译或选中状态变化。
/// @param rect 完整触摸矩形，系统边缘缓冲只绘制而不参与开关命中。
/// @param opened 展开时连接抽屉外沿，收起时连接屏幕或工具栏边界。
/// @details 可见页耳较矮，实际点击和纵向拖动仍保留完整手指高度。
/// 图标文字横排，主题圆角只作用于伸向画布的一端，不创建额外边框。
/// @warning 每帧只借用当前字体并绘制固定图元，不加载资源或分配后台任务。
void MobileWorkspacePresentation::drawHandle(const char* id, MobileRect rect,
                                             bool opened)
{
    const bool left  = opened ? m_model.drawer() == MobileDrawer::Left
                              : std::string_view(id) == "MobileLeftHandle";
    auto       panel = rect;
    if ( !opened ) {
        // 连接条仅用于视觉归属，系统最外缘继续留给 Android 返回导航。
        // 右侧有工具栏时连接到工具栏左边界，而不是穿过按钮画到屏幕外。
        const float connector = 32.0f * m_scale;
        if ( left ) panel.m_x -= connector;
        panel.m_width += connector;
    }
    // 面板不添加自己的背景和内边距，页耳底色仅由下方单个矩形决定。
    // 保持独立窗口层级，抽屉遮罩不应遮住页耳本身。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{});
    if ( beginPanel(id, panel, false) ) {
        auto*        draw = ImGui::GetWindowDrawList();
        const ImVec2 hit{ m_origin.x + rect.m_x, m_origin.y + rect.m_y };
        // 视觉高度与触摸高度分离，小页耳不要求用户精确点中一条细线。
        // 用户放大字号时随完整触摸区一起增高，不能裁掉文字上下边缘。
        const float  inset = std::min(8.0f * m_scale, rect.m_height * .15f);
        const ImVec2 start{ m_origin.x + panel.m_x, hit.y + inset };
        const ImVec2 end{ start.x + panel.m_width,
                          hit.y + rect.m_height - inset };
        const bool   pressed =
            ImGui::IsMouseDown(0) &&
            rect.contains(ImGui::GetIO().MousePos.x - m_origin.x,
                          ImGui::GetIO().MousePos.y - m_origin.y);
        // 底色与圆角都取当前主题，浅色和深色皮肤使用同一侧边形状。
        // 只给内侧端圆角，使外侧边与屏幕或抽屉衔接，不出现四周悬空的胶囊。
        draw->AddRectFilled(
            start,
            end,
            ImGui::GetColorU32(opened || pressed ? ImGuiCol_HeaderActive
                                                 : ImGuiCol_Header),
            ImGui::GetStyle().FrameRounding,
            left ? ImDrawFlags_RoundCornersRight
                 : ImDrawFlags_RoundCornersLeft);
        // 隐藏标签的反馈按钮只负责统一音效和输入 Item，不再绘制第二层卡片。
        // 开关动作仍由纯模型独占；不能在此重复提交一次点击。
        ImGui::SetCursorScreenPos(hit);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4{});
        (void)FeedbackButton("##drawerTab", { rect.m_width, rect.m_height });
        // 透明按钮的样式作用域立即结束，不能影响随后绘制的抽屉业务控件。
        // 页耳不会留下可见按钮边框，也不修改持久化的主题参数。
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar();
        // 图标字体与文字字体分别借用当前皮肤，切换皮肤后不保留旧指针。
        // 组合块在真实命中区内居中，连接条不挤占文字布局宽度。
        auto* iconFont = Config::SkinManager::instance().getFont("pure_icons");
        if ( !iconFont ) iconFont = ImGui::GetFont();
        const char* icon = left ? ICON_MMM_FOLDER_OPEN : ICON_MMM_SLIDERS;
        // 翻译结果借用稳定字符串池，本帧不创建拥有字符串或复制字体资源。
        // 展开与收起共用同一职责文案，身份只依赖固定窗口 ID。
        const auto label = TR(left ? "ui.mobile.resources" : "ui.mobile.tools");
        const auto textSize  = ImGui::CalcTextSize(label.data());
        const float iconSize = 16.0f * m_scale;
        const auto  iconBounds =
            iconFont->CalcTextSizeA(iconSize, rect.m_width, 0, icon);
        // 间隔随内容倍率缩放；文案宽度已经由帧首模型几何预留。
        // 英文和中文都按实际字形宽度居中，不借缩小字号塞进固定宽度。
        const float gap = 6.0f * m_scale;
        const float x =
            hit.x + (rect.m_width - iconBounds.x - gap - textSize.x) * .5f;
        const float centerY = hit.y + rect.m_height * .5f;
        // 使用窗口裁剪约束页耳图元，动画或短屏情况下不盖到其他分区。
        const auto color = ImGui::GetColorU32(ImGuiCol_Text);
        draw->AddText(iconFont,
                      iconSize,
                      { x, centerY - iconBounds.y * .5f },
                      color,
                      icon);
        draw->AddText({ x + iconBounds.x + gap, centerY - textSize.y * .5f },
                      color,
                      label.data());
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

/// @brief 组合类别导航和当前业务管理器，形成联动的两级抽屉。
/// @param manager 管理内容视图的原宿主，借用仅在本帧有效。
/// @param rect 两级抽屉的整体矩形，遮罩判定也使用此同一边界。
/// @details 资源类别选择既有 FloatingManager 子视图，设置由右侧专用入口打开。
/// 关闭抽屉不清空活动类别，下一次打开仍能直接看到原来的内容。
/// @warning 每帧只绘制固定导航项和当前内容，不复制文件树或音轨列表。
void MobileWorkspacePresentation::drawLeftDrawer(UIManager& manager,
                                                 MobileRect rect)
{
    auto* sidebar  = manager.getView<SideBarUI>("SideBarUI");
    auto* floating = manager.getView<FloatingManagerUI>("SideBarManager");
    // 第一级宽度先容纳文字按钮，再增加左右配置留白。
    // 第二级使用整体抽屉的剩余区域，与第一级共享动画位移。
    // 窄屏压缩导航建议宽度，不压缩按钮外侧由用户配置的留白。
    const float railWidth =
        (m_size.x < 600.0f * m_scale ? 64.0f : 76.0f) * m_scale + 2 * m_padding;
    MobileRect rail{
        rect.m_x, rect.m_y, std::min(railWidth, rect.m_width), rect.m_height
    };
    if ( beginPanel("MobileNavigationDrawer", rail) ) {
        const std::array tabs{
            std::pair{ SideBarTab::Search, ICON_MMM_SEARCH },
            std::pair{ SideBarTab::FileExplorer, ICON_MMM_FOLDER_OPEN },
            std::pair{ SideBarTab::AudioExplorer, ICON_MMM_MUSIC },
            std::pair{ SideBarTab::BeatMapExplorer, ICON_MMM_FILE },
            std::pair{ SideBarTab::Collaboration, ICON_MMM_USERS },
            std::pair{ SideBarTab::GalleryDiscussion, ICON_MMM_COMMENT }
        };
        // 类别列表固定且数量有限，不在绘制路径扫描业务视图注册表。
        // 选中状态直接可见，不要求用户通过悬停才能区分入口。
        for ( const auto& [tab, icon] : tabs ) {
            // 和桌面侧栏一样，只在展览会话活动时提供讨论类别。
            if ( tab == SideBarTab::GalleryDiscussion &&
                 !manager.isGalleryDiscussionAvailable() )
                continue;
            const auto label    = TabToShortLabel(tab);
            const bool selected = sidebar && sidebar->getActiveTab() == tab;
            // 切换类别保留其他资源管理器的当前业务选择。
            // 其他类别直接复用已注册的子视图，不重复构造资源管理器。
            ImGui::PushID(static_cast<int>(tab));
            // 分类枚举保证稳定身份，图标或翻译变化不会丢失按下反馈。
            const bool clicked = MobileNavigationButton(
                "category",
                icon,
                label.c_str(),
                { rail.m_width - 2 * m_padding, 56 * m_scale },
                selected);
            ImGui::PopID();
            if ( clicked ) {
                if ( floating && sidebar ) {
                    sidebar->setActiveTab(tab);
                    floating->restoreSubViewState(TabToSubViewId(tab), true);
                }
            }
        }
    }
    ImGui::End();
    m_contentRect = { rect.m_x + rail.m_width + m_gap,
                      rect.m_y,
                      std::max(1.0f, rect.m_width - rail.m_width - m_gap),
                      rect.m_height };
    if ( sidebar && sidebar->getActiveTab() == SideBarTab::FileExplorer ) {
        // 文件页顶部只保留菜单入口，导出、打包等操作展开时才占用弹层空间。
        // 只为入口预留一行，文件树在打开菜单时也不移动。
        const float height =
            mobileFileMenuHeight(
                std::max(1.f, m_contentRect.m_width - 2 * m_padding), m_scale) +
            2 * m_padding;
        auto actionsRect     = m_contentRect;
        actionsRect.m_height = std::min(height, m_contentRect.m_height);
        bool activated       = false;
        if ( beginPanel("MobileFileActions", actionsRect) )
            activated = drawMobileFileMenu(manager, m_scale);
        ImGui::End();
        if ( activated ) {
            // 延迟模态与关闭确认由公共菜单推进，抽屉遮罩不能盖住新窗口。
            m_model.closeDrawer();
            return;
        }
        m_contentRect.m_y += actionsRect.m_height + m_gap;
        m_contentRect.m_height = std::max(
            1.f, m_contentRect.m_height - actionsRect.m_height - m_gap);
    }
    m_drawingDrawer = true;
    // 借用标记仅包围同步 update，公共窗口入口据此应用内容矩形。
    // 业务视图和文件选择状态的所有权仍留在原管理器中。
    if ( floating && floating->isVisible() ) {
        floating->updateAsDrawer(&manager);
    }
    m_drawingDrawer = false;
    // 立刻离开抽屉作用域，随后绘制的弹窗不会错误继承第二级尺寸。
}

/// @brief 通过大面积选中按钮控制辅助编辑窗口的显示状态。
/// @param rect 完整内容矩形，外沿把手不参与面板内部高度分配。
/// @details 标签和底色直接表达状态，不使用悬浮 tooltip 解释开关。
/// 开关属于移动工作区会话，不把每次触摸写入配置文件。
/// 几何变化在下一帧统一计算，避免同帧部分窗口使用旧边界。
/// @warning 用户激活时只改布尔值，连续绘制不执行持久化 I/O。
void MobileWorkspacePresentation::drawRightDrawer(UIManager& manager,
                                                  MobileRect rect)
{
    // 三个开关彼此独立，开关按钮自身始终留在抽屉内。
    // 因此关闭工具栏不会同时移除重新打开它的入口。
    if ( beginPanel("MobileWorkspaceControls", rect) ) {
        // 开关属于显式操作，不利用悬浮、长按或隐蔽的右键菜单来发现。
        // 固定标题与选中底色使用户可以直接判断当前工作区状态。
        // 移动入口和桌面共享语言版本，不在工作区初始化时缓存显示文字。
        // 专用状态句允许不同语言调整词序，不能简单拼接中文冒号和动词。
        ImGui::TextUnformatted(TR_CACHE("ui.mobile.workspace").data());
        // 采用两列紧凑卡片网格排布，使手机横屏一屏即可展示全部面板开关、编辑模式和系统入口。
        // 列宽从当前内容区实时扣除单个横向间距后平分，不硬编码设备分辨率或抽屉像素宽度。
        // 奇数项编辑模式在末尾独占整行宽度，保持左右边界与上方双列按钮完全对齐。
        // 两列布局只用于移动抽屉，桌面菜单不使用这些宽度约束。
        // 较长翻译增加高度而不缩小阅读字号，保持触控目标清晰。
        // 显隐两种状态预留相同高度，点击后不让按钮位置突然跳动。
        // 统一高度保证右列与左列的触摸矩形处于同一行。
        // 不缓存字体测量，语言或字号切换下一帧即可正确刷新。
        // 测量只读取 UI 本地样式，不访问文件或可变会话。
        const float gap      = ImGui::GetStyle().ItemSpacing.x;
        const float availW   = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        const float colWidth = std::max(44.0f * m_scale, (availW - gap) * 0.5f);
        float       rowHeight = 48.0f * m_scale;
        // 两列采用同一实测高度，较长英文开关不能让右列覆盖下一行。
        // 显隐两种文案都参与测量，点击切换时不会产生布局抖动。
        for ( const char* key : { "ui.mobile.toolbar_shown",
                                  "ui.mobile.toolbar_hidden",
                                  "ui.mobile.timing_shown",
                                  "ui.mobile.timing_hidden",
                                  "ui.mobile.preview_shown",
                                  "ui.mobile.preview_hidden",
                                  "ui.mobile.workbench_shown",
                                  "ui.mobile.workbench_hidden",
                                  "ui.edit.professional_mode",
                                  "ui.edit.bms_editing",
                                  "ui.edit.polyline_editing",
                                  "title.settings_manager",
                                  "ui.welcome.title" } )
            rowHeight = std::max(
                rowHeight,
                mobileActionButtonSize(TR(key).data(), { colWidth, rowHeight })
                    .y);
        const ImVec2 halfSize = { colWidth, rowHeight };
        const ImVec2 fullSize = { availW, 48.0f * m_scale };
        // 状态文案与稳定 ID 分开，切换显示状态后仍从同一按钮继续渐暗。
        // 图标表达窗口职责，文字和选中底色共同表达当前开关状态。
        // 隐藏窗口只停止显示，不终止其会话或重新加载谱面资源。
        // 选中底色表达状态，开关不依赖 tooltip 或小型复选框。
        if ( MobileActionButton(
                 "MobileToolbarToggle",
                 ICON_MMM_SLIDERS,
                 m_showToolbar ? TR_CACHE("ui.mobile.toolbar_shown").data()
                               : TR_CACHE("ui.mobile.toolbar_hidden").data(),
                 halfSize,
                 m_showToolbar) )
            m_showToolbar = !m_showToolbar;
        ImGui::SameLine(0.0f, gap);
        if ( MobileActionButton(
                 "MobileTimingToggle",
                 ICON_MMM_CLOCK,
                 m_showTiming ? TR_CACHE("ui.mobile.timing_shown").data()
                              : TR_CACHE("ui.mobile.timing_hidden").data(),
                 halfSize,
                 m_showTiming) )
            m_showTiming = !m_showTiming;
        if ( MobileActionButton(
                 "MobilePreviewToggle",
                 ICON_MMM_EYE,
                 m_showPreview ? TR_CACHE("ui.mobile.preview_shown").data()
                               : TR_CACHE("ui.mobile.preview_hidden").data(),
                 halfSize,
                 m_showPreview) )
            m_showPreview = !m_showPreview;
        ImGui::SameLine(0.0f, gap);
        if ( MobileActionButton(
                 "MobileWorkbenchToggle",
                 ICON_MMM_COPY,
                 m_showWorkbench
                     ? TR_CACHE("ui.mobile.workbench_shown").data()
                     : TR_CACHE("ui.mobile.workbench_hidden").data(),
                 halfSize,
                 m_showWorkbench) )
            m_showWorkbench = !m_showWorkbench;
        const auto& settings =
            Config::AppConfig::instance().getEditorSettings();
        const auto restoreLabel = TR_CACHE("ui.mobile.restore_layout");
        // 旧资源包可能没有新翻译，恢复入口仍须显示可读文案。
        const char* restoreText =
            restoreLabel.view() != "ui.mobile.restore_layout"
                ? restoreLabel.data()
                : (settings.language == "zh_cn" ? "还原布局"
                                                : "Restore Layout");
        // 入口由抽屉提供，所有辅助窗口丢失时仍可进入。
        if ( MobileActionButton("MobileRestoreLayout",
                                ICON_MMM_UNDO,
                                restoreText,
                                fullSize) ) {
            // 沿用抽屉关闭动画及触点拦截，释放事件不能落到重排后的画布。
            m_layoutResetPending = true;
            m_model.closeDrawer();
        }
        // 编辑模式放在抽屉中，复用菜单动作的门禁、配置广播和持久化。
        // 专业模式是全局能力开关，不能与工作台的临时显隐保存在同一配置值。
        // BMS 在普通模式下显示为关闭，但保留用户专业模式下的子偏好。
        // 折线独立于 BMS，不通过一个总开关同时改写两个功能。
        // 动作处理器会在执行时复核能力，表中状态只是本帧显示快照。
        ImGui::Separator();
        const std::array modes{ std::tuple{ "ProfessionalModeToggleAction",
                                            "ui.edit.professional_mode",
                                            ICON_MMM_SLIDERS,
                                            settings.professionalMode,
                                            true },
                                std::tuple{ "BmsEditingToggleAction",
                                            "ui.edit.bms_editing",
                                            ICON_MMM_KEYBOARD,
                                            settings.professionalMode &&
                                                settings.enableBmsEditing,
                                            settings.professionalMode },
                                std::tuple{ "PolylineEditingToggleAction",
                                            "ui.edit.polyline_editing",
                                            ICON_MMM_POLYLINE,
                                            settings.enablePolylineEditing,
                                            true } };
        for ( std::size_t i = 0; i < modes.size(); ++i ) {
            const auto& [id, label, icon, active, enabled] = modes[i];
            // 常驻状态底色用于触摸识别，不以 tooltip 代替开关状态。
            // 按钮 ID 不包含翻译或状态，语言和专业模式变化不会中断反馈。
            // BeginDisabled 只覆盖这一项，不能让 BMS 门禁影响下面的折线入口。
            const ImVec2 modeSize =
                (i + 1 == modes.size() && (modes.size() % 2 == 1)) ? fullSize
                                                                   : halfSize;
            ImGui::BeginDisabled(!enabled);
            if ( MobileActionButton(
                     id, icon, TR(label).data(), modeSize, active) )
                Interaction::executeAction(id, &manager);
            ImGui::EndDisabled();
            if ( i % 2 == 0 && i + 1 < modes.size() )
                ImGui::SameLine(0.0f, gap);
        }
        // 展览与桌面一样在设置入口上方，通过公共窗口入口停靠到移动中心区域。
        // 完整行给展览标题留出可读宽度，避免触摸焦点误落到相邻设置项。
        ImGui::Separator();
        if ( MobileActionButton("MobileGallery",
                                ICON_MMM_GALLERY,
                                TR_CACHE("ui.gallery.title").data(),
                                fullSize) ) {
            // 只收起当前抽屉，进入后的讨论仍从左侧资源分类打开。
            // 不直接切换项目，旧项目保存确认仍由统一窗口流程处理。
            manager.openGalleryWindow();
            m_model.closeDrawer();
        }
        // 匿名浏览展览不需要账号，但个人消息与关系只能从有效登录进入。
        // 两项共用登录判断，注销后不再提交带有旧计数的按钮。
        if ( manager.isCreatorSignedIn() ) {
            // 消息按钮保留整行触摸尺寸；角标采用同一绘制入口，不改变布局。
            const bool open =
                MobileActionButton("MobileGalleryInbox",
                                   ICON_MMM_INBOX,
                                   TR_CACHE("ui.inbox.title").data(),
                                   fullSize);
            // 角标跟随整行按钮的右边界，不按设备方向或屏幕绝对坐标定位。
            // 触摸数字仍由原按钮处理，不再叠加小尺寸热区。
            manager.drawGalleryUnreadBadge();
            if ( open ) {
                manager.openGalleryInbox();
                m_model.closeDrawer();
            }
            // 申请数来自与桌面相同的后台关系表，抽屉展开不单独发起查询。
            // 同步响应晚于关闭时，下次打开仍可读取更新后的快照。
            const bool openFriends =
                MobileActionButton("MobileCreatorFriends",
                                   ICON_MMM_USERS,
                                   TR_CACHE("ui.friends.title").data(),
                                   fullSize);
            // 绘制气泡后才执行导航，抽屉切换可能改变当前控件的坐标系。
            // 在入口右上角预留的空间内显示数字，不因申请增加而改变触摸布局。
            manager.drawFriendRequestBadge();
            if ( openFriends ) {
                // 只有确认或拒绝后的联系人回执才改变待办，关闭抽屉不作已读。
                manager.openCreatorFriends();
                m_model.closeDrawer();
            }
        }
        // 设置和欢迎页共用一行，保留既有触摸入口位置。
        if ( MobileActionButton("MobileSettings",
                                ICON_MMM_COG,
                                TR_CACHE("title.settings_manager").data(),
                                halfSize) ) {
            manager.openSettingsWindow(Event::SettingsTab::Software);
            m_model.closeDrawer();
        }
        ImGui::SameLine(0.0f, gap);
        // 欢迎标签关闭后仍有纯触屏重开入口，不要求重启或使用桌面菜单。
        if ( MobileActionButton("MobileWelcome",
                                ICON_MMM_BOOK,
                                TR_CACHE("ui.welcome.title").data(),
                                halfSize) ) {
            manager.openWelcome();
            m_model.closeDrawer();
        }
        // 移动分组在自己的实现中布局，只借用公共业务动作，不包含桌面菜单头。
        // 新工具激活后先解除抽屉遮罩，下一帧由动作持有者显示其窗口。
        ImGui::Separator();
        if ( drawMobileDrawerMenus(manager, m_scale) ) m_model.closeDrawer();
    }
    ImGui::End();
}

/// @brief 专属触摸工作台复用公共动作，剪贴板与撤销历史仍由原编辑命令维护。
/// @details 只随主画布选中状态提交，不把欢迎、设置和音频页当作编辑目标。
/// @warning 每帧只绘制固定数量按钮；不读取会话锁、文件或可变谱面容器。
void MobileWorkspacePresentation::drawWorkbench(UIManager& manager)
{
    const std::string title =
        TR_CACHE("ui.mobile.workbench").toString() + "###MobileWorkbench";
    // 工具区保留标签，可拖动布局或长按关闭；右侧抽屉始终提供重新打开入口。
    // 固定身份继续用于停靠与恢复，切换语言只更改可见标题。
    // 窗口只提供滚动和裁剪，按钮布局完全交给移动工作台实现。
    // 主区标签选择决定是否调用本函数，后台活动谱面不能自行拉回工作台。
    const bool opened = beginWindow("MobileWorkbench", title, nullptr, 0);
    if ( opened ) drawMobileWorkbench(manager, m_scale);
    // Begin 即使被遮住也必须配对结束，不能把按钮裁剪传播到主画布。
    ImGui::End();
}

/// @brief 绘制独立的触摸工具条，工具语义由既有命令通道解释。
/// @param manager 提供当前工具权威状态，不以按钮最近点击代替业务状态。
/// @details 工具高亮从应用服务读取，不以按钮上次点击结果冒充权威状态。
/// 每个按钮保持方形倾向，同时为中文标签保留实际测量出的宽度。
/// 外框宽度包含配置留白，不能只给按钮分配宽度导致边缘裁切。
/// @warning 每帧只读稳定服务观察指针，点击时投递低频编辑命令。
void MobileWorkspacePresentation::drawToolbar(UIManager& manager)
{
    // 工具条与宿主共享上下边界，右侧也不再额外缩进一个窗口间距。
    // 按钮周围的可配置留白仍由工具条内部 padding 提供。
    MobileRect rect{ m_size.x - m_toolbarWidth, 0, m_toolbarWidth, m_size.y };
    if ( beginPanel("MobileTouchToolbar", rect) ) {
        // 基础工具只组合公共命令，原有工具实现仍掌管选取和物件修改。
        // 此处不复制编辑器手势状态机，也不模拟键盘快捷键。
        const std::array tools{
            std::pair{ TR_CACHE("ui.toolbar.short.marquee").data(),
                       Logic::EditTool::Marquee },
            std::pair{ TR_CACHE("ui.toolbar.short.draw").data(),
                       Logic::EditTool::Draw }
        };
        const auto* service = manager.getEditorApplicationService();
        // 图标沿用桌面工具的语义，文字常驻，触摸用户无需猜测图形含义。
        // 选择工具统一承接物件/子物件拖动与空白框选，触屏端不再保留抓取入口。
        // 工具和图标一一对应，避免同值兼容别名产生重复按钮与 ImGui ID。
        const std::array icons{ ICON_MMM_SQUARE_SELECT, ICON_MMM_PEN };
        // 图标顺序与固定工具表对应，不能依据当前工具名称动态查找字体资源。
        std::size_t index = 0;
        // 服务尚未绑定时不显示虚假的选中工具，点击仍走统一命令路由。
        for ( const auto& [label, tool] : tools ) {
            // 工具枚举提供稳定作用域，标签只是显示值，不参与操作语义。
            // 语言变化不会重置正在播放的按钮反馈或改变命令目标。
            ImGui::PushID(static_cast<int>(tool));
            if ( MobileNavigationButton(
                     "tool",
                     icons[index],
                     label,
                     { ImGui::GetContentRegionAvail().x, 52 * m_scale },
                     service && service->currentTool() == tool) )
                MenuUtil::dispatchCommand(Logic::CmdChangeTool{ tool });
            ImGui::PopID();
            ++index;
        }
        // 与桌面相同，参数组贴底；空间不足时只保留组间空白而不覆盖工具。
        // 使用真实字号和主题间距计算，按钮不会因旋转或美化配置改变而重叠。
        const float height = std::max(
            52.0f * m_scale, ImGui::GetFontSize() * 2 + 12.0f * m_scale);
        const float groupHeight =
            height * 5 + ImGui::GetStyle().ItemSpacing.y * 4;
        ImGui::SetCursorPosY(
            ImGui::GetCursorPosY() +
            std::max(height * .5f,
                     ImGui::GetContentRegionAvail().y - groupHeight));
        // 两组仍共用滚动区，短屏能从空白处拖动到最末的缩放按钮。
        m_playbackControls.drawButtons(ImGui::GetContentRegionAvail().x,
                                       m_scale);
    }
    ImGui::End();
}

/// @brief 用移动端自己的确认窗口表达退出意图，不复用桌面菜单布局。
/// @details 窗口没有原生 X，只有继续编辑或确认退出两种明确结果。
/// 确认前不发送关闭命令，返回手势也不会直接结束原生线程。
/// 取消会保留业务视图与当前编辑会话，下一次手势可以重新操作。
/// @warning 打开时仅绘制固定内容；实际退出由正常窗口生命周期处理。
void MobileWorkspacePresentation::drawExitConfirmation()
{
    // 模型拥有是否退出的意图，ImGui Popup 仅承担这一状态的显示。
    // 业务退出事件必须等确认按钮，不根据 Popup 是否消失推断同意。
    // 标题通过 ### 固定内部身份，已打开时切换语言也不新建第二个确认框。
    // 提示与两个操作均实时读取当前语言，取消和退出仍由原模型解释。
    if ( m_model.exitConfirmation() )
        ImGui::OpenPopup((TR_CACHE("ui.exit.confirm_title").toString() +
                          "###MobileExitConfirmation")
                             .c_str());
    // 确认窗口按当前安全区居中，旋转后仍保留屏幕边距。
    // 不缓存上一次方向的像素位置，防止按钮落到屏幕之外。
    const auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(
        { viewport->WorkPos.x + viewport->WorkSize.x * .5f,
          viewport->WorkPos.y + viewport->WorkSize.y * .5f },
        ImGuiCond_Always,
        { .5f, .5f });
    ImGui::SetNextWindowSize(
        { std::min(420.0f * m_scale, viewport->WorkSize.x * .9f), 0 });
    if ( ImGui::BeginPopupModal(
             (TR_CACHE("ui.exit.confirm_title").toString() +
              "###MobileExitConfirmation")
                 .c_str(),
             nullptr,
             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove) ) {
        // 再次返回可以撤销退出意图，但不能让 ImGui 留下无状态的模态窗口。
        // 再次系统返回已经取消模型状态时，同帧结束真正的 ImGui 模态。
        // 这里不能继续提交确认按钮，否则同一次返回可能留下第二个退出入口。
        if ( !m_model.exitConfirmation() ) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        // 退出必须由独立确认按钮完成；手势、遮罩点击均不能直接终止进程。
        ImGui::TextWrapped("%s", TR_CACHE("ui.mobile.exit_message").data());
        ImGui::Dummy({ 0, 12 * m_scale });
        if ( MobileActionButton("cancelExit",
                                ICON_MMM_ARROW_LEFT,
                                TR_CACHE("ui.mobile.continue_editing").data(),
                                { -1, 56 * m_scale }) ) {
            m_model.finishExitConfirmation(false);
            ImGui::CloseCurrentPopup();
        }
        if ( MobileActionButton("confirmExit",
                                ICON_MMM_CLOSE,
                                TR_CACHE("ui.exit.confirm_title").data(),
                                { -1, 56 * m_scale }) ) {
            m_model.finishExitConfirmation(true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

/// @brief 按背景、遮罩、抽屉、确认层的顺序完成移动帧组合。
/// @param manager 当前 UI 宿主，业务子视图仍由其统一持有和销毁。
/// @details 更高层业务模态存在时不重新提升抽屉，保留其输入优先级。
/// 原始画布输入和 ImGui 窗口层级共同阻挡，不能仅依赖视觉暗化。
/// 返回事件只在确认后消费一次，避免下一帧重复发送应用关闭命令。
/// @warning 每帧固定数量面板与状态检查，不执行文件、网络或跨线程等待。
void MobileWorkspacePresentation::endFrame(UIManager& manager)
{
    // 此时公共生命周期和工作区初始化已完成，不会覆盖刚恢复的客户端选择。
    // 只保留一次待恢复意图；视图尚未注册时留待下一帧，不用等待或重复创建。
    if ( m_restoreResourceTab > 0 ) {
        auto* sidebar  = manager.getView<SideBarUI>("SideBarUI");
        auto* floating = manager.getView<FloatingManagerUI>("SideBarManager");
        if ( sidebar && floating ) {
            const auto tab = static_cast<SideBarTab>(m_restoreResourceTab);
            sidebar->setActiveTab(tab);
            floating->restoreSubViewState(TabToSubViewId(tab), true);
            m_restoreResourceTab = 0;
        }
    }
    // 移动外壳不绘制桌面侧栏，因此在抽屉绘制前同步临时讨论的选中状态。
    if ( auto* sidebar = manager.getView<SideBarUI>("SideBarUI") ) {
        sidebar->syncGalleryDiscussion(manager);
    }
    // 业务模态拥有比抽屉更高的优先级，文件选择与确认流程不受外壳干扰。
    // 遮罩不是装饰效果，它和原始输入守卫一起建立明确的输入归属。
    const bool popup = ImGui::GetTopMostPopupModal() != nullptr;
    // 外壳面板使用同一内边距作用域，所有路径最后统一弹出样式。
    // 遮罩和内容按提交顺序叠放，但不会使用前景绘制覆盖业务弹窗。
    // 关闭动画结束前继续保留遮罩，避免抽屉还可见时背景先收到输入。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2{ m_padding, m_padding });
    // 业务模态由抽屉内的文件／音频面板提交，模态存在时仍须推进其宿主。
    // ImGui 自身阻挡背景输入；隐藏整个宿主会使确认框下一帧因未提交而消失。
    // 只省略外壳遮罩和握柄，不撤掉面板、输入字段及确认操作的生命周期。
    if ( m_model.drawer() != MobileDrawer::None ) {
        // 遮罩窗口占据背景输入层，原始画布输入另由模型守卫共同阻挡。
        if ( !popup ) {
            ImGui::PushStyleColor(ImGuiCol_WindowBg,
                                  ImVec4{ 0, 0, 0, .42f * m_model.fraction() });
            beginPanel("MobileDrawerScrim", { 0, 0, m_size.x, m_size.y });
            ImGui::End();
            ImGui::PopStyleColor();
        }
        const auto rect = m_model.drawerRect();
        // 面板内容用满高度，外沿把手单独叠加，不再扣除顶部收起条。
        if ( m_model.drawer() == MobileDrawer::Left )
            drawLeftDrawer(manager, rect);
        else
            drawRightDrawer(manager, rect);
        if ( !popup )
            drawHandle("MobileDrawerGrip", m_model.drawerGrip(), true);
        // 外沿把手与抽屉共享展开比例，内容区域不因把手显隐改变宽高。
        // 普通弹层仍由 ImGui 保持在上方，握柄不会抢占其输入。
    }
    if ( !popup && m_model.drawer() == MobileDrawer::None ) {
        drawHandle("MobileLeftHandle", m_model.leftHandle());
        drawHandle("MobileRightHandle", m_model.rightHandle());
    }
    // 参数弹层在所有边缘面板结束后提交，保持独立的裁剪区和输入优先级。
    m_playbackControls.drawPopup(manager, m_scale, m_showToolbar);
    // 共享的工具内容在主布局之后推进，入口来自工作台，不运行桌面工具条。
    // 主界面拥有工具对象；移动入口只借用，不能通过注册第二个 ToolbarView 获取。
    // 在抽屉和业务窗口之后提交，工具内容不继承工作台的窄矩形裁剪。
    // 外壳隐藏时仍推进关闭分支，以便保存未完成连续编辑的最终值。
    // 观察指针在当前帧重新获取，不跨越主界面的销毁和重建。
    // 弹出列表的触点会暂时阻挡背景输入，但不能因此关闭它的父工具窗口。
    // 工具可见性只跟随实际抽屉／退出确认，不复用含释放保护的输入门禁。
    // 下拉选项与取色器继续独占触点，画布仍由原来的输入门禁保护。
    if ( auto* toolbar = [&]() -> ToolbarView* {
             auto* dock = manager.getView<MainDockSpaceUI>("MainDockSpaceUI");
             return dock ? &dock->toolbarView() : nullptr;
         }() )
        toolbar->renderMobileTools(&manager,
                                   m_scale,
                                   m_showWorkbench &&
                                       m_dock.isMainCanvasSelected() &&
                                       m_model.drawer() == MobileDrawer::None &&
                                       !m_model.exitConfirmation());
    drawExitConfirmation();
    m_touchScroll.endFrame();
    m_dock.finishFrame();
    ImGui::PopStyleVar();
    // 普通帧和拖动中不保存；松手读取最终比例，也覆盖原生分隔条拖动。
    const bool commitLayout = std::exchange(m_commitLayout, false);
    // 点击还原的释放帧仍是旧拓扑，等下一帧重建后再保存。
    if ( !m_layoutResetPending && (ImGui::IsMouseReleased(0) || commitLayout) )
        saveLayout(manager);
    // 确认只发布既有窗口命令，继续走工程收尾和资源销毁流程。
    // 不调用进程终止、Activity.finish 或跨线程 join 来模拟退出。
    if ( m_model.takeExitRequest() ) {
        // 请求经过现有关闭处理器，项目保存与线程停止继续由原生命周期负责。
        Event::GLFWNativeEvent request;
        request.type = Event::NativeEventType::GLFW_CLOSE_WINDOW;
        Event::EventBus::instance().publish(request);
    }
    // 与 beginFrame 的表格样式配对，抽屉和公共模态均已完成绘制。
    ImGui::PopStyleVar();
    m_frameManager = nullptr;
}

/// @brief 将当前移动布局按值冻结，配置层仅在实际变化时发布后台请求。
/// @details 活动标签和宽度取原生树的最终值，把手取归一化位置。
/// 不保存抽屉开合动画，重启始终从清晰的双把手入口开始。
/// @warning 仅由明确交互边沿调用；不得移入逐帧或连续触点更新路径。
void MobileWorkspacePresentation::saveLayout(UIManager& manager)
{
    auto& app   = Config::AppConfig::instance();
    auto  value = app.getMobileWorkspaceSettings();
    // 从上次提交副本开始，未显示的分区与未匹配的旧标签不会被零值覆盖。
    // 配置层再以值比较去重，无布局变化的普通点击不产生完整保存请求。
    value.m_toolbar     = m_showToolbar;
    value.m_timing      = m_showTiming;
    value.m_preview     = m_showPreview;
    value.m_workbench   = m_showWorkbench;
    value.m_leftCenter  = m_model.leftHandleCenter();
    value.m_rightCenter = m_model.rightHandleCenter();
    // 保留旧配置字段以兼容存档，新的完整标签不再恢复隐藏细线状态。
    // 纵向位置仍分别保存，不记录开合动画或未结束的触点。
    value.m_leftHandleDocked  = false;
    value.m_rightHandleDocked = false;
    m_dock.capture(value.m_timingRatio,
                   value.m_previewRatio,
                   value.m_selectedTab,
                   &value.m_workbenchRatio);
    const auto* settings = manager.getView<IUIView>("SettingsWindow");
    // 原生返回可能刚关闭设置页，读取业务开关而非上一帧可见窗口缓存。
    value.m_settingsOpen = settings && settings->isOpen();
    if ( const auto* sidebar = manager.getView<SideBarUI>("SideBarUI") )
        value.m_resourceTab = static_cast<int>(sidebar->getActiveTab());
    app.saveMobileWorkspaceSettings(value);
}
}  // namespace

/// @brief Android 目标唯一的平台外壳工厂，与桌面工厂不同时链接。
/// @details 将创建与选择策略移到构建边界，业务视图无需散布平台宏。
/// @return 由 UIManager 独占的长生命周期外壳实例。
std::unique_ptr<IWorkspacePresentation> createWorkspacePresentation()
{
    // 创建发生在 UIManager 初始化期；后续帧只复用模型和窗口存储。
    // 工厂定义只链接一次，不依赖运行时平台枚举或 Android 宏分支。
    // 移动选择器在所有业务视图创建前安装，不在键盘动画中替换对象。
    installMobileFileDialog();
    return std::make_unique<MobileWorkspacePresentation>();
}
}  // namespace MMM::UI
