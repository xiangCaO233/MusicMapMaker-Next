#include "ui/workspace/MobileDrawerMenus.h"

#include "config/AppConfig.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "event/core/EventBus.h"
#include "event/project/ProjectEvents.h"
#include "logic/EditorEngine.h"
#include "ui/Icons.h"
#include "ui/UIManager.h"
#include "ui/imgui/menu/utils/MenuUtil.h"
#include "ui/interaction/EditorInteraction.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/workspace/MobileButton.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <imgui.h>
#include <span>
#include <string>

namespace MMM::UI
{
namespace
{
/// @brief 启用条件只描述入口能力，执行时公共动作还会再次复核。
enum class Requirement {
    None,     ///< 不要求打开谱面，例如插件列表和关于。
    Project,  ///< BPM 测量允许项目存在但尚未加载谱面。
    Beatmap,  ///< 编辑和导出要求活动谱面，不能把欢迎页当作目标。
    Desktop   ///< 平台能力缺失时保留说明，不执行失败的系统命令。
};
/// @brief 移动入口只借用稳定字符串，不持有桌面视图或后台谱面。
/// @details 描述表属于移动布局，不能传给桌面菜单改变其注册顺序。
/// 动作名称必须与公共注册表逐字一致，翻译只用于显示而不用于查找。
/// 插件可用性和导出任务状态仍由执行目标最终校验。
/// 新增项目应同时提供语义图标和翻译键，不依赖 Hover 说明用途。
struct Entry {
    const char* m_action;  ///< 与桌面注册表一致的语义身份。
    const char* m_label;   ///< 可见文本按当前语言解析。
    const char* m_icon;    ///< 已加载图标字体中的语义字形。
    Requirement m_requirement{ Requirement::None };  ///< 入口前置条件。
};

/// @brief 文件页与工具抽屉共用动作身份，入口迁移不能遗漏关闭或导出。
/// @details 谱面文件走原另存为流程，长截图走共用的图像导出动作。
/// 两种导出均需有活动谱面，所以这里复用同一入口前置条件。
/// 文件树上方只保留菜单按钮，展开后才绘制这一组操作。
constexpr std::array FILE_ACTIONS{ Entry{ "SaveBeatmapAsAction",
                                          "ui.mobile.export_chart",
                                          ICON_MMM_SAVE,
                                          Requirement::Beatmap },
                                   Entry{ "ExportBeatmapScreenshotAction",
                                          "ui.file.long_screenshot",
                                          ICON_MMM_SAVE,
                                          Requirement::Beatmap },
                                   Entry{ "PackBeatmapAction",
                                          "ui.file.pack",
                                          ICON_MMM_PACK,
                                          Requirement::Project },
                                   Entry{ "CloseProjectAction",
                                          "ui.file.close_pro",
                                          ICON_MMM_CLOSE,
                                          Requirement::Project } };

/// @brief 打开系统选文件界面，然后交给桌面拖入谱包共用的临时项目流程。
/// @details 取消不产生项目请求；选择失败沿用公共项目失败弹窗。
/// 回调不持有本帧绘图状态，因此来自平台的延迟结果不会访问已收起的抽屉。
/// 文件选择器返回的本地路径保留原包名，临时项目另存时可复用该名称。
/// 业务层自行确认活动工程是否需要先保存，文件选择阶段不改变工程生命周期。
/// @warning 用户触发的低频操作，解包由项目切换流程负责。
void chooseProjectPackage()
{
    // 某些系统选择器会让应用暂时失焦，打开反馈在失焦发生前提交。
    PlayPopupOpenFeedback();
    NativeFileDialog::openProjectPackageAsync([](nfdresult_t        result,
                                                 const std::string& selected) {
        if ( result == NFD_CANCEL ) return;
        if ( result != NFD_OKAY || selected.empty() ) {
            // 平台复制失败时还没有可用于打开的本地路径，保留包类型提示，
            // 让失败显示在公共项目弹窗而不误报为目录打开失败。
            Event::ProjectOpenFailedEvent failed;
            failed.m_isPackage = true;
            failed.m_errorMessage =
                TR("ui.mobile.open_package_picker_error").toString();
            Event::EventBus::instance().publish(failed);
            return;
        }

        // 路径先完成 UTF-8 转换，再按值交给与文件树共享的项目事件。
        MenuUtil::submitProjectPackageSelection(Config::utf8ToPath(selected));
    });
}

/// @brief 按实际文字和列宽量出一行动作高度，与文件页预留区域共用。
/// @warning 可见帧只测量固定数量标签，不访问项目或文件系统。
ImVec2 actionRowSize(std::span<const Entry> entries, std::size_t first,
                     float width, float scale)
{
    ImVec2 size{ width, 48 * scale };
    // 同行两列共用较高标签，窄屏和大字号不能把最后一个入口裁掉。
    for ( auto i = first; i < std::min(first + 2, entries.size()); ++i )
        size.y = std::max(
            size.y,
            mobileActionButtonSize(TR(entries[i].m_label).data(), size).y);
    return size;
}

/// @brief 两列按钮共用整行高度，长英文不挤压相邻按钮。
/// @param entries 固定入口表，不在绘制时创建或注册动作。
/// @param manager 只借用当前帧的应用上下文。
/// @param scale 最小指尖命中高度的缩放。
/// @return 任一普通动作成功派发时返回真。
/// @warning 热路径不复制共享所有权；谱面检查使用现有轻量查询。
/// @details 所有条目保持固定顺序，灰色项目不能被折叠后替换为别的动作。
/// 第一列和第二列均通过统一触摸按钮，手指从标签起滑仍能交给滚动器。
/// 该函数不会保存已注册处理器的指针，生命周期由主菜单注册表保证。
/// 不在这里调用工具的 update 或 renderDeferred，避免后台任务重复推进。
/// 用户选中不同谱面后下一帧重新查询条件，不能缓存项目观察指针。
/// 返回值仅表示派发成功，不表示后台导出或更新下载已经完成。
bool actions(std::span<const Entry> entries, UIManager& manager, float scale)
{
    // 父窗口已经扣除内边距与滚动条，这里只扣两列之间的一次间距。
    // 不使用桌面菜单的内容宽度，避免长标题撑大移动抽屉。
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float width =
        std::max(1.0f, (ImGui::GetContentRegionAvail().x - gap) * .5f);
    // 不从窗口焦点猜测编辑目标；上下文检查与桌面工具入口保持一致。
    const bool project =
        Logic::EditorEngine::instance().getCurrentProject() != nullptr;
    const bool beatmap   = MenuUtil::hasActiveBeatmap(true);
    bool       activated = false;
    for ( std::size_t i = 0; i < entries.size(); i += 2 ) {
        // 最小高度保留指尖目标；同行中较长标签决定两侧共同高度。
        // 奇数末项保持半宽，下一分组仍从完整新行开始。
        const auto size = actionRowSize(entries, i, width, scale);
        for ( std::size_t j = i; j < std::min(i + 2, entries.size()); ++j ) {
            const auto& entry = entries[j];
            const bool  enabled =
                entry.m_requirement == Requirement::None ||
                (entry.m_requirement == Requirement::Project && project) ||
                (entry.m_requirement == Requirement::Beatmap && beatmap);
            // 桌面目录与停靠专用入口显式禁用，不能在安卓调用 xdg-open。
            // 禁用区域只包围一个按钮，不能让项目门禁泄漏到插件与帮助入口。
            // 描述表不拥有动作，不能为检测可用性重复创建动作处理器。
            ImGui::BeginDisabled(!enabled);
            if ( MobileActionButton(entry.m_action,
                                    entry.m_icon,
                                    TR(entry.m_label).data(),
                                    size) )
                activated |=
                    Interaction::executeAction(entry.m_action, &manager);
            // 执行失败时保留抽屉，让用户能切换项目后重试。
            // 成功结果在整组布局结束后交给外壳，不在按钮作用域内销毁宿主。
            ImGui::EndDisabled();
            if ( j == i && j + 1 < entries.size() ) ImGui::SameLine(0, gap);
        }
    }
    return activated;
}

/// @brief 分组开合状态放在当前抽屉的局部存储，避免引入全局状态。
/// @param id 固定身份独立于翻译和语言切换。
/// @param key 不含桌面键盘助记符的移动分组翻译键。
/// @param scale 触摸高度倍率。
/// @return 当前分组展开时返回真。
/// @warning 每帧仅访问窗口存储，不保存文件或持有字体指针。
bool section(const char* id, const char* key, float scale)
{
    // 状态存在当前窗口中；关闭抽屉后仍可保持分组展开位置。
    // 标题取翻译键，内部 ID 不随语言变化，因此切换语言不会折叠内容。
    auto*      storage = ImGui::GetStateStorage();
    const auto stateId = ImGui::GetID(id);
    bool       open    = storage->GetBool(stateId, false);
    // 使用普通触摸按钮，轻点释放与拖动滚动共用既有仲裁。
    if ( MobileActionButton(id,
                            open ? ICON_MMM_ARROW_DOWN : ICON_MMM_BARS,
                            TR(key).data(),
                            { ImGui::GetContentRegionAvail().x, 48 * scale },
                            open) ) {
        // 只在释放确认后更新，不把按住分组标题解释为连续切换。
        // 保持同一窗口存储键，手势中途滚动不会重置折叠状态。
        open = !open;
        storage->SetBool(stateId, open);
    }
    return open;
}

/// @brief 绘制二级文件操作，选中后由外壳退出当前抽屉。
/// @param manager 用于访问本帧业务动作和项目切换状态。
/// @param scale 当前设备的触摸尺寸倍率。
/// @return 任一操作成功派发时返回 true，由外壳恢复背景交互。
/// @details 谱包按钮横跨两列，长扩展名列表不缩小触摸区域。
/// 导出、打包和关闭沿用同一个列表，项目状态变化不会重排按钮位置。
/// @warning 仅菜单可见时绘制固定操作；文件授权只由明确点击启动。
bool drawMobileFileActions(UIManager& manager, float scale)
{
    // 从空工作区也可以选包。项目切换期间不启动第二个系统选择请求。
    ImGui::BeginDisabled(manager.isProjectTransitionInProgress());
    const bool package =
        MobileActionButton("OpenTemporaryProjectPackage",
                           ICON_MMM_FOLDER_OPEN,
                           TR("ui.mobile.open_package").data(),
                           { ImGui::GetContentRegionAvail().x, 48.0f * scale });
    ImGui::EndDisabled();
    // 平台选择器打开仍属于一次成功派发，最终结果由回调单独处理。
    if ( package ) chooseProjectPackage();

    // 保存、打包和关闭保留原有启用条件、未保存确认及导出任务。
    return actions(FILE_ACTIONS, manager, scale) || package;
}
}  // namespace

/// @brief 文件树顶部只预留一个与实际文字高度一致的二级菜单按钮。
/// @param availableWidth 扣除抽屉左右内边距后的按钮宽度。
/// @param scale 当前触摸尺寸倍率。
/// @return 与文件页绘制时相同的按钮高度，不包含面板内边距。
/// @warning 可见帧只测量一个标签，不访问文件系统。
float mobileFileMenuHeight(float availableWidth, float scale)
{
    return mobileActionButtonSize(TR("ui.mobile.file_actions").data(),
                                  { availableWidth, 48.0f * scale })
        .y;
}

/// @brief 点击文件操作后展开第二级操作，成功派发时关闭弹层。
/// @param manager 提供活动项目状态与公用业务动作宿主。
/// @param scale 当前触摸尺寸倍率。
/// @return 用户派发实际文件动作时返回 true，单纯展开菜单保持抽屉打开。
/// @details 弹层依附文件页。切到其他资源分类后不再提交该弹层，避免遮住新页面。
/// 列宽与视口边界每帧重算，旋转后不沿用上次打开时的矩形。
/// @warning UI 可见帧只访问当前控件和菜单，文件操作由用户激活触发。
bool drawMobileFileMenu(UIManager& manager, float scale)
{
    // 弹层身份独立于翻译，切换语言时同一个菜单保留自己的滚动位置。
    constexpr const char* MENU_ID = "MobileFileMenu";
    const float           width   = ImGui::GetContentRegionAvail().x;
    if ( MobileActionButton("MobileFileActionsButton",
                            ICON_MMM_BARS,
                            TR("ui.mobile.file_actions").data(),
                            { width, 48.0f * scale }) )
        FeedbackOpenPopup(MENU_ID);

    // 窄屏按抽屉宽度换行，横屏高度不足时交给弹层自身滚动。
    const auto work = ImGui::GetMainViewport()->WorkSize;
    ImGui::SetNextWindowSizeConstraints({ std::min(width, work.x), 0.0f },
                                        work);
    if ( !ImGui::BeginPopup(MENU_ID) ) return false;
    const bool activated = drawMobileFileActions(manager, scale);
    // 必须在弹层作用域内关闭，外壳随后才能解除抽屉遮罩。
    if ( activated ) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return activated;
}

/// @brief 仅组合移动菜单，工具生命周期与弹窗仍由公共动作拥有。
/// @details 返回激活结果后外壳收起抽屉，避免遮罩盖住新打开的工具。
/// 各分组独立折叠，主窗口开关始终留在抽屉顶部。
/// 目录入口受安卓私有存储限制，明确展示说明而不伪造打开成功。
/// @warning 每帧固定表遍历，不扫描插件、访问目录或触发更新请求。
bool drawMobileDrawerMenus(UIManager& manager, float scale)
{
    // 普通工具成功激活才解除背景遮罩；显示偏好切换可在抽屉中连续操作。
    // 打开请求仍由公共菜单的延迟阶段处理，移动绘制不自行 Begin 工具窗口。
    bool activated = false;
    if ( section("MobileFile", "ui.mobile.file", scale) ) {
        // 与文件页共用同一入口表，导出保留格式选择，关闭保留未保存确认。
        activated |= drawMobileFileActions(manager, scale);
    }
    if ( section("MobileTools", "ui.mobile.tools", scale) ) {
        // 测量读取项目音频，但不要求当前已有活动谱面。
        // 检测和元数据入口允许先打开空工具，再由原视图提示选择谱面。
        // 数据源替换与节拍对齐会修改谱面，必须保留原业务的活动目标检查。
        // 对齐沿用同一撤销事务，移动端不能另行取整后绕过历史系统。
        // 模板工具通过公共动作定位时间线，不依赖时间线面板是否可见。
        // 倍速导出沿用后台任务状态，禁止在绘制时直接转码音频。
        // 插件列表与重载沿用应用级实例，不能因抽屉关闭重新创建插件。
        // 列表展示只借用文字与图标，不在此扫描磁盘或重载脚本。
        const std::array entries{ Entry{ "OpenBpmMeasurementAction",
                                         "ui.tools.bpm_measure",
                                         ICON_MMM_MUSIC,
                                         Requirement::Project },
                                  Entry{ "ToggleOverlapCheckWindowAction",
                                         "ui.tools.overlap_check",
                                         ICON_MMM_SELECT_ALL },
                                  Entry{ "ToggleMetadataEditorWindowAction",
                                         "ui.tools.metadata_editor",
                                         ICON_MMM_PEN },
                                  Entry{ "OpenDataSourceReplaceWindowAction",
                                         "ui.tools.data_source_replace",
                                         ICON_MMM_EXCHANGE,
                                         Requirement::Beatmap },
                                  Entry{ "AlignSelectedToCommonBeatsAction",
                                         "ui.tools.format",
                                         ICON_MMM_MAGNET,
                                         Requirement::Beatmap },
                                  Entry{ "OpenTimingTemplateAction",
                                         "ui.tools.timing_template",
                                         ICON_MMM_CLOCK,
                                         Requirement::Beatmap },
                                  Entry{ "OpenBeatmapSpeedExportAction",
                                         "ui.tools.speed_export",
                                         ICON_MMM_SPEEDOMETER,
                                         Requirement::Beatmap },
                                  Entry{ "OpenPluginListAction",
                                         "ui.tools.plugin_list",
                                         ICON_MMM_PUZZLE },
                                  Entry{ "ReloadPluginsAction",
                                         "ui.tools.reload_plugins",
                                         ICON_MMM_REFRESH } };
        activated |= actions(entries, manager, scale);
    }
    if ( section("MobileView", "ui.mobile.view", scale) ) {
        // 直接读取配置中的当前值，其他设置入口的变化下一帧即可反映。
        // 仅点击时通过正式开关动作保存，绘制本身不写配置。
        auto& settings = Config::AppConfig::instance().getEditorSettings();
        // 窗口开关已在顶部提供，此处补充内容显示偏好，不重复维护显隐值。
        if ( MobileActionButton(
                 "AnnotationDetailsToggleAction",
                 ICON_MMM_COMMENT,
                 TR("ui.view.annotation_details").data(),
                 { ImGui::GetContentRegionAvail().x, 48 * scale },
                 settings.showAnnotationDetails) )
            Interaction::executeAction("AnnotationDetailsToggleAction",
                                       &manager);
        // 工具栏内容由移动工作台和参数组分别组合，桌面停靠配置不应用于移动布局。
        ImGui::TextWrapped("%s", TR("ui.mobile.desktop_view_options").data());
    }
    if ( section("MobileHelp", "ui.mobile.help", scale) ) {
        // 欢迎页复用主区标签；更新动作沿用证书校验及更新弹窗。
        // 关于动作拥有跨帧模态状态，不能在抽屉内创建同名第二实例。
        // 安卓应用私有目录对系统文件管理器不可见，不能当成普通路径传出。
        // 明确禁用三个目录按钮并常驻说明，避免给用户无响应的假入口。
        // 该限制只属于移动呈现层，桌面帮助菜单继续正常打开原生目录。
        const std::array entries{
            Entry{ "OpenWelcomeAction", "ui.welcome.title", ICON_MMM_BOOK },
            Entry{ "CheckUpdateAction",
                   "ui.help.check_update",
                   ICON_MMM_DOWNLOAD },
            Entry{ "ShowAboutAction", "ui.help.about", ICON_MMM_INFO_CIRCLE },
            Entry{ "OpenConfigurationAction",
                   "ui.help.open_software_configuration",
                   ICON_MMM_COG,
                   Requirement::Desktop },
            Entry{ "OpenSkinsDirectoryAction",
                   "ui.help.open_skins_directory",
                   ICON_MMM_PAINT_BRUSH,
                   Requirement::Desktop },
            Entry{ "OpenPluginsDirectoryAction",
                   "ui.help.open_plugins_directory",
                   ICON_MMM_PUZZLE,
                   Requirement::Desktop }
        };
        activated |= actions(entries, manager, scale);
        // 私有目录不能交给安卓系统文件管理器，说明始终可见且不依赖 Hover。
        ImGui::TextWrapped(
            "%s", TR("ui.mobile.private_directory_unavailable").data());
    }
    // 此处不结束抽屉窗口，外壳需要先完成自己的 Begin/End 配对。
    // 打开工具后收起只改变外壳遮罩，不关闭工具自身的会话状态。
    return activated;
}
}  // namespace MMM::UI
