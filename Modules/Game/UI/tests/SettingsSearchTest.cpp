#include "config/AppConfig.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "log/colorful-log.h"
#include "ui/UIManager.h"
#ifndef MMM_MOBILE
#    include "ui/ai/EditorAgent.h"
#endif
#include "ui/imgui/manager/SettingsSearchIndex.h"
#include "ui/imgui/manager/SettingsView.h"
#include "ui/imgui/menu/MainMenuTypes.h"
#include "ui/imgui/menu/actions/MainMenuEditActions.h"
#include "ui/imgui/menu/actions/MainMenuViewActions.h"
#include "ui/imgui/menu/interfaces/IMainMenuItemActionHandler.h"
#include "ui/imgui/menu/interfaces/IMainMenuToggleItemActionHandler.h"
#include "ui/imgui/menu/items/MainMenuToggleItem.h"
#include "ui/imgui/status/IStatusMessageSink.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/workspace/IWorkspacePresentation.h"

#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

/// @file SettingsSearchTest.cpp
/// @brief 搜索目录、跨语言近义词和真实设置页定位高亮的无 GPU 回归。
/// @details 直接复用生产索引与 Clay 设置行，禁止用复制的行表或假控件替代。
///
/// 回归边界：
/// - 目录只描述真实设置行，重复标签通过分类与分组身份区分；
/// - 双语名称和近义词在两种活动语言下都可检索；
/// - 多关键词可以跨字段命中，但不能把不相关行并入结果；
/// - 精确名称优先于仅选项或说明命中，结果缓存不会每帧翻译；
/// - 条件隐藏设置不自动启用依赖，而是定位到所属组；
/// - 折叠组和正文滚动均通过生产 SettingsView 的布局驱动；
/// - 高亮计时必须等真实设置行可见，三秒后边框停止绘制；
/// - 用户手动滚动不被导航持续拉回；
/// - 字体图集只为 ImGui 生成可检查顶点，不连接图形后端；
/// - 语言资源从源码只读读取，配置根由 CTest 单独隔离。

namespace MMM::UI
{
/// @brief 无 GPU 测试只提交导航请求并读取真实布局，不修改设置控件实现。
struct SettingsSearchTestAccess {
    /// @brief 根据稳定标签键选择目录目标；目标不存在即拒绝导航。
    /// @param view 本测试独占的设置视图，不发布外部打开窗口事件。
    /// @param tab 实际分类，不能根据标签键前缀猜测。
    /// @param key 标签翻译键，跨语言时保持不变。
    /// @return 找到目录条目并提交导航请求时返回 true。
    static bool choose(SettingsView& view, Event::SettingsTab tab,
                       std::string_view key)
    {
        // 此入口只代替结果按钮提交索引，不替代真实的展开、滚动或高亮。
        // 后续检查仍要求生产设置行回调提供实际矩形。
        const auto& entries = view.m_settingsSearch->entries();
        const auto  item    = std::find_if(
            entries.begin(), entries.end(), [&](const auto& entry) {
                return entry.m_tab == tab && entry.m_labelKey == key;
            });
        if ( item == entries.end() ) return false;
        view.navigateToSetting(
            static_cast<std::size_t>(item - entries.begin()));
        return true;
    }
    /// @brief 在真实嵌套分组里绘制共用单选行，保留各层生产内边距。
    /// @details 此入口只构造夹具，不替代 RadioButton 测量、换行或控件绘制。
    /// @param view 本用例独占的生产设置视图，对象池在本次渲染期间保持存活。
    /// @param options 从同一数据生成测量控件和生产控件，避免测试文案不一致。
    /// 两层分组模拟自动备份等关联设置项，不能只在无边距根容器里验证。
    /// 配置值仅为夹具局部变量，不调用 AppConfig 的持久化或事件发布入口。
    /// 当前值与 changed 的局部生命周期覆盖 renderInCurrent 中所有绘制回调。
    /// 节点查询结果只在本帧检查，下一次 Clay_BeginLayout 后不复用旧矩形。
    static void drawRadioRow(
        SettingsView&                                   view,
        const std::vector<std::pair<std::string, int>>& options)
    {
        CLayVBox root;
        root.setPadding(8, 8, 8, 8);
        size_t row = 0, section = 0;
        auto&  group = view.addSettingGroup(root, section, "RadioGroup");
        auto& nested = view.addSettingGroup(group, section, "NestedRadioGroup");
        int   current = 0;
        bool  changed = false;
        view.addRadioSetting(nested,
                             row,
                             section,
                             "Radio clipping",
                             200,
                             options,
                             current,
                             changed);
        // 生成并执行真实 Clay 节点后，测试从公开节点查询取得最终分配矩形。
        root.renderInCurrent(ImGui::GetCursorScreenPos(),
                             { ImGui::GetContentRegionAvail().x, 0 });
    }
    /// @brief 检查真实行已经出现，且高亮在目标可见后仍有完整三秒。
    /// 检查必须放在滚动请求生效之后，不能只验证目标索引存在。
    /// 标题回退仍可高亮，但不算已找到实际设置行。
    /// 此判断只读取本帧状态，不延长截止时间。
    /// @param view 已完成本帧布局的生产视图。
    /// @return 行可见、没有回退且截止时间有效时返回 true。
    /// @details 2.9 秒容差仅吸收首帧 DeltaTime，不接受在点击时提前计时。
    static bool highlighted(const SettingsView& view)
    {
        return view.m_settingsSearchRowBounds &&
               !view.m_settingsSearchTargetUnavailable &&
               view.m_settingsSearchHighlightUntil - ImGui::GetTime() > 2.9;
    }
    /// @brief 返回本帧目标矩形；仅在调用者确认其存在之后使用。
    /// @param view 上一帧已绘制目标设置行的视图。
    /// @return 标准行或单选组报告的实际屏幕矩形。
    /// @details 不用测试估算标签长度或布局行号，防止假几何掩盖回归。
    static Clay_BoundingBox bounds(const SettingsView& view)
    {
        return *view.m_settingsSearchRowBounds;
    }
    /// @brief 验证条件隐藏设置回退到分组标题，没有伪造可编辑设置行。
    /// @param view 正在浏览隐藏设置所属分类的视图。
    /// @return 没有实际行但有真实所属分组标题时返回 true。
    /// @details 源控件的条件分支保持原样，搜索不能绕开它绘制输入框。
    static bool unavailable(const SettingsView& view)
    {
        return view.m_settingsSearchTargetUnavailable &&
               view.m_settingsSearchHeaderBounds &&
               !view.m_settingsSearchRowBounds;
    }
};
}  // namespace MMM::UI

namespace
{
using MMM::Event::SettingsTab;
using MMM::UI::SettingsSearchIndex;
using MMM::UI::SettingsSearchTestAccess;

/// @brief 从当前翻译池借用字符串，测试与生产使用相同版本失效条件。
/// @param key 生命周期稳定且以空字符结尾的翻译键。
/// @return 翻译器稳定字符串池中的零拥有视图。
/// @details 不构造独立测试字典，皮肤默认语言与生产缓存完全一致。
std::string_view translate(std::string_view key)
{
    return MMM::Translation::getActiveTranslator()
        .translate(MMM::Hash::hashString(key), key.data())
        .view();
}

/// @brief 将查询转换为稳定标签键集合，避免断言依赖可见语言或结果行号。
/// @param index 使用生产内置目录的索引。
/// @param query 用户可输入的关键词或多词组合。
/// @param showCursorSettings 模拟桌面或纯触屏工作区的光标组可见性。
/// @param showPointerSettings 模拟外接鼠标决定的快捷键与指针专属行。
/// @return 命中真实行的稳定标签键集合。
/// @details 排序在单独用例验证，此处只检查跨语言命中身份。
std::set<std::string> matches(SettingsSearchIndex& index,
                              std::string_view     query,
                              bool                 showCursorSettings  = true,
                              bool                 showPointerSettings = true)
{
    index.update(query,
                 MMM::Translation::getActiveTranslator().getVersion(),
                 translate,
                 showCursorSettings,
                 showPointerSettings);
    std::set<std::string> result;
    for ( const auto& match : index.results() )
        result.insert(index.entries()[match.m_index].m_labelKey);
    return result;
}

/// @brief 菜单查询测试的状态接收器，不持有真正状态栏或原生窗口。
/// @details 本场景只查询入口能力，不应产生消息；接收器满足生产上下文契约。
class MenuQueryStatusSink final : public MMM::UI::IStatusMessageSink
{
public:
    /// @brief 接收并忽略不参与能力判断的状态消息。
    /// @param message 查询测试不检查的临时文本。
    /// @param durationSeconds 不启动真实计时器的显示时长。
    void showStatusMessage(std::string message, float durationSeconds) override
    {
        (void)message;
        (void)durationSeconds;
    }
};

/// @brief 验证专业总开关约束高级菜单，并保留 BMS 子开关偏好。
/// @return 普通模式入口隐藏或禁用，专业模式恢复且子偏好未被修改时返回 true。
/// @details 使用生产动作处理器，不调用 execute 或 save，也不创建项目会话。
/// 展示值与持久偏好分别检查，避免把置灰的勾选误解为仍可使用 BMS。
/// 测试先关闭再开启总开关，保证不依赖动作构造时的模式快照。
/// 音量菜单需要真正隐藏；仅禁止点击不足以简化普通编辑的入口。
/// 模式恢复时复用相同动作实例，检查其查询会采用最新软件配置。
/// 两个原始配置值均在返回前恢复，失败路径也不会污染其他套件用例。
/// 不消费快捷键或提交命令，逻辑命令拒绝另由会话回归覆盖。
bool checkProfessionalMenuPolicy()
{
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    const auto originalProfessional = settings.professionalMode;
    const auto originalBms          = settings.enableBmsEditing;
    auto       bms                  = MMM::UI::createBmsEditingToggleAction();
    auto       volume = MMM::UI::createEditSelectedObjectVolumeAction();
    MenuQueryStatusSink      sink;
    MMM::UI::MainMenuContext context{ sink };
    settings.enableBmsEditing = true;
    settings.professionalMode = false;
    // 菜单展示有效状态，但不能把普通模式的 false 写回已保存的子偏好。
    const char* reason = bms->disabledTooltipKey(context);
    // 原因由动作提供，空原因不能构造 string_view 或误判为模式限制。
    const bool disabled = !bms->isEnabled(context) && !*bms->value(context) &&
                          !volume->isVisible(context) &&
                          !volume->isEnabled(context) &&
                          settings.enableBmsEditing && reason &&
                          std::string_view(reason) ==
                              "ui.settings.software.professional_required";
    settings.professionalMode = true;
    const bool restored = bms->isEnabled(context) && *bms->value(context) &&
                          volume->isVisible(context) &&
                          volume->isEnabled(context) &&
                          !bms->disabledTooltipKey(context);
    // 恢复测试前的配置，避免在同进程套件中影响其他 UI 用例。
    settings.professionalMode = originalProfessional;
    settings.enableBmsEditing = originalBms;
    return disabled && restored;
}

/// @brief 检查分类覆盖与复合身份唯一性，防止同名字段跨页合并。
/// @return 原有八类以及桌面专属的模型设置均可检索且身份不重复时返回 true。
/// @details 不固定总行数，允许将来增加设置而不改测试期望。
/// 同一标签在软件和项目页分别指向不同作用域，必须保留两个条目。
bool checkCatalog()
{
    SettingsSearchIndex                                         index;
    std::set<SettingsTab>                                       tabs;
    std::set<std::tuple<SettingsTab, std::string, std::string>> identities;
    for ( const auto& entry : index.entries() ) {
        // 自动备份同时存在软件和项目页，两者必须以分类区分。
        if ( entry.m_labelKey.empty() || entry.m_sectionKey.empty() ||
             !identities
                  .emplace(entry.m_tab, entry.m_sectionKey, entry.m_labelKey)
                  .second )
            return false;
        tabs.insert(entry.m_tab);
    }
    // 桌面客户端新增模型设置；移动端不注册对应视图，也不能留下悬空索引。
#ifndef MMM_MOBILE
    // 显式要求目标分类存在，避免增加无关分类也通过计数检查。
    return tabs.contains(SettingsTab::AgentModels) && tabs.size() == 9;
#else
    return tabs.size() == 8;
#endif
}

/// @brief 验证当前中英文界面都能用 offset、偏移、误差找到三项视觉偏移。
/// @details 组合词还应区分波形与对数谱图，不能全部指向同一个泛化结果。
/// @return 两种界面语言的同义查询、分词筛选和空查询都正确时返回 true。
/// 默认双语别名与当前活动语言无关，因此每次切换都复用同一个索引。
/// 其他明确包含偏移的设置可以同时出现，不能把搜索硬编码为三条结果。
bool checkSynonyms()
{
    SettingsSearchIndex index;
    auto&               translator = MMM::Translation::getActiveTranslator();
    const std::set<std::string> offsetKeys{
        "ui.settings.visual.visual_offset",
        "ui.settings.visual.waveform_visual_offset",
        "ui.settings.visual.spectrum_visual_offset"
    };
    for ( const auto* language : { "zh_cn", "en_us" } ) {
        if ( !translator.switchLang(language) ) return false;
#ifndef MMM_MOBILE
        // 检查按提供方、用途、中文名称和英文名称进入同一模型页。
        // 开关订阅或新增来源只改变页面内容，不应影响搜索索引。
        // 这里故意用目录别名，因为用户输入的密钥和记忆不能进入搜索缓存。
        for ( const auto* query : { "Claude",
                                    "Gemini",
                                    "记忆管理",
                                    "model settings",
                                    "联网搜索",
                                    "共享焦点谱面" } )
            if ( !matches(index, query).contains("ui.agent.settings") )
                return false;
#endif
        // 相同查询跨平台切换也必须使缓存失效，不能残留桌面的光标组命中。
        // 逐个检查组内稳定标签键，覆盖全部参数，而非仅检查本地化的组名。
        // 分组键不作为搜索词收录，不能用它构造本来就不命中的查询。
        for ( const auto& entry : index.entries() ) {
            if ( entry.m_sectionKey != "ui.settings.software.cursor_params" )
                continue;
            // 目录身份在重译和筛选期间保持稳定，查询不依赖结果行号。
            const auto desktopCursor = matches(index, entry.m_labelKey);
            if ( !desktopCursor.contains(entry.m_labelKey) ||
                 matches(index, entry.m_labelKey, false)
                     .contains(entry.m_labelKey) ||
                 matches(index, entry.m_labelKey) != desktopCursor )
                return false;
        }
        // 每个内置条目都独立验证，新增快捷键不能遗漏到触屏搜索结果中。
        // 设备变化不要求重新加载语言包，缓存命中也必须遵守新能力。
        // 比较整组身份集合，同时检查恢复设备能力后没有遗漏其他匹配行。
        // 不把翻译文本写死，避免语言切换掩盖稳定目录身份的错误。
        // 同一查询在鼠标能力变化后重新筛选，恢复能力后须找回原命中。
        // 用目录身份覆盖全部快捷键行及两个仅限滚轮的编辑参数。
        for ( const auto& entry : index.entries() ) {
            const bool pointerOnly =
                entry.m_tab == SettingsTab::Shortcut ||
                entry.m_labelKey.starts_with("ui.settings.shortcut.") ||
                entry.m_labelKey ==
                    "ui.settings.editor.toolbar_value_wheel_adjustment" ||
                entry.m_labelKey == "ui.settings.editor.scroll_multiplier";
            if ( !pointerOnly ) continue;
            const auto withMouse = matches(index, entry.m_labelKey);
            if ( !withMouse.contains(entry.m_labelKey) ||
                 matches(index, entry.m_labelKey, true, false)
                     .contains(entry.m_labelKey) ||
                 matches(index, entry.m_labelKey) != withMouse )
                return false;
        }
        // 通用滚动设置仍属于触控方案，不能因移除“鼠标”文案而隐藏整组。
        if ( !matches(index, "ui.settings.editor.reverse_scroll", true, false)
                  .contains("ui.settings.editor.reverse_scroll") )
            return false;
        for ( const auto* query : { "offset", "  OFFSET\t", "偏移", "误差" } ) {
            const auto result = matches(index, query);
            // 允许其他明确含偏移的设置出现，但截图中的三项必须全部命中。
            for ( const auto& key : offsetKeys )
                if ( !result.contains(key) ) return false;
        }
        const auto waveform = matches(index, "waveform 误差");
        const auto spectrum = matches(index, "对数图 offset");
        if ( !waveform.contains("ui.settings.visual.waveform_visual_offset") ||
             waveform.contains("ui.settings.visual.spectrum_visual_offset") ||
             !spectrum.contains("ui.settings.visual.spectrum_visual_offset") ||
             spectrum.contains("ui.settings.visual.waveform_visual_offset") )
            return false;
        // 搜索选项名称同样指向其实际设置行，未知词与空白查询不返回全目录。
        if ( !matches(index, "Experimental")
                  .contains("ui.settings.visual.spectrum_detail") ||
             !matches(index, "\t  ").empty() ||
             !matches(index, "不存在的关键词xyz").empty() )
            return false;
    }
    return true;
}

/// @brief 验证精确名称优先与查询缓存，常态帧不再调用翻译器。
/// @return 相同输入不重译、版本失效会重译且精确结果首位时返回 true。
/// @details 计数回调只观察正式 update 是否查询翻译，不改变候选数据。
/// 版本递增模拟语言覆写发布，避免为缓存测试扫描额外皮肤文件。
bool checkCacheAndRanking()
{
    SettingsSearchIndex index;
    int                 lookups             = 0;
    const auto          countingTranslation = [&](std::string_view key) {
        ++lookups;
        return translate(key);
    };
    const auto version = MMM::Translation::getActiveTranslator().getVersion();
    // 原设置名直接取当前语言文案，不能依赖测试机器的默认语言。
    const std::string name(
        translate("ui.settings.visual.waveform_visual_offset"));
    index.update(name, version, countingTranslation);
    if ( index.results().empty() ||
         index.entries()[index.results().front().m_index].m_labelKey !=
             "ui.settings.visual.waveform_visual_offset" )
        return false;
    const auto before = lookups;
    index.update(name, version, countingTranslation);
    if ( lookups != before ) return false;
    // 语言版本变化必须更新展示文本，而稳定目录索引不变。
    index.update(name, version + 1, countingTranslation);
    return lookups > before;
}

/// @brief 查找生产设置正文 Child，搜索结果必须使用另一个滚动身份。
/// @return 本帧活动正文 Child；缺失时返回空指针。
/// @details 只借用 ImGui 管理的窗口，测试不拥有或销毁该指针。
/// 窗口标题允许本地化，固定 Child 后缀仍用于确定目标容器。
ImGuiWindow* settingsContent()
{
    for ( auto* window : ImGui::GetCurrentContext()->Windows )
        if ( window->Active &&
             std::string_view(window->Name).find("SettingsContent") !=
                 std::string_view::npos )
            return window;
    return nullptr;
}

/// @brief 检查行边框顶点确实使用主题强调色，避免仅修改状态却没有实际绘制。
/// @param content 实际正文窗口，不能读取前景遮罩的 DrawList。
/// @param bounds 原设置行报告的真实边界。
/// @return 上边框角点存在主题强调色顶点时返回 true。
/// @details 同色分组背景处于另一高度，边界几何同时参与判定。
bool hasHighlightVertices(const ImGuiWindow& content, Clay_BoundingBox bounds)
{
    const auto color = ImGui::GetColorU32(ImGuiCol_HeaderActive);
    return std::any_of(content.DrawList->VtxBuffer.begin(),
                       content.DrawList->VtxBuffer.end(),
                       [&](const auto& vertex) {
                           // 设置行上边框有两个同色端点，不与分组标题背景混淆。
                           return vertex.col == color &&
                                  std::abs(vertex.pos.y - bounds.y) < 2.0f &&
                                  std::abs(vertex.pos.x - bounds.x) < 4.0f;
                       });
}

/// @brief 通过真实禁用菜单项验证专业模式提示能在悬浮时绘制。
/// @return 普通模式有提示且不改变 BMS 偏好，专业模式不再显示限制时为 true。
/// @details 不以单独检查翻译键代替控件渲染，覆盖提示内部再次判断悬浮的回归。
/// @note 使用与主菜单相同的动作、图标菜单项和动画提示入口。
/// @note 鼠标事件送入 ImGui，矩形来自生产控件，不猜测文字宽度或行高。
/// @note 不创建真实系统窗口或 GPU，检查当前帧 Tooltip 窗口的可见几何。
/// @note 暂时修改的模式与 BMS 偏好在返回前恢复，不污染导航测试。
/// @note 只测试原因提示，不消费快捷键、不调用配置持久化。
/// @warning 无 GPU 测试仅推进有限帧，动画用 DeltaTime 演进而非阻塞等待。
bool checkProfessionalDisabledTooltip()
{
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    const bool originalProfessional = settings.professionalMode;
    const bool originalBms          = settings.enableBmsEditing;
    // 故意保留已开启的 BMS 偏好，覆盖切回普通模式后的禁用状态。
    // 专业限制只能改变可操作性，不能因绘制提示而清除用户偏好。
    settings.professionalMode = false;
    settings.enableBmsEditing = true;
    MenuQueryStatusSink      sink;
    MMM::UI::MainMenuContext context{ sink };
    // 图标分支与真实 BMS 菜单一致，动作负责决定禁用及原因。
    MMM::UI::MainMenuToggleItem item("BMS Editing",
                                     MMM::UI::MainMenuItemTextKind::Literal,
                                     MMM::UI::createBmsEditingToggleAction(),
                                     "*");
    auto&                       io = ImGui::GetIO();
    ImVec2                      itemCenter;
    bool                        initialFrame = true;
    const auto                  frame        = [&]() {
        // 用独立窗口 ID 隔离导航页；禁用提示动画仍由生产组件管理。
        // 固定尺寸让鼠标命中不受此前设置页的布局与滚动位置影响。
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({ 0, 0 });
        ImGui::SetNextWindowSize({ 400, 200 });
        ImGui::Begin("ProfessionalTooltipTest",
                     nullptr,
                     ImGuiWindowFlags_NoSavedSettings);
        item.render(context);
        // 首帧没有提示，LastItem 是菜单项，可安全读取真实矩形供后续悬浮。
        if ( initialFrame ) {
            const auto low  = ImGui::GetItemRectMin();
            const auto high = ImGui::GetItemRectMax();
            itemCenter   = { (low.x + high.x) * .5f, (low.y + high.y) * .5f };
            initialFrame = false;
        }
        ImGui::End();
        ImGui::Render();
        // 只看本帧活动且非隐藏的 Tooltip，旧帧留下的窗口对象不能算通过。
        // 检查顶点同时排除存在窗口但内容未提交的首帧布局占位。
        // 不要求具体顶点数量，字体与主题变化不应改变提示可见性结论。
        for ( const auto* window : ImGui::GetCurrentContext()->Windows ) {
            if ( (window->Flags & ImGuiWindowFlags_Tooltip) && window->Active &&
                 !window->Hidden && !window->DrawList->VtxBuffer.empty() )
                return true;
        }
        return false;
    };
    // 先建立窗口及菜单项布局，窗口命中由下一帧鼠标事件计算。
    io.AddMousePosEvent(-100.0f, -100.0f);
    frame();
    io.AddMousePosEvent(itemCenter.x, itemCenter.y);
    bool displayed = false;
    // 有限帧推进现有提示动画，不能通过直接改动画缓存伪造提示可见。
    // 持续悬浮而不发送点击，专门覆盖灰色菜单项仍可解释禁用原因。
    // 多帧结果取并集，允许 ImGui 在首次出现时先完成弹窗布局。
    for ( int index = 0; index < 8; ++index ) displayed |= frame();
    const bool preserved = settings.enableBmsEditing;
    // 模式恢复后同一个动作立即停止给出限制，不靠重新构造菜单生效。
    settings.professionalMode = true;
    // 先推进一帧撤销旧提示，再检查下一帧，避免旧帧几何造成假失败。
    frame();
    const bool cleared        = !frame();
    settings.professionalMode = originalProfessional;
    settings.enableBmsEditing = originalBms;
    // 失败也先恢复配置，日志和后续检查不得观察临时测试模式。
    // 鼠标位置也恢复到窗口外，避免后续导航测试意外悬浮某个设置。
    io.AddMousePosEvent(-100.0f, -100.0f);
    if ( !displayed || !cleared || !preserved ) {
        XERROR("专业模式禁用提示回归失败：显示={}，恢复={}，偏好={}",
               displayed,
               cleared,
               preserved);
    }
    return displayed && cleared && preserved;
}

/// @brief 验证提示左右翻转、底部避让与长文本换行后的真实窗口边界。
/// @return 每个场景均出现完整位于主视口内的提示时为 true。
/// @note 使用真实提示入口与鼠标命中，不复制生产定位公式。
/// @details 右侧不足应翻到左侧，左侧不足应翻到右侧。
/// 方向检查独立于包含性检查，防止仅把提示压到边缘被误判为正确。
/// 底部场景使用超长文本，同时验证换行后的高度参与避让。
/// 无空格文本覆盖单词宽度超限时的字符级折行，不依赖中文字体资源。
/// 可见窗口必须来自当前帧，旧提示残留对象不能计入结果。
/// 所有几何以工作区为准，不假设视口原点或某个固定窗口尺寸。
/// 不通过手工修改 Tooltip 窗口位置或尺寸伪造成功。
/// 测试失败仍恢复共享 ImGui 时钟与鼠标位置。
/// @warning 无 GPU 有限帧测试；动画通过 DeltaTime 推进，不阻塞等待。
bool checkTooltipViewportBounds()
{
    using MMM::UI::Utils::TooltipDir;
    auto&       io            = ImGui::GetIO();
    const float originalDelta = io.DeltaTime;
    // 边缘位置来自测试视口而不是某套皮肤，避免依赖实际显示器尺寸。
    const auto check = [&](ImVec2 itemPos, TooltipDir dir, bool longText) {
        // 两种长度都经过实际字体测量，短提示只需要正常单行宽度。
        // 长提示必须超过默认最大宽度，才能触发换行与底部避让组合。
        const std::string text =
            longText ? std::string(240, 'W') : "Tooltip direction test";
        bool displayed = false;
        bool valid     = true;
        // 每个场景先解除上一控件悬浮，避免延续上个方向的动画结果。
        // 不调用渲染后端，窗口顶点和几何已足够验证原生窗口裁剪风险。
        io.AddMousePosEvent(-100.0f, -100.0f);
        for ( int frame = 0; frame < 10; ++frame ) {
            // 首帧建立命中矩形，后续帧持续悬浮以覆盖进入动画及最终位置。
            if ( frame == 1 )
                io.AddMousePosEvent(itemPos.x + 10.0f, itemPos.y + 10.0f);
            ImGui::NewFrame();
            ImGui::SetNextWindowPos({ 0, 0 });
            ImGui::SetNextWindowSize(io.DisplaySize);
            ImGui::Begin(
                "TooltipBoundsTest",
                nullptr,
                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar);
            ImGui::SetCursorScreenPos(itemPos);
            // 无可见外观的命中区域不播放反馈音，只提供真实 Item 矩形。
            ImGui::InvisibleButton("TooltipAnchor", { 40.0f, 24.0f });
            MMM::UI::Utils::renderTooltip(text.c_str(), dir);
            ImGui::End();
            ImGui::Render();
            // BeginTooltip 首次建立尺寸时可能暂时隐藏，不把布局占位算显示。
            // 随后的任意可见帧越界都判失败，不能只检查动画最终落点。
            for ( const auto* window : ImGui::GetCurrentContext()->Windows ) {
                if ( !(window->Flags & ImGuiWindowFlags_Tooltip) ||
                     !window->Active || window->Hidden ||
                     window->DrawList->VtxBuffer.empty() )
                    continue;
                displayed            = true;
                const auto* viewport = ImGui::GetMainViewport();
                // 几何检查包含整块背景，不允许仅文字留在窗口内。
                valid &=
                    window->Pos.x >= viewport->WorkPos.x &&
                    window->Pos.y >= viewport->WorkPos.y &&
                    window->Pos.x + window->Size.x <=
                        viewport->WorkPos.x + viewport->WorkSize.x + 1.0f &&
                    window->Pos.y + window->Size.y <=
                        viewport->WorkPos.y + viewport->WorkSize.y + 1.0f;
                // 左右边缘必须翻转，而不是仅钳制到边缘遮住触发项。
                if ( !longText ) {
                    // 短提示有足够对侧空间，必须整体位于触发项另一侧。
                    valid &= dir == TooltipDir::Right
                                 ? window->Pos.x + window->Size.x <= itemPos.x
                                 : window->Pos.x >= itemPos.x + 40.0f;
                }
            }
        }
        if ( !displayed || !valid )
            XERROR("Tooltip 边界回归失败：显示={}，边界={}", displayed, valid);
        return displayed && valid;
    };
    io.DeltaTime = 0.05f;
    // 固定模拟步长让有限帧覆盖动画过程，不受测试机器运行速度影响。
    // 短路失败不跳过末尾恢复逻辑，避免污染同一套件其他测试。
    const bool passed =
        check({ io.DisplaySize.x - 70.0f, 100.0f }, TooltipDir::Right, false) &&
        check({ 15.0f, 100.0f }, TooltipDir::Left, false) &&
        check({ io.DisplaySize.x * 0.5f, io.DisplaySize.y - 40.0f },
              TooltipDir::Right,
              true);
    // 所有返回路径统一恢复时钟与鼠标，避免影响后续导航计时测试。
    io.DeltaTime = originalDelta;
    io.AddMousePosEvent(-100.0f, -100.0f);
    return passed;
}

/// @brief 为同一设置行选择移动布局策略，不创建平台窗口或真实管理器资源。
class TouchSettingsPresentation final : public MMM::UI::IWorkspacePresentation
{
public:
    /// @brief 夹具直接绘制设置行，不提交工作区外壳。
    void renderWorkspace(MMM::UI::MainDockSpaceUI&,
                         MMM::UI::UIManager&) override
    {
    }
    /// @brief 关闭悬浮反馈与生产移动外壳一致，触发窄屏纵向布局分支。
    bool allowsHoverFeedback() const override { return false; }
};

/// @brief 对照真实原生控件边界验证设置行，不能用同一宽度公式伪造预期值。
/// @details 覆盖手机和平板宽度、英文长选项及不同字体与帧内边距。
/// 相邻项不重叠、完整命中区不越出分配区域，才说明文字不会被后项圆点盖住。
/// 测试保存并恢复主题与视口，不修改隔离配置中的任何业务选项。
/// 手机宽度覆盖单项不能放入固定值列时的纵向排版。
/// 平板宽度覆盖保持双列但多个选项必须换行的情况。
/// 字体倍率和帧内边距同时变化，复现固定圆点预留值小于实际控件的问题。
/// 以原生 GetItemRectSize 作为独立参照，不在断言中重复生产测量公式。
/// 分配宽度必须至少容纳原生完整组件，而不是仅容纳其文本或选中圆点。
/// 最右边界还必须位于宿主内容范围内，避免扩大控件却把裁切移到视口外。
/// 同行用水平边界判定相邻项分离，换行则要求前行底边不超过后行顶边。
/// 半像素容差只容纳 Clay 与 ImGui 的浮点取整，不接受整字符宽度的裁切。
/// 所有几何在真实布局执行之后读取，缺失节点按失败处理。
/// 使用同一视图连续切换宽度，兼顾对象池复用后是否残留上一种排版。
/// 选项包含保存格式、事件触发和时间单位等长文案，不用短占位符代替问题场景。
/// 原生参照使用未选中状态，选中圆点只改变绘制颜色而不应改变尺寸。
/// 反馈包装只改变颜色与音效，参照故意直接使用原生组件作为独立尺寸来源。
/// 不比较 GPU 像素，字体与布局的最终浮点矩形足以证明组件发生相互遮盖。
/// @return 所有宽度和样式组合都满足完整边界与不重叠约束时返回 true。
/// @warning 只推进有限内存 UI 帧，不创建窗口、GPU 纹理或平台服务。
bool checkRadioGeometry()
{
    MMM::UI::SettingsView        view("RadioGeometryTest");
    TouchSettingsPresentation    presentation;
    MMM::UI::WorkspaceFrameScope scope(presentation);
    auto&                        io           = ImGui::GetIO();
    const auto                   savedStyle   = ImGui::GetStyle();
    const auto                   savedDisplay = io.DisplaySize;
    io.DisplaySize                            = { 1600, 1000 };
    const std::vector<std::pair<std::string, int>> options{
        { "Keep original file format", 0 },
        { "Force save as .mmm", 1 },
        { "Event triggered", 2 },
        { "Seconds / Minutes", 3 }
    };
    bool passed = true;
    for ( const float scale : { 1.0f, 2.0f } ) {
        // 固定标签列宽让窄场景明确触发移动纵向路径，宽场景保留双列。
        // 两种布局都比较实际原生尺寸，不能只断言某个分支布尔量。
        for ( const float width : { 620.0f, 1100.0f } ) {
            ImGui::GetStyle().FontScaleMain    = scale;
            ImGui::GetStyle().FramePadding     = { 4 * scale, 12 * scale };
            ImGui::GetStyle().ItemInnerSpacing = { 9 * scale, 4 * scale };
            // 先稳定窗口尺寸；第一次 Begin 可能仍引用前一场景的可用内容宽度。
            for ( int frame = 0; frame < 2; ++frame ) {
                ImGui::NewFrame();
                ImGui::SetNextWindowPos({ 0, 0 });
                ImGui::SetNextWindowSize({ width, 900 });
                ImGui::Begin("RadioGeometryHost",
                             nullptr,
                             ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoTitleBar);
                const auto origin = ImGui::GetCursorScreenPos();
                // 参照组件与设置行在同一窗口、同一字体和样式作用域内绘制。
                // 只读取它们的最终尺寸，不用自己的文本宽度推导来替代原生结果。
                std::vector<ImVec2> nativeSizes;
                for ( const auto& option : options ) {
                    // 原生 RadioButton 自己报告尺寸，与生产布局估算相互独立。
                    ImGui::RadioButton(option.first.c_str(), false);
                    nativeSizes.push_back(ImGui::GetItemRectSize());
                }
                ImGui::SetCursorScreenPos(origin);
                // 测量组件没有参与 Clay 树，重置游标后不应改变被测区域的起点。
                // 后续边界检查全部采用根布局局部坐标，不混用屏幕原点偏移。
                const float available = ImGui::GetContentRegionAvail().x;
                // 恢复原起点后执行生产布局，参照控件不能占掉设置行的可用空间。
                // 原生组件只是测量参照，不参与被测布局的换行决策。
                SettingsSearchTestAccess::drawRadioRow(view, options);
                Clay_BoundingBox previous{};
                for ( size_t i = 0; i < options.size(); ++i ) {
                    // 两层生产分组已消费 section
                    // 0/1，行前缀由生产索引规则确定。
                    const std::string id =
                        "S2_R1_L_Radio clipping_opt_" + std::to_string(i);
                    const auto item = Clay_GetElementData(
                        Clay_GetElementId(MMM::UI::ToCS(id)));
                    const auto& box = item.boundingBox;
                    const bool  fits =
                        item.found && box.width + .5f >= nativeSizes[i].x &&
                        box.height + .5f >= nativeSizes[i].y &&
                        box.x + nativeSizes[i].x <= available + .5f;
                    // 相邻元素可能在同一行或下一行，分别验证两种合法空间关系。
                    // 不限定必须几行，字体和翻译变化后仍允许布局自行选择换行位置。
                    const bool separated =
                        i == 0 ||
                        (box.y >= previous.y + previous.height - .5f) ||
                        (box.x >= previous.x + previous.width - .5f);
                    if ( frame && (!fits || !separated) ) {
                        XERROR(
                            "Radio geometry: scale={}, width={}, option={}, "
                            "allocated=({}, {}, {}, {}), native=({}, {})",
                            scale,
                            width,
                            i,
                            box.x,
                            box.y,
                            box.width,
                            box.height,
                            nativeSizes[i].x,
                            nativeSizes[i].y);
                        // 保留失败状态并继续检查其他矩形，日志可定位所有有问题的组合。
                        passed = false;
                    }
                    previous = box;
                }
                ImGui::End();
                ImGui::Render();
            }
        }
    }
    // 归还完整样式快照，避免本组的大圆点尺寸影响其他设置页回归。
    // 视图与平台策略在上下文销毁前析构，不保留 Clay 节点的借用结果。
    ImGui::GetStyle() = savedStyle;
    io.DisplaySize    = savedDisplay;
    return passed;
}

#ifndef MMM_MOBILE
/// @brief 在无 GPU 的帧里检查查看菜单与模型设置使用的实际视图。
/// @details 只控制可见性，不添加来源、不访问凭据或发起推理。
/// 验证固定窗口身份，避免中文和英文标题改变时重复打开停靠窗口。
/// @param manager 与设置页共享的真实工作区入口。
/// @return 菜单开关与聊天窗口可见性一致且设置页有绘制输出。
bool checkAgentWindow(MMM::UI::UIManager& manager)
{
    MenuQueryStatusSink      sink;
    MMM::UI::MainMenuContext context{ sink, &manager };
    auto                     action = MMM::UI::createAgentWindowToggleAction();
    auto*                    open   = action->value(context);
    // 默认关闭，启动后不应自动抢占编辑画布。
    // 直接观察动作提供的布尔地址，覆盖菜单勾选与窗口关闭共用同一状态。
    // 不能在测试中创建额外的可见性变量，否则可能绕过生产菜单的写入目标。
    if ( !open || *open ) return false;
    const auto frame = [&] {
        ImGui::NewFrame();
        action->renderDeferred(context);
        ImGui::Render();
        // 同一个聊天窗口包含历史和输入子区，仅检查标题所在的顶层窗口。
        for ( auto* w : ImGui::GetCurrentContext()->Windows )
            if ( w->Active &&
                 std::string_view(w->Name).ends_with("###EditorAgentChat") )
                return true;
        return false;
    };
    // 复用菜单翻转值、执行动作、在延迟阶段绘制的顺序。
    // 第二帧还会走已保存的浮动窗口尺寸和历史滚动逻辑。
    // 此步骤不借用任意主画布，覆盖还没有打开项目时访问智能体的入口。
    // 只看动作的布尔值无法捕获延迟绘制函数忘记注册窗口的问题。
    *open = true;
    action->execute(context, {});
    if ( !frame() || !frame() || ImGui::GetDrawData()->TotalVtxCount == 0 )
        return false;
    // 不读取测试账号。直接为视图准备含长模型名的对话，保证回复、用量环、
    // 多行提示词和历史滚动都参与布局，而测试进程绝不会访问远程模型。
    auto& agent = MMM::UI::editorAgent();
    // 同时启用用量环和非默认强度，覆盖模型入口可用宽度最小的情况。
    // 文件名只存在于已发送的消息中，不能触发附件预览任务。
    agent.m_model        = "a-model-name-longer-than-the-sidebar";
    agent.m_effort       = "high";
    agent.m_inputTokens  = 127;
    agent.m_contextLimit = 512;
    agent.m_messages     = {
        { "user", "One more note?", {}, { "music.mp3" } },
        { "assistant", std::string(1800, 'x'), "summary", {} }
    };
    // 正常宽度、窄侧栏、宽画布之间连续切换，第二帧才能看到稳定的 ScrollMax。
    // 真实停靠窗口在缩放中也经历两帧重排，单帧断言会把上一布局当成结果。
    // 这三档宽度分别覆盖单行工具条、分行工具条和阅读列限宽。
    // 依次在同一个菜单动作上改变尺寸，不能重建窗口来清除上一次滚动值。
    for ( float width : { 420.F, 235.F, 970.F } ) {
        for ( int i = 0; i < 3; ++i ) {
            ImGui::NewFrame();
            ImGui::SetWindowSize("###EditorAgentChat", { width, 505 });
            ImGui::SetNextWindowPos({ 0, 0 });
            action->renderDeferred(context);
            ImGui::Render();
        }
        // 通过稳定后缀识别生产窗口，避免活动语言或当前对话标题干扰测量。
        // 多行输入框本身还有一级子窗，不能与整张输入卡片混淆。
        // 停靠窗口关闭后 ImGui 仍可保留其对象，只认可本帧处于活动的行。
        // 不按窗口创建顺序取值，避免弹层和字体图集改变遍历顺序。
        ImGuiWindow *host = nullptr, *history = nullptr, *composer = nullptr;
        for ( auto* window : ImGui::GetCurrentContext()->Windows ) {
            if ( !window->Active ) continue;
            std::string_view name(window->Name);
            if ( name.ends_with("###EditorAgentChat") ) host = window;
            if ( name.contains("/AgentHistory_") ) history = window;
            if ( name.contains("/AgentComposer_") &&
                 !name.contains("##AgentPrompt") )
                composer = window;
        }
        // 长回复只能滚动历史。输入底板如果发生溢出，禁用滚动条会把最后一排
        // 操作裁切掉，因此同时检查内部滚动范围和相对父窗边界。
        if ( !host || !history || !composer || host->ScrollMax.y > 1 ||
             history->ScrollMax.y <= 0 || composer->ScrollMax.y > 1 ||
             history->Pos.y + history->Size.y > composer->Pos.y ||
             composer->Pos.y + composer->Size.y > host->Pos.y + host->Size.y ||
             composer->Pos.x + composer->Size.x > host->Pos.x + host->Size.x )
            return false;
    }
    // 恢复临时显示快照，后续设置页应继续看到未绑定的真实状态。
    // 后续空连接测试需要使用正常的默认强度和未知用量。
    // 直接恢复测试替身，不能经会写入本机配置的选择接口清空。
    agent.m_messages.clear();
    agent.m_model.clear();
    agent.m_effort      = "default";
    agent.m_inputTokens = agent.m_contextLimit = 0;
    // 主动关闭后仍调用延迟入口，保证不会在下一帧自行重新打开。
    // 这个检查独立于后台任务，隐藏面板不表示销毁对话服务。
    *open = false;
    action->execute(context, {});
    if ( frame() ) return false;
    // 通过真实设置窗口切换到模型页，不直接调用字段回调。
    // 这样能覆盖共用侧栏和内容区占宽，捕获只在停靠时出现的裁切。
    MMM::UI::SettingsView view("AgentSettingsTest");
    view.open(SettingsTab::AgentModels);
    // 宽窗口先对齐双列，缩窄后允许字段上下排列，再放大恢复原布局。
    // 不重建视图，才能发现子窗口误用上一次宽度的问题。
    for ( float width : { 850.F, 380.F, 620.F } ) {
        // 行高和卡片高度分别由一层自动测量决定，等待两层均完成重排。
        // 额外渲染一帧，让滚动范围反映更新后的内容尺寸。
        for ( int i = 0; i < 5; ++i ) {
            ImGui::NewFrame();
            ImGui::SetNextWindowSize({ width, 750 });
            ImGui::SetNextWindowPos({ 0, 0 });
            view.update(&manager);
            ImGui::Render();
        }
        // 使用字段内部标识，不依赖翻译字宽、皮肤配色或图标字体。
        // 两个开关在没有任何模型连接的情况下也要可见。
        ImGuiWindow *share = nullptr, *search = nullptr;
        for ( auto* window : ImGui::GetCurrentContext()->Windows ) {
            if ( !window->Active ) continue;
            // 这里仅匹配独立行，避免把顶层设置搜索输入框当成联网开关。
            const std::string_view name(window->Name);
            if ( name.contains("/Share_") ) share = window;
            if ( name.contains("/Search_") ) search = window;
        }
        // 共享与搜索是相邻的全局偏好，必须有共同的列边界。
        // 只要保留相对顺序和间隔，翻译换行引起的高度变化就是合法的。
        if ( !share || !search || share->ParentWindow != search->ParentWindow ||
             share->Pos.x != search->Pos.x || share->Size.x != search->Size.x ||
             share->Pos.y + share->Size.y >= search->Pos.y )
            return false;
        // 子行禁用滚动条，溢出的部分无法通过滚动恢复。
        // 一像素余量用于字体和边框在非整数坐标的取整差异。
        for ( auto* row : { share, search } ) {
            if ( row->ScrollMax.x > 1 || row->ScrollMax.y > 1 ||
                 row->Pos.x <= row->ParentWindow->Pos.x ||
                 row->Pos.x + row->Size.x >=
                     row->ParentWindow->Pos.x + row->ParentWindow->Size.x )
                return false;
        }
    }
    return settingsContent() != nullptr &&
           ImGui::GetDrawData()->TotalVtxCount > 0;
}
#endif

/// @brief 驱动真实视觉页，验证展开、滚动、三秒高亮及手动滚动不被抢回。
/// @param manager 唯一 UIManager，负责初始化 Clay 字体测量桥。
/// @return 所有实际布局和隐藏设置场景都通过时返回 true。
/// @details 初始折叠状态与滚动位置故意不利于目标显示，以覆盖自动定位。
/// 前方折叠组的行数改变不能使目标组状态 ID 漂移。
/// 导航提交后只允许一次自动滚动，不能持续覆盖用户的滚动输入。
/// 隐藏设置使用系统光标作为场景，避免依赖项目或谱面的测试资源。
/// 实际边框与计时状态分别验证，防止只改成员而遗漏 DrawList 绘制。
/// 检查不写配置文件、不提交命令，仅改变隔离实例的 UI 状态。
/// 失败输出包含实际几何参数，正常通过时保持日志简洁。
/// 每次 frame 都执行 SettingsView::update 与 ImGui::Render，不使用虚拟行。
/// 软件光标用例临时修改隔离配置草稿，检查结束后恢复原值。
/// @warning 无 GPU 测试只推进有限帧；模拟时间通过 DeltaTime，不执行 sleep。
bool checkNavigation(MMM::UI::UIManager& manager)
{
    MMM::UI::SettingsView view("SettingsSearchTest");
    view.open(SettingsTab::Visual);
    auto&      io    = ImGui::GetIO();
    const auto frame = [&] {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({ 0, 0 });
        ImGui::SetNextWindowSize({ 1050, 700 });
        view.update(&manager);
        ImGui::Render();
    };
    // 两帧让 Child 建立完整滚动上限，再模拟所有分组已被用户折叠。
    frame();
    frame();
    auto* content = settingsContent();
    if ( !content ) {
        XERROR("设置搜索测试：正文窗口未创建");
        return false;
    }
    // 模拟真实用户已折叠的标题状态，而非直接设置目标组为展开。
    // 导航必须在生产 header helper 中建立实际设置子树才能通过。
    for ( auto& item : content->StateStorage.Data ) item.val_i = 0;
    content->Scroll.y = content->ScrollMax.y;
    if ( !SettingsSearchTestAccess::choose(
             view,
             SettingsTab::Visual,
             "ui.settings.visual.spectrum_visual_offset") )
        return false;
    // 第一帧展开组并提出滚动请求，第二帧目标可见才开始三秒计时。
    frame();
    frame();
    // 重新查找活动窗口，防止误读取首帧之前的 Child 绘制缓存。
    // 几何必须落在正文可见区域，不能用离屏矩形启动高亮计时。
    content = settingsContent();
    if ( !content || !SettingsSearchTestAccess::highlighted(view) ) {
        XERROR("设置搜索测试：目标未获得完整高亮，正文存在 {}",
               content != nullptr);
        return false;
    }
    const auto bounds = SettingsSearchTestAccess::bounds(view);
    if ( bounds.y < content->Pos.y ||
         bounds.y + bounds.height > content->Pos.y + content->Size.y ||
         !hasHighlightVertices(*content, bounds) ) {
        XERROR(
            "设置搜索测试：目标边框检查失败，行 y={} 高={}，窗口 y={} "
            "高={}，顶点={}",
            bounds.y,
            bounds.height,
            content->Pos.y,
            content->Size.y,
            hasHighlightVertices(*content, bounds));
        return false;
    }
    // 经过三秒后边框必须消失，不能让持续渲染重置截止时间。
    // 推进 ImGui 的单调帧时间，不等待真实三秒，保持测试快速可重复。
    // 状态截止时间和真实边框顶点分别检查，不能只验证其中之一。
    io.DeltaTime = 1.1f;
    frame();
    frame();
    frame();
    if ( hasHighlightVertices(*content,
                              SettingsSearchTestAccess::bounds(view)) )
        return false;
    io.DeltaTime      = 1.0f / 60.0f;
    content->Scroll.y = content->ScrollMax.y;
    frame();
    if ( std::abs(content->Scroll.y - content->ScrollMax.y) > 1.0f )
        return false;

    // 系统光标模式隐藏软件光标尺寸，定位不能擅自打开软件光标。
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    const auto original  = settings.cursorStyle;
    settings.cursorStyle = MMM::Config::CursorStyle::System;
    const bool chosen    = SettingsSearchTestAccess::choose(
        view, SettingsTab::Software, "ui.settings.software.cursor_size");
    frame();
    frame();
    const bool hidden =
        chosen && SettingsSearchTestAccess::unavailable(view) &&
        settings.cursorStyle == MMM::Config::CursorStyle::System;
    // 搜索导航没有配置提交；恢复草稿避免影响后续同进程套件测试。
    // 此检查不调用 save，也不创建音频、光标纹理或原生窗口。
    settings.cursorStyle = original;
    if ( !hidden ) XERROR("设置搜索测试：隐藏设置未回退到所属分组");
    if ( !hidden ) return false;
    // 专业模式位于软件页通用组，搜索导航应能定位到真实开关并绘制高亮。
    const bool professionalChosen = SettingsSearchTestAccess::choose(
        view, SettingsTab::Software, "ui.settings.software.professional_mode");
    frame();
    frame();
    if ( !professionalChosen || !SettingsSearchTestAccess::highlighted(view) )
        return false;
    // 交互方案迁入软件页后，搜索必须定位真实标准行，不能仍指向快捷键页。
    // 保留原翻译键避免破坏皮肤覆写；所属分类由目录明确指定。
    // 搜索条目存在还不够，必须让软件页真实控件报告可见行矩形。
    // 连续两帧使跨页滚动和 Clay 布局完成，避免用目录身份冒充显示成功。
    // 快捷键页不再包含该目标，旧分类查询不能误跳到另一行。
    // 导航只观察页面布局，不切换用户实际的操作方案或保存配置。
    const bool profileChosen = SettingsSearchTestAccess::choose(
        view,
        SettingsTab::Software,
        "ui.settings.shortcut.interaction_profile");
    frame();
    frame();
    return profileChosen && SettingsSearchTestAccess::highlighted(view) &&
           !SettingsSearchTestAccess::choose(
               view,
               SettingsTab::Shortcut,
               "ui.settings.shortcut.interaction_profile");
}
}  // namespace

/// @brief 加载只读默认语言资源，并运行内存索引与无 GPU 界面检查。
/// @param argc 必须提供默认翻译目录。
/// @param argv 翻译目录由 CMake 显式传入，不依赖工作目录。
/// @return 分阶段退出码分别表示目录、语言、匹配、缓存或导航失败。
/// @details 语言加载与索引先验证，通过后才创建 ImGui 上下文。
/// 无 GPU 场景使用正式字体图集，边框检查读取真实绘制顶点。
/// UIManager 的作用域先结束，防止视图析构引用已销毁的上下文。
/// 配置隔离由套件注册入口完成，测试不覆盖用户主配置。
/// 不连接音频、网络、Vulkan 或原生平台后端，避免依赖桌面状态。
/// 每个阶段都有独立退出码，CI 能区分数据目录与几何导航问题。
/// 对界面失败记录实际行与窗口尺寸，方便定位裁剪和计时差异。
/// 测试推进虚拟时间后恢复正常帧步长，避免污染后续断言。
/// 所有资源都通过值语义或上下文作用域释放，无跨线程等待。
int main(int argc, char** argv)
{
    if ( argc != 2 || !checkCatalog() || !checkProfessionalMenuPolicy() )
        return 1;
    auto&      translator   = MMM::Translation::getActiveTranslator();
    const auto translations = std::filesystem::path(argv[1]);
    if ( !translator.loadLanguage(
             "zh_cn", MMM::Config::pathToUtf8(translations / "zh_cn.lua")) ||
         !translator.loadLanguage(
             "en_us", MMM::Config::pathToUtf8(translations / "en_us.lua")) )
        return 2;
    if ( !checkSynonyms() ) return 3;
    if ( !checkCacheAndRanking() ) return 4;
    // CTest 配置根已隔离；关闭 ini 与后端，测试不创建真实系统窗口。
    ImGui::CreateContext();
    auto& io              = ImGui::GetIO();
    io.IniFilename        = nullptr;
    io.DisplaySize        = { 1050, 720 };
    io.DeltaTime          = 1.0f / 60.0f;
    unsigned char* pixels = nullptr;
    int            width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    bool passed = false;
    {
        // 管理器初始化 Clay 文本测量，并早于 ImGui 上下文析构释放视图。
        MMM::UI::UIManager manager;
        passed = checkProfessionalDisabledTooltip() &&
                 checkTooltipViewportBounds() && checkRadioGeometry() &&
                 checkNavigation(manager);
#ifndef MMM_MOBILE
        // 视觉页的滚动和高亮检查完成后再切换分类，避免影响既有输入序列。
        passed = passed && checkAgentWindow(manager);
#endif
    }
    ImGui::DestroyContext();
    return passed ? 0 : 5;
}
