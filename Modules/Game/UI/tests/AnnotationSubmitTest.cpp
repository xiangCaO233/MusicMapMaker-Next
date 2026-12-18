/// @file AnnotationSubmitTest.cpp
/// @brief 用真实批注弹窗、输入队列与会话命令验证回车提交，不模拟保存回调。
/// @details 交互谱面驻留内存，展览入口文件位于测试配置目录，不访问线上服务。
/// @par 输入与持久化边界
/// - 字符必须由正式输入队列写入控件，测试不得预填 action 私有缓冲。
/// - 换行后检查真实谱面仍为空，排除任何提前保存。
/// - 提交后核对完整正文，不能只以弹窗关闭或批注数量判断成功。
/// - 两种提交偏好分别与主回车、小键盘回车组合，互不借用结果。
/// - 不启动引擎线程，会话仅在每帧末尾显式执行正常命令队列。
/// - 权限和身份在正文有效后改变，保证门禁测试不被空正文掩盖。
/// - 配置仅在隔离进程中改变，退出不调用 AppConfig 保存入口。
/// @par 展览场景
/// - 普通谱上已经输入的正文在权限变化后仍归原会话持有，不能作为评论发出。
/// - 直接在展览原谱上发起的动作只负责请求远端编辑器，不预写本机模型。
/// - 独立创建项目和编辑会话，按先关会话再关项目的实际生命周期释放资源。
/// - 只观察公开动作与模型结果，不依赖工具窗口内部的静态字段或控件 ID。
#include "common/LogicCommands.h"
#include "config/AppConfig.h"
#include "config/AppPaths.h"
#include "config/EditorConfig.h"
#include "config/EditorSettings.h"
#include "config/skin/translation/Translation.h"
#include "event/core/EventBus.h"
#include "event/project/GalleryCanvasAnnotationRequestedEvent.h"
#include "log/colorful-log.h"
#include "logic/BeatmapSession.h"
#include "logic/EditorEngine.h"
#include "logic/GalleryAccess.h"
#include "logic/ProjectController.h"
#include "logic/ProjectMediaService.h"
#include "logic/ProjectTypes.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/annotation/BeatmapAnnotation.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/beatmap/BeatmapMutationObserver.h"
#include "mmm/editor/ProjectMediaRead.h"
#include "mmm/metadata/MapMetadata.h"
#include "ui/imgui/menu/MainMenuTypes.h"
#include "ui/imgui/menu/actions/MainMenuEditActions.h"
#include "ui/imgui/menu/actions/MainMenuFileActions.h"
#include "ui/imgui/menu/actions/MainMenuToolsActions.h"
#include "ui/imgui/menu/interfaces/IMainMenuItemActionHandler.h"
#include "ui/imgui/status/IStatusMessageSink.h"
#include "ui/interaction/EditorActivityInput.h"
#include "ui/interaction/EditorInteraction.h"
#include "ui/utils/UIWidgetUtils.h"
#include <chrono>
#include <filesystem>
#include <imgui.h>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace
{
/// @brief 弹窗上下文需要状态接口，测试不向实际应用发布消息。
struct Sink final : MMM::UI::IStatusMessageSink {
    /// @brief 忽略测试进程内的临时状态，不访问日志以外的输出设备。
    /// @param message 测试不展示的状态文本，按值接收后直接释放。
    /// @param durationSeconds 不使用真实墙钟计时，保持 CPU 帧完全可重复。
    void showStatusMessage(std::string message, float durationSeconds) override
    {
    }
};

/// @brief 每个场景独占 CPU ImGui 上下文和一个实际谱面会话。
/// @details 输入全部进入正式 action，只有 update 才把排队命令应用到谱面。
struct Fixture {
    /// @brief 比菜单上下文活得更久，避免借用失效。
    Sink m_sink;
    /// @brief 与主菜单相同的依赖，不安装测试专用的输入或命令代理。
    MMM::UI::MainMenuContext m_context{ m_sink };
    /// @brief 内存谱面，检查的是命令处理后的真实批注记录。
    std::shared_ptr<MMM::BeatMap> m_map = std::make_shared<MMM::BeatMap>();
    /// @brief 当前测试的命令接收端，不与引擎后台循环并发运行。
    std::shared_ptr<MMM::Logic::BeatmapSession> m_session;
    /// @brief 正式批注动作，不创建测试专用的保存或键盘处理器。
    std::unique_ptr<MMM::UI::IMainMenuItemActionHandler> m_action;
    /// @brief 只关闭本测试创建的会话，不保存工作区。
    int m_index{};
    /// @brief 从真实 ImGui 弹窗状态读取，不使用 action 私有标记。
    bool m_open{};
    /// @brief 该帧的生产路径是否上报了有效撰写操作。
    bool m_activity{};

    /// @brief 创建一个真实可选物件，并通过正常载图建立稳定批注目标。
    /// @param openLocal 是否在普通会话阶段先打开编辑弹窗。
    explicit Fixture(bool openLocal = true)
    {
        // 各场景重新创建上下文，上一弹窗的焦点和输入边沿不能污染下一场景。
        // 默认字体只计算 CPU 几何，不创建平台窗口或上传纹理。
        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        // 不继承用户工作区；事件一次消费使每个按下和抬起精确对应测试帧。
        io.IniFilename                  = nullptr;
        io.ConfigInputTrickleEventQueue = false;
        io.DisplaySize                  = { 1200, 900 };
        io.DeltaTime                    = .02f;
        unsigned char* pixels{};
        int            w{}, h{};
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
        // 静音只影响反馈，实际控件和业务命令均保留。
        MMM::UI::SetInteractionFeedbackEnabled(false);
        MMM::UI::Interaction::synchronizeProfile("classic-desktop", true);
        MMM::UI::Interaction::synchronizeProfile("classic-desktop", true);
        // 普通单键避开折线子项选择；固定时间用于产生稳定物件目标。
        // sync 先建立源模型引用，正式载入才能同时生成 ECS 和持久化身份。
        auto& note       = m_map->m_noteData.notes.emplace_back();
        note.m_timestamp = 1000;
        note.m_track     = 0;
        m_map->sync();
        auto& engine = MMM::Logic::EditorEngine::instance();
        // 显式切换到当前会话，避免上一场景关闭后产生的 Logo 占位成为目标。
        m_index = engine.createSession(m_map, "Annotation submit");
        engine.setActiveSessionIndex(m_index);
        m_session = engine.getActiveSession();
        // 初始化队列先于选择；不能让后续 CmdLoadBeatmap 清掉测试目标。
        m_session->update(0, engine.getEditorConfig(), true);
        // 通过正式全选命令建立交互组件与选择索引，不能假设加载器预先创建它们。
        // 夹具只有一个物件，全轨道区消除了未提供鼠标悬浮轨道时的区域歧义。
        engine.pushCommand(MMM::Logic::CmdSelectAll{
            MMM::Logic::SelectAllScope::AllTrackAreas });
        m_session->update(0, engine.getEditorConfig(), true);
        m_action = MMM::UI::createAddSelectedObjectAnnotationAction();
        // 首帧先建立宿主作用域，OpenPopup 随后在与绘制相同的 ID 栈里执行。
        frame();
        // 用户打开动作后多推进一帧，让正常的默认键盘焦点协议完成。
        frame(openLocal);
        frame();
    }

    /// @brief 清理局部 UI 和会话，禁止把工作区或谱面写到磁盘。
    ~Fixture()
    {
        // 动作先于 ImGui 上下文销毁，避免其跨帧状态借用已释放的输入对象。
        // false 禁止关闭会话时刷新项目工作区，夹具不创建任何用户文件。
        m_action.reset();
        MMM::Logic::EditorEngine::instance().closeSession(m_index, false);
        m_session.reset();
        ImGui::DestroyContext();
    }

    /// @brief 输入帧只绘制生产弹窗，结束后处理真实会话命令队列。
    /// @param open 是否模拟用户从菜单执行一次添加批注动作。
    /// @warning 测试固定推进单帧，不使用 sleep 或后台更新线程。
    void frame(bool open = false)
    {
        // 不直接调用批注保存函数，菜单动作自行解析目标、作者和变更权限。
        // 创建与关闭弹窗由 action 完成，测试只读取公开的弹层状态。
        ImGui::NewFrame();
        MMM::UI::EditorActivity::beginFrame(true);
        ImGui::Begin("AnnotationTestHost");
        if ( open ) m_action->execute(m_context, {});
        m_action->renderDeferred(m_context);
        m_open = ImGui::IsPopupOpen(
            TR("ui.edit.add_selected_annotation.title").data());
        ImGui::End();
        ImGui::EndFrame();
        m_activity = MMM::UI::EditorActivity::finishFrame();
        // 只有正式 UI 提交了命令，正文才会出现在实际 BeatMap 的批注列表中。
        m_session->update(
            0, MMM::Logic::EditorEngine::instance().getEditorConfig(), true);
    }

    /// @brief 文本由输入队列进入正文，不能直接改写 action 的缓冲区。
    /// @param text 当前帧输入的 UTF-8 字符，生命周期覆盖立即入队。
    void type(const char* text)
    {
        // 队列消费由下一次 NewFrame 驱动，焦点错误会导致正文丢失并使对照失败。
        ImGui::GetIO().AddInputCharactersUTF8(text);
        frame();
    }

    /// @brief 注入一次完整按下和抬起，支持主回车和小键盘回车。
    /// @param shift 同一帧是否按下 Shift 修饰键。
    /// @param keypad 为真时使用小键盘回车，否则使用主回车。
    void enter(bool shift, bool keypad = false)
    {
        auto&      io  = ImGui::GetIO();
        const auto key = keypad ? ImGuiKey_KeypadEnter : ImGuiKey_Enter;
        // 同一帧提交修饰键和主键，保持与平台后端一致的组合语义。
        io.AddKeyEvent(ImGuiMod_Shift, shift);
        io.AddKeyEvent(key, true);
        frame();
        // 松开帧再次经过弹窗路由，检查关闭后不会重复保存或穿透。
        io.AddKeyEvent(key, false);
        io.AddKeyEvent(ImGuiMod_Shift, false);
        frame();
    }
};

/// @brief 两种设置都必须让另一组合换行，确认组合只添加一次完整正文。
/// @param shiftSubmit 选择普通 Enter 或 Shift+Enter 为确认组合。
/// @param keypad 使用与主回车等价的小键盘回车。
/// @return 真正保存的批注内容、目标和作者正确，且弹窗关闭时为真。
bool submission(bool shiftSubmit, bool keypad)
{
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    settings.annotationSubmitWithShiftEnter = shiftSubmit;
    settings.defaultCreator                 = "SubmitTest";
    Fixture f;
    // 必须真的打开模态；直接保存空载荷不能替代弹窗输入路径。
    if ( !f.m_open ) {
        // 打开失败单独诊断，不能把没有正文框的结果解释成权限拒绝成功。
        // 同时记录选择数，区分夹具没有选区和模态本身没有出现。
        XERROR("Annotation popup not open: shift={}, keypad={}, selected={}",
               shiftSubmit,
               keypad,
               f.m_session->getContext().selectedNoteEntities.size());
        return false;
    }
    // 聚焦正文的空闲帧不应报告活动，字符和纯光标移动则应分别报告。
    // 控件自动取得焦点时不会通过方向键或编辑结果路径。
    // 先测试焦点后的空白帧，避免以始终为真掩盖后续用例。
    if ( f.m_activity ) return false;
    f.type("First");
    if ( !f.m_activity ) return false;
    // 注入物理方向键；正文字符不变，但输入已经归属于批注框。
    // 紧接的空批注列表保证光标移动未被错解成提交。
    auto& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_LeftArrow, true);
    f.frame();
    if ( !f.m_activity || !f.m_map->m_annotations.empty() ) return false;

    // 将插入点移回末尾以复用下面原有的逐字保存断言。
    io.AddKeyEvent(ImGuiKey_LeftArrow, false);
    io.AddKeyEvent(ImGuiKey_End, true);
    f.frame();
    io.AddKeyEvent(ImGuiKey_End, false);
    f.frame();
    if ( f.m_activity ) return false;
    f.enter(!shiftSubmit, keypad);
    // 换行必须留在草稿，不能提前生成任何批注或关闭窗口。
    if ( !f.m_open || !f.m_map->m_annotations.empty() ) {
        // 新增记录或弹窗提前关闭都表示换行被错误当成提交。
        // 两个条件独立检查，不能接受关闭弹窗却丢失正文的假成功。
        XERROR(
            "Annotation newline submitted: shift={}, keypad={}, open={}, "
            "count={}",
            shiftSubmit,
            keypad,
            f.m_open,
            f.m_map->m_annotations.size());
        return false;
    }
    f.type("Second");
    // 第二行只能通过先前的换行留在草稿中，提交时不能额外附加尾部换行。
    f.enter(shiftSubmit, keypad);
    // 同时检查唯一数量与内容，避免把插入多余换行的提交误判为成功。
    if ( f.m_open || f.m_map->m_annotations.size() != 1 ) {
        // 正常提交既要产生一条记录，也要关闭输入事务，防止长按重复添加。
        // 保留模式与回车来源诊断，避免主键成功掩盖小键盘路径失效。
        XERROR(
            "Annotation submit failed: shift={}, keypad={}, open={}, count={}",
            shiftSubmit,
            keypad,
            f.m_open,
            f.m_map->m_annotations.size());
        return false;
    }
    const auto& saved = f.m_map->m_annotations.front();
    // 目标类别检查防止误走独立时间戳批注路径而让物件批注仍未修好。
    return saved.m_content == "First\nSecond" &&
           saved.m_author == "SubmitTest" &&
           saved.m_targetKind ==
               MMM::BeatmapAnnotationTargetKind::PLAYER_OBJECT;
}

/// @brief 空正文、空作者和禁止批注权限都不能被键盘提交绕过。
/// @return 三类门禁均保留弹窗且没有写入谱面时为真。
bool rejectedSubmissions()
{
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    settings.annotationSubmitWithShiftEnter = false;
    settings.defaultCreator                 = "SubmitTest";
    Fixture f;
    f.enter(false);
    if ( !f.m_open || !f.m_map->m_annotations.empty() ) return false;
    // 正文有效后单独关闭身份与权限，排除空正文掩盖其他门禁缺失。
    f.type("Draft");
    settings.defaultCreator.clear();
    // 清除作者发生在弹窗打开之后，提交必须读取本帧身份而非打开时缓存。
    f.enter(false);
    if ( !f.m_open || !f.m_map->m_annotations.empty() ) return false;
    settings.defaultCreator = "SubmitTest";
    // 恢复身份后单独撤销权限，确认键和可见按钮必须共用这一安全边界。
    f.m_session->setCollaborationAllowedMutationFlags(
        MMM::BeatmapMutationFlags::None);
    f.enter(false);
    return f.m_open && f.m_map->m_annotations.empty();
}
/// @brief 原谱权限变化必须保留弹窗草稿，不能关闭后丢弃命令。
/// @return 权限收紧后仍停留在表单且模型没有新增批注时为真。
/// @details 测试权限在正文有效后发生变化，空输入不会掩盖误关窗。
/// 模型无新增且弹窗保持打开共同证明用户没有看到虚假的提交完成。
/// 不安装网络消费者，不产生线上批注或要求账号登录。
bool galleryReadOnlySubmission()
{
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    settings.annotationSubmitWithShiftEnter = false;
    settings.defaultCreator                 = "SubmitTest";
    Fixture f;
    f.type("Gallery draft");
    // 使用生产只读入口，覆盖输入完成后权限变化的提交边界。
    // 拦截必须发生在关窗之前；模型为空本身不能证明草稿没有被吞掉。
    // 只读会话仍允许播放和浏览，本场景只约束本地批注提交。
    f.m_session->makeGalleryReadOnly();
    f.enter(false);
    return f.m_open && f.m_map->m_annotations.empty();
}

/// @brief 草稿不跟随活动标签移动，回到原会话后仍可正常提交原内容。
/// @return 第二会话无批注且原会话收到完整草稿时为真。
/// @details 两个标签都使用真实生产 Session，不替换命令派发器。
/// 临时切换活动标签后确认不能把原草稿提交到第二个标签。
/// 返回时正文必须逐字相同，单纯保持弹窗打开不足以证明草稿被保留。
bool draftSessionIdentity()
{
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    settings.annotationSubmitWithShiftEnter = false;
    settings.defaultCreator                 = "SubmitTest";
    Fixture f;
    f.type("Keep original draft");
    // 第二个会话用独立的模型和命令队列。切走后按键仍送达原来的模态框，
    // 可以区分弹窗跨帧存在和当前标签拥有提交权限这两个条件。
    auto& engine                         = MMM::Logic::EditorEngine::instance();
    auto  other                          = std::make_shared<MMM::BeatMap>();
    other->m_baseMapMetadata.track_count = 4;
    const auto index = engine.createSession(other, "Other annotation source");
    engine.setActiveSessionIndex(index);
    // 两份 Registry 允许出现同值 entity，因此必须依靠会话身份而非整数目标。
    const auto otherSession = engine.getActiveSession();
    otherSession->update(0, engine.getEditorConfig(), true);
    f.enter(false);
    // 先核对错误目标没有写入，再恢复原标签。只检查最后的原标签会漏掉误提交。
    const bool isolated = f.m_open && other->m_annotations.empty();
    // 焦点恢复走公开引擎接口，表单下一帧读取原所有者后恢复正常输入。
    // 不通过私有缓冲重新填正文，因此丢草稿会使后面的内容断言失败。
    engine.setActiveSessionIndex(f.m_index);
    f.frame();
    // 自动聚焦的请求和控件取得键盘焦点分属两帧，与首次打开的准备顺序相同。
    f.frame();
    f.enter(false);
    const bool restored =
        !f.m_open && f.m_map->m_annotations.size() == 1 &&
        f.m_map->m_annotations.front().m_content == "Keep original draft";
    // 移除额外标签时保留夹具来源，避免析构时访问已重排索引。
    engine.closeSession(index, false);
    engine.setActiveSessionIndex(f.m_index);
    // 分开记录两阶段结果，最终成功不能掩盖切换期间曾经写错目标。
    // 打印两个阶段而不记录用户输入，区分误关弹窗、重复提交和草稿未恢复。
    if ( !isolated || !restored )
        XERROR("Annotation draft isolated={} restored={} open={} count={}",
               isolated,
               restored,
               f.m_open,
               f.m_map->m_annotations.size());
    return isolated && restored;
}
/// @brief 复用真实菜单上下文，检查展览内短路的入口和仍允许打开查看的窗口。
/// @details 两个元数据窗口过去会在渲染期间创建属性，单测命令队列无法发现。
/// @param f 已打开并选中一个 Note 的原谱，调用时远端批注事件已经退订。
/// @return 禁用文件操作且渲染前后两份元数据都没有变化时返回 true。
bool galleryEditors(Fixture& f)
{
    using namespace MMM;
    // 同时检查文件和工具菜单，避免只禁用了谱面管理器里的加号。
    // 这里不触发系统文件选择器或真实的新建项目操作。
    if ( UI::createOpenNewBeatmapWizardAction()->isEnabled(f.m_context) ||
         UI::createOpenDataSourceReplaceWindowAction()->isEnabled(
             f.m_context) ||
         UI::createOpenProjectDirectoryAction()->isEnabled(f.m_context) ||
         UI::createExportBeatmapScreenshotAction()->isEnabled(f.m_context) )
        return false;
    // 选区由载图后执行的正式命令产生。若建立失败，空窗口不能算权限通过。
    const auto& state = f.m_session->getContext();
    if ( state.selectedNoteEntities.size() != 1 ) return false;
    const auto entity = *state.selectedNoteEntities.begin();
    // 保留原始属性表，包括本来没有键的格式。只比较字段值会漏掉空表插入。
    const auto props = f.m_map->m_metadata.map_properties;
    const auto note  = state.noteRegistry.get<Logic::NoteComponent>(entity)
                           .m_metadata.note_properties;
    const bool dirty = state.actionStack.isDirty();
    // 第一帧处理打开请求，第二帧覆盖自动调整大小后的正常内容绘制。
    // 即便菜单禁用也直接调用动作，模拟在项目切换前已打开的工具窗口。
    f.m_action = UI::createToggleMetadataEditorWindowAction();
    f.frame(true);
    f.frame();
    // 谱面级窗口与物件级窗口使用不同路径，后者直接访问所选实体的组件。
    // 按钮是否可用无法证明组件保持原值，两种窗口必须分别实际绘制。
    f.m_action = UI::createOpenNoteMetadataAction();
    f.frame(true);
    f.frame();
    // 观察模型和注册表，防止直接修改组件却没有提交撤销命令的假阴性。
    // 重新从实体取组件，避免跨帧持有可能因刷新而失效的引用。
    return state.actionStack.isDirty() == dirty &&
           f.m_map->m_metadata.map_properties == props &&
           state.noteRegistry.get<Logic::NoteComponent>(entity)
                   .m_metadata.note_properties == note;
}

/// @brief 通过实际项目交接验证物件批注路由，事件只由本地测试订阅者接收。
/// @details 不直接注入帖子编号，以免漏测打开与关闭时的权限发布顺序。
/// @return 仅在正确传递帖子和物件时间、未写本机批注且退出后解除限制时成功。
bool galleryTarget()
{
    using namespace MMM;
    using Request    = Event::GalleryCanvasAnnotationRequestedEvent;
    auto& controller = Logic::ProjectController::instance();
    if ( !Logic::currentGalleryAccess().canPersist() ) return false;

    // 只把本进程新建的目录交给暂存句柄。若重名就失败，避免清理其它测试的文件。
    const auto path =
        Config::AppPaths::configRootPath() / "gallery-preview" /
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
    std::error_code error;
    if ( !std::filesystem::create_directories(path, error) ) return false;
    // 用项目控制器的正式所有权交接路径，保存失败也能释放本次创建的目录。
    auto staged         = std::make_unique<Logic::StagedGalleryProject>();
    staged->m_root      = path;
    staged->m_postId    = 73;
    const auto chart    = path / "annotation.mmm";
    staged->m_chartPath = chart;
    // 项目控制器只需要真实可解析的入口，选中物件由现有交互夹具提供。
    BeatMap entry;
    entry.sync();
    if ( !entry.saveToFile(chart) ||
         !controller
              .openProject(chart, std::nullopt, std::nullopt, std::move(staged))
              .m_opened )
        return false;
    // 项目级身份在创建会话之前已经可用，不能依赖激活画布后才禁止文件工具。
    bool ok = !Logic::currentGalleryAccess().canPersist();
    {
        // 关闭本地弹窗的默认准备步骤，使第一次触发就发生在展览原谱上。
        Fixture f(false);
        // createSession 要从控制器实际继承只读身份，不能在这里人工设标记。
        // 同一张内存谱在前面的常规场景必须允许正常提交本地批注。
        ok &= Logic::galleryAccess(*f.m_session).isOriginal();
        auto& bus      = Event::EventBus::instance();
        int   requests = 0;
        // 同步总线不会延迟访问测试栈变量。订阅必须在夹具退出前解除，
        // 防止关闭项目时的其它通知或后续场景借用局部计数器。
        const auto subscription =
            bus.subscribe<Request>([&](const Request& event) {
                // 源模型用毫秒，运行时物件用秒。最终必须只发一次正确的毫秒定位。
                ++requests;
                ok &= event.m_postId == 73 && event.m_timeMs == 1000;
            });
        f.frame(true);
        f.frame();
        bus.unsubscribe<Request>(subscription);
        // 本地弹窗即使尚未写入模型也不应打开，否则用户会误以为可以提交。
        // 再推进一帧后的事件数也能发现重复路由。
        ok &= requests == 1 && !f.m_open && f.m_map->m_annotations.empty();
        // 确认发出批注请求后仍保留选区，元数据窗口才会进入真实选中路径。
        // 将菜单与原谱检查作为独立结果，便于区分窗口状态错误和事件路由错误。
        // 两者复用同一选区，事件处理不得偷偷取消选择来规避后续检查。
        const bool editors = galleryEditors(f);
        if ( !ok || !editors )
            XERROR("Gallery route={} requests={} open={} editors={}",
                   ok,
                   requests,
                   f.m_open,
                   editors);
        ok &= editors;
    }
    // 使用无效资源键，确认 MCP 与 Lua 共享实现会先检查权限，再解析音频。
    // 单纯因没有可用解码器而失败不能证明禁止了展览输出。
    const auto args = nlohmann::json::object();
    for ( auto operation :
          { Logic::readAudioSlice, Logic::selectAudioStemCache } ) {
        // 资源列表仍可浏览，但切片不能带回 WAV，选择缓存也不能改变音轨状态。
        auto result = operation(args);
        ok &= result.m_wav.empty() &&
              result.m_data.value("error", "") ==
                  "Gallery projects only support audio playback.";
    }
    // 关闭结果独占暂存目录，离开作用域时清理；普通项目不应继承上个帖子身份。
    const auto close = controller.closeProject();
    if ( !ok ) XERROR("Gallery annotation routing or media permission failed");
    return ok && close.m_closed && Logic::currentGalleryAccess().canPersist();
}
}  // namespace

/// @brief 只在隔离测试进程中修改偏好，退出前恢复完整编辑设置。
int main()
{
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    const auto original = settings;
    // 所有样本都执行，失败场景不能通过短路跳过另一种回车或提交偏好。
    bool passed = true;
    // 普通回车和小键盘回车必须在两个模式下保持相同的提交／换行契约。
    passed &= submission(false, false);
    passed &= submission(true, false);
    passed &= submission(false, true);
    passed &= submission(true, true);
    passed &= rejectedSubmissions();
    passed &= galleryReadOnlySubmission();
    passed &= draftSessionIdentity();
    // 涉及全局项目身份的用例放在最后，避免先前的普通输入测试复用暂存目录。
    passed &= galleryTarget();
    settings = original;
    if ( !passed ) XERROR("Annotation Enter submit/newline regression failed");
    return passed ? 0 : 1;
}
