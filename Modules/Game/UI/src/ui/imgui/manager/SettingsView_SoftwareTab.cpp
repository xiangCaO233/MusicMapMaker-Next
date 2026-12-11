#include "audio/AudioManager.h"
#include "common/LogicCommands.h"
#ifdef __ANDROID__
// Android 的资源目录由文档授权管理，不按桌面本地目录处理。
#    include "common/platform/DocumentStorage.h"
#    include "font/AsciiFontRasterizer.h"
#endif
#include "config/AppConfig.h"
#include "config/AppPaths.h"
#include "config/AudioPlaybackConfig.h"
#include "config/EditorConfig.h"
#include "config/EditorSettings.h"
#include "config/FontPreferenceValidator.h"
#include "config/McpPreferences.h"
#include "config/Utf8Path.h"
#include "config/skin/SkinConfig.h"
#include "config/skin/translation/Translation.h"
#include "event/core/EventBus.h"
#include "event/logic/LogicCommandEvent.h"
#include "graphic/imguivk/VKContext.h"
#include "graphic/theme/ImGuiThemeRegistry.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "log/colorful-log.h"
#include "logic/EditorEngine.h"
#include "logic/session/PlaybackController.h"
#include "ui/Icons.h"
#include "ui/McpConnectionSettings.h"
#include "ui/UIManager.h"
#include "ui/imgui/MainDockSpaceUI.h"
#include "ui/imgui/manager/SettingsView.h"
#include "ui/interaction/EditorInteraction.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/walkthrough/WalkthroughSpotlight.h"
#include "ui/workspace/IWorkspacePresentation.h"
#include <ImGuiFileDialog.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <nfd.h>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

namespace MMM::UI
{
namespace
{
/// @brief 默认皮肤目录名。
///
/// 该名称同时用于候选排序、无加载路径时的回退和恢复默认皮肤入口。
constexpr const char* kDefaultSkinDirectoryName = "mmm-default";

/// @brief 区分 ASCII 与 CJK 偏好，跨文件选择回调只传递成员身份。
using FontPreference = std::string Config::EditorSettings::*;

/// @brief 共享两类字体行的排版，只保留各控件独立的配置字段和标识。
/// @details 控件标识用于 ImGui
/// 焦点、文件选择器及个性化引导，不能由翻译文本推导。
/// 角色通过字段身份重新访问当前配置，不保存设置对象的跨帧引用。
struct FontSettingRow {
    const char*    m_label;        ///< 本帧的行标题，参与设置搜索。
    const char*    m_comboId;      ///< 保持现有组合框 ID，避免状态串行。
    const char*    m_browseLabel;  ///< 桌面按钮的可见文本和隐藏 ID。
    const char*    m_dialogId;     ///< 分离两种字体的内置模态状态。
    const char*    m_guideId;      ///< 引导按字体类型分别报告位置。
    FontPreference m_preference;   ///< 选择结果写入的字段。
};

/// @brief 提交一种字体的选择，图集更新留给图形上下文的安全阶段。
/// @param preference 当前配置中负责此文字集的字段。
/// @param value 皮肤字体名称、Default 或已选择的外部文件路径。
/// @warning 点击或选择文件完成时调用，不在原绘制回调中上传图集。
void selectFont(std::string& preference, const std::string& value)
{
    preference = value;
    // 选择写入配置独立于图形上下文，关闭阶段也可正常提交。
    if ( auto context = Graphic::VKContext::get() )
        context->get().requestFontRebuild();
}

/// @brief 以指定起始目录打开内置字体选择器，允许选择 TTF 或 OTF。
/// @param dialogId 两种字体选择器各自的稳定 ID。
/// @param directory 已由调用方按平台选择的浏览起点。
/// @warning 点击时调用，取消结果在独立模态的后续帧处理。
void openFontFileDialog(const char* dialogId, const char* directory)
{
    // 选择从现有列表得到，不使用可编辑文件名栏来创建目标文件。
    IGFD::FileDialogConfig config;
    config.path  = directory;
    config.flags = ImGuiFileDialogFlags_Modal |
                   ImGuiFileDialogFlags_HideColumnType |
                   ImGuiFileDialogFlags_ReadOnlyFileNameField;
    auto* dialog = ImGuiFileDialog::Instance();
    // 已打开实例仍由模态驱动，避免重复播放打开音效。
    const bool wasOpen = dialog->IsOpened(dialogId);
    dialog->OpenDialog(dialogId,
                       TR_CACHE("ui.settings.software.font.browse").data(),
                       ".ttf,.otf",
                       config);
    if ( !wasOpen && dialog->IsOpened(dialogId) ) PlayPopupOpenFeedback();
}

#ifdef __ANDROID__
/// @brief 显示文件选择或字体格式失败，保留用户当前的字体。
/// @details 取消属于正常返回，调用方只在真实错误时显示通知。
/// @warning 仅在选择结果失败时调用，不参与逐帧布局。
void showAndroidFontPickerError()
{
    if ( auto context = Graphic::VKContext::get() ) {
        // 系统未限制文件类型时，提示可选择的实际字体格式。
        const auto& settings =
            Config::AppConfig::instance().getEditorSettings();
        context->get().showCenterNotification(
            settings.language == "zh_cn"
                ? "无法加载字体，请选择有效的 TTF 或 OTF 文件。"
                : "Could not load the font. Choose a valid TTF or OTF file.");
    }
}

/// @brief 验证并持久化 Android 的字体选择，在安全阶段重建图集。
/// @param path 文件选择器回传的 UTF-8 本地路径，系统授权已转换为持久工作文件。
/// @param preference 仅修改点击的字体行。
/// @details 拒绝后缀合法但损坏的文件，也拒绝可解析但与编辑器图集不兼容的字体。
/// 三项验证均通过后才替换偏好，避免下次启动持续尝试加载坏文件。
/// @warning 用户确认后的低频路径，会读字体文件，不得用于布局或逐帧检查。
void commitAndroidFontFile(const std::string& path, FontPreference preference)
{
    const auto fontPath  = Config::utf8ToPath(path);
    auto       extension = Config::pathToUtf8(fontPath.extension());
    // 后缀以 ASCII 比较，文件名其余部分仍按原 UTF-8 保存。
    std::ranges::transform(extension, extension.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    // Android 系统选择器可能回传其他类型，先检查扩展名再解析字体文件。
    // 空码点集合只验证 FreeType 能加载 face，不为 CJK
    // 偏好强制要求某个固定字形。
    if ( (extension != ".ttf" && extension != ".otf") ||
         !Graphic::AsciiFontRasterizer::rasterizeUnicode(fontPath, {}) ) {
        showAndroidFontPickerError();
        return;
    }
    // 临时图集与编辑器采用相同加载后端，试载失败不会改动正在显示的字体。
    ImFontAtlas  probeAtlas;
    ImFontConfig probeConfig;
    // 不可信的外部文件读取失败时走提示路径，不能触发调试断言。
    probeConfig.Flags |= ImFontFlags_NoLoadError;
    if ( !probeAtlas.AddFontFromFileTTF(path.c_str(), 16.0f, &probeConfig) ) {
        showAndroidFontPickerError();
        return;
    }

    auto& app = Config::AppConfig::instance();
    // 系统工作文件随应用数据保留，下一次启动仍使用同一实际路径。
    selectFont(app.getEditorSettings().*preference, path);
    // 系统和兼容选择器共用提交过程，结果不依赖设置页的帧内聚合状态。
    // 先写出已经验证的偏好，随后才向其他编辑器会话广播当前配置。
    // 持久化诊断只记录文件名，完整的系统授权工作路径留在偏好内部。
    if ( !app.save() )
        XWARN("Could not save the Android font preference");
    else
        XINFO("Saved Android font preference: {}",
              Config::pathToUtf8(fontPath.filename()));
    Interaction::dispatchCommand(Event::LogicCommandEvent(
        Logic::CmdUpdateEditorConfig{ app.getEditorConfig() }));
}

/// @brief 按移动端文件访问方式打开字体选择器。
/// @param dialogId 内置选择器的独立身份，与另一种字体的模态隔离。
/// @param preference 回调结束后要更新的字段，不借用当前帧设置引用。
/// @details 系统路径使用 Android 持久文档授权，源文件仍由提供器持有。
/// 本机兼容模式仅在已有共享存储授权时使用，控件不会隐式改变权限。
/// @warning 用户触发后调用，只由系统或内置选择器的结果路径访问选定文件。
void openAndroidFontPicker(const char* dialogId, FontPreference preference)
{
    if ( NativeFileDialog::requiresSystemPicker() ) {
        PlayPopupOpenFeedback();
        // 系统选择器允许返回 MIME 不明确的字体，由 commitAndroidFontFile
        // 统一验证。
        NativeFileDialog::openFileAsync(
            nullptr,
            0,
            nullptr,
            [preference](nfdresult_t result, const std::string& path) {
                // 返回时设置页可能已经关闭，所以不捕获视图或帧内 changed。
                if ( result == NFD_CANCEL ) return;
                if ( result != NFD_OKAY ) {
                    showAndroidFontPickerError();
                    return;
                }
                commitAndroidFontFile(path, preference);
            });
        return;
    }

    // 已授权本机访问时，从共享存储或上次位置打开内置选择器。
    // requiresSystemPicker 已处理无法从内置选择器打开的私有工作路径。
    openFontFileDialog(dialogId,
                       Config::AppConfig::instance()
                           .getEditorSettings()
                           .lastFilePickerPath.c_str());
}

/// @brief 保存字体行在设置内容区中的组合框与触控按钮几何。
struct AndroidFontRowLayout {
    float  m_comboWidth;    ///< 值列在预留按钮和间距后的宽度。
    float  m_buttonWidth;   ///< 使用实际剩余空间限制按钮宽度。
    ImVec2 m_buttonOrigin;  ///< 按钮左上角的屏幕坐标。
};

/// @brief 在较高的触控行中居中标准组合框，并为文件夹按钮留出位置。
/// @param row Clay 分配的值列矩形，已扣除名称列和设置行边距。
/// @return 本帧几何，不能跨窗口缩放或停靠变化复用。
/// @warning UI 热路径：只读布局和样式，不查询存储权限。
AndroidFontRowLayout alignAndroidFontCombo(Clay_BoundingBox row)
{
    // 可用宽度允许时给出方形按钮，极窄分区保留组合框宽度。
    // 间距也从同一矩形扣除，保证两个触控区域彼此独立。
    const float gap =
        std::min(ImGui::GetStyle().ItemSpacing.x, row.width * 0.1f);
    const float buttonWidth =
        std::max(1.0f, std::min(row.height, row.width * 0.45f));
    const float comboWidth = std::max(1.0f, row.width - buttonWidth - gap);
    ImGui::SetCursorScreenPos(
        { row.x, row.y + (row.height - ImGui::GetFrameHeight()) * 0.5f });
    // 组合框仍使用主题帧高，按钮独占额外的触控高度。
    return { comboWidth, buttonWidth, { row.x + comboWidth + gap, row.y } };
}

/// @brief 绘制独立命中区的 Android 文件夹按钮，点击才解析文件选择策略。
/// @param layout 与组合框共享计算的行内布局。
/// @param height 已由 Clay 预留的按钮高度。
/// @param dialogId 区分两种外观相同的浏览按钮与选择器。
/// @param preference 选定文件只写入这一行的字体偏好。
/// @warning UI 热路径：无点击时只提交按钮和提示。
void drawAndroidFontBrowseButton(const AndroidFontRowLayout& layout,
                                 float height, const char* dialogId,
                                 FontPreference preference)
{
    ImGui::SetCursorScreenPos(layout.m_buttonOrigin);
    // 两个按钮共用完整图标，稳定 ID 防止焦点与反馈状态串扰。
    ImGui::PushID(dialogId);
    if ( FeedbackButton(ICON_MMM_FOLDER_OPEN,
                        { layout.m_buttonWidth, height }) )
        openAndroidFontPicker(dialogId, preference);
    Utils::renderTooltip(TR_CACHE("ui.settings.software.font.browse").data());
    ImGui::PopID();
}
#endif

/// @brief 获取指定皮肤目录的入口脚本路径。
/// @param skinDirectoryName skins 根目录下的皮肤目录名。
/// @return 皮肤入口脚本完整路径。
///
/// 函数只做词法路径拼接，不检查目录名是否合法或文件是否存在。存在性验证由
/// `skinLuaFileExists` 在实际选择与扫描阶段统一完成。
std::filesystem::path skinLuaPathForDirectory(
    const std::string& skinDirectoryName)
{
    // 以应用配置的 skins 根目录为唯一基准，避免依赖当前工作目录。
    std::filesystem::path path = Config::AppPaths::skinsRootPath();
    // UTF-8 目录名通过平台路径转换 helper 加入。
    path /= Config::utf8ToPath(skinDirectoryName);
    // 每个可加载皮肤必须以 skin.lua 作为固定入口。
    path /= "skin.lua";
    return path;
}

/// @brief 获取当前实际加载的皮肤目录名。
/// @param settings 编辑器设置。
/// @return 当前皮肤目录名。
///
/// 解析顺序优先采用 SkinManager 已实际加载的路径，其次采用持久化选择，最后回退
/// 内置默认目录。这样加载失败时 UI 仍能展示可恢复的配置值。
std::string currentSkinDirectoryName(const Config::EditorSettings& settings)
{
    // 实际加载路径是运行态真值，优先级高于可能过期的 AppConfig。
    auto loadedName = Config::pathToUtf8(
        Config::SkinManager::instance().getData().skinPath.filename());
    if ( !loadedName.empty() ) {
        return loadedName;
    }
    if ( !settings.selectedSkinDirectory.empty() ) {
        // 尚无已加载路径时保留用户的持久化选择供下拉框显示。
        return settings.selectedSkinDirectory;
    }
    return kDefaultSkinDirectoryName;
}

/// @brief 检查皮肤入口脚本是否存在。
/// @param skinLuaPath 皮肤入口脚本路径。
/// @return 文件存在且是普通文件时返回 true。
///
/// 使用 error_code 接口避免权限错误或路径竞态通过异常中断设置页。
bool skinLuaFileExists(const std::filesystem::path& skinLuaPath)
{
    // 同一 error_code 承接 exists 与文件类型查询，任一失败都会返回 false。
    std::error_code ec;
    return std::filesystem::exists(skinLuaPath, ec) &&
           std::filesystem::is_regular_file(skinLuaPath, ec);
}

/// @brief 按当前皮肤配置预加载所有皮肤音效。
///
/// 每个 audioPaths 条目按相同 key 查询可选 lead-in；缺失时使用零秒。预加载只
/// 填充 AudioManager 音效池，不触发实际播放。
/// @warning 低频资源重载路径：皮肤热切换后调用，会触发音频资源加载。
void preloadCurrentSkinSoundEffects()
{
    // SkinData 在皮肤切换流程内保持稳定，本函数只借用只读引用。
    const auto& skinData = Config::SkinManager::instance().getData();
    for ( const auto& [key, path] : skinData.audioPaths ) {
        // lead-in 表与路径表允许不完全对应，按 key 独立查找。
        const auto   leadInIt = skinData.audioLeadInSeconds.find(key);
        const double leadInSeconds =
            leadInIt != skinData.audioLeadInSeconds.end() ? leadInIt->second
                                                          : 0.0;
        // 路径转换为音频层使用的 UTF-8，并保持皮肤定义的起播偏移。
        Audio::AudioManager::instance().preloadSoundEffect(
            key, Config::pathToUtf8(path), 1.0f, leadInSeconds);
    }
}
}  // namespace

/// @brief 刷新可选皮肤目录名缓存。
///
/// 只有包含普通 `skin.lua` 的直接子目录才进入候选。默认皮肤在字典序排序后再次
/// 稳定移到首位，重复名称最终去除。
///
/// 扫描容错约定：
/// - skins 根目录缺失视为没有候选；
/// - 根目录不是文件夹时同样返回空候选；
/// - 无权限子目录由 directory_iterator 选项跳过；
/// - 单个条目状态查询失败不会中止其余候选；
/// - `skin.lua` 必须存在并是普通文件；
/// - 扫描不解析 Lua，也不验证皮肤内部资源完整性；
/// - 缓存只保存目录名，不保留迭代器或 filesystem entry。
/// @warning 低频文件系统路径：只在设置窗口打开或缓存标脏时扫描
/// AppPaths::skinsRootPath()，禁止每帧无条件调用。
void SettingsView::refreshAvailableSkinDirectories()
{
    // 先清空旧快照，扫描失败时不会继续展示已经删除的目录。
    m_availableSkinDirectories.clear();

    // 根目录缺失或不可访问时视为空候选，并消费 dirty 标志。
    std::error_code ec;
    const auto      skinsRoot = Config::AppPaths::skinsRootPath();
    if ( !std::filesystem::exists(skinsRoot, ec) ||
         !std::filesystem::is_directory(skinsRoot, ec) ) {
        m_availableSkinDirectoriesDirty = false;
        return;
    }

    // 只遍历 skins 根目录一层，皮肤内部资源目录不作为独立皮肤。
    std::filesystem::directory_iterator it(
        skinsRoot,
        std::filesystem::directory_options::skip_permission_denied,
        ec);
    const std::filesystem::directory_iterator end;
    while ( it != end ) {
        // 每个条目使用独立错误码，单项失败不会污染迭代器推进状态。
        std::error_code itemEc;
        if ( it->is_directory(itemEc) ) {
            const auto skinLuaPath = it->path() / "skin.lua";
            if ( skinLuaFileExists(skinLuaPath) ) {
                // 缓存只保存 UTF-8 目录名，完整路径在选择时重新构造。
                m_availableSkinDirectories.push_back(
                    Config::pathToUtf8(it->path().filename()));
            }
        }
        it.increment(ec);
        if ( ec ) {
            // 跳过本次推进错误，继续尝试后续可访问条目。
            ec.clear();
        }
    }

    // 首轮字典序排序为确定性展示和 unique 去重提供前提。
    std::sort(m_availableSkinDirectories.begin(),
              m_availableSkinDirectories.end());
    // 稳定二次排序仅把内置默认皮肤移动到最前，其他顺序保持不变。
    std::stable_sort(
        m_availableSkinDirectories.begin(),
        m_availableSkinDirectories.end(),
        [](const std::string& lhs, const std::string& rhs) {
            // 相等元素不建立额外顺序，满足稳定排序比较器要求。
            if ( lhs == rhs ) return false;
            const bool lhsDefault = lhs == kDefaultSkinDirectoryName;
            const bool rhsDefault = rhs == kDefaultSkinDirectoryName;
            if ( lhsDefault != rhsDefault ) return lhsDefault;
            return lhs < rhs;
        });
    // 排序后的相邻重复名称一次性移除。
    m_availableSkinDirectories.erase(
        std::unique(m_availableSkinDirectories.begin(),
                    m_availableSkinDirectories.end()),
        m_availableSkinDirectories.end());
    // 无论候选数量如何，本轮扫描已经完成。
    m_availableSkinDirectoriesDirty = false;
}

/// @brief 应用皮肤选择并请求图形/音频资源热重载。
/// @param skinDirectoryName skins 根目录下的皮肤目录名。
/// @param skinLuaPath 皮肤入口脚本路径。
/// @return 切换成功时返回 true。
///
/// 成功切换需要依次完成 Lua 配置加载、字体偏好校验、调色板刷新、音效池重建、
/// 图形主题应用和 UI 资源重载请求。函数不保存 AppConfig，调用方通过返回值并入
/// 当前设置页的统一保存路径。
///
/// 失败发生在验证或 SkinManager 加载阶段时保持原运行态皮肤，并通过中心通知告知
/// 用户。后续资源重载只在新皮肤已经成为 SkinManager 当前数据后执行。
///
/// 成功后的刷新顺序：
/// - 校验新皮肤是否仍包含用户偏好的 ASCII/CJK 字体；
/// - 保存新皮肤稳定目录名；
/// - 失效设置窗口活动和预备布局缓存；
/// - 通知主 Dock 刷新调色板解析；
/// - 清空旧皮肤音效池；
/// - 预加载新皮肤定义的所有音效和 lead-in；
/// - 重新登记当前工程覆盖的效果音；
/// - 重载已经打开的效果音轨引用；
/// - 应用主题并请求字体图集重建；
/// - 请求 UIManager 重载其余皮肤资源。
///
/// 该流程不持有 session 锁，也不直接保存配置文件。调用者必须位于用户明确选择
/// 皮肤的低频路径，并在 true 返回值后完成统一持久化。
///
/// 失败语义：
/// - 空目录名直接失败；
/// - 入口缺失或不是普通文件直接失败；
/// - Lua 加载失败保留旧运行态数据；
/// - 没有 VKContext 时仍可完成非图形资源切换；
/// - 没有 UIManager 时跳过视图级刷新，但不撤销已加载皮肤；
/// - 后续异步重建请求不改变本函数的成功结果。
///
/// 成功返回只表示新皮肤配置已被接受并已安排相关刷新，不保证所有 GPU 资源已在
/// 当前调用栈完成上传。消费者必须尊重各自的安全帧边界。
/// @warning 低频资源重载路径：会加载 Lua、清理音效池并请求 Vulkan
/// 资源重建，只能由设置页皮肤选择触发。
bool SettingsView::applySkinSelection(const std::string& skinDirectoryName,
                                      const std::filesystem::path& skinLuaPath)
{
    // 目录名和入口文件都必须有效，避免把空选择写入持久化设置。
    if ( skinDirectoryName.empty() || !skinLuaFileExists(skinLuaPath) ) {
        // VKContext 可暂时不可用；通知是可选反馈，不影响失败返回值。
        if ( auto ctx = Graphic::VKContext::get() ) {
            ctx->get().showCenterNotification("皮肤入口不存在");
        }
        return false;
    }

    // 逻辑会话会在更新中借用皮肤数据；锁只用于发布已完整解析的配置。
    if ( !Config::SkinManager::instance().loadSkin(
             Config::pathToUtf8(skinLuaPath),
             Logic::EditorEngine::instance().getSessionMutex()) ) {
        if ( auto ctx = Graphic::VKContext::get() ) {
            // 加载失败保持原皮肤，不执行后续资源清理。
            ctx->get().showCenterNotification("皮肤加载失败");
        }
        return false;
    }

    // 加载成功后再调整与新皮肤字体清单相关的持久化偏好。
    auto& settings = Config::AppConfig::instance().getEditorSettings();
    if ( Config::resetUnavailableFontPreferences(
             settings, Config::SkinManager::instance()) ) {
        // 字体回退属于兼容处理，记录警告便于诊断用户偏好变化。
        XWARN("Unavailable font preference reset after skin switch");
    }
    // 保存稳定目录名，而不是机器相关的绝对 skin.lua 路径。
    settings.selectedSkinDirectory = skinDirectoryName;
    // 翻译、字体与布局可能全部变化，活动和预备尺寸缓存同时失效。
    m_layoutMetricsCache.valid = false;
    m_hasPreparedLayoutMetrics = false;

    if ( m_sourceManager ) {
        // 主停靠区存在时立即刷新依赖皮肤的调色板可见状态。
        if ( auto* mainDock = m_sourceManager->getView<MainDockSpaceUI>(
                 "MainDockSpaceUI") ) {
            mainDock->refreshPaletteAfterSkinChange();
        }
    }

    // 旧皮肤音效不能与新 key/path 映射混用，先清池再预加载。
    auto& audio = Audio::AudioManager::instance();
    audio.clearSoundEffects();
    preloadCurrentSkinSoundEffects();
    // 独立编辑器节拍音池借用新皮肤资源；皮肤切换是允许同步加载的低频事件。
    static_cast<void>(Logic::PlaybackController::preloadMetronomeSounds(
        settings.sfxConfig.editorMetronomeGain));
    // 皮肤音效之后重新叠加当前工程自定义特效资源。
    Logic::EditorEngine::instance().registerCurrentProjectEffectSoundEffects();
    if ( m_sourceManager ) {
        // 已打开的效果音轨需重新绑定清池后的音频资源。
        m_sourceManager->reloadOpenEffectAudioTracks();
    }

    if ( auto ctx = Graphic::VKContext::get() ) {
        // 主题立即应用，字体图集通过重建请求在安全帧边界更新。
        ctx->get().applyTheme();
        ctx->get().requestFontRebuild();
    }

    if ( m_sourceManager ) {
        // 图形资源准备完毕后由 UIManager 显示切换成功通知。
        m_sourceManager->requestSkinResourceReload(skinDirectoryName);
    } else if ( auto ctx = Graphic::VKContext::get() ) {
        // 没有视图级资源需要等待时，由当前上下文直接反馈。
        ctx->get().showCenterNotification("皮肤已切换: " + skinDirectoryName);
    }
    // true 表示调用方应把设置页标记为已修改并保存选择。
    return true;
}

/// @brief 渲染软件设置页。
///
/// 本页编辑全局
/// `EditorSettings`，覆盖语言、身份、帧率、音频、皮肤、字体、光标、
/// 外观、自动保存、备份、时间格式和同步策略。普通字段在本帧末尾统一保存并发布
/// `CmdUpdateEditorConfig`。
///
/// 部分设置具有即时副作用：语言切换更新 Translator，音频模式与后端通知
/// AudioManager，皮肤选择执行资源热重载，字体与 UI 缩放请求图形资源重建。这些
/// 副作用只在控件实际提交时运行。
///
/// 数值拖动中使用局部临时值的控件会在 `IsItemDeactivatedAfterEdit` 后提交高成本
/// 更新，使拖动视觉保持流畅。普通轻量配置可以随控件变化直接写入内存草稿。
///
/// Clay 负责设置行矩形，ImGui 负责控件交互。所有 Lambda 捕获仅在当前帧布局执行
/// 期间有效，不得保存配置引用、字体指针或局部数组到后续帧。
///
/// 折叠状态只存入 ImGui StateStorage，不持久化到软件配置。隐藏分组不登记内部
/// 控件，因此不会产生副作用或占用布局高度。
///
/// 文件系统与资源重载只允许位于明确的低频交互分支：皮肤缓存标脏、用户导入导出
/// 或主动切换皮肤。不得把目录扫描和皮肤加载移入每帧无条件路径。
///
/// 状态所有权约定：
/// - `EditorSettings` 是所有普通偏好的持久化真值；
/// - `SkinManager` 持有当前已加载皮肤、字体和翻译资源；
/// - `AudioManager` 持有解码偏好、播放后端和空间音频运行态；
/// - `VKContext` 持有主题注册表以及字体/主题重建请求；
/// - `UIManager` 负责已打开视图的皮肤资源和效果音轨刷新；
/// - `EditorEngine` 负责重新登记当前工程的自定义效果音。
///
/// 普通控件的提交约定：
/// - 复选框、单选与轻量组合框可直接修改设置并设置 `changed`；
/// - 需要外部系统确认的后端切换只有成功后才写设置；
/// - 高成本主题更新在连续拖动结束后执行；
/// - 文件对话框取消不视为配置变化；
/// - 折叠、悬浮、Tooltip 和弹窗打开状态不触发保存。
///
/// 字体偏好有三种表示：`Default`、皮肤字体稳定名称、外部字体文件路径。切换皮肤
/// 后会校验名称是否仍可用；无效偏好重置为默认，并请求字体图集在安全帧边界重建。
/// ASCII 与 CJK 偏好相互独立，共同组成最终字体回退链。
///
/// 皮肤切换的顺序具有依赖关系：先让 SkinManager 建立新数据，再刷新调色板；清空
/// 旧音效池后预加载皮肤音效，再叠加工程音效并重载已打开音轨；最后应用主题、
/// 请求字体与 UI 资源重载。调整顺序可能造成旧资源 key 残留或工程音效丢失。
///
/// 原生文件选择器返回的 UTF-8 路径由 NFD 分配，成功分支必须释放；ImGui 文件
/// 对话框由单例持有，显示完成后无论确认或取消都必须 Close。两种实现使用相同的
/// `.ttf/.otf` 过滤范围。
///
/// 自动保存与自动备份共享模式结构但职责不同。自动保存写回当前谱面，自动备份
/// 生成可轮换副本并额外具有保留数量上限；两组触发器不能互相代替或共享字段。
///
/// 同步配置只描述算法参数，不在 UI 线程等待网络或逻辑确认。连续修改应由消费者
/// 覆盖旧状态并继续推进本地交互，不能引入固定时长阻塞。
///
/// 所有 ImGui 内部 ID 必须与翻译文本分离。动态字体和主题候选以稳定名称或资源
/// 路径参与隐藏 ID，避免同名可见项共享状态。
///
/// 单位约定：
/// - UI 缩放和字体缩放是无量纲倍率；
/// - 光标、轨迹、烟雾和圆角、间距、padding 使用逻辑像素；
/// - 轨迹、烟雾、动画过渡与同步间隔使用秒；
/// - OpenAL 方向分量是无量纲向量值；
/// - OpenAL 距离字段使用音频系统约定的世界单位；
/// - 自动保存/备份间隔由数值和 Seconds/Minutes 枚举共同解释。
///
/// 运行态刷新边界：
/// - Translator 可在当前帧立即切换语言；
/// - Theme 可通过 VKContext 立即应用颜色和尺寸；
/// - Font rebuild 只提交请求，不在本函数同步上传图集；
/// - Skin resource reload 只提交给 UIManager，在安全阶段完成；
/// - Audio backend 返回成功后才改变持久化选择；
/// - OpenAL 参数在连续拖动结束后一次性提交；
/// - EditorConfig 事件在本帧末尾汇总发布。
///
/// 临时滑块值采用函数内 static，以跨帧维持 ImGui 拖动状态。控件非活动时必须从
/// EditorSettings 回填，确保配置重载、皮肤切换或其他入口修改后不会保留陈旧值。
/// static 只保存轻量 float，不持有外部对象引用。
///
/// 皮肤目录缓存的 dirty 标志在打开设置窗口和导入资源后设置。扫描失败也会消费
/// 当前 dirty 状态并返回空列表，防止每帧重复访问一个不可用目录；后续显式刷新
/// 可以再次标脏。
///
/// UI 缩放与字体倍率的可见通知使用“需要重启”翻译文本，但 UI 缩放仍会立即调用
/// applyTheme
/// 更新可安全热应用的样式部分。字体图集和其他启动期资源按现有生命周期
/// 在后续重建或重启时完成。
///
/// CursorStyle 为 System 时隐藏软件光标粒子参数，但不清空这些字段。重新选择
/// Software 后应恢复用户此前的尺寸与生命周期偏好。
///
/// 动画过渡持续时间允许在拖动期间写入内存以预览效果，但只有交互结束才把页面
/// 标记为 changed。AlwaysClamp 与显式 clamp 共同覆盖拖动和文本输入路径。
///
/// 自动任务的隐藏字段始终保留：切换到 Disabled 不清空间隔和触发器，Timed 与
/// EventTriggered 之间切换也不重置另一模式的参数。用户返回原模式时应恢复配置。
///
/// 同步算法参数根据模式条件显示。切换模式不清空积分因子或 WaterTank 缓冲值，
/// syncInterval 对所有模式保持可编辑，由消费者决定关闭模式下是否忽略。
///
/// 配置迁移边界：
/// - 本页不修正旧版本未知枚举；
/// - 未知主题 ID 原样显示；
/// - 空字体偏好兼容显示为 Default；
/// - 已删除皮肤字体由切换皮肤流程统一重置；
/// - 旧数值范围的迁移应在 AppConfig 加载时完成；
/// - 控件范围只限制本次用户输入；
/// - 页面不会在纯展示帧静默覆盖持久化值。
///
/// ImGui 作用域约定：
/// - `FeedbackBeginCombo` 成功后必须配对 `FeedbackEndCombo`；
/// - NativeFileDialog 成功路径必须 `NFD_FreePathU8`；
/// - ImGuiFileDialog 显示完成后必须 `Close`；
/// - 动作按钮的 `PushID` 与 `PopID` 必须逐项配对；
/// - 紧凑按钮样式必须在同一回调内恢复；
/// - OpenAL 条件控件不能让禁用或样式状态逃逸；
/// - 折叠标题会临时修改 WorkRect，离开回调前必须恢复。
///
/// 错误反馈约定：
/// - 皮肤入口缺失和加载失败通过中心通知显示；
/// - 原生文件选择器错误写入项目日志；
/// - 用户取消对话框不记录错误；
/// - VKContext 或 UIManager 暂不可用时跳过对应可选刷新；
/// - AudioManager 后端切换失败时保留旧偏好；
/// - 本页不抛出异常，也不使用对话框阻塞主循环。
///
/// 性能约定：
/// - 皮肤目录只在 dirty 时扫描；
/// - 皮肤 Lua 只在用户选择新目录时加载；
/// - 字体只提交重建请求；
/// - 主题只在选择或拖动结束时应用；
/// - 音频空间配置只在编辑结束时提交；
/// - 未展开分组不构造内部控件；
/// - 无 changed 帧不发布事件或保存配置。
///
/// 可见通知与日志不是持久化成功确认。中心通知用于说明资源切换结果或重启要求，
/// 配置文件写入仍由 AppConfig::save 统一负责并使用其自身错误处理。
///
/// 页面打开期间外部系统可能修改部分设置。临时拖动值在控件空闲时回读配置；普通
/// 控件每帧直接引用 EditorSettings，因此自然显示最新内存状态。
///
/// 新增即时副作用时，应先明确所属系统、失败回滚语义和调用频率，并仍把持久化
/// 合并到函数末尾；不能在普通悬浮或布局测量路径执行。
///
/// 新增文件或资源选择时，必须保持选择器只在用户动作后打开，取消不改变配置，
/// 成功结果的外部分配由对应库要求释放。
///
/// 新增条件设置行时，隐藏状态应保留已有值，除非配置规范明确要求模式切换重置。
/// @warning UI 热路径：软件设置页可见时每帧执行；无修改帧不得保存配置、发布命令
/// 或重建图形与音频资源。
void SettingsView::drawSoftwareSettings()
{
    // EditorSettings 由 AppConfig 持有，本函数只借用当前帧引用。
    // 函数结束后不缓存该引用，也不转移配置对象所有权。
    auto& settings = Config::AppConfig::instance().getEditorSettings();
    // 值类型快照只比较备份字段，其他设置变化或仅打开页面不算备份选择。
    const auto previousAutoBackup = settings.autoBackup;
    // changed 汇总需要统一发布和持久化的普通配置变化。
    // 即时副作用成功但字段未变化时也不应触发额外保存。
    bool changed = false;
    // 本机服务属于客户端配置，保存时不必发布谱面逻辑命令。
    bool mcpChanged = false;

    // 根 VBox 每帧重建父子关系，行与 section 对象由 SettingsView 缓存复用。
    // clear 不影响已经编辑的 EditorSettings 数据。
    m_contentVBox.clear();
    // 统一间距和内边距维持各设置标签页一致外观。
    m_contentVBox.setSpacing(6).setPadding(8, 8, 8, 8);
    // 行索引包含标题和控件，section 索引只覆盖本帧展开分组。
    // 两个索引每帧从零开始，稳定复用同一缓存槽。
    size_t rowIndex     = 0;
    size_t sectionIndex = 0;

    // 使用布局缓存中的统一标签列宽，避免设置页每帧重复测量全部标签。
    // 当前内容缩放作为缓存键，DPI 变化后值列仍保持对齐。
    const float maxLabelW = getCurrentTabLabelWidth(
        Config::AppConfig::instance().getWindowContentScale());
    // 所有设置行共享该宽度，动态显示参数时不会横向跳动。
    // 布局回调在本函数返回前同步执行，保存首尾位置以一次突出整个美化分组。
    // 标题在折叠时仍能被绘制；最后一行只会在内容已经展开时出现。
    // 两个矩形都是本帧屏幕坐标，不能跨帧复用或缓存到 SettingsView 成员。
    // 用标题而非首个滑块作为上边界，避免把分组名称留在暗区。
    // 用第六行而非固定像素作为下边界，适应字体大小与 UI 缩放。
    std::optional<Clay_BoundingBox> aestheticsHeaderBounds;
    std::optional<Clay_BoundingBox> aestheticsLastRowBounds;
    constexpr const char*           AESTHETICS_TARGET =
        "personalization.settings.aesthetics";
    // 同一常规组依次承载主题和两类字体；折叠时按当前步骤突出组标题。
    // 只匹配正在等待的语义目标，避免后续步骤提前抢走本组提示。
    // 目标仍由实际设置行负责，标题仅在内容不可见时兜底。
    const char* generalGuideTarget = nullptr;
    if ( m_sourceManager ) {
        const auto& spotlight = m_sourceManager->walkthroughSpotlight();
        for ( const char* target : { "personalization.settings.theme",
                                     "personalization.settings.font-ascii",
                                     "personalization.settings.font-cjk" } ) {
            // 每个步骤最多命中一个候选；无需为常规组维护持久状态。
            if ( spotlight.awaitingTarget(target) ) {
                generalGuideTarget = target;
                break;
            }
        }
    }

    /// 创建一个可折叠软件设置分组并返回当前帧内容 section。
    /// @param label 本地化标题，也参与页面内稳定 ID 构造。
    /// @param defaultOpen StateStorage 无记录时使用的首次展开状态。
    /// @param guideTarget 可选分组目标，仅收集标题边界供布局结束后上报。
    /// @return 展开时返回非拥有 section 指针，折叠时返回空指针。
    ///
    /// 调用方只在非空返回值下登记控件。section 由 SettingsView 缓存所有，返回
    /// 指针不能跨帧保存。
    ///
    /// 引导展开要在建立 Clay 子树前决定，回调执行时已无法补建缺失的六行。
    /// ImGui 折叠状态也需同步更新，避免视觉标题与实际子树状态不同。
    /// 只有新引导步骤触发自动展开；普通设置页遵循用户保存的状态。
    ///
    /// 折叠状态改变只影响下一帧内容树，不设置页面 changed，也不保存配置。
    auto addHeader = [&](const char* label,
                         bool        defaultOpen,
                         const char* guideTarget = nullptr) -> CLayVBox* {
        // 页面前缀、节、行和标题共同隔离不同折叠状态。
        // 元素与布局继续使用不同后缀，避免 Clay ID 冲突。
        std::string baseIdStr = "SW_S" + std::to_string(sectionIndex) + "_R" +
                                std::to_string(rowIndex) + "_H_" + label;
        // 折叠状态不包含可变行号；搜索展开前面的组时不能重置后面的标题。
        ImGuiID id = ImGui::GetID((std::string("SW_Header_") + label).c_str());

        // 在登记回调前读取状态，以决定本帧是否创建内容区。
        bool isOpen =
            ImGui::GetStateStorage()->GetInt(id, defaultOpen ? 1 : 0) != 0;
        // 搜索导航同帧展开目标分组，后续普通浏览保留用户折叠状态。
        bool forceOpen = revealSettingsSearchSection(label, id);
        if ( forceOpen ) isOpen = true;
        if ( guideTarget && m_sourceManager ) {
            const auto& spotlight = m_sourceManager->walkthroughSpotlight();
            // 引导首次到达美化组时展开折叠内容，让六项同时参与布局。
            // 只在新步骤首次执行，之后允许用户主动折叠或重新展开。
            if ( spotlight.awaitingTarget(guideTarget) &&
                 spotlight.stepToken() != m_lastGuideScrollToken && !isOpen ) {
                isOpen    = true;
                forceOpen = true;
                ImGui::GetStateStorage()->SetInt(id, 1);
            }
        }

        // 标题独占一行，使用当前 ImGui frame 高度适配主题与 DPI。
        auto& row = getRow(rowIndex++);
        row.setPadding(0, 0, 0, 0).setSpacing(0);
        float h = ImGui::GetFrameHeight();

        row.addElement(
            (baseIdStr + "_el").c_str(),
            Sizing::Grow(),
            Sizing::Fixed(h),
            [label,
             id,
             defaultOpen,
             guideTarget,
             forceOpen,
             AESTHETICS_TARGET,
             &aestheticsHeaderBounds,
             this](Clay_BoundingBox r, bool) {
                // 标题与最后一行在同一轮布局中给出分组的完整纵向范围。
                // 即使内容折叠，也保留标题位置作为引导的可见回退锚点。
                // 美化组使用整组边界；其他设置组仍由各自控件上报矩形。
                if ( guideTarget &&
                     std::string_view(guideTarget) == AESTHETICS_TARGET )
                    aestheticsHeaderBounds = r;
                // Clay 给出绝对矩形，ImGui 游标必须移动到标题起点。
                // 记录真实标题边界，条件隐藏的设置可以定位到所属组。
                reportSettingsSearchHeader(label, r);
                ImGui::SetCursorScreenPos({ r.x, r.y });
                // Header 三态颜色从当前主题基础色逐级增亮。
                ImVec4 bgCol = ImGui::GetStyle().Colors[ImGuiCol_Header];
                // 三次颜色压栈与回调末尾 PopStyleColor(3) 配对。
                ImGui::PushStyleColor(ImGuiCol_Header, bgCol);
                ImGui::PushStyleColor(ImGuiCol_HeaderHovered,
                                      { bgCol.x + 0.05f,
                                        bgCol.y + 0.05f,
                                        bgCol.z + 0.05f,
                                        bgCol.w + 0.1f });
                ImGui::PushStyleColor(ImGuiCol_HeaderActive,
                                      { bgCol.x + 0.1f,
                                        bgCol.y + 0.1f,
                                        bgCol.z + 0.1f,
                                        bgCol.w + 0.15f });

                // 将 TreeNodeEx 约束到 Clay 边界：临时将 WindowPadding 设为 0
                // 以消除外扩，并把 WorkRect.Max.x 调整到 Clay 宽度。
                // WorkRect 属于 ImGui 内部窗口状态，必须在回调结束前恢复。
                ImGuiWindow* win         = ImGui::GetCurrentWindow();
                float        savedWRMaxX = win->WorkRect.Max.x;
                win->WorkRect.Max.x      = r.x + r.width;
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                                    { 0.0f, 0.0f });

                // 数值 ID 借用指针重载传入，不表示可解引用对象地址。
                // CollapsingHeader 不建立树嵌套，因此无需 TreePop。
                // 布局登记时已展开分组，ImGui 的 TreeNode 状态也须同帧同步。
                if ( forceOpen ) ImGui::SetNextItemOpen(true, ImGuiCond_Always);
                bool nowOpen = ImGui::TreeNodeEx(
                    (void*)(intptr_t)id,
                    ImGuiTreeNodeFlags_CollapsingHeader |
                        (defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0),
                    "%s",
                    label);

                // 恢复临时 padding 与 WorkRect，再写回新的折叠状态。
                ImGui::PopStyleVar();
                win->WorkRect.Max.x = savedWRMaxX;

                ImGui::GetStateStorage()->SetInt(id, nowOpen ? 1 : 0);
                ImGui::PopStyleColor(3);
                // 用户在引导中重新折叠分组时，标题仍须可见并可点击展开。
                // 展开动作只改变本地 UI 状态，不视作完成主题或字体设置。
                // 折叠内容下一帧才会加入 Clay 树，标题填补这期间的目标空档。
                if ( guideTarget && !nowOpen && m_sourceManager )
                    m_sourceManager->walkthroughSpotlight().reportTarget(
                        guideTarget,
                        { r.x, r.y },
                        { r.x + r.width, r.y + r.height });
            });

        // 标题始终加入根 VBox，内容 section 仅在展开时加入。
        m_contentVBox.addLayout((baseIdStr + "_layout").c_str(),
                                row,
                                Sizing::Grow(),
                                Sizing::Fixed(h));

        if ( isOpen ) {
            // 装饰 section 统一提供背景、行距和内边距。
            auto& sec = getSection(sectionIndex++);
            sec.setDecorated(true).setSpacing(4).setPadding(8, 8, 8, 8);
            m_contentVBox.addLayout((baseIdStr + "_sec").c_str(),
                                    sec,
                                    Sizing::Grow(),
                                    Sizing::Fit());
            // Fit 高度紧贴当前组实际控件。
            return &sec;
        }
        // 折叠时不登记隐藏控件，也不触发任何即时副作用。
        // 标题自身仍保留在根 VBox 中供用户重新展开。
        return nullptr;
    };

    // 常规组配置边界：
    // - language 控制 Translator 当前语言和下次启动偏好；
    // - defaultCreator 经过统一身份规范化后保存；
    // - frameLimit 只表达渲染调度偏好；
    // - PGO 上传开关同时记录用户已明确回答授权；
    // - audioDecodingMode 只影响新加载资源的缓存策略；
    // - audioPlaybackBackend 必须由 AudioManager 成功切换后才提交；
    // - OpenAL 空间参数仅在 OpenAL 后端且功能启用时显示；
    // - selectedSkinDirectory 保存目录名而非绝对路径；
    // - theme 保存稳定注册表 ID，Auto 使用保留常量；
    // - 字体偏好可保存 Default、皮肤名称或外部路径；
    // - UI 与字体缩放在拖动结束时提交。
    //
    // 该组包含多个即时运行态更新，但所有持久化字段仍通过函数末尾的一次 save
    // 提交。任何提前返回或失败分支都不得把 changed 设为 true。
    if ( auto* sec = addHeader(TR_CACHE("ui.settings.software.general").data(),
                               true,
                               generalGuideTarget) ) {
        // 常规组包含程序级身份、帧调度、音频、皮肤、字体与光标设置。
        // 采用统一标签宽度，使动态 OpenAL 参数和字体行保持同一值列起点。

        // 总开关放在常规组首部，默认用户只需要单主音轨与普通谱面编辑。
        // 总开关属于软件配置，不写入单个谱面的元数据。
        // 共用 changed 提交路径，保证多会话配置同步。
        // 统一设置行身份让搜索能够展开分组并高亮真实控件。
        // 提示说明既有数据保留，模式切换仅约束显示和编辑入口。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.professional_mode").data(),
            maxLabelW,
            [&](Clay_BoundingBox, bool) {
                if ( FeedbackCheckbox("##ProfessionalEditing",
                                      &settings.professionalMode) ) {
                    changed = true;
                }
                if ( ImGui::IsItemHovered() ) {
                    Utils::renderTooltip(
                        TR_CACHE("ui.settings.software.professional_mode.hint")
                            .data());
                }
            });

        // 从设置可恢复被启动弹窗关闭的自动提醒，沿用软件页统一保存入口。
        // 跳过记录属于单次发布，切换自动提醒开关时保留。
        // 该开关只控制下一轮启动检查，当前手动检查不会被中断。
        // 每帧读取全局配置，确保从弹窗返回后显示真实的提醒状态。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.show_update_on_startup").data(),
            maxLabelW,
            [&](Clay_BoundingBox, bool) {
                changed |= FeedbackCheckbox("##ShowUpdateOnStartup",
                                            &settings.m_showUpdateOnStartup);
            });

#ifndef __ANDROID__
        // MCP 使用通用组已有的行边框、缩进和标签列，折叠组时自然隐藏。
        // 入口始终排在同一位置，搜索导航可直接展开通用组定位到复选框。
        // 开关表达用户意愿，实际监听仍由桌面主循环安排。
        // 折叠或切换软件页只移除控件，服务继续按已保存的意愿运行。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.mcp.enabled").data(),
            maxLabelW,
            [&](Clay_BoundingBox, bool) {
                // 只在用户实际切换时更新意愿，后台失败由状态行反馈。
                // 使用隐藏 ID 让左列独占可见标题，复选框与相邻项对齐。
                // 写入的新值供同帧余下控件和下一轮主循环读取。
                bool enabled = Config::mcpEnabled();
                if ( FeedbackCheckbox("##McpEnabled", &enabled) ) {
                    Config::setMcpEnabled(enabled);
                    mcpChanged = true;
                }
                Utils::renderTooltip(
                    TR_CACHE("ui.settings.software.mcp.enabled_hint").data());
            });

        // 运行阶段由主线程发布；绘制不查询套接字，也不等待启停任务。
        const auto phase = mcpConnectionPhase();
        // Clay 在回调前固定行数；同帧关闭时回调复核意愿并马上隐藏地址。
        // 状态切换从下一帧重排，不在当前布局回调中增删 Clay 节点。
        // 实际地址必须在监听成功后读取，不能从端口配置推测。
        // 地址按钮使用完整值列，窄停靠区仍可复制实际地址。
        if ( Config::mcpEnabled() && phase == McpConnectionPhase::Ready ) {
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.mcp.address").data(),
                           maxLabelW,
                           [](Clay_BoundingBox r, bool) {
                               if ( Config::mcpEnabled() )
                                   drawMcpAddress(r.width);
                           });
        } else if ( phase == McpConnectionPhase::Stopping ||
                    (Config::mcpEnabled() &&
                     (phase == McpConnectionPhase::Starting ||
                      phase == McpConnectionPhase::Failed)) ) {
            // 状态同样占用一行，避免错误文本改变相邻设置行的对齐。
            // 已关闭复选框仍可见收尾状态，直到后台完成当前调用。
            // 启动失败只在启用意愿仍存在时显示，用户可在同一行重新启用。
            // 已完全关闭时不再登记状态行，给常用设置留下空间。
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.mcp.status").data(),
                           maxLabelW,
                           [](Clay_BoundingBox, bool) { drawMcpStatus(); });
        }
#endif

        // 语言选择使用固定自描述名称，选中后立即切换 Translator。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.language").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 可见名称与持久化语言 ID 通过相同索引严格配对。
                const char* langs[] = { "简体中文 (zh_cn)", "English (en_us)" };
                const char* langIDs[] = { "zh_cn", "en_us" };
                int currentLang       = (settings.language == "en_us") ? 1 : 0;
                // 未知语言 ID 在界面中回退中文索引，不主动覆盖原值。
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackCombo("##LangCombo",
                                              &currentLang,
                                              langs,
                                              IM_ARRAYSIZE(langs)) ) {
                    settings.language = langIDs[currentLang];
                    // Translator 即时切换使本页后续帧采用新语言并失效尺寸缓存。
                    Config::SkinManager::instance().getTranslator().switchLang(
                        settings.language);
                    changed = true;
                }
            });

        // 交互方案是应用级偏好，与语言一起放在软件页的通用组。
        // 使用标准设置行提供左侧标签，组合框只占右侧值列，不重复绘制标题。
        // 标签参与软件页统一宽度测量，长翻译不会挤到下拉框右侧。
        // 仍沿用原翻译键与配置字段，已有皮肤文本和用户选择无需迁移。
        if ( workspaceShowsPointerSettings() ) {
            addSettingItem(
                *sec,
                rowIndex,
                TR_CACHE("ui.settings.shortcut.interaction_profile").data(),
                maxLabelW,
                [&](Clay_BoundingBox r, bool) {
                    // 运行态仍由安全帧切换协议管理，选择只写持久化请求。
                    // 引用仅在本帧使用，不把活动方案借用保存进布局缓存。
                    const auto& active = Interaction::activeProfile();
                    // 宽度来自 Clay
                    // 实际值列，窗口缩放和主题留白由统一布局处理。 控件使用隐藏
                    // ID，显示标签由设置行负责，避免重复计算文字占位。
                    ImGui::SetNextItemWidth(r.width);
                    if ( FeedbackBeginCombo("##InteractionProfile",
                                            active.name().data()) ) {
                        for ( const auto& profile : Interaction::profiles() ) {
                            // 名称可本地化或重名，控件身份始终来自稳定方案 ID。
                            const auto id = profile->id();
                            // 触控方案仅用于移动端，桌面的可选项保持原样。
                            if ( profile->touchGestures() && m_sourceManager &&
                                 m_sourceManager->workspacePresentation()
                                     .usesDesktopLayout() )
                                continue;
                            ImGui::PushID(id.data(), id.data() + id.size());
                            const bool selected =
                                settings.m_interactionProfileId == id;
                            // 保存选择请求而非直接激活，避免移交尚未结束的画布手势。
                            // 运行态预览跟随安全帧协议，待切换期间仍显示真实活动方案。
                            if ( FeedbackSelectable(profile->name().data(),
                                                    selected) ) {
                                settings.m_interactionProfileId = id;
                                changed                         = true;
                                // 复用软件页末尾的一次配置发布和保存，不单独写文件。
                            }
                            ImGui::PopID();
                        }
                        // 和统一反馈控件成对结束，保持悬浮与点击反馈一致。
                        FeedbackEndCombo();
                    }
                });
        }

        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.default_creator").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 账号身份不进入本地编辑缓冲。退出后原有值仍可直接恢复编辑。
                const auto& username =
                    Config::AppConfig::instance().getAccountCreatorForUi();
                if ( !username.empty() ) {
                    // 账号名只作为展示文本。点击和焦点切换都不会触发设置保存。
                    ImGui::TextUnformatted(username.c_str());
                    return;
                }
                // 未登录时固定缓冲仍从持久化的本地 Creator 初始化。
                ImGui::SetNextItemWidth(r.width);
                if ( ImGui::InputTextWithHint(
                         "##DefaultCreator",
                         TR_CACHE("ui.settings.software.default_creator.hint")
                             .data(),
                         m_defaultCreatorInputBuffer.data(),
                         m_defaultCreatorInputBuffer.size()) ) {
                    settings.defaultCreator = Config::normalizeCreatorIdentity(
                        m_defaultCreatorInputBuffer.data());
                    // 每次编辑都把规范化值写入设置，最终统一保存。
                    changed = true;
                }
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 编辑结束后用规范化结果刷新缓冲，移除被截断或非法的尾部。
                    refreshDefaultCreatorInputBuffer();
                }
            });

        // 帧率偏好是离散枚举，具体等待与 VSync 由渲染循环解释。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.framelimit").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 临时整数与选项数组顺序必须对应 FrameLimitPreference 枚举。
                int         limit    = (int)settings.frameLimit;
                const char* limits[] = {
                    TR_CACHE("ui.settings.software.framelimit.vsync").data(),
                    TR_CACHE("ui.settings.software.framelimit.2x").data(),
                    TR_CACHE("ui.settings.software.framelimit.4x").data(),
                    TR_CACHE("ui.settings.software.framelimit.8x").data(),
                    TR_CACHE("ui.settings.software.framelimit.unlimited").data()
                };
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackCombo("##FrameLimitCombo",
                                              &limit,
                                              limits,
                                              IM_ARRAYSIZE(limits)) ) {
                    // 只更新偏好，不在设置回调中直接 sleep 或重建交换链。
                    settings.frameLimit = (Config::FrameLimitPreference)limit;
                    changed             = true;
                }
            });

        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.auto_upload_pgo_profiles").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 复选框垂直居中到 Clay 行，保持与相邻组合框一致。
                ImGui::SetCursorScreenPos(
                    { r.x, r.y + (r.height - ImGui::GetFrameHeight()) * 0.5f });
                if ( ::MMM::UI::FeedbackCheckbox(
                         "##AutoUploadPgoProfiles",
                         &settings.autoUploadPgoProfiles) ) {
                    // 用户主动切换即视为已询问授权，避免再次弹出同意流程。
                    settings.pgoProfileUploadConsentAsked = true;
                    changed                               = true;
                }
            });

        // 偏好仅影响新加载资源，避免在设置回调中同步重建当前播放图。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.audio_decoding").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // UI 整数只映射 Cached 与 Streaming 两个稳定模式。
                int         mode = settings.audioDecodingMode ==
                                           Config::AudioDecodingMode::Streaming
                                       ? 1
                                       : 0;
                const char* modes[] = {
                    TR_CACHE("ui.settings.software.audio_decoding.cached")
                        .data(),
                    TR_CACHE("ui.settings.software.audio_decoding.streaming")
                        .data()
                };
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackCombo(
                         "##AudioDecodingMode", &mode, modes, 2) ) {
                    settings.audioDecodingMode =
                        mode == 1 ? Config::AudioDecodingMode::Streaming
                                  : Config::AudioDecodingMode::Cached;
                    // AudioManager
                    // 记录新加载资源的默认策略，当前播放对象不重建。
                    Audio::AudioManager::instance().setDecodingMode(
                        settings.audioDecodingMode);
                    changed = true;
                }
                ImGui::SetItemTooltip(
                    // 提示说明内存与磁盘读取权衡，不占常驻布局宽度。
                    "%s",
                    TR_CACHE("ui.settings.software.audio_decoding.help")
                        .data());
            });

        // 音频后端切换需要 AudioManager 成功建立目标设备后才持久化。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.audio_backend").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 零映射 SDL，一映射 OpenAL；未知配置在此回退 SDL 预览。
                int backend = settings.audioPlaybackBackend ==
                                      Config::AudioPlaybackBackend::OpenAL
                                  ? 1
                                  : 0;
                const char* backends[] = {
                    TR_CACHE("ui.settings.software.audio_backend.sdl").data(),
                    TR_CACHE("ui.settings.software.audio_backend.openal").data()
                };
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackCombo("##AudioBackendCombo",
                                              &backend,
                                              backends,
                                              IM_ARRAYSIZE(backends)) ) {
                    // 先构造强类型目标，再让 AudioManager 执行实际后端切换。
                    auto target = backend == 1
                                      ? Config::AudioPlaybackBackend::OpenAL
                                      : Config::AudioPlaybackBackend::SDL;
                    if ( Audio::AudioManager::instance().setPlaybackBackend(
                             target) ) {
                        // 只有运行态切换成功才保存偏好，失败时保留原设置。
                        settings.audioPlaybackBackend = target;
                        changed                       = true;
                    }
                }
            });

        // OpenAL 专用配置边界：
        // - enabled 控制空间声像处理总开关；
        // - directionX/Y/Z 构成声源方向向量；
        // - distance 表示当前声源距离；
        // - referenceDistance 定义开始衰减的参考尺度；
        // - maxDistance 定义衰减计算的远端边界；
        // - rolloffFactor 控制随距离衰减强度；
        // - 所有滑块在释放时一次性提交完整结构。
        if ( settings.audioPlaybackBackend ==
             Config::AudioPlaybackBackend::OpenAL ) {
            // 空间音频设置只对 OpenAL 有意义，SDL 模式隐藏但保留已有值。
            addSettingItem(
                *sec,
                rowIndex,
                TR_CACHE("ui.settings.software.openal_spatial").data(),
                maxLabelW,
                [&](Clay_BoundingBox r, bool) {
                    // 复选框垂直居中，切换后立即提交完整空间配置。
                    ImGui::SetCursorScreenPos(
                        { r.x,
                          r.y + (r.height - ImGui::GetFrameHeight()) * 0.5f });
                    if ( ::MMM::UI::FeedbackCheckbox(
                             "##OpenALSpatial",
                             &settings.openALSpatialConfig.enabled) ) {
                        // AudioManager 即时更新运行态，最终 AppConfig
                        // 仍统一保存。
                        Audio::AudioManager::instance().setOpenALSpatialConfig(
                            settings.openALSpatialConfig);
                        changed = true;
                    }
                });

            if ( settings.openALSpatialConfig.enabled ) {
                /// 登记一个 OpenAL 空间参数滑块。
                /// @param label 设置行可见标签。
                /// @param id 页面内唯一 ImGui ID。
                /// @param value 目标配置字段地址。
                /// @param minValue 最小交互值。
                /// @param maxValue 最大交互值。
                /// @param format 数值显示格式。
                ///
                /// 拖动期间仅编辑内存字段，释放控件后一次性通知
                /// AudioManager，避免 每个中间值重建或同步空间音频状态。
                auto addSpatialSlider = [&](const char* label,
                                            const char* id,
                                            float*      value,
                                            float       minValue,
                                            float       maxValue,
                                            const char* format) {
                    addSettingItem(
                        *sec,
                        rowIndex,
                        label,
                        maxLabelW,
                        [&, id, value, minValue, maxValue, format](
                            Clay_BoundingBox r, bool) {
                            // 滑块占满当前值列，参数范围由调用点明确给出。
                            ImGui::SetNextItemWidth(r.width);
                            ::MMM::UI::FeedbackSliderFloat(
                                id, value, minValue, maxValue, format);
                            if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                                // 编辑结束后提交完整结构，保证各字段组成一致快照。
                                Audio::AudioManager::instance()
                                    .setOpenALSpatialConfig(
                                        settings.openALSpatialConfig);
                                changed = true;
                            }
                        });
                };

                // 方向向量三个分量允许 -1 至 1，由音频层负责规范化解释。
                addSpatialSlider(
                    TR_CACHE("ui.settings.software.openal_direction_x").data(),
                    "##OpenALDirX",
                    &settings.openALSpatialConfig.directionX,
                    -1.0f,
                    1.0f,
                    "%.4f");
                addSpatialSlider(
                    TR_CACHE("ui.settings.software.openal_direction_y").data(),
                    "##OpenALDirY",
                    &settings.openALSpatialConfig.directionY,
                    -1.0f,
                    1.0f,
                    "%.4f");
                addSpatialSlider(
                    TR_CACHE("ui.settings.software.openal_direction_z").data(),
                    "##OpenALDirZ",
                    &settings.openALSpatialConfig.directionZ,
                    -1.0f,
                    1.0f,
                    "%.4f");
                // 声源距离允许从监听器原点到 100 个配置单位。
                addSpatialSlider(
                    TR_CACHE("ui.settings.software.openal_distance").data(),
                    "##OpenALDistance",
                    &settings.openALSpatialConfig.distance,
                    0.0f,
                    100.0f,
                    "%.4f");
                // 参考距离保持正数，避免衰减公式出现退化分母。
                addSpatialSlider(
                    TR_CACHE("ui.settings.software.openal_reference_distance")
                        .data(),
                    "##OpenALReferenceDistance",
                    &settings.openALSpatialConfig.referenceDistance,
                    0.01f,
                    100.0f,
                    "%.4f");
                // 最大距离上限高于参考距离交互范围，支持大场景衰减。
                addSpatialSlider(
                    TR_CACHE("ui.settings.software.openal_max_distance").data(),
                    "##OpenALMaxDistance",
                    &settings.openALSpatialConfig.maxDistance,
                    0.01f,
                    1000.0f,
                    "%.4f");
                // rolloff 为非负衰减系数，零值表示不随距离衰减。
                addSpatialSlider(
                    TR_CACHE("ui.settings.software.openal_rolloff").data(),
                    "##OpenALRolloff",
                    &settings.openALSpatialConfig.rolloffFactor,
                    0.0f,
                    10.0f,
                    "%.4f");
            }
        }

        // 桌面皮肤行内联三个动作，Android 将可用操作放进独立触控行。
        // 候选缓存只保存合法入口目录名；高成本选择流程由 applySkinSelection
        // 封装。
        if ( m_availableSkinDirectoriesDirty ) {
            // 扫描只在显式标脏后发生，完成后缓存供后续帧复用。
            refreshAvailableSkinDirectories();
        }
        // 活动皮肤名称按运行态、持久化值、默认目录的顺序解析。
        const std::string activeSkinDirectory =
            currentSkinDirectoryName(settings);
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.skin").data(),
            maxLabelW,
            [this, &changed, activeSkinDirectory](Clay_BoundingBox r, bool) {
#ifdef __ANDROID__
                // 皮肤名称和下拉箭头共用完整值列，避免被相邻触控目标挤压。
                ImGui::SetNextItemWidth(std::max(1.0f, r.width));
#else
                // 三个动作按钮固定宽度，剩余空间全部分给皮肤组合框。
                const ImGuiStyle& style         = ImGui::GetStyle();
                constexpr float   actionButtonW = 35.0f;
                const float       comboWidth =
                    std::max(1.0f,
                             r.width - actionButtonW * 3.0f -
                                 style.ItemSpacing.x * 3.0f);
                // std::max 保证极窄窗口下组合框仍有合法正宽度。
                ImGui::SetNextItemWidth(comboWidth);
#endif
                if ( m_availableSkinDirectories.empty() ) {
                    // 没有合法入口时展示禁用组合框，而不是空弹窗。
                    ImGui::BeginDisabled();
                    if ( ::MMM::UI::FeedbackBeginCombo(
                             "##SkinCombo",
                             TR_CACHE("ui.settings.software.skin.none")
                                 .data()) ) {
                        ::MMM::UI::FeedbackEndCombo();
                    }
                    ImGui::EndDisabled();
                } else if ( ::MMM::UI::FeedbackBeginCombo(
                                "##SkinCombo", activeSkinDirectory.c_str()) ) {
                    // 候选来自低频目录缓存，不在打开下拉框时再次扫描。
                    for ( const auto& directoryName :
                          m_availableSkinDirectories ) {
                        const bool selected =
                            directoryName == activeSkinDirectory;
                        if ( ::MMM::UI::FeedbackSelectable(
                                 directoryName.c_str(), selected) ) {
                            // 重选当前目录不执行高成本资源重载。
                            if ( directoryName != activeSkinDirectory &&
                                 applySkinSelection(
                                     directoryName,
                                     skinLuaPathForDirectory(directoryName)) ) {
                                // 切换成功才并入统一 AppConfig 保存路径。
                                changed = true;
                            }
                        }
                        if ( selected ) {
                            // 弹窗打开后键盘焦点定位到实际活动皮肤。
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ::MMM::UI::FeedbackEndCombo();
                }

#ifndef __ANDROID__
                // 桌面动作按钮与组合框同排，并使用紧凑横向 padding。
                ImGui::SameLine();
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                    ImVec2(0.0f, style.FramePadding.y));
                ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign,
                                    ImVec2(0.5f, 0.5f));

                // 打开按钮仅访问 skins 根目录，不修改配置。
                ImGui::PushID("OpenSkinDirectory");
                if ( ::MMM::UI::FeedbackButton(ICON_MMM_FOLDER_OPEN,
                                               { actionButtonW, 0.0f }) ) {
                    openSkinDirectory();
                }
                Utils::renderTooltip(
                    TR_CACHE("ui.settings.software.skin.open_directory")
                        .data());
                ImGui::PopID();

                ImGui::SameLine();
                // 导入按钮打开文件选择器，成功导入可能切换并保存皮肤。
                ImGui::PushID("ImportSkinPackage");
                if ( ::MMM::UI::FeedbackButton(ICON_MMM_DOWNLOAD,
                                               { actionButtonW, 0.0f }) ) {
                    changed |= openSkinImportFilePicker();
                }
                Utils::renderTooltip(
                    TR_CACHE("ui.settings.software.skin.import").data());
                ImGui::PopID();

                ImGui::SameLine();
                // 导出按钮不修改设置，因此不并入 changed。
                ImGui::PushID("ExportSkinPackage");
                if ( ::MMM::UI::FeedbackButton(ICON_MMM_PACK,
                                               { actionButtonW, 0.0f }) ) {
                    openSkinExportFilePicker();
                }
                Utils::renderTooltip(
                    TR_CACHE("ui.settings.software.skin.export").data());
                ImGui::PopID();

                // 恢复三个动作按钮共享的 padding 与文字对齐样式。
                ImGui::PopStyleVar(2);
#endif
            });

#ifdef __ANDROID__
        // 私有皮肤目录对外部文件管理器不可见，Android 只提供包导入和导出。
        // 触控行跨过名称列，窄面板也能为两个动作腾出空间。
        // 动作行参加分组布局和内容滚动，避免和下一项 UI 主题重叠。
        // 搜索结果仍定位皮肤选择框，相关动作始终跟在其后。
        // 即使安装目录没有合法皮肤，导入也必须保留可用入口。
        // 触屏无需悬浮提示即可知道用途，直接沿用已有的本地化选择器标题。
        // 取当前窗口的倍率，与其他移动布局使用的触控坐标一致。
        const float skinActionScale =
            Config::AppConfig::instance().getWindowContentScale();
        sec->addElement(
            "AndroidSkinPackageActions",
            Sizing::Grow(),
            Sizing::Fixed(
                std::max(ImGui::GetFrameHeight(), 48.0f * skinActionScale)),
            [this, &changed, skinActionScale](Clay_BoundingBox r, bool) {
                // 布局与按钮共用同一高度，间隔不计入任何按钮的点击范围。
                // 宽度取分组分配的行矩形，避免动作进入右侧时间线或滚动条。
                // 行太窄时压缩间隔，并保证传给按钮的宽度是正数。
                const float gap   = std::min(8.0f * skinActionScale, r.width);
                const float width = std::max(1.0f, (r.width - gap) * 0.5f);
                ImGui::SetCursorScreenPos({ r.x, r.y });
                if ( FeedbackButton(
                         TR_CACHE(
                             "ui.settings.software.skin.import_dialog_title")
                             .data(),
                         { width, r.height }) ) {
                    // 只有同步完成的配置修改能并入这一帧，系统选择结果随后处理。
                    // 与原皮肤选择框共用保存状态，避免同一帧各自写盘。
                    changed |= openSkinImportFilePicker();
                }
                ImGui::SameLine(0.0f, gap);
                if ( FeedbackButton(
                         TR_CACHE(
                             "ui.settings.software.skin.export_dialog_title")
                             .data(),
                         { width, r.height }) ) {
                    // 文件发布由导出事务负责，按钮不改变当前皮肤配置。
                    openSkinExportFilePicker();
                }
            });
#endif

        // 主题选择契约：
        // - Auto 始终作为第一个固定候选；
        // - 注册表主题使用稳定 id 持久化、displayName 展示；
        // - 未知持久化 id 原样显示，不静默覆盖；
        // - VKContext 缺失时保持只读式回退显示；
        // - 选择成功后立即 applyTheme 并统一保存。
        // UI 主题列表由当前 Vulkan 上下文的注册表提供，Auto 是固定入口。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.theme").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // VKContext 缺失时仍显示持久化主题 ID，但无法枚举或应用主题。
                auto context = Graphic::VKContext::get();
                const Graphic::ImGuiThemeRegistry* themeRegistry =
                    context ? &context->get().getThemeRegistry() : nullptr;
                const Graphic::ImGuiTheme* selectedTheme =
                    themeRegistry ? themeRegistry->findTheme(settings.theme)
                                  : nullptr;
                // 预览优先本地化 Auto，再用注册主题名称，最后保留未知 ID。
                const char* preview =
                    settings.theme == Config::UI_THEME_AUTO_ID
                        ? TR_CACHE("ui.settings.software.theme.auto").data()
                    : selectedTheme ? selectedTheme->displayName().data()
                                    : settings.theme.c_str();

                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackBeginCombo("##ThemeCombo", preview) ) {
                    // Auto 由平台或系统主题选择实际配色。
                    const bool automaticSelected =
                        settings.theme == Config::UI_THEME_AUTO_ID;
                    if ( ::MMM::UI::FeedbackSelectable(
                             TR_CACHE("ui.settings.software.theme.auto").data(),
                             automaticSelected) ) {
                        settings.theme = Config::UI_THEME_AUTO_ID;
                        if ( context ) {
                            // 上下文存在时立即应用，不等待设置页关闭。
                            context->get().applyTheme();
                        }
                        changed = true;
                    }
                    if ( automaticSelected ) {
                        ImGui::SetItemDefaultFocus();
                    }

                    if ( themeRegistry ) {
                        // 注册表可能包含空主题条目，枚举时显式跳过。
                        for ( const auto& theme : themeRegistry->themes() ) {
                            if ( !theme ) continue;
                            const bool selected = settings.theme == theme->id();
                            // 稳定主题 ID 隔离可能重复的可见 displayName。
                            ImGui::PushID(theme->id().data());
                            if ( ::MMM::UI::FeedbackSelectable(
                                     theme->displayName().data(), selected) ) {
                                settings.theme = theme->id();
                                // 当前 registry 来自有效
                                // context，可安全立即应用。
                                context->get().applyTheme();
                                changed = true;
                            }
                            ImGui::PopID();
                            if ( selected ) {
                                ImGui::SetItemDefaultFocus();
                            }
                        }
                    }
                    // 主题候选属于独立弹窗，展开时与值列共同保持明亮可点击。
                    // 关闭后本调用不再发生，Spotlight 的 beginFrame
                    // 会清理旧几何。
                    if ( m_sourceManager )
                        m_sourceManager->walkthroughSpotlight()
                            .reportCurrentPopup(
                                "personalization.settings.theme");
                    ::MMM::UI::FeedbackEndCombo();
                }
            },
            // 主题变更可能重载皮肤，目标随每帧真实控件位置重新上报。
            // 引导确认不代替用户实际选择，原有立即应用逻辑继续负责写入。
            false,
            true,
            "personalization.settings.theme");

        // 两个角色仍用原来的下拉框、文件选择器和引导 ID，只共享排版与提交逻辑。
        // Default 选项由运行时皮肤提供，外部字体则保存选择器返回的可加载路径。
        // 每帧持有名称和值的短引用，皮肤切换后重新取候选而不保留旧资源引用。
        // 布局阶段只固定角色，真正绘制时才读取可能随前置皮肤回调变化的候选列表。
        // 描述按值传入回调，不借用分组构造函数执行时的局部数组。
        const std::array<FontSettingRow, 2> fontRows{
            { { TR_CACHE("ui.settings.software.font.ascii").data(),
                "##AsciiFontCombo",
                "...##BrowseAscii",
                "AsciiFontPicker",
                "personalization.settings.font-ascii",
                &Config::EditorSettings::preferredAsciiFont },
              { TR_CACHE("ui.settings.software.font.cjk").data(),
                "##CjkFontCombo",
                "...##BrowseCjk",
                "CjkFontPicker",
                "personalization.settings.font-cjk",
                &Config::EditorSettings::preferredCjkFont } }
        };
#ifdef __ANDROID__
        // 仅 Android
        // 放大这两行，避免窄面板用桌面省略号按钮截断文字或缩小命中区。
        const float fontControlHeight =
            48.0f * Config::AppConfig::instance().getWindowContentScale();
#else
        constexpr float fontControlHeight = 0.0f;
#endif
        // 零值恢复桌面标准帧高，Android 使用与窗口内容一致的倍率。
        for ( const auto& fontRow : fontRows ) {
            addSettingItem(
                *sec,
                rowIndex,
                fontRow.m_label,
                maxLabelW,
                [this, &settings, &changed, fontRow](Clay_BoundingBox r, bool) {
                    auto&       preference = settings.*fontRow.m_preference;
                    const auto& skin       = Config::SkinManager::instance();
                    // 取当前皮肤的独立字体列表，切换皮肤和绘制字体行可发生在同一帧。
                    const auto& fonts =
                        fontRow.m_preference ==
                                &Config::EditorSettings::preferredAsciiFont
                            ? skin.getAsciiFonts()
                            : skin.getCjkFonts();
                    const auto* defaultLabel =
                        TR_CACHE("ui.settings.software.font.default").data();
                    const bool usingDefault =
                        preference.empty() || preference == "Default";
                    const char* preview =
                        usingDefault ? defaultLabel : preference.c_str();
#ifdef __ANDROID__
                    // 真实路径留在配置，安卓私有工作目录名不占用组合框预览空间。
                    if ( !usingDefault && preference.starts_with('/') )
                        preview += preference.rfind('/') + 1;
                    const auto fontLayout = alignAndroidFontCombo(r);
                    ImGui::SetNextItemWidth(fontLayout.m_comboWidth);
#else
                    const auto&     style             = ImGui::GetStyle();
                    constexpr float browseButtonWidth = 35.0f;
                    ImGui::SetNextItemWidth(std::max(
                        1.0f,
                        r.width - browseButtonWidth - style.ItemSpacing.x));
#endif
                    if ( FeedbackBeginCombo(fontRow.m_comboId, preview) ) {
                        if ( FeedbackSelectable(defaultLabel, usingDefault) ) {
                            selectFont(preference, "Default");
                            changed = true;
                        }
                        if ( usingDefault ) ImGui::SetItemDefaultFocus();
                        for ( const auto& [name, path] : fonts ) {
                            // 皮肤字体按名称持久化，路径仅用于区分同名选项的交互状态。
                            const bool        selected = preference == name;
                            const std::string label =
                                name + "##" + Config::pathToUtf8(path);
                            if ( FeedbackSelectable(label.c_str(), selected) ) {
                                selectFont(preference, name);
                                changed = true;
                            }
                            if ( selected ) ImGui::SetItemDefaultFocus();
                        }
                        if ( m_sourceManager )
                            m_sourceManager->walkthroughSpotlight()
                                .reportCurrentPopup(fontRow.m_guideId);
                        FeedbackEndCombo();
                    }
#ifdef __ANDROID__
                    drawAndroidFontBrowseButton(fontLayout,
                                                r.height,
                                                fontRow.m_dialogId,
                                                fontRow.m_preference);
#else
                    // 桌面浏览按钮沿用原来的间距、对齐和固定宽度。
                    ImGui::SameLine();
                    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                                        { 0.0f, style.FramePadding.y });
                    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign,
                                        { 0.5f, 0.5f });
                    const bool browseClicked = FeedbackButton(
                        fontRow.m_browseLabel, { browseButtonWidth, 0 });
                    ImGui::PopStyleVar(2);
                    if ( !browseClicked ) return;
                    if ( settings.filePickerStyle !=
                         Config::FilePickerStyle::Native ) {
                        openFontFileDialog(fontRow.m_dialogId, ".");
                        return;
                    }
                    PlayPopupOpenFeedback();
                    nfdu8char_t*            path = nullptr;
                    const nfdu8filteritem_t filter{ "Font Files", "ttf,otf" };
                    const auto              result =
                        NativeFileDialog::openFile(&path, &filter, 1, nullptr);
                    // NFD 路径只在同步调用成功时存在，保存到配置后立即释放。
                    if ( result == NFD_OKAY && path ) {
                        selectFont(preference, path);
                        NFD_FreePathU8(path);
                        changed = true;
                    } else if ( result == NFD_ERROR ) {
                        XERROR("NFD Error: {}", NFD_GetError());
                    }
#endif
                },
                false,
                true,
                fontRow.m_guideId,
                fontControlHeight);
        }

        // 界面全局缩放影响主题尺寸，拖动结束后再应用以避免每帧重算样式。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.ui_scale.multiplier").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 静态临时值在控件活动期间保持连续拖动状态。
                static float tmpUIScale = settings.uiScaleMultiplier;
                ImGui::SetNextItemWidth(r.width);
                ::MMM::UI::FeedbackSliderFloat(
                    "##UIScale", &tmpUIScale, 0.5f, 2.0f, "%.4f");
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 释放控件时把最终值写入配置并重新应用缩放主题。
                    settings.uiScaleMultiplier = tmpUIScale;
                    changed                    = true;
                    if ( auto ctx = Graphic::VKContext::get() ) {
                        // 主题应用更新运行态尺寸，通知提示部分资源需重启完成。
                        ctx->get().applyTheme();
                        ctx->get().showCenterNotification(
                            TR_CACHE("ui.settings.software.font.restart")
                                .data());
                    }
                } else if ( !ImGui::IsItemActive() ) {
                    // 非活动帧从配置刷新临时值，接受其他入口的外部修改。
                    tmpUIScale = settings.uiScaleMultiplier;
                }
            });

        // 字体大小倍率独立于 UI 几何缩放，提交后提示重启完成字体变化。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.font.multiplier").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 静态临时值避免拖动过程中反复写配置和触发通知。
                static float tmpFontScale = settings.fontSizeMultiplier;
                ImGui::SetNextItemWidth(r.width);
                ::MMM::UI::FeedbackSliderFloat(
                    "##FontScale", &tmpFontScale, 0.5f, 2.0f, "%.4f");
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 只在编辑结束边沿提交最终倍率。
                    settings.fontSizeMultiplier = tmpFontScale;
                    changed                     = true;
                    if ( auto ctx = Graphic::VKContext::get() ) {
                        // 当前流程不立即重建字体，中心通知明确需要重启。
                        ctx->get().showCenterNotification(
                            TR_CACHE("ui.settings.software.font.restart")
                                .data());
                    }
                } else if ( !ImGui::IsItemActive() ) {
                    // 控件空闲时同步可能来自配置重载的实际值。
                    tmpFontScale = settings.fontSizeMultiplier;
                }
            });

        // 两种内置选择器各自持有模态身份，记录选择结果时只改对应的字体偏好。
        // 系统回调由 UIManager 在独立阶段处理，不会与这里重复应用字体。
        // 字体组重绘不会重复打开已完成的选择器，用户可继续编辑同组其他设置。
        for ( const auto& fontRow : fontRows ) {
            auto* dialog = ImGuiFileDialog::Instance();
            if ( !dialog->IsOpened(fontRow.m_dialogId) ) continue;

            // 复用工作区的文件选择尺寸，移动端的底部确认按钮需要随密度缩放。
            // 只在模态已打开时申请尺寸与样式，普通设置帧不触及其他窗口。
            // 无工作区时沿用桌面尺寸，保持设置视图独立预览的布局。
            const float dpiScale =
                Config::AppConfig::instance().getWindowContentScale();
            const ImVec2 dialogSize =
                m_sourceManager
                    ? m_sourceManager->workspacePresentation().fileDialogSize(
                          dpiScale, ImGui::GetMainViewport()->WorkSize)
                    : ImVec2{ 600, 400 };
            Utils::CenteredModalPopupScope fileDialogStyle(dpiScale);
            Utils::prepareCenteredModalWindow(dialogSize);
            if ( !dialog->Display(fontRow.m_dialogId,
                                  ImGuiWindowFlags_NoCollapse |
                                      ImGuiWindowFlags_NoResize |
                                      ImGuiWindowFlags_NoSavedSettings,
                                  dialogSize) )
                continue;
            if ( dialog->IsOk() ) {
#ifdef __ANDROID__
                // 系统选择与本机兼容选择共享试载，坏字体不会破坏现用图集。
                commitAndroidFontFile(dialog->GetFilePathName(),
                                      fontRow.m_preference);
#else
                selectFont(settings.*fontRow.m_preference,
                           dialog->GetFilePathName());
                changed = true;
#endif
            }
            // 结果完成后立即关闭，避免下一帧再次写入同一选择。
            dialog->Close();
        }
    }

    // 光标配置契约：
    // - CursorStyle::System 把指针绘制交给操作系统；
    // - CursorStyle::Software 启用自定义光标、轨迹与烟雾；
    // - cursorSize、trailSize、smokeSize 使用逻辑像素；
    // - trailLifeTime 和 smokeLifeTime 使用秒；
    // - enableBpmSyncSmokeLife 让烟雾寿命改由音乐节拍推导；
    // - BPM 同步启用时固定 smokeLifeTime 仍保留但不可编辑；
    // - 所有字段只改变后续帧绘制，不创建或销毁持久资源。
    // 光标组选择系统光标或软件绘制光标，并展示后者的粒子参数。
    // 纯触屏工作区不创建标题或内部控件，不根据外接鼠标改变入口可见性。
    // 仅隐藏界面，保留已有配置，桌面工作区继续按原规则显示。
    if ( auto* sec =
             workspaceAllowsHoverFeedback()
                 ? addHeader(
                       TR_CACHE("ui.settings.software.cursor_params").data(),
                       true,
                       "personalization.settings.cursor")
                 : nullptr ) {

        // 采用统一标签宽度，使动态软件光标参数保持对齐。

        // CursorStyle 枚举通过通用单选 helper 在 Software/System 间切换。
        addRadioSetting(
            *sec,
            rowIndex,
            sectionIndex,
            TR_CACHE("ui.settings.editor.cursor_style").data(),
            maxLabelW,
            { { TR_CACHE("ui.settings.editor.cursor_software").data(),
                (int)Config::CursorStyle::Software },
              { TR_CACHE("ui.settings.editor.cursor_system").data(),
                (int)Config::CursorStyle::System } },
            (int&)settings.cursorStyle,
            changed,
            true,
            // 软件/系统光标两项共同组成一个可选引导目标。
            "personalization.settings.cursor");

        if ( settings.cursorStyle == Config::CursorStyle::Software ) {
            // 软件光标参数仅在对应模式可见，切换到系统光标时保留配置。
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.cursor_size").data(),
                           maxLabelW,
                           [&](Clay_BoundingBox r, bool) {
                               // 主光标直径以屏幕像素配置。
                               ImGui::SetNextItemWidth(r.width);
                               changed |= ::MMM::UI::FeedbackSliderFloat(
                                   "##CursorSize",
                                   &settings.softwareCursorConfig.cursorSize,
                                   4.0f,
                                   512.0f,
                                   "%.4f px");
                           });
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.trail_size").data(),
                           maxLabelW,
                           [&](Clay_BoundingBox r, bool) {
                               // 轨迹粒子尺寸独立于主光标尺寸。
                               ImGui::SetNextItemWidth(r.width);
                               changed |= ::MMM::UI::FeedbackSliderFloat(
                                   "##TrailSize",
                                   &settings.softwareCursorConfig.trailSize,
                                   4.0f,
                                   512.0f,
                                   "%.4f px");
                           });
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.trail_life").data(),
                           maxLabelW,
                           [&](Clay_BoundingBox r, bool) {
                               // 轨迹生命周期以秒保存，决定残影持续时间。
                               ImGui::SetNextItemWidth(r.width);
                               changed |= ::MMM::UI::FeedbackSliderFloat(
                                   "##TrailLife",
                                   &settings.softwareCursorConfig.trailLifeTime,
                                   0.05f,
                                   5.0f,
                                   "%.4f s");
                           });
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.smoke_size").data(),
                           maxLabelW,
                           [&](Clay_BoundingBox r, bool) {
                               // 烟雾粒子尺寸使用像素单位。
                               ImGui::SetNextItemWidth(r.width);
                               changed |= ::MMM::UI::FeedbackSliderFloat(
                                   "##SmokeSize",
                                   &settings.softwareCursorConfig.smokeSize,
                                   4.0f,
                                   512.0f,
                                   "%.4f px");
                           });
            addSettingItem(
                *sec,
                rowIndex,
                TR_CACHE("ui.settings.software.cursor_bpm_sync").data(),
                maxLabelW,
                [&](Clay_BoundingBox r, bool) {
                    // BPM 同步让烟雾寿命由音乐节拍驱动，而非固定秒数。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##BpmSync",
                        &settings.softwareCursorConfig.enableBpmSyncSmokeLife);
                });
            addSettingItem(
                *sec,
                rowIndex,
                TR_CACHE("ui.settings.software.smoke_life").data(),
                maxLabelW,
                [&](Clay_BoundingBox r, bool) {
                    // BPM 同步启用时保留固定寿命值但禁止编辑，供关闭后恢复。
                    if ( settings.softwareCursorConfig.enableBpmSyncSmokeLife )
                        ImGui::BeginDisabled();
                    ImGui::SetNextItemWidth(r.width);
                    changed |= ::MMM::UI::FeedbackSliderFloat(
                        "##SmokeLife",
                        &settings.softwareCursorConfig.smokeLifeTime,
                        0.05f,
                        10.0f,
                        "%.4f s");
                    // 禁用作用域仅覆盖当前滑块。
                    if ( settings.softwareCursorConfig.enableBpmSyncSmokeLife )
                        ImGui::EndDisabled();
                });
        }
    }

    // 外观配置契约：
    // - windowRounding 作用于独立窗口轮廓；
    // - frameRounding 作用于按钮、输入框等 Frame；
    // - windowGap 控制窗口与布局区域之间的间隙；
    // - itemSpacing 控制相邻 ImGui Item 间距；
    // - windowPadding 控制窗口内容内边距并影响最小尺寸缓存；
    // - animationTransitionDuration 控制 UI 动画过渡时间；
    // - 五个几何字段使用逻辑像素，动画字段使用秒；
    // - 需要主题刷新的字段只在拖动结束后 applyTheme；
    // - 临时值在控件空闲时始终回读实际配置。
    // 外观组编辑窗口、控件、间距和动画参数；高成本主题应用延迟到拖动结束。
    // 个性化演练一次突出标题和六项设置，用户可在同一步比较参数。
    if ( auto* sec =
             addHeader(TR_CACHE("ui.settings.software.aesthetics").data(),
                       true,
                       AESTHETICS_TARGET) ) {
        // 采用统一标签宽度，让所有像素滑块和持续时间控件对齐。

        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.aesthetics.window_rounding").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 静态临时值承接窗口圆角的连续拖动，避免每帧应用主题。
                static float tmpRounding = settings.aesthetics.windowRounding;
                ImGui::SetNextItemWidth(r.width);
                ::MMM::UI::FeedbackSliderFloat(
                    "##WinRounding", &tmpRounding, 0.0f, 32.0f, "%.4f px");
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 释放滑块后提交最终像素值并刷新运行态主题。
                    settings.aesthetics.windowRounding = tmpRounding;
                    changed                            = true;
                    if ( auto ctx = Graphic::VKContext::get() )
                        ctx->get().applyTheme();
                } else if ( !ImGui::IsItemActive() ) {
                    // 控件空闲时同步外部配置变化。
                    tmpRounding = settings.aesthetics.windowRounding;
                }
            },
            false,
            true);
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.aesthetics.frame_rounding").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // frameRounding 作用于按钮、输入框等 frame，不等同窗口圆角。
                static float tmpFrame = settings.aesthetics.frameRounding;
                ImGui::SetNextItemWidth(r.width);
                ::MMM::UI::FeedbackSliderFloat(
                    "##FrameRounding", &tmpFrame, 0.0f, 32.0f, "%.4f px");
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 最终值提交后立即应用主题，使控件圆角可见。
                    settings.aesthetics.frameRounding = tmpFrame;
                    changed                           = true;
                    if ( auto ctx = Graphic::VKContext::get() )
                        ctx->get().applyTheme();
                } else if ( !ImGui::IsItemActive() ) {
                    // 非活动帧以持久化内存值校正临时滑块。
                    tmpFrame = settings.aesthetics.frameRounding;
                }
            },
            false,
            true);
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.aesthetics.window_gap").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // windowGap 控制窗口间布局距离，不要求调用 applyTheme。
                static float tmpGap = settings.aesthetics.windowGap;
                // 约束下一弹窗/控件宽度与 Clay 值列保持一致。
                ImGui::SetNextWindowSizeConstraints(ImVec2(r.width, -1),
                                                    ImVec2(r.width, -1));
                ImGui::SetNextItemWidth(r.width);
                ::MMM::UI::FeedbackSliderFloat(
                    "##WinGap", &tmpGap, 0.0f, 32.0f, "%.4f px");
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 拖动完成后保存最终间隔值。
                    settings.aesthetics.windowGap = tmpGap;
                    changed                       = true;
                } else if ( !ImGui::IsItemActive() ) {
                    // 控件空闲时接受外部更新。
                    tmpGap = settings.aesthetics.windowGap;
                }
            },
            false,
            true);
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.aesthetics.item_spacing").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // itemSpacing 会影响大量 ImGui 元素，延迟到释放后统一应用。
                static float tmpSpacing = settings.aesthetics.itemSpacing;
                ImGui::SetNextItemWidth(r.width);
                ::MMM::UI::FeedbackSliderFloat(
                    "##ItemSpacing", &tmpSpacing, 0.0f, 32.0f, "%.4f px");
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 保存并应用主题，让后续帧使用新的控件间距。
                    settings.aesthetics.itemSpacing = tmpSpacing;
                    changed                         = true;
                    if ( auto ctx = Graphic::VKContext::get() )
                        ctx->get().applyTheme();
                } else if ( !ImGui::IsItemActive() ) {
                    // 非拖动帧重新对齐实际设置。
                    tmpSpacing = settings.aesthetics.itemSpacing;
                }
            },
            false,
            true);
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.aesthetics.window_padding").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // windowPadding 同时影响最小窗口尺寸缓存和实际主题布局。
                static float tmpPadding = settings.aesthetics.windowPadding;
                ImGui::SetNextItemWidth(r.width);
                ::MMM::UI::FeedbackSliderFloat(
                    "##WinPadding", &tmpPadding, 0.0f, 32.0f, "%.4f px");
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 释放后提交并应用主题，缓存键会在下一帧检测变化。
                    settings.aesthetics.windowPadding = tmpPadding;
                    changed                           = true;
                    if ( auto ctx = Graphic::VKContext::get() )
                        ctx->get().applyTheme();
                } else if ( !ImGui::IsItemActive() ) {
                    // 空闲时从配置刷新，防止静态临时值跨重载陈旧。
                    tmpPadding = settings.aesthetics.windowPadding;
                }
            },
            false,
            true);
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.aesthetics.animation_transition")
                .data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 最后一行的下沿决定六项设置共同亮区的结束位置。
                aestheticsLastRowBounds = r;
                // 动画过渡时长使用秒，临时值支持连续精细拖动。
                static float tmpDuration =
                    settings.aesthetics.animationTransitionDuration;
                // 最大一秒限制交互响应不会因配置过大而显著滞后。
                constexpr float maxDuration = 1.0f;
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackDragFloat(
                         "##AnimationTransitionDuration",
                         &tmpDuration,
                         0.005f,
                         Config::UIAestheticsConfig::
                             MIN_ANIMATION_TRANSITION_DURATION,
                         maxDuration,
                         "%.2f s",
                         ImGuiSliderFlags_AlwaysClamp) ) {
                    // 文本输入等路径同样显式钳制到配置最小值和页面最大值。
                    tmpDuration =
                        std::clamp(tmpDuration,
                                   Config::UIAestheticsConfig::
                                       MIN_ANIMATION_TRANSITION_DURATION,
                                   maxDuration);
                    settings.aesthetics.animationTransitionDuration =
                        // 拖动期间更新内存值，让动画预览可即时响应。
                        tmpDuration;
                }
                if ( ImGui::IsItemDeactivatedAfterEdit() ) {
                    // 交互结束时标记持久化修改。
                    settings.aesthetics.animationTransitionDuration =
                        tmpDuration;
                    changed = true;
                } else if ( !ImGui::IsItemActive() ) {
                    // 未编辑时同步外部设置值。
                    tmpDuration =
                        settings.aesthetics.animationTransitionDuration;
                }
            },
            false,
            true);
    }

    // 偏好与同步配置契约：
    // - FilePickerStyle 只影响未来打开的文件对话框实现；
    // - SaveFormatPreference 只影响未来保存的输出格式；
    // - AutoSaveConfig 保存当前文档，不维护轮换副本；
    // - autoBackup 使用相同模式枚举并额外限制 maxBackupCount；
    // - 两种自动任务都支持定时或四类事件触发；
    // - TimeFormatPreference 只影响时间文本显示；
    // - recentProjectsLimit 限制历史列表容量，不删除工程；
    // - SyncMode 决定显示积分因子或 WaterTank 缓冲参数；
    // - syncInterval 使用 double 秒值并对所有模式保留。
    // 偏好与同步组包含文件选择器、保存格式、自动保存/备份和联机同步参数。
    if ( auto* sec =
             addHeader(TR_CACHE("ui.settings.software.sync").data(), true) ) {

        // 采用统一标签宽度，让动态模式参数不会改变值列起点。

#ifdef __ANDROID__
        // 兼容模式使用普通路径，必须由用户显式进入设置授权，不能因切换单选自动申请。
        // Android 的 Unified 对应本机目录，Native 对应系统文档选择器。
        // 此映射复用现有选择器消费流程，不增加第二套文件浏览布局。
        // 权限是否有效只在打开选择器时确认，设置绘制不会访问系统服务。
        // 单选改变偏好不改变现有工程来源，SAF 工作副本仍保留原授权映射。
        // 用户从旧工作副本切换到直接目录时，须重新打开原始共享工程目录。
        // 授权按钮只修改本包访问方式，不修复或扩大其他文件提供器的权限。
        // 取消授权后仍可使用系统选择，不把空目录结果误报为成功。
        // 兼容目录直接修改原文件，工作副本不会在两种模式之间自动互相覆盖。
        // 文件入口在打开时刷新授权，用户从系统设置返回后无需重启应用。
        // 授权入口与选择器模式分开保存，权限撤销仍由系统设置最终控制。
        addRadioSetting(
            *sec,
            rowIndex,
            sectionIndex,
            "文件访问方式",
            maxLabelW,
            { { "本机目录兼容", (int)Config::FilePickerStyle::Unified },
              { "系统文件选择", (int)Config::FilePickerStyle::Native } },
            (int&)settings.filePickerStyle,
            changed);
        addSettingItem(
            *sec,
            rowIndex,
            "本机目录授权",
            maxLabelW,
            [&settings, &changed](Clay_BoundingBox, bool) {
                // 固定文字入口始终可见，也可用于撤销权限；无逐帧 JNI 状态查询。
                if ( FeedbackButton("打开所有文件访问设置") ) {
                    settings.filePickerStyle = Config::FilePickerStyle::Unified;
                    changed                  = true;
                    if ( !Common::requestLocalFileAccess() )
                        XERROR("Failed to open Android file access settings");
                }
            });
#else
        // 文件选择器偏好决定后续打开操作使用 ImGui 统一界面还是系统原生对话框。
        addRadioSetting(
            *sec,
            rowIndex,
            sectionIndex,
            TR_CACHE("ui.settings.software.picker_style").data(),
            maxLabelW,
            { { TR_CACHE("ui.settings.software.picker_unified").data(),
                (int)Config::FilePickerStyle::Unified },
              { TR_CACHE("ui.settings.software.picker_native").data(),
                (int)Config::FilePickerStyle::Native } },
            (int&)settings.filePickerStyle,
            changed);

#endif

        // 保存格式偏好只作用于后续保存；不会立即转换当前已打开的谱面文件。
        addRadioSetting(
            *sec,
            rowIndex,
            sectionIndex,
            TR(workspaceSettingLabelKey("ui.settings.software.save_format")
                   .data())
                .data(),
            maxLabelW,
            { { TR_CACHE("ui.settings.software.save_format.original").data(),
                (int)Config::SaveFormatPreference::Original },
              { TR_CACHE("ui.settings.software.save_format.force_mmm").data(),
                (int)Config::SaveFormatPreference::ForceMMM } },
            (int&)settings.saveFormatPreference,
            changed);

        // 自动保存使用独立子组，模式行与条件参数共享装饰边界。
        // 自动保存模式状态机：
        //
        // Disabled：
        // - 不展示间隔或触发器控件；
        // - 保留 intervalUnit、intervalValue 和全部触发器值；
        // - 不代表关闭手动保存；
        // - 重新启用时恢复此前模式参数。
        //
        // Timed：
        // - 展示 Seconds/Minutes 单位单选；
        // - 展示 5 至 60 的整数间隔；
        // - 隐藏但保留事件触发器；
        // - 计时与实际保存由逻辑服务负责。
        //
        // EventTriggered：
        // - 展示对象修改、换谱、ImGui 失焦和原生窗口失焦；
        // - 四项可以任意组合，包括全部关闭；
        // - 隐藏但保留定时间隔；
        // - UI 不合并、消抖或执行实际保存操作。
        auto& autoSaveGroup =
            addSettingGroup(*sec, sectionIndex, "AutoSaveSettingsGroup");
        // Disabled、Timed 与 EventTriggered 三种模式互斥，枚举值显式映射。
        addRadioSetting(
            autoSaveGroup,
            rowIndex,
            sectionIndex,
            TR_CACHE("ui.settings.software.auto_save.mode").data(),
            maxLabelW,
            { { TR_CACHE("ui.settings.software.auto_save.mode.disabled").data(),
                (int)Config::AutoSaveMode::Disabled },
              { TR_CACHE("ui.settings.software.auto_save.mode.timed").data(),
                (int)Config::AutoSaveMode::Timed },
              { TR_CACHE("ui.settings.software.auto_save.mode.event").data(),
                (int)Config::AutoSaveMode::EventTriggered } },
            (int&)settings.autoSave.mode,
            changed,
            false);

        if ( settings.autoSave.mode == Config::AutoSaveMode::Timed ) {
            // 定时模式通过秒/分钟单位与整数间隔共同表达周期。
            addRadioSetting(
                autoSaveGroup,
                rowIndex,
                sectionIndex,
                TR_CACHE("ui.settings.software.auto_save.interval_unit").data(),
                maxLabelW,
                { { TR_CACHE(
                        "ui.settings.software.auto_save.interval_unit.seconds")
                        .data(),
                    (int)Config::AutoSaveIntervalUnit::Seconds },
                  { TR_CACHE(
                        "ui.settings.software.auto_save.interval_unit.minutes")
                        .data(),
                    (int)Config::AutoSaveIntervalUnit::Minutes } },
                (int&)settings.autoSave.intervalUnit,
                changed,
                false);
            // 间隔值范围 5 至 60，实际时间尺度由 intervalUnit 决定。
            addSettingItem(
                autoSaveGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_save.interval").data(),
                maxLabelW,
                [&](Clay_BoundingBox r, bool) {
                    // 滑块占满子组值列，修改直接并入 changed。
                    ImGui::SetNextItemWidth(r.width);
                    changed |= ::MMM::UI::FeedbackSliderInt(
                        "##AutoSaveInterval",
                        &settings.autoSave.intervalValue,
                        5,
                        60);
                },
                false,
                false);
        } else if ( settings.autoSave.mode ==
                    Config::AutoSaveMode::EventTriggered ) {
            // 事件模式允许任意组合多个触发器，不强制至少启用一个。
            addSettingItem(
                autoSaveGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_save.on_object_modified")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // 对象修改触发由编辑命令层判断，本页只保存许可开关。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoSaveObjectModified",
                        &settings.autoSave.onObjectModified);
                },
                false,
                false);
            addSettingItem(
                autoSaveGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_save.on_beatmap_switch")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // 换谱触发在离开当前谱面前执行保存。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoSaveBeatmapSwitch",
                        &settings.autoSave.onBeatmapSwitch);
                },
                false,
                false);
            addSettingItem(
                autoSaveGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_save.on_imgui_focus_lost")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // ImGui 窗口失焦与原生应用失焦属于不同事件源。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoSaveImGuiFocusLost",
                        &settings.autoSave.onImGuiWindowFocusLost);
                },
                false,
                false);
            addSettingItem(
                autoSaveGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_save.on_native_focus_lost")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // 原生窗口失焦覆盖切换到其他桌面应用的场景。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoSaveNativeFocusLost",
                        &settings.autoSave.onNativeWindowFocusLost);
                },
                false,
                false);
        }

        // 自动备份与自动保存使用相同模式结构，但产生独立副本并管理保留数量。
        // 自动备份模式状态机：
        //
        // Disabled：
        // - 不生成新备份副本；
        // - 隐藏间隔、触发器和最大保留数量；
        // - 保留全部隐藏值供重新启用；
        // - 不影响普通自动保存状态。
        //
        // Timed：
        // - 单位和间隔范围与自动保存保持一致；
        // - 生成独立备份而不是覆盖当前谱面文件；
        // - 展示最大保留数量；
        // - 轮换和删除由备份服务完成。
        //
        // EventTriggered：
        // - 四类触发器与自动保存字段彼此独立；
        // - 同一事件可同时触发保存和备份；
        // - 展示最大保留数量；
        // - 本页只持久化策略，不创建文件。
        auto& autoBackupGroup =
            addSettingGroup(*sec, sectionIndex, "AutoBackupSettingsGroup");
        // 模式枚举与自动保存一致，但字段位于独立 autoBackup 配置中。
        addRadioSetting(
            autoBackupGroup,
            rowIndex,
            sectionIndex,
            TR_CACHE("ui.settings.software.auto_backup.mode").data(),
            maxLabelW,
            { { TR_CACHE("ui.settings.software.auto_backup.mode.disabled")
                    .data(),
                (int)Config::AutoSaveMode::Disabled },
              { TR_CACHE("ui.settings.software.auto_backup.mode.timed").data(),
                (int)Config::AutoSaveMode::Timed },
              { TR_CACHE("ui.settings.software.auto_backup.mode.event").data(),
                (int)Config::AutoSaveMode::EventTriggered } },
            (int&)settings.autoBackup.mode,
            changed,
            false);

        if ( settings.autoBackup.mode == Config::AutoSaveMode::Timed ) {
            // 定时备份同样以单位和间隔值组合周期。
            addRadioSetting(
                autoBackupGroup,
                rowIndex,
                sectionIndex,
                TR_CACHE("ui.settings.software.auto_backup.interval_unit")
                    .data(),
                maxLabelW,
                { { TR_CACHE("ui.settings.software.auto_backup.interval_unit."
                             "seconds")
                        .data(),
                    (int)Config::AutoSaveIntervalUnit::Seconds },
                  { TR_CACHE("ui.settings.software.auto_backup.interval_unit."
                             "minutes")
                        .data(),
                    (int)Config::AutoSaveIntervalUnit::Minutes } },
                (int&)settings.autoBackup.intervalUnit,
                changed,
                false);
            // 隐藏事件触发字段时保留其值，来回切换模式不会丢失偏好。
            addSettingItem(
                autoBackupGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_backup.interval").data(),
                maxLabelW,
                [&](Clay_BoundingBox r, bool) {
                    // 间隔范围与自动保存保持一致，便于理解和维护。
                    ImGui::SetNextItemWidth(r.width);
                    changed |= ::MMM::UI::FeedbackSliderInt(
                        "##AutoBackupInterval",
                        &settings.autoBackup.intervalValue,
                        5,
                        60);
                },
                false,
                false);
        } else if ( settings.autoBackup.mode ==
                    Config::AutoSaveMode::EventTriggered ) {
            // 事件备份允许四种触发条件独立组合。
            addSettingItem(
                autoBackupGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_backup.on_object_modified")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // 对象修改可生成备份而不改变普通自动保存策略。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoBackupObjectModified",
                        &settings.autoBackup.onObjectModified);
                },
                false,
                false);
            addSettingItem(
                autoBackupGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_backup.on_beatmap_switch")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // 换谱备份在会话切换边界生成独立副本。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoBackupBeatmapSwitch",
                        &settings.autoBackup.onBeatmapSwitch);
                },
                false,
                false);
            addSettingItem(
                autoBackupGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_backup.on_imgui_focus_lost")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // ImGui 子窗口失焦触发与系统窗口焦点分开配置。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoBackupImGuiFocusLost",
                        &settings.autoBackup.onImGuiWindowFocusLost);
                },
                false,
                false);
            addSettingItem(
                autoBackupGroup,
                rowIndex,
                TR_CACHE(
                    "ui.settings.software.auto_backup.on_native_focus_lost")
                    .data(),
                maxLabelW,
                [&](Clay_BoundingBox, bool) {
                    // 原生焦点丢失覆盖应用级切换场景。
                    changed |= ::MMM::UI::FeedbackCheckbox(
                        "##AutoBackupNativeFocusLost",
                        &settings.autoBackup.onNativeWindowFocusLost);
                },
                false,
                false);
        }

        if ( settings.autoBackup.mode != Config::AutoSaveMode::Disabled ) {
            // 只有会产生备份的模式才展示保留数量，禁用时仍保留已有值。
            addSettingItem(
                autoBackupGroup,
                rowIndex,
                TR_CACHE("ui.settings.software.auto_backup.max_count").data(),
                maxLabelW,
                [&](Clay_BoundingBox r, bool) {
                    // 上下限来自公共 Config 常量，避免 UI 与备份服务约束漂移。
                    ImGui::SetNextItemWidth(r.width);
                    changed |= ::MMM::UI::FeedbackSliderInt(
                        "##AutoBackupMaxCount",
                        &settings.autoBackup.maxBackupCount,
                        Config::AUTO_BACKUP_COUNT_MIN,
                        Config::AUTO_BACKUP_COUNT_MAX);
                },
                false,
                false);
        }

        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.time_format").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 时间格式使用局部整数映射四种稳定显示偏好。
                int         timeFormat    = (int)settings.timeFormatPreference;
                const char* timeFormats[] = {
                    TR_CACHE("ui.settings.software.time_format.clock").data(),
                    TR_CACHE("ui.settings.software.time_format.seconds").data(),
                    TR_CACHE("ui.settings.software.time_format.milliseconds")
                        .data(),
                    TR_CACHE("ui.settings.software.time_format.beat").data()
                };
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackCombo("##TimeFormat",
                                              &timeFormat,
                                              timeFormats,
                                              IM_ARRAYSIZE(timeFormats)) ) {
                    // 格式变化只影响后续时间文本呈现，不修改底层时间值。
                    settings.timeFormatPreference =
                        (Config::TimeFormatPreference)timeFormat;
                    changed = true;
                }
            });

        // 最近项目上限控制持久化历史容量，不会删除磁盘上的工程。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.recent_limit").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 一至五十保证列表至少保留一个入口且避免无限增长。
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackSliderInt("##RecentLimit",
                                                  &settings.recentProjectsLimit,
                                                  1,
                                                  50) ) {
                    changed = true;
                }
            });

        // 同步配置契约：
        // - None 关闭校正算法，但继续保留参数；
        // - Integral 使用零至一的积分权重；
        // - WaterTank 使用零至 0.5 秒的缓冲目标；
        // - syncInterval 为 double 秒值；
        // - 模式切换不等待远端确认；
        // - 页面不创建网络连接或重启协作会话；
        // - 完整配置通过 CmdUpdateEditorConfig 交给消费者；
        // - 消费者应以最新配置覆盖旧值。
        // 联机同步模式选择关闭、积分校正或 WaterTank 缓冲算法。
        addSettingItem(
            *sec,
            rowIndex,
            TR_CACHE("ui.settings.software.sync_mode").data(),
            maxLabelW,
            [&](Clay_BoundingBox r, bool) {
                // 组合框索引与 SyncMode 枚举值显式对应。
                int         syncMode    = (int)settings.syncConfig.mode;
                const char* syncModes[] = {
                    TR_CACHE("ui.settings.software.sync_mode.none").data(),
                    TR_CACHE("ui.settings.software.sync_mode.integral").data(),
                    TR_CACHE("ui.settings.software.sync_mode.watertank").data()
                };
                ImGui::SetNextItemWidth(r.width);
                if ( ::MMM::UI::FeedbackCombo("##SyncMode",
                                              &syncMode,
                                              syncModes,
                                              IM_ARRAYSIZE(syncModes)) ) {
                    // 切换只更新配置，网络消费者通过最终 EditorConfig
                    // 命令应用。
                    settings.syncConfig.mode = (Config::SyncMode)syncMode;
                    changed                  = true;
                }
            });

        if ( settings.syncConfig.mode == Config::SyncMode::Integral ) {
            // 积分模式只展示零至一的校正系数。
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.sync_factor").data(),
                           maxLabelW,
                           [&](Clay_BoundingBox r, bool) {
                               // 系数是无量纲权重，由同步算法解释。
                               ImGui::SetNextItemWidth(r.width);
                               changed |= ::MMM::UI::FeedbackSliderFloat(
                                   "##IntegralFactor",
                                   &settings.syncConfig.integralFactor,
                                   0.0f,
                                   1.0f);
                           });
        } else if ( settings.syncConfig.mode == Config::SyncMode::WaterTank ) {
            // WaterTank 模式展示以秒为语义的缓冲目标。
            addSettingItem(*sec,
                           rowIndex,
                           TR_CACHE("ui.settings.software.sync_buffer").data(),
                           maxLabelW,
                           [&](Clay_BoundingBox r, bool) {
                               // 半秒上限限制同步缓冲不会显著拖慢交互反馈。
                               ImGui::SetNextItemWidth(r.width);
                               changed |= ::MMM::UI::FeedbackSliderFloat(
                                   "##WaterTankBuffer",
                                   &settings.syncConfig.waterTankBuffer,
                                   0.0f,
                                   0.5f);
                           });
        }

        addSettingItem(*sec,
                       rowIndex,
                       TR_CACHE("ui.settings.software.sync_interval").data(),
                       maxLabelW,
                       [&](Clay_BoundingBox r, bool) {
                           // 同步间隔使用 double 存储，DragScalar 避免精度降为
                           // float。
                           ImGui::SetNextItemWidth(r.width);
                           changed |= ::MMM::UI::FeedbackDragScalar(
                               "##SyncInterval",
                               ImGuiDataType_Double,
                               &settings.syncConfig.syncInterval,
                               0.1f,
                               nullptr,
                               nullptr,
                               "%.1f s");
                       });
    }

    // 所有展开分组登记完成后统一执行 Clay 布局与 ImGui 回调。
    ImVec2 startPos = ImGui::GetCursorScreenPos();
    // 根布局使用当前剩余宽度，高度由标题和设置行自动计算。
    const float contentWidth = ImGui::GetContentRegionAvail().x;
    ImVec2 sz = m_contentVBox.renderInCurrent(startPos, { contentWidth, 0 });
    if ( aestheticsHeaderBounds && m_sourceManager ) {
        // 高亮整个分组而非逐个滑块；折叠时只突出标题，提示用户展开。
        // 展开后用完整高度定位滚动，使六项能在同一帧共同呈现。
        // 高度取最后一行下沿加 section 底部内边距，标题和所有标签都在框内。
        // 宽度取根布局实际宽度，包含左侧标签列和右侧滑块，而非仅值列。
        // 分组上下边界从同一帧的布局结果取值，不混用旧滚动位置。
        // 视口空间有限时可能只显示交集，但目标仍是完整六行构成的分组。
        const float bottom =
            aestheticsLastRowBounds
                ? aestheticsLastRowBounds->y + aestheticsLastRowBounds->height +
                      8.0f
                : aestheticsHeaderBounds->y + aestheticsHeaderBounds->height;
        const Clay_BoundingBox groupBounds{ startPos.x,
                                            aestheticsHeaderBounds->y,
                                            contentWidth,
                                            bottom -
                                                aestheticsHeaderBounds->y };
        // 首帧设定 Child 滚动目标，下一帧 Clay 才能得到滚动后的屏幕坐标。
        // 折叠状态不占用滚动令牌，重新展开时仍能定位完整六行。
        if ( aestheticsLastRowBounds )
            scrollGuideRowIntoView(AESTHETICS_TARGET, groupBounds);
        const ImVec2 childPos  = ImGui::GetWindowPos();
        const ImVec2 childSize = ImGui::GetWindowSize();
        const ImVec2 minimum{ std::max(groupBounds.x, childPos.x),
                              std::max(groupBounds.y, childPos.y) };
        const ImVec2 maximum{ std::min(groupBounds.x + groupBounds.width,
                                       childPos.x + childSize.x),
                              std::min(groupBounds.y + groupBounds.height,
                                       childPos.y + childSize.y) };
        // 裁剪到当前 Child，避免宽提示或邻接时间线被误认为设置亮区。
        // 仅可见交集有正面积时上报，离屏分组由下一帧滚动结果接管。
        // Spotlight 会单独为提示框留亮区，此处只负责设置内容本身。
        if ( maximum.x > minimum.x && maximum.y > minimum.y )
            m_sourceManager->walkthroughSpotlight().reportTarget(
                AESTHETICS_TARGET, minimum, maximum);
    }
    // 推进游标，使父窗口正确计算内容高度与滚动范围。
    ImGui::SetCursorScreenPos({ startPos.x, startPos.y + sz.y });

    // 皮肤导入/导出模态在根布局后渲染，成功导入可标记配置变化。
    changed |= renderSkinPackageFileDialogs(
        Config::AppConfig::instance().getWindowContentScale());

    // Clay 控件回调在布局时执行，必须在回调结束后识别实际策略变化。
    // 主动关闭与调整间隔均记录选择，下一次启动不会再覆盖用户策略。
    if ( settings.autoBackup != previousAutoBackup ) {
        settings.m_autoBackupUserConfigured = true;
        changed                             = true;
    }

    if ( changed ) {
        // 一帧内全部普通设置变化合并为一次逻辑命令和一次磁盘保存。
        // 即时副作用已经执行，完整配置命令保证其他消费者最终一致。
        Interaction::dispatchCommand(
            Event::LogicCommandEvent(Logic::CmdUpdateEditorConfig{
                Config::AppConfig::instance().getEditorConfig() }));
    }
    // AppConfig 负责路径和失败日志；两类变更共享本帧的一次保存。
    // 连接信息不属于客户端配置，仅持久化开关布尔值。
    // 仅切换 MCP 时不会发布完整编辑器配置事件，谱面会话无需参与。
    if ( changed || mcpChanged ) Config::AppConfig::instance().save();
}

}  // namespace MMM::UI
