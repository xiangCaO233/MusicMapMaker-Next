#define IMGUI_DEFINE_MATH_OPERATORS

#include "canvas/AnnotationTableWindow.h"
#include "config/EditorSettings.h"
#include "config/VisualConfig.h"
#include "presentation/AnnotationTablePresentation.h"
#include "ui/interaction/EditorInteraction.h"

#include "canvas/AuxiliaryWindowState.h"
#include "canvas/AuxiliaryWindowUi.h"
#include "config/AppConfig.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/TranslationFormat.h"
#include "event/core/EventBus.h"
#include "event/logic/LogicCommandEvent.h"
#include "imgui.h"
#include "log/colorful-log.h"
#include "logic/GalleryAccess.h"
#include "ui/UIManager.h"
#include "ui/imgui/markdown/AnnotationImageCache.h"
#include "ui/imgui/markdown/MarkdownRenderer.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/TimeFormatUtils.h"
#include "ui/utils/UIThemeUtils.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ImGuiFileDialog.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fmt/format.h>
#include <imgui_internal.h>
#include <nfd.h>
#include <string>

namespace MMM::Canvas
{
namespace
{
/// @brief 批注表读取逻辑缓存的最小间隔，单位秒。
///
/// UI 帧率可能远高于逻辑缓存更新频率。该间隔只限制加锁查询，不延迟
/// 已经复制到窗口内的数据绘制，也不参与批注逻辑命令的提交。
constexpr double ANNOTATION_TABLE_REFRESH_INTERVAL_SECONDS = 0.1;

/// @brief 获取批注目标类型对应的翻译键。
/// @param targetKind 批注目标类型。
/// @return 可交给翻译系统的稳定键。
const char* annotationTargetLabelKey(
    ::MMM::BeatmapAnnotationTargetKind targetKind)
{
    // 翻译键在绘制时再解析，使运行期间切换语言后不必重建批注缓存。
    // 未知枚举值与时间戳目标共享安全回退键，避免把内部数值直接暴露到 UI。
    switch ( targetKind ) {
    case ::MMM::BeatmapAnnotationTargetKind::PLAYER_OBJECT:
        return "ui.annotation.target.player_object";
    case ::MMM::BeatmapAnnotationTargetKind::AUDIO_SAMPLE:
        return "ui.annotation.target.audio_sample";
    case ::MMM::BeatmapAnnotationTargetKind::TIMESTAMP:
    default: return "ui.annotation.target.timestamp";
    }
}

/// @brief 匿名展览批注与没有记录作者的旧谱面批注使用各自的提示。
/// @warning 绘制时仅借用已发布正文和翻译；不会根据账号名推断归属。
const char* annotationAuthor(const AnnotationTableRow& row)
{
    if ( !row.author.empty() ) return row.author.c_str();
    return row.galleryEntryId > 0 ? TR("ui.annotation.table.anonymous").data()
                                  : TR("ui.annotation.unknown_author").data();
}

/// @brief 消息跳转、表格双击与跳转按钮使用相同的播放时间基准。
/// @param row 当前表格快照中的批注，时间戳在逻辑命令入队前转换完毕。
/// @warning 只在用户主动定位时发一条命令，不从渲染线程修改会话时钟。
void seekToAnnotation(const AnnotationTableRow& row)
{
    // 视觉偏移由客户端本地设置决定，不能取自作者环境或网络中的预览文案。
    const float offset = Config::AppConfig::instance()
                             .getVisualConfig()
                             .getEffectiveVisualOffset();
    Event::EventBus::instance().publish(
        Event::LogicCommandEvent(Logic::CmdSeek{ row.timestamp - offset }));
}

/// @brief 将界面序号转换为导出格式，避免未知序号进入写文件逻辑。
/// @param index 下拉框的零基序号。
/// @return 对应的导出格式，越界时回退纯文本。
/// @details 选择序号只属于窗口状态，不会写入谱面或导出文件。
/// 文件后缀和实际编码均以转换后的枚举决定，防止两者脱节。
AnnotationExportFormat exportFormatFromIndex(int index)
{
    switch ( index ) {
    case 1: return AnnotationExportFormat::Docx;
    case 2: return AnnotationExportFormat::Xlsx;
    default: return AnnotationExportFormat::Txt;
    }
}

/// @brief 获取文件格式的扩展名，供两个文件选择器共用。
/// @param format 当前锁定的导出格式。
/// @return 不带点的 ASCII 扩展名。
/// @details 原生过滤器需要无点形式，内置过滤器由调用方补点。
/// 统一此映射可防止扩展名与压缩包内容格式发生错配。
const char* exportExtension(AnnotationExportFormat format)
{
    switch ( format ) {
    case AnnotationExportFormat::Docx: return "docx";
    case AnnotationExportFormat::Xlsx: return "xlsx";
    default: return "txt";
    }
}

/// @brief 在用户触发导出时解析当前语言的所有文件标签。
/// @return 不依赖翻译系统临时缓冲区的独立字符串集合。
/// @details 备注表允许运行中切换语言，标签必须在导出当下采样。
/// 导出器本身不访问全局翻译系统，便于独立测试与后续复用。
/// TXT 和 DOCX 使用作者标签，XLSX 同时使用四个列标题。
/// 类型标签与轨道前缀按当前语言拼接，正文始终保留原文。
AnnotationExportLabels makeExportLabels()
{
    return {
        .track           = TR("ui.annotation.export.track").toString(),
        .bgmTrack        = TR("ui.annotation.export.bgm_track").toString(),
        .note            = TR("ui.annotation.export.note").toString(),
        .hold            = TR("ui.annotation.export.hold").toString(),
        .flick           = TR("ui.annotation.export.flick").toString(),
        .polyline        = TR("ui.annotation.export.polyline").toString(),
        .polylineSubNote = TR("ui.annotation.export.sub_note").toString(),
        .sample          = TR("ui.annotation.export.sample").toString(),
        .playerObject    = TR("ui.annotation.export.object").toString(),
        .targetMissing   = TR("ui.annotation.export.missing").toString(),
        .author          = TR("ui.annotation.export.author").toString(),
        .positionHeader  = TR("ui.annotation.export.position").toString(),
        .targetHeader    = TR("ui.annotation.export.target").toString(),
        .authorHeader    = TR("ui.annotation.export.author").toString(),
        .contentHeader   = TR("ui.annotation.table.content").toString(),
        .anonymousAuthor = TR("ui.annotation.table.anonymous").toString(),
    };
}
}  // namespace

/// @brief 创建批注表辅助窗口并注册稳定的 UI 视图名称。
/// @param name UIManager 用于查找视图的稳定名称。
///
/// 可见性、数据缓存与选择状态均由本类独立持有，不继承时间线窗口的
/// 生命周期；构造时保持关闭，等待菜单命令显式激活。
AnnotationTableWindow::AnnotationTableWindow(const std::string& name)
    : UI::IUIView(name), m_presentation(createAnnotationTablePresentation())
{
}
/// @brief 平台对象在完整类型可见处析构，不在头文件要求移动实现。
AnnotationTableWindow::~AnnotationTableWindow() = default;

/// @brief 查询批注表窗口自身的可见状态。
/// @return 窗口应参与本帧绘制时返回 true。
bool AnnotationTableWindow::isWindowOpen() const
{
    return m_isWindowOpen;
}

/// @brief 直接设置窗口可见状态并初始化下一帧恢复动作。
/// @param open 是否打开批注表。
///
/// 这是菜单勾选等“设为某状态”的入口；与 activateWindow 的切换语义
/// 分开，避免外部调用方必须知道窗口当前是否聚焦或是否位于屏幕外。
void AnnotationTableWindow::setWindowOpen(bool open)
{
    // 新打开的窗口需要检查旧 ImGui 布局是否仍在显示器工作区内，但菜单
    // 勾选不应强抢焦点，焦点请求只由明确的激活命令发起。
    m_isWindowOpen          = open;
    m_shouldRecoverWindow   = open;
    m_shouldFocusWindow     = false;
    m_isFocusedAndReachable = false;
    m_nextDataRefreshTime   = 0.0;
    // 关闭时立即释放与项目绑定的数据，杜绝下次打开短暂显示旧谱面批注。
    if ( !open ) resetData();
}

/// @brief 按辅助窗口统一规则切换、恢复或聚焦批注表。
///
/// 已聚焦且可达时再次激活表示关闭；隐藏、失焦或落在屏幕外时则保持打开，
/// 并在下一帧请求恢复和聚焦。
void AnnotationTableWindow::activateWindow()
{
    // 公共解析器统一时间线表、批注表等辅助窗口的菜单交互语义。
    const auto activation = resolveAuxiliaryWindowActivation(
        isWindowOpen(), m_isFocusedAndReachable);
    m_isWindowOpen        = activation.open;
    m_shouldFocusWindow   = activation.requestFocus;
    m_shouldRecoverWindow = activation.requestRecovery;
    // 激活后立刻允许刷新，避免沿用关闭前的节流截止时间。
    m_nextDataRefreshTime = 0.0;
    if ( !activation.open ) {
        // 关闭分支同步清空可达状态和项目数据，保持与标题栏关闭行为一致。
        m_isFocusedAndReachable = false;
        resetData();
    }
}

/// @brief 数据刷新后按稳定 ID 恢复选择，而不是沿用可能失效的行号。
/// @param selectedId 刷新前选中批注的稳定 ID；空值表示没有历史选择。
///
/// 删除或插入批注会改变排序索引。通过 ID 重定位可以保持用户正在阅读的
/// 批注；目标已经被删除时选择第一行，为键盘与详情区提供确定起点。
void AnnotationTableWindow::restoreSelection(const std::string& selectedId)
{
    m_selectedRow.reset();
    const auto& rows = m_data.rows();
    if ( !selectedId.empty() ) {
        // 数据量通常较小，且只在版本变化时线性查找；无需维护额外索引。
        const auto selected =
            std::find_if(rows.begin(), rows.end(), [&](const auto& row) {
                return row.id == selectedId;
            });
        if ( selected != rows.end() ) {
            m_selectedRow =
                static_cast<std::size_t>(std::distance(rows.begin(), selected));
        }
    }
    // 历史项消失后选中首行，避免详情区因悬空索引继续引用旧容器。
    if ( !m_selectedRow && !rows.empty() ) m_selectedRow = 0U;
}

/// @brief 清空项目相关数据及当前详情选择。
///
/// 窗口控制标志由调用方分别处理，本函数只负责数据生命周期，便于关闭、
/// 会话失效和显式隐藏三条路径共享同一清理规则。
void AnnotationTableWindow::resetData()
{
    m_presentation->reset();
    m_data.reset();
    m_dataStatus  = AnnotationTableDataStatus::Close;
    m_targetEntry = m_targetPost = 0;
    m_selectedRow.reset();
}

/// @brief 从数据层发现活动谱面失效时完整关闭窗口。
///
/// 与 resetData 相比，这里还重置所有一次性 UI 请求，防止关闭后的下一帧
/// 残留 SetNextWindowFocus 或位置恢复操作影响别的窗口。
void AnnotationTableWindow::closeWindow()
{
    m_isWindowOpen          = false;
    m_shouldRecoverWindow   = false;
    m_shouldFocusWindow     = false;
    m_isFocusedAndReachable = false;
    m_nextDataRefreshTime   = 0.0;
    resetData();
}

/// @brief 将快照写入选定文件，并按成功状态记录下次选择目录。
/// @param selectedPath 文件选择器返回的路径。
/// @warning 用户显式确认路径：生成全部内容和写磁盘均仅在此执行。
/// @details 同一入口处理原生和内置文件选择器，避免两套输出路径分叉。
/// 弹窗开启时锁定格式，确认时不能被背景窗口的选项变化影响。
/// 已解析的表格数据不再借用活动会话；导出过程中不持会话锁。
/// 失败详情写日志，界面只显示本地化结果，避免露出平台错误码。
/// 导出完成后再保存最近目录，取消或失败不会改写用户偏好。
void AnnotationTableWindow::exportToPath(
    const std::filesystem::path& selectedPath)
{
    // 桌面和移动选择器都可能在切换项目后才回传路径。
    // 即使暂存项目已关闭，也不能把残留的远端行当作普通谱面批注导出。
    if ( m_data.gallery() || !Logic::currentGalleryAccess().canPersist() )
        return;
    // 扩展名由打开弹窗时的格式决定；NFD 与内置对话框都可能返回无后缀路径。
    auto path = selectedPath;
    // 用户手输任意后缀时按所选格式归一，内容与文件名保持一致。
    // 这一处理也覆盖部分原生选择器不自动添加扩展名的情况。
    path.replace_extension(exportExtension(m_dialogExportFormat));
    const auto labels  = makeExportLabels();
    const auto records = buildAnnotationExportRecords(
        // 这里消费同一刷新版本的行和 BPM 上下文。
        // build 函数只读值类型，不重入会话锁。
        m_data.rows(),
        m_data.timeFormatContext(),
        m_exportPosition == 1 ? AnnotationExportPosition::Beat
                              : AnnotationExportPosition::Timestamp,
        labels);
    std::string error;
    m_exportSucceeded = writeAnnotationExportFile(
        records, labels, m_dialogExportFormat, path, error);
    m_exportStatusKey = m_exportSucceeded ? "ui.annotation.export.success"
                                          : "ui.annotation.export.failed";
    if ( !m_exportSucceeded ) {
        // 原始错误保留在日志，用户仍可重新选择路径再次尝试。
        XERROR("Annotation export failed: {}", error);
        return;
    }
    // 最近目录只在文件完整落盘后更新，失败不改变用户的文件选择偏好。
    auto& app = Config::AppConfig::instance();
    app.getEditorSettings().lastFilePickerPath =
        Config::pathToUtf8(path.parent_path());
    app.save();
}

/// @brief 根据用户文件选择器偏好打开备注导出保存对话框。
/// @warning 点击导出后的低频路径；原生保存对话框会暂时阻塞当前线程。
/// @details 默认目录来自最近一次成功使用的文件选择器路径。
/// 建议名称固定为 annotations 加所选扩展名，不依赖谱面标题合法性。
/// 取消保存不是失败；仅平台错误或异常空成功路径显示失败提示。
/// NFD 返回的路径内存必须在同步写入结束后释放。
/// 内置弹窗则跨帧存在，由 renderExportFileDialog 消费确认结果。
/// 重复点击同一打开的弹窗不重复播放开启音效。
/// 文件格式过滤只用于限制建议后缀，最终后缀在共享入口再次规范化。
/// 对话框路径用 UTF-8 与 AppConfig 往返，避免 Windows 中文路径损坏。
/// 最近目录只在成功导出后更新，因此取消不会改变后续默认目录。
/// 原生对话框返回后不保留路径指针，防止跨帧悬空引用。
/// 此入口不负责修改谱面批注，导出是纯读取操作。
/// 成功提示在用户下一次操作之前持续显示，便于确认导出完成。
void AnnotationTableWindow::openExportFilePicker()
{
    m_dialogExportFormat = exportFormatFromIndex(m_exportFormat);
    m_exportStatusKey.clear();
    const char* extension = exportExtension(m_dialogExportFormat);
    const auto& settings  = Config::AppConfig::instance().getEditorSettings();
    const std::string directory = settings.lastFilePickerPath.empty()
                                      ? std::string(".")
                                      : settings.lastFilePickerPath;
    const std::string fileName  = fmt::format("annotations.{}", extension);
    if ( settings.filePickerStyle == Config::FilePickerStyle::Native ) {
        // 原生选择器不与 ImGui 的 Display 生命周期混合。
        // 选择完成即调用共享的 exportToPath 写入。
        ::MMM::UI::PlayPopupOpenFeedback();
        nfdu8char_t*            path     = nullptr;
        const nfdu8filteritem_t filter[] = { { "Annotation export",
                                               extension } };
        const auto              result   = UI::NativeFileDialog::saveFile(
            &path, filter, 1, directory.c_str(), fileName.c_str());
        if ( result == NFD_OKAY && path ) {
            // 文件名和格式仍在共享入口规范化，过滤器只提供选择建议。
            exportToPath(Config::utf8ToPath(path));
            NFD_FreePathU8(path);
        } else if ( result == NFD_ERROR || result == NFD_OKAY ) {
            // NFD_CANCEL 被有意排除，用户取消不应显示红色失败信息。
            const char* dialogError = NFD_GetError();
            XERROR("Annotation export file dialog failed: {}",
                   dialogError ? dialogError : "empty path");
            m_exportSucceeded = false;
            m_exportStatusKey = "ui.annotation.export.failed";
        }
        return;
    }

    IGFD::FileDialogConfig config;
    // Modal 保持保存流程完整，隐藏类型列避免用户把类型列误认成格式选择。
    // 格式已经由备注表下拉框确定，过滤器只允许当前一种扩展名。
    config.path              = directory;
    config.fileName          = fileName;
    config.countSelectionMax = 1;
    config.flags =
        ImGuiFileDialogFlags_Modal | ImGuiFileDialogFlags_HideColumnType;
    const bool wasOpen =
        ImGuiFileDialog::Instance()->IsOpened("AnnotationExportPicker");
    const std::string filter = fmt::format(".{}", extension);
    ImGuiFileDialog::Instance()->OpenDialog(
        "AnnotationExportPicker",
        TR("ui.annotation.export.dialog").data(),
        filter.c_str(),
        config);
    if ( !wasOpen &&
         ImGuiFileDialog::Instance()->IsOpened("AnnotationExportPicker") ) {
        ::MMM::UI::PlayPopupOpenFeedback();
    }
}

/// @brief 处理内置备注导出对话框，确认后只执行一次实际写入。
/// @param dpiScale 当前窗口内容缩放。
/// @warning UI 热路径：未确认时只消费固定的弹窗状态。
/// @details Display 返回 true 同时覆盖确认和取消，两者都必须 Close。
/// 弹层使用项目共用的居中样式；其窗口状态不进入用户布局文件。
/// 仅 IsOk 时把 UTF-8 路径转换为平台路径并触发实际导出。
/// 输入焦点停留在模态弹层时，备注表仍可保持已复制的数据快照。
void AnnotationTableWindow::renderExportFileDialog(float dpiScale)
{
    UI::Utils::CenteredModalPopupScope popupStyle(dpiScale);
    if ( ImGuiFileDialog::Instance()->IsOpened("AnnotationExportPicker") ) {
        UI::Utils::prepareCenteredModalWindow({ 600, 400 });
    }
    if ( ImGuiFileDialog::Instance()->Display(
             "AnnotationExportPicker",
             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                 ImGuiWindowFlags_NoSavedSettings,
             { 600, 400 }) ) {
        if ( ImGuiFileDialog::Instance()->IsOk() ) {
            // 文件对话框返回 UTF-8，Windows 路径不能直接以窄字节构造。
            exportToPath(Config::utf8ToPath(
                ImGuiFileDialog::Instance()->GetFilePathName()));
        }
        ImGuiFileDialog::Instance()->Close();
    }
}

/// @brief 刷新并绘制独立的批注表窗口。
/// @param sourceManager 当前 UI 管理器；批注表暂不需要反向访问管理器。
///
/// 本函数依次处理可见性、低频数据刷新、窗口恢复、表格虚拟化和详情预览。
/// 数据只由 AnnotationTableData 提供，不依赖时间线画布是否打开或渲染。
/// 导出选项位于表格滚动区外，长列表滚动时仍能选格式与定位方式。
/// 写文件只发生在点击和确认路径时，绝不进入 clipper 的逐行循环。
///
/// @warning UI 热路径：每帧调用。关闭时必须保持常量级早退；打开时会绘制
/// 可见表格行，但会话加锁刷新受固定间隔与版本号共同限制。
void AnnotationTableWindow::update(UI::UIManager* sourceManager)
{
    // UIManager 仍会更新已注册但隐藏的视图。这里尽早返回，既避免构造
    // ImGui 窗口，也确保关闭期间不持有任何活动项目的数据副本。
    if ( !isWindowOpen() ) {
        m_shouldRecoverWindow   = false;
        m_shouldFocusWindow     = false;
        m_isFocusedAndReachable = false;
        resetData();
        return;
    }

    // 普通选择保留滚动位置。只有消息中心发出的定位同时影响播放时间和表格视口。
    // 触屏视图也使用下方选中的详情，但没有桌面表格的列滚动逻辑。
    // 定位只影响命中后的第一帧，不能在正常浏览时持续拉回选中行。
    bool         revealRow = false;
    const double now       = ImGui::GetTime();
    // GetTime 单调递增且与系统墙钟无关，修改系统时间不会造成刷新长期停滞。
    if ( now >= m_nextDataRefreshTime ) {
        // 在刷新前复制稳定 ID，而不是保留行引用；refresh 可能交换整个容器。
        std::string selectedId;
        const auto& rowsBeforeRefresh = m_data.rows();
        // selectedRow 可能来自上一个数据版本，取值前必须同时验证容器边界。
        if ( m_selectedRow && *m_selectedRow < rowsBeforeRefresh.size() ) {
            selectedId = rowsBeforeRefresh[*m_selectedRow].id;
        }
        // 数据层请求并读取不可变发布，窗口只消费 Ready/Pending/Close 状态。
        const auto refreshResult = m_data.refresh();
        m_dataStatus             = refreshResult.status;
        // 即使数据未变也推进截止时间，将批注投影请求控制在低频。
        m_nextDataRefreshTime = now + ANNOTATION_TABLE_REFRESH_INTERVAL_SECONDS;
        if ( m_dataStatus == AnnotationTableDataStatus::Close ) {
            // 没有活动谱面时关闭而不是展示空壳，保持菜单勾选状态真实。
            closeWindow();
            return;
        }
        // Pending 保留旧选择；只有行容器真正替换后才需要按 ID 重定位。
        if ( refreshResult.rowsChanged ) restoreSelection(selectedId);
        if ( sourceManager &&
             m_dataStatus == AnnotationTableDataStatus::Ready ) {
            const auto post = m_data.galleryPostId();
            // 展览切换可能经历没有有效快照的短暂阶段。仅在就绪后核对归属，
            // 防止旧表格第一次 Pending 就丢弃了刚刚点开的消息。
            if ( post != m_targetPost ) m_targetEntry = 0;
            const auto requested =
                sourceManager->takeGalleryAnnotationTarget(post);
            if ( requested > 0 ) {
                m_targetPost  = post;
                m_targetEntry = requested;
                // 请求只消费一次。如果服务器迟到，后续刷新不反复抢回键盘焦点。
                m_shouldFocusWindow = true;
            }
            // 打开表格、远端批注到达和逻辑快照发布不在同一帧。
            // 等待期间只随数据变动重查；同一时间可能有多条批注，不能靠时间匹配。
            // 旧快照已经匹配的行不依赖下一次刷新，重开同帖也能立即定位。
            // 只在有导航意图时搜索；渲染可见行的路径不会遍历全表。
            if ( m_targetEntry && (requested || refreshResult.rowsChanged) ) {
                const auto matches = [this](const auto& row) {
                    return row.galleryEntryId == m_targetEntry;
                };
                // 只有筛选挡住目标时才恢复全量列表，否则保留“只看自己”。
                if ( m_data.ownOnly() &&
                     std::ranges::none_of(m_data.rows(), matches) )
                    m_data.setOwnOnly(false);
                // 切换筛选会更新显示集合，此后必须重新借用行和索引。
                // 未命中时保留原选择，绝不能用第一行替代消息所指的批注。
                const auto& all    = m_data.rows();
                const auto  target = std::ranges::find_if(all, matches);
                if ( target != all.end() ) {
                    m_selectedRow =
                        static_cast<std::size_t>(target - all.begin());
                    // 在发布命令前清除目标，避免下一次修订刷新时重复跳转。
                    m_targetEntry = 0;
                    revealRow     = true;
                    seekToAnnotation(*target);
                }
            }
        }
    }

    // 辅助窗口直接遵循编辑器外观设置，所有像素量在此统一乘 DPI，避免
    // 高分屏下圆角与间距仍停留在逻辑像素尺寸。
    auto& editorSettings = Config::AppConfig::instance().getEditorSettings();
    const float dpiScale =
        Config::AppConfig::instance().getWindowContentScale();
    // 像素对齐后的圆角和间距在非整数 DPI 下更稳定，避免边框落在半像素上。
    const float windowRound =
        std::floor(editorSettings.aesthetics.windowRounding * dpiScale);
    const float frameRound =
        std::floor(editorSettings.aesthetics.frameRounding * dpiScale);
    const ImVec2 itemSpacing{
        std::floor(editorSettings.aesthetics.itemSpacing * dpiScale),
        std::floor(editorSettings.aesthetics.itemSpacing * dpiScale),
    };

    // 样式作用域覆盖窗口、表格子区域和弹出层；末尾必须严格弹出六项。
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        ImVec2(std::floor(editorSettings.aesthetics.windowPadding * dpiScale),
               std::floor(editorSettings.aesthetics.windowPadding * dpiScale)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, windowRound);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, windowRound);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, frameRound);
    // Popup 使用 frameRound 而非 windowRound，与按钮、输入框的视觉层级一致。
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, frameRound);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, itemSpacing);

    // 仅首次出现时指定默认大小，之后尊重用户在 imgui.ini 中保存的布局。
    ImGui::SetNextWindowSize(ImVec2(860.0F, 560.0F), ImGuiCond_FirstUseEver);
    // 平台仅在触控方案覆盖初次尺寸，桌面和鼠标方案保留原工作区布局。
    m_presentation->prepareWindow();
    if ( m_shouldFocusWindow ) {
        // SetNextWindowFocus 必须位于 Begin 之前，并且只消费一次激活请求。
        ImGui::SetNextWindowFocus();
    }
    // 可见标题允许翻译，### 后的稳定 ID 保证切换语言不会破坏停靠关系。
    std::string windowTitle =
        TR("ui.annotation.table.title").toString() + "###AnnotationTableWindow";
    bool& windowOpen = m_isWindowOpen;
    // 将成员直接交给 Begin 的关闭参数，标题栏操作可在本帧同步回写可见性。
    const bool wasOpenBeforeBegin = windowOpen;
    const bool opened = ImGui::Begin(windowTitle.c_str(), &windowOpen);
    // 原生标题栏关闭按钮没有走业务按钮包装，统一入口在此补发反馈音效。
    ::MMM::UI::FeedbackCurrentWindowCloseButton(wasOpenBeforeBegin,
                                                &windowOpen);
    if ( windowOpen ) {
        // 恢复只在显式打开或激活后执行一次，避免用户拖动窗口时被持续拉回。
        recoverCurrentAuxiliaryWindow(m_shouldRecoverWindow, dpiScale);
        const bool focused =
            ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
        // RootAndChildWindows 使详情 Child 或表格滚动区域获得焦点时，辅助
        // 窗口整体仍被视为已激活。
        const bool reachable = isCurrentAuxiliaryWindowReachable(dpiScale);
        const bool popupOpen = ImGui::IsPopupOpen(
            nullptr,
            ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        // 弹窗会暂时转移焦点，此时延续上一帧的可达状态，避免菜单误判为
        // 失焦并重复激活；真正不可达时仍允许恢复到当前显示器。
        m_isFocusedAndReachable = resolveAuxiliaryWindowFocusedAndReachable(
            m_isFocusedAndReachable, reachable, focused, popupOpen);
    } else {
        // Begin 后发现标题栏已关闭时不再保留上一帧的聚焦可达结论。
        m_isFocusedAndReachable = false;
    }
    // Begin 已消费本帧的一次性请求，无论窗口内容是否因折叠而实际绘制。
    m_shouldRecoverWindow = false;
    m_shouldFocusWindow   = false;

    if ( opened ) {
        // opened 为 false 只表示窗口折叠或被裁剪；Begin/End 和样式栈仍需配对。
        if ( m_dataStatus != AnnotationTableDataStatus::Ready ) {
            // Pending 时保留窗口结构并显示同步状态，不把旧缓存冒充最新数据。
            ImGui::TextDisabled("%s", TR("ui.annotation.table.syncing").data());
        } else {
            if ( m_data.gallery() ) {
                // 筛选是展览阅览偏好，与谱面渲染和服务端存储完全独立。
                // 普通谱面的自填作者不是账号归属，因此不提供此筛选。
                auto ownOnly = m_data.ownOnly();
                if ( UI::FeedbackCheckbox(
                         TR("ui.annotation.table.own_only").data(),
                         &ownOnly) ) {
                    // 保存稳定 ID 再交换显示行。仍然匹配的当前项保持选中；
                    // 若所选项被筛掉，则按表格惯例回到第一条可见批注。
                    const auto& previous = m_data.rows();
                    const auto  selectedId =
                        m_selectedRow && *m_selectedRow < previous.size()
                            ? previous[*m_selectedRow].id
                            : std::string{};
                    m_data.setOwnOnly(ownOnly);
                    restoreSelection(selectedId);
                }
            }
            const auto& rows = m_data.rows();
            // 汇总文字与操作提示放在滚动表格外，滚动大量行时仍保持可见。
            ImGui::Text(
                "%s", TR_FMT("ui.annotation.table.count", rows.size()).c_str());
            // TR_FMT 临时字符串存活到完整表达式结束，ImGui 会在调用内复制文本。
            ImGui::SameLine();
            if ( !m_presentation->touchLayout() )
                ImGui::TextDisabled("%s",
                                    TR("ui.annotation.table.hint").data());

            // 展览表仍保留跳转、筛选和批注操作，隐藏会向外部文件写数据的整组控件。
            if ( !m_data.gallery() &&
                 Logic::currentGalleryAccess().canPersist() ) {
                // 选择项固定且很少，保持在滚动表格外，使长批注表仍能直接导出。
                // 文件格式与定位方式是正交选项，三种输出共用同一套记录。
                // Combo 的隐藏 ID 保证切换翻译后控件身份不变。
                const char* formats[]   = { "TXT", "DOCX", "XLSX" };
                const char* positions[] = {
                    TR("ui.annotation.export.timestamp").data(),
                    TR("ui.annotation.export.beat").data(),
                };
                // 明示两个选择器的含义，避免只凭当前值猜测哪个是定位方式。
                // 标签跟随语言即时翻译，隐藏 Combo ID 则保持稳定。
                // 固定宽度只影响当前操作行，不改动下面表格的列宽。
                // 当前选择仅保存在窗口实例中，不写回谱面配置。
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(
                    TR("ui.annotation.export.format").data());
                ImGui::SameLine();
                ImGui::SetNextItemWidth(120.0F * dpiScale);
                UI::FeedbackCombo(
                    "##AnnotationExportFormat", &m_exportFormat, formats, 3);
                if ( !m_presentation->touchLayout() ) ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(
                    TR("ui.annotation.export.position").data());
                ImGui::SameLine();
                ImGui::SetNextItemWidth(130.0F * dpiScale);
                UI::FeedbackCombo("##AnnotationExportPosition",
                                  &m_exportPosition,
                                  positions,
                                  2);
                if ( !m_presentation->touchLayout() ) ImGui::SameLine();
                if ( UI::FeedbackButton(
                         TR("ui.annotation.export.button").data()) ) {
                    // 点击后才可能打开平台保存对话框；普通 UI 帧不碰文件系统。
                    openExportFilePicker();
                }
                if ( !m_exportStatusKey.empty() ) {
                    // 反馈保留到下一次导出，方便用户看到上一次的真实结果。
                    // 颜色只区分结果；文字仍是本地化内容以满足可读性。
                    ImGui::SameLine();
                    const ImVec4 color = m_exportSucceeded
                                             ? ImVec4(0.34F, 0.81F, 0.48F, 1.0F)
                                             : ImVec4(1.0F, 0.42F, 0.32F, 1.0F);
                    ImGui::TextColored(
                        color, "%s", TR(m_exportStatusKey.c_str()).data());
                }
            }

            // 详情区占可用高度的固定比例，并限制上下界；表格获得剩余空间，
            // 从而在矮窗口中仍保留至少一段可滚动的行区域。
            if ( !m_presentation->render(
                     m_data, m_selectedRow, sourceManager) ) {
                const float availableHeight = ImGui::GetContentRegionAvail().y;
                const float detailHeight =
                    // 比例用于适配常规窗口，上下界分别保障详情可读性与表格容量。
                    std::clamp(availableHeight * 0.38F, 150.0F, 260.0F);
                const float tableHeight =
                    // 扣除详情、主题间距和少量边界余量，避免两个区域发生重叠。
                    std::max(160.0F,
                             availableHeight - detailHeight -
                                 ImGui::GetStyle().ItemSpacing.y - 4.0F);
                // 表格负责结构化浏览，详情负责完整阅读；两者共享同一份只读
                // rows。
                constexpr ImGuiTableFlags tableFlags =
                    // 用户可以调整列宽，交替底色与边框提高长列表的横向可读性；
                    // ScrollY 将内容限制在计算出的 tableHeight 内。
                    ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                    ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersV |
                    ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
                if ( ImGui::BeginTable("AnnotationTableRows",
                                       8,
                                       tableFlags,
                                       ImVec2(0.0F, tableHeight)) ) {
                    // 禁用 ImGui 默认列菜单，避免与业务窗口自身的右键语义冲突。
                    if ( ImGuiTable* table = ImGui::GetCurrentTable() ) {
                        table->DisableDefaultContextMenu = true;
                    }
                    // 表头固定在纵向滚动区域顶部；数据行仍由 clipper 虚拟化。
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn(
                        TR("ui.annotation.table.index").data(),
                        // 序号列保持固定宽度，避免正文拉伸时漂移。
                        ImGuiTableColumnFlags_WidthFixed,
                        52.0F * dpiScale);
                    ImGui::TableSetupColumn(
                        TR("ui.annotation.timestamp").data(),
                        // 时间格式长度可预测，固定宽度留给正文。
                        ImGuiTableColumnFlags_WidthFixed,
                        125.0F * dpiScale);
                    ImGui::TableSetupColumn(
                        TR("ui.canvas.beat_index").data(),
                        // 拍号独立于时间显示偏好，固定宽度便于纵向核对。
                        ImGuiTableColumnFlags_WidthFixed,
                        70.0F * dpiScale);
                    ImGui::TableSetupColumn(
                        TR("ui.canvas.beat_fraction").data(),
                        // 分拍位使用约分后的短分数，列宽无需参与正文拉伸。
                        ImGuiTableColumnFlags_WidthFixed,
                        82.0F * dpiScale);
                    ImGui::TableSetupColumn(
                        TR("ui.annotation.target").data(),
                        // 目标类型与轨道号共同使用此固定列。
                        ImGuiTableColumnFlags_WidthFixed,
                        140.0F * dpiScale);
                    ImGui::TableSetupColumn(
                        TR("ui.annotation.author").data(),
                        // 作者和正文按相对权重分享剩余宽度。
                        ImGuiTableColumnFlags_WidthStretch,
                        0.75F);
                    ImGui::TableSetupColumn(
                        TR("ui.annotation.table.content").data(),
                        // 正文摘要权重更高，优先减少长文本截断。
                        ImGuiTableColumnFlags_WidthStretch,
                        1.7F);
                    // 两个操作按钮共享列宽。用翻译后较长标签计算，避免某种语言
                    // 下按钮文字截断或挤压正文列。
                    const ImGuiStyle& style = ImGui::GetStyle();
                    const float       actionButtonWidth =
                        std::max(
                            ImGui::CalcTextSize(
                                TR("ui.annotation.table.jump").data())
                                .x,
                            ImGui::CalcTextSize(TR("ui.common.delete").data())
                                .x) +
                        style.FramePadding.x * 2.0F;
                    const float actionColumnWidth =
                        actionButtonWidth * 2.0F +
                        // 两按钮之间保留主题定义的间距，
                        // 额外留白避免右侧边框贴近控件。
                        style.ItemSpacing.x + 8.0F * dpiScale;
                    ImGui::TableSetupColumn(
                        TR("ui.annotation.table.action").data(),
                        // 操作列不参与剩余宽度分配，始终容纳双按钮。
                        ImGuiTableColumnFlags_WidthFixed,
                        actionColumnWidth);
                    ImGui::TableHeadersRow();

                    // Clipper
                    // 只遍历当前可见行，批注正文很多时仍保持绘制开销稳定。
                    ImGuiListClipper clipper;
                    // rows 在整段绘制期间不变，因此 clipper
                    // 的总数与索引始终一致。
                    clipper.Begin(static_cast<int>(rows.size()));
                    // 消息目标可能远离当前视口。仅额外提交这一行，保留长表裁剪。
                    // 用户可在上方重置筛选，重新检查索引后才交给裁剪器。
                    if ( revealRow && m_selectedRow &&
                         *m_selectedRow < rows.size() )
                        clipper.IncludeItemByIndex(
                            static_cast<int>(*m_selectedRow));
                    while ( clipper.Step() ) {
                        // DisplayStart/DisplayEnd
                        // 已由当前滚动位置裁剪，循环中不得 再对全量 rows
                        // 排序或构造派生列表。
                        for ( int rowIndex = clipper.DisplayStart;
                              rowIndex < clipper.DisplayEnd;
                              ++rowIndex ) {
                            const auto index =
                                static_cast<std::size_t>(rowIndex);
                            // Clipper 返回有符号范围，转换发生在确认位于 rows
                            // 范围后。
                            const auto& row      = rows[index];
                            const bool  selected = m_selectedRow == index;
                            ImGui::TableNextRow();
                            // 每行首先创建跨列
                            // Selectable，之后各列内容覆盖在同一行上。
                            ImGui::TableSetColumnIndex(0);
                            // 显示序号与稳定控件 ID 分离，排序或翻译不会造成 ID
                            // 冲突。
                            const std::string rowLabel =
                                fmt::format("#{}###AnnotationTableRow_{}",
                                            index + 1U,
                                            index);
                            const bool rowClicked =
                                ::MMM::UI::FeedbackSelectable(
                                    rowLabel.c_str(),
                                    selected,
                                    ImGuiSelectableFlags_SpanAllColumns |
                                        ImGuiSelectableFlags_AllowOverlap,
                                    ImVec2(0.0F, ImGui::GetFrameHeight()));
                            // 以整行选择控件作为锚点，列内按钮的宽高不会影响对齐。
                            if ( revealRow && selected )
                                ImGui::SetScrollHereY(0.5F);
                            // AllowOverlap
                            // 允许同一行的操作按钮独立响应；只有点击
                            // 非按钮区域时 Selectable 才承担整行选择。
                            // 双击使用映射按键，行归属仍以实际悬停为准。
                            const bool rowDoubleClicked =
                                ImGui::IsItemHovered() &&
                                UI::Interaction::mouseDoubleClicked(
                                    ImGuiMouseButton_Left);
                            if ( rowClicked ) {
                                // 详情区引用索引只在当前 rows 生命周期内使用。
                                m_selectedRow = index;
                            }

                            // 单击只改变详情，显式双击才移动时间轴。
                            if ( rowDoubleClicked ) seekToAnnotation(row);
                            // 跳转不会自动关闭窗口，用户可以连续核对多条批注位置。

                            // 时间文本由批注表自己的 Timing
                            // 上下文格式化，不读取
                            // 时间线窗口快照，因此时间线隐藏时仍能正常显示拍号位置。
                            ImGui::TableSetColumnIndex(1);
                            ImGui::AlignTextToFramePadding();
                            const auto timeText =
                                MMM::UI::Utils::formatCanvasTime(
                                    row.timestamp, m_data.timeFormatContext());
                            ImGui::TextUnformatted(timeText.c_str());
                            // timeText 生命周期覆盖本次调用，TextUnformatted
                            // 不保存指针。

                            // 拍号与分拍位始终分列显示，不受全局时间格式偏好影响；
                            // 结构化换算复用已缓存节点，不在可见行循环中分配或排序。
                            const auto beatPosition =
                                MMM::UI::Utils::calculateCanvasBeatPosition(
                                    row.timestamp, m_data.timeFormatContext());
                            ImGui::TableSetColumnIndex(2);
                            ImGui::AlignTextToFramePadding();
                            if ( beatPosition.valid ) {
                                ImGui::Text("%lld",
                                            static_cast<long long>(
                                                beatPosition.beatNumber));
                            } else {
                                // 空 BPM
                                // 时间线无法推导拍位置，占位符也能区别合法零拍号。
                                ImGui::TextDisabled("-");
                            }
                            ImGui::TableSetColumnIndex(3);
                            ImGui::AlignTextToFramePadding();
                            if ( beatPosition.valid ) {
                                ImGui::Text("%d/%d",
                                            beatPosition.numerator,
                                            beatPosition.denominator);
                            } else {
                                ImGui::TextDisabled("-");
                            }

                            // 目标轨仅对存在具体轨道的批注显示；内部零基索引转换为
                            // 面向用户的一基编号，丢失目标另以醒目标记提示。
                            ImGui::TableSetColumnIndex(4);
                            ImGui::AlignTextToFramePadding();
                            ImGui::TextUnformatted(
                                TR(annotationTargetLabelKey(row.targetKind))
                                    .data());
                            // 轨道号仅作为目标类型的补充，不改变目标类型的翻译文本。
                            if ( row.track >= 0 ) {
                                ImGui::SameLine();
                                ImGui::TextDisabled("#%d", row.track + 1);
                            }
                            if ( row.targetMissing ) {
                                // 单字符警告保持表格紧凑，完整说明在下方详情中展示。
                                ImGui::SameLine();
                                ImGui::TextColored(
                                    ImVec4(1.0F, 0.42F, 0.32F, 1.0F), "!");
                            }

                            // 空作者使用翻译后的占位文本，不把空字符串渲染成空格。
                            // 只请求本表快照所属展览的头像。同步尚未交换时，
                            // 保留当前快照允许展示的作者文本。
                            ImGui::TableSetColumnIndex(5);
                            if ( !sourceManager ||
                                 !sourceManager->drawGalleryAnnotationCreator(
                                     m_data.galleryPostId(),
                                     row.galleryEntryId,
                                     ImGui::GetFrameHeight()) ) {
                                ImGui::AlignTextToFramePadding();
                                ImGui::TextUnformatted(annotationAuthor(row));
                            }

                            // 表格只显示 Markdown
                            // 首行作为摘要，完整正文留给详情区；
                            // 使用指针对避免为每个可见行创建临时子串。
                            ImGui::TableSetColumnIndex(6);
                            ImGui::AlignTextToFramePadding();
                            const auto firstLineEnd = row.content.find('\n');
                            // npos 分支使用完整长度，指针终点始终落在 string
                            // 存储范围内。
                            const std::size_t firstLineLength =
                                firstLineEnd == std::string::npos
                                    ? row.content.size()
                                    : firstLineEnd;
                            ImGui::TextUnformatted(
                                row.content.data(),
                                row.content.data() + firstLineLength);

                            // 操作列按当前单元格剩余宽度均分，窄窗口下仍保证正尺寸。
                            ImGui::TableSetColumnIndex(7);
                            const bool canEditRemote =
                                m_data.canEditGalleryAnnotation(row);
                            // 外部展览只向本人开放远端编辑。其余楼层只有跳转，
                            // 保证发布到只读展览的数据不会误送普通删除命令。
                            const bool hasSecondAction =
                                !m_data.gallery() || canEditRemote;
                            const float rowActionWidth =
                                // 列被用户压缩到极窄时以 1 像素兜底，避免向
                                // ImGui 传入负宽度后按钮反向占满可用区域。
                                std::max(
                                    1.0F,
                                    hasSecondAction
                                        ? (ImGui::GetContentRegionAvail().x -
                                           ImGui::GetStyle().ItemSpacing.x) /
                                              2.0F
                                        : ImGui::GetContentRegionAvail().x);
                            const std::string jumpLabel =
                                // ## 后缀只参与 ImGui ID，不会显示给用户。
                                fmt::format(
                                    "{}##AnnotationTableJump_{}",
                                    TR("ui.annotation.table.jump").view(),
                                    index);
                            if ( ::MMM::UI::FeedbackButton(
                                     jumpLabel.c_str(),
                                     ImVec2(rowActionWidth,
                                            ImGui::GetFrameHeight())) ) {
                                seekToAnnotation(row);
                            }
                            if ( !hasSecondAction ) continue;
                            ImGui::SameLine();
                            if ( canEditRemote ) {
                                // 远端编辑入口借用当前可见行，不把远端 ID
                                // 当成本机批注键。
                                // 打开共用弹窗之后由网络会话验证实际写入权限。
                                const auto editLabel =
                                    fmt::format("{}##GalleryAnnotationEdit_{}",
                                                TR("ui.annotation.edit").view(),
                                                index);
                                if ( UI::FeedbackButton(
                                         editLabel.c_str(),
                                         { rowActionWidth,
                                           ImGui::GetFrameHeight() }) )
                                    m_data.editGalleryAnnotation(row);
                                continue;
                            }
                            // 控件 ID
                            // 包含行号，使相同的翻译标签在每行仍保持唯一。
                            const std::string deleteLabel =
                                fmt::format("{}##AnnotationTableDelete_{}",
                                            TR("ui.common.delete").view(),
                                            index);
                            if ( ::MMM::UI::FeedbackButton(
                                     deleteLabel.c_str(),
                                     ImVec2(rowActionWidth,
                                            ImGui::GetFrameHeight())) ) {
                                // 删除通过逻辑命令排队；当前帧继续使用现有
                                // rows，等
                                // 下次修订号变化后统一刷新，避免迭代中修改容器。
                                Event::EventBus::instance().publish(
                                    // 仅传稳定
                                    // ID，不把表格行地址跨线程传给逻辑层。
                                    Event::LogicCommandEvent(
                                        Logic::CmdRemoveBeatmapAnnotation{
                                            row.id }));
                            }
                            // 逻辑命令只会在后续缓存修订中反映到
                            // rows，本循环继续 使用当前不可变快照，保证 clipper
                            // 的索引范围始终有效。
                        }
                    }
                    ImGui::EndTable();
                    // EndTable 在 BeginTable 成功的同一分支内调用，维持 ImGui
                    // 栈平衡。
                }

                if ( rows.empty() ) {
                    // 空状态位于表格之后，保留列标题以帮助用户理解窗口用途。
                    ImGui::TextDisabled(
                        "%s",
                        m_data.ownOnly()
                            ? TR("ui.annotation.table.own_empty").data()
                            : TR("ui.annotation.table.empty").data());
                } else if ( m_selectedRow && *m_selectedRow < rows.size() ) {
                    // 重新检查边界以防关闭或异步刷新后的过期选择进入详情绘制。
                    const auto& selected = rows[*m_selectedRow];
                    // selected 引用仅覆盖当前绘制分支，不会保存到下一帧。
                    // 详情使用独立可滚动 Child，长 Markdown
                    // 不会挤压或扩张主窗口。
                    ImGui::BeginChild("AnnotationTableDetail",
                                      ImVec2(0.0F, detailHeight),
                                      ImGuiChildFlags_Borders);
                    // 固定 Child ID 让 ImGui 跨帧保存详情正文自身的滚动位置。
                    // 标题行组合时间、作者与目标元数据，正文仍交给 Markdown
                    // 渲染器。
                    const auto timeText = MMM::UI::Utils::formatCanvasTime(
                        selected.timestamp, m_data.timeFormatContext());
                    ImGui::Text("%s: %s",
                                TR("ui.annotation.timestamp").data(),
                                timeText.c_str());
                    // 展览沿用统一署名，详情 Child 与列表拥有各自交互作用域。
                    // 访客可阅读公开身份，批注管理权限仍由会话和服务端判断。
                    // 普通项目的作者文本不用于联网查找账户。
                    // 作者与时间放在同一视觉行，点号只承担元数据分隔作用。
                    ImGui::SameLine();
                    if ( !sourceManager ||
                         !sourceManager->drawGalleryAnnotationCreator(
                             m_data.galleryPostId(),
                             selected.galleryEntryId,
                             ImGui::GetFrameHeight(),
                             true) )
                        ImGui::TextDisabled("· %s", annotationAuthor(selected));
                    // 目标状态另起一行，避免作者较长时挤掉目标与轨道提示。
                    ImGui::Text(
                        "%s: %s",
                        TR("ui.annotation.target").data(),
                        TR(annotationTargetLabelKey(selected.targetKind))
                            .data());
                    // 详情重复目标信息，使横向滚动表格后仍能独立理解正文上下文。
                    if ( selected.track >= 0 ) {
                        // 与表格列一致，面向用户展示一基轨道编号。
                        ImGui::SameLine();
                        ImGui::TextDisabled("#%d", selected.track + 1);
                    }
                    if ( selected.targetMissing ) {
                        // 丢失目标不影响批注正文可读性，只附加明确的状态警告。
                        ImGui::SameLine();
                        ImGui::TextColored(
                            ImVec4(1.0F, 0.42F, 0.32F, 1.0F),
                            "%s",
                            TR("ui.annotation.target_missing").data());
                    }
                    // 即使目标已丢失，作者、时间和正文仍是有效的批注历史信息。
                    ImGui::Separator();
                    // 分隔线明确区分结构化元数据与用户编写的自由格式正文。
                    // 正文保留完整 Markdown 语义，包括链接、图片和换行。
                    // 远端正文是来自其他用户的纯文本；只有本地批注沿用可交互
                    // Markdown。
                    const auto options = UI::annotationMarkdownOptions(
                        sourceManager,
                        selected.content,
                        { .interactiveLinks = !m_data.gallery() });
                    UI::renderMarkdown(
                        beatmapAnnotationMarkdown(selected.content), options);
                    // MarkdownRenderer 在当前 Child
                    // 的裁剪矩形内输出，滚动状态由 Child
                    // 自己保存，不会改变上方表格的滚动位置。
                    ImGui::EndChild();
                }
            }  // 桌面列表回退只在平台未呈现时执行。
        }
    }
    ImGui::End();
    // 对话框在宿主窗口 End 后绘制，可停靠表格不受模态窗口布局影响。
    renderExportFileDialog(dpiScale);
    // 与上方六次 PushStyleVar 成对，不能让批注表外观泄漏到其它停靠窗口。
    ImGui::PopStyleVar(6);

    // 标题栏关闭发生在 Begin 内；结束 ImGui 生命周期后再安全释放数据。
    if ( !windowOpen ) resetData();
    // 标题栏关闭时 m_isWindowOpen 已由 ImGui 写回；下一帧会命中早退路径，
    // 因此这里无需再调用 closeWindow 或重复操纵停靠状态。
}

}  // namespace MMM::Canvas
