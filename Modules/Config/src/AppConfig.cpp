#include "config/AppConfig.h"
#include "ConfigSnapshotWriter.h"
#include "config/AppPaths.h"
#include "config/AudioPresets.h"
#include "config/CreatorAvatarPlacement.h"
#include "config/CreatorIdentity.h"
#include "config/EditorConfig.h"
#include "config/LayoutPresets.h"
#include "config/McpPreferences.h"
#include "config/MobileWorkspaceSettings.h"
#include "config/Utf8Path.h"
#include "log/colorful-log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <iomanip>

namespace MMM::Config
{
namespace
{
/// @brief 客户端的本机服务开关，不随项目或逻辑线程的编辑器快照复制。
/// @warning 主线程在低频配置加载或设置操作中写，主循环和保存线程可读。
/// 单个布尔值不发布其他状态，宽松读写即可。
std::atomic<bool> g_mcpEnabled{ false };
}  // namespace

/// @brief 读取独立的桌面服务启用意愿。
/// @warning 每帧读取，禁止等待配置保存锁。
bool mcpEnabled() noexcept
{
    return g_mcpEnabled.load(std::memory_order_relaxed);
}

/// @brief 更新服务启用意愿，网络生命周期由主循环负责。
void setMcpEnabled(bool enabled) noexcept
{
    g_mcpEnabled.store(enabled, std::memory_order_relaxed);
}

/// @brief 完整配置和两类客户端预设的长期存储，只在单例构造时创建。
struct AppConfig::State {
    /// @brief 配置仍按值拥有；重置、加载不会更换这一字段的地址。
    EditorConfig m_editorConfig;
    /// @brief 独立于项目快照，防止切换项目覆盖个人听音方案。
    AudioPresets m_audioPresets;
    /// @brief 客户端布局集合，保存时捕获当前实时布局。
    // const 保存入口可更新派生的预设身份，但不会改变实时视觉布局。
    mutable LayoutPresets m_layoutPresets;
    /// @brief 与桌面布局、项目快照分离的移动客户端标量状态。
    MobileWorkspaceSettings m_mobileWorkspace;
    /// @brief 独立保存个人头像位置，不随谱面或预设切换。
    CreatorAvatarPlacement m_creatorAvatarPlacement =
        CreatorAvatarPlacement::Hidden;
    /// @brief 只影响客户端裁剪样式，无需改变服务端保存的头像。
    bool m_creatorAvatarCircular = false;
    /// @brief 仅由 UI 线程更新的账号名。后台借用前必须通过锁复制快照。
    std::string m_accountCreator;
    /// @brief 串行化账号状态变化与后台复制；与文件持久化锁独立。
    mutable std::mutex m_accountCreatorMutex;
};


/// @brief 获取进程级应用配置管理器。
/// @return 生命周期覆盖应用主流程的唯一配置实例。
AppConfig& AppConfig::instance()
{
    // C++ 保证函数内静态对象只初始化一次，所有模块共享同一配置状态。
    static AppConfig instance;
    return instance;
}

/// @brief 创建默认编辑器配置并生成本机协作者稳定标识。
AppConfig::AppConfig()
    : m_state(std::make_unique<State>())
    , m_collaborationParticipantId(makeCollaborationStableId())
{
    // reset 只更新稳定存储中的值，不替换私有状态或构造时生成的协作标识。
    reset();
}


/// @brief 在完整类型可见处释放配置与预设的共同存储。
AppConfig::~AppConfig() = default;

/// @brief 借用单例持久配置，不复制内容或转移所有权。
/// @note 重置与加载只更新字段值，既有对象引用保持有效。
/// @warning 界面热路径：只读取稳定私有指针，不分配、加锁或访问文件系统。
EditorConfig& AppConfig::getEditorConfig()
{
    return m_state->m_editorConfig;
}

/// @brief 借用单例持久配置，不复制内容或转移所有权。
/// @note 重置与加载只更新字段值，既有对象引用保持有效。
/// @warning 界面热路径：只读取稳定私有指针，不分配、加锁或访问文件系统。
const EditorConfig& AppConfig::getEditorConfig() const
{
    return m_state->m_editorConfig;
}

/// @brief 借用单例持久配置，不复制内容或转移所有权。
/// @note 重置与加载只更新字段值，既有对象引用保持有效。
/// @warning 界面热路径：只读取稳定私有指针，不分配、加锁或访问文件系统。
VisualConfig& AppConfig::getVisualConfig()
{
    return m_state->m_editorConfig.visual;
}

/// @brief 借用单例持久配置，不复制内容或转移所有权。
/// @note 重置与加载只更新字段值，既有对象引用保持有效。
/// @warning 界面热路径：只读取稳定私有指针，不分配、加锁或访问文件系统。
const VisualConfig& AppConfig::getVisualConfig() const
{
    return m_state->m_editorConfig.visual;
}

/// @brief 借用单例持久配置，不复制内容或转移所有权。
/// @note 重置与加载只更新字段值，既有对象引用保持有效。
/// @warning 界面热路径：只读取稳定私有指针，不分配、加锁或访问文件系统。
EditorSettings& AppConfig::getEditorSettings()
{
    return m_state->m_editorConfig.settings;
}

/// @brief 借用单例持久配置，不复制内容或转移所有权。
/// @note 重置与加载只更新字段值，既有对象引用保持有效。
/// @warning 界面热路径：只读取稳定私有指针，不分配、加锁或访问文件系统。
const EditorSettings& AppConfig::getEditorSettings() const
{
    return m_state->m_editorConfig.settings;
}

/// @brief 发布服务端确认的完整谱师名，或在退出时清空运行时身份。
/// @details 不跟随用户配置加载、项目恢复或配置保存。
void AppConfig::setAccountCreator(std::string username)
{
    // 只有账号状态变化才触碰身份锁，后台保存配置不参与此同步关系。
    const std::lock_guard lock(m_state->m_accountCreatorMutex);
    m_state->m_accountCreator.swap(username);
    // 旧字符串由入参在锁释放后销毁。
}

/// @brief 为工作线程提供独立的身份值，随后的登录状态切换不会改变它。
/// @warning 低频复制入口。不可用于绘制或逐帧轮询。
std::string AppConfig::getAccountCreator() const
{
    // 身份锁只保护内存字符串，调用者不会持锁执行后续磁盘或网络操作。
    const std::lock_guard lock(m_state->m_accountCreatorMutex);
    return m_state->m_accountCreator;
}

/// @brief UI 线程读取自己发布的运行时账号名。
/// @warning 仅在 UI 线程同步借用，不转交给异步任务。
const std::string& AppConfig::getAccountCreatorForUi() const noexcept
{
    return m_state->m_accountCreator;
}

/// @brief 选择当前账号名或持久化的本地 Creator。
/// @warning UI 热路径：不加锁、复制或分配。
const std::string& AppConfig::getEffectiveDefaultCreatorForUi() const noexcept
{
    const auto& account = getAccountCreatorForUi();
    // 本地设置不被账号覆盖，因此退出无需恢复备份或写配置。
    return account.empty() ? m_state->m_editorConfig.settings.defaultCreator
                           : account;
}

/// @brief 读取包含用户倍率的界面缩放，隐藏完整配置定义。
/// @warning UI 热路径：只进行稳定状态读取与标量乘法，不触发锁或所有权复制。
float AppConfig::getUIScale() const
{
    return m_uiScale * m_state->m_editorConfig.settings.uiScaleMultiplier;
}

/// @brief 读取包含用户倍率的界面缩放，隐藏完整配置定义。
/// @warning UI 热路径：只进行稳定状态读取与标量乘法，不触发锁或所有权复制。
float AppConfig::getWindowContentScale() const
{
    return m_uiScale * m_state->m_editorConfig.settings.uiScaleMultiplier;
}

/// @brief 借用随单例存活的预设集合，不复制库或转移所有权。
/// @return 原预设对象引用，生命周期由配置单例保证。
/// @warning 界面可逐帧访问；只解引用稳定私有状态，不分配或加锁。
AudioPresets& AppConfig::getAudioPresets()
{
    return m_state->m_audioPresets;
}

/// @brief 借用随单例存活的预设集合，不复制库或转移所有权。
/// @return 原预设对象引用，生命周期由配置单例保证。
/// @warning 界面可逐帧访问；只解引用稳定私有状态，不分配或加锁。
const AudioPresets& AppConfig::getAudioPresets() const
{
    return m_state->m_audioPresets;
}

/// @brief 借用随单例存活的预设集合，不复制库或转移所有权。
/// @return 原预设对象引用，生命周期由配置单例保证。
/// @warning 界面可逐帧访问；只解引用稳定私有状态，不分配或加锁。
LayoutPresets& AppConfig::getLayoutPresets()
{
    return m_state->m_layoutPresets;
}

/// @brief 借用随单例存活的预设集合，不复制库或转移所有权。
/// @return 原预设对象引用，生命周期由配置单例保证。
/// @warning 界面可逐帧访问；只解引用稳定私有状态，不分配或加锁。
const LayoutPresets& AppConfig::getLayoutPresets() const
{
    return m_state->m_layoutPresets;
}

/// @brief 借用 UI 线程管理的移动布局，加载前采用默认两标签状态。
/// @warning 只读稳定私有字段，不在每帧执行锁或文件访问。
const MobileWorkspaceSettings& AppConfig::getMobileWorkspaceSettings() const
{
    return m_state->m_mobileWorkspace;
}

/// @brief 从移动交互提交边沿发布完整不可变配置快照。
/// @details 标量比较在生成 JSON 前完成；未变化的点击不触发后台保存。
/// @warning 低频 UI 操作调用，磁盘写入由已有单槽后台队列收尾。
void AppConfig::saveMobileWorkspaceSettings(
    const MobileWorkspaceSettings& value, const std::filesystem::path& path)
{
    {
        // 该锁仅保护配置快照，不持有到后台写盘或跨线程等待阶段。
        std::lock_guard<std::mutex> lock(m_mutex);
        if ( m_state->m_mobileWorkspace == value ) return;
        m_state->m_mobileWorkspace = value;
    }
    // 后台只读取冻结的 JSON，不能解引用 UI 正在拖动的可变布局。
    queueConfigSnapshot(path.empty() ? getDefaultConfigPath() : path,
                        snapshotForSave());
}

/// @brief 返回可供两侧工作区控件共享的头像位置。
/// @warning 只在配置加载与界面交互所属的 UI 线程读取，不等待后台保存。
CreatorAvatarPlacement AppConfig::creatorAvatarPlacement() const
{
    return m_state->m_creatorAvatarPlacement;
}

/// @brief 在 UI 选择边沿更新位置并排队保存不可变配置。
/// @warning 无磁盘等待；只在确实切换位置时生成一次保存快照。
void AppConfig::setCreatorAvatarPlacement(CreatorAvatarPlacement placement)
{
    {
        // 位置与完整配置快照在同一锁下更新，后台不借用 UI 成员。
        std::lock_guard<std::mutex> lock(m_mutex);
        if ( m_state->m_creatorAvatarPlacement == placement ) return;
        m_state->m_creatorAvatarPlacement = placement;
    }
    queueConfigSnapshot(getDefaultConfigPath(), snapshotForSave());
}

/// @brief 读取账号页与独立头像窗共用的形状偏好。
/// @warning 仅 UI 热路径读取，不与后台保存共用可变引用。
bool AppConfig::creatorAvatarCircular() const
{
    return m_state->m_creatorAvatarCircular;
}

/// @brief 更新显示形状，不改动当前账号或图片数据。
/// @warning 用户点击边沿使用，与位置偏好共享后台快照队列。
void AppConfig::setCreatorAvatarCircular(bool circular)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if ( m_state->m_creatorAvatarCircular == circular ) return;
        m_state->m_creatorAvatarCircular = circular;
    }
    queueConfigSnapshot(getDefaultConfigPath(), snapshotForSave());
}

/// @brief 将编辑器设置恢复到类型定义的默认值。
/// @warning 低频配置路径：获取互斥锁，只能在初始化或显式重置时调用。
void AppConfig::reset()
{
    // 整体替换保证新增字段自动采用 EditorConfig 的成员默认值。
    std::lock_guard<std::mutex> lock(m_mutex);
    m_state->m_editorConfig           = EditorConfig();
    m_state->m_audioPresets           = AudioPresets();
    m_state->m_layoutPresets          = LayoutPresets();
    m_state->m_mobileWorkspace        = {};
    m_state->m_creatorAvatarPlacement = CreatorAvatarPlacement::Hidden;
    m_state->m_creatorAvatarCircular  = false;
    setMcpEnabled(false);
}

/// @brief 从指定或默认 JSON 文件加载编辑器配置与协作者稳定标识。
/// @param path 显式配置路径；为空时使用 AppPaths 的用户配置文件。
/// @return 文件存在、可读且能解析为配置对象时返回 true。
/// @warning 低频文件系统路径：执行存在性检查、JSON 解析并可能迁移旧配置。
bool AppConfig::load(const std::filesystem::path& path)
{
    // 只有默认路径允许查找旧版文件并在成功后自动迁移。
    bool useDefaultPath = path.empty();
    // 显式路径通常用于测试或导入，必须严格按调用方目标读取。
    std::filesystem::path finalPath =
        useDefaultPath ? getDefaultConfigPath() : path;

    // error_code 版本把权限和路径错误留在可恢复启动流程中。
    std::error_code configExistsError;
    if ( !std::filesystem::exists(finalPath, configExistsError) &&
         useDefaultPath ) {
        // 新路径查询错误也进入旧路径探测，最终存在性检查会给出统一结果。
        // 仅在新默认文件缺失时读取旧工作目录布局，避免覆盖已迁移配置。
        std::filesystem::path legacyPath = AppPaths::legacyUserConfigFilePath();
        // 旧路径查询使用独立错误码，不与新路径失败状态混用。
        std::error_code legacyExistsError;
        if ( std::filesystem::exists(legacyPath, legacyExistsError) ) {
            // 先从旧文件恢复内存，函数末尾再保存到当前默认位置。
            finalPath = legacyPath;
            XINFO("Using legacy config for migration: {}",
                  pathToUtf8(finalPath));
        }
        // 旧路径错误或缺失时保留新默认路径，由下方缺失分支使用默认值。
    }

    // 默认和显式路径统一在这里验证，缺失时保留当前内存默认值。
    std::error_code finalExistsError;
    if ( !std::filesystem::exists(finalPath, finalExistsError) ) {
        // 不调用 reset，允许调用方在加载失败时继续使用当前内存配置。
        XINFO("Config file not found: {}. Using default values.",
              pathToUtf8(finalPath));
        return false;
    }

    nlohmann::json j;
    {
        // 读取句柄仅在解析时持有。迁移会原子替换同一文件，Windows 上尚未
        // 关闭的读取句柄会阻止重命名，因此进入状态恢复前必须释放它。
        std::ifstream file(finalPath);
        if ( !file.is_open() ) {
            // 存在但不可读与缺失分开记录，便于定位权限和文件占用问题。
            XERROR("Failed to open config file for reading: {}",
                   pathToUtf8(finalPath));
            return false;
        }

        // 禁用异常解析；语法错误、非对象根或底层 I/O 错误都按加载失败处理。
        j = nlohmann::json::parse(file, nullptr, false);
        if ( j.is_discarded() || !j.is_object() || file.bad() ) {
            // 根数组和标量不符合 EditorConfig 契约，不能交给 from_json
            // 部分恢复。
            XERROR("Failed to parse config file: {}", pathToUtf8(finalPath));
            return false;
        }
    }

    // 协作者标识独立于 EditorConfig 序列化，先以可选字符串读取并规范化。
    std::string serializedCollaborationParticipantId;
    if ( const auto identity = j.find("collaborationParticipantId");
         identity != j.end() && identity->is_string() ) {
        // 非字符串类型视同旧版缺失字段，不尝试隐式 JSON 数值转换。
        serializedCollaborationParticipantId = identity->get<std::string>();
    }
    // 规范化统一大小写并拒绝旧文件中的损坏长度或非十六进制字符。
    const auto collaborationParticipantId =
        normalizeCollaborationStableId(serializedCollaborationParticipantId);
    // 记录是否需要补写新字段，避免加载后再次从 JSON 推断迁移条件。
    const bool generatedCollaborationParticipantId =
        collaborationParticipantId.empty();
    bool layoutMigrated = false;
    {
        // JSON 转换和身份切换作为单个配置状态提交，读取方不会看到半更新值。
        std::lock_guard<std::mutex> lock(m_mutex);
        // EditorConfig 的 from_json 自行处理缺失字段与范围约束。
        m_state->m_editorConfig = j.get<EditorConfig>();
        // 旧配置缺字段或字段类型错误都采用安全的默认关闭状态。
        const auto mcp = j.find("mcpEnabled");
        setMcpEnabled(mcp != j.end() && mcp->is_boolean() && mcp->get<bool>());
        // 移动布局属于根级客户端状态，切换谱面和桌面预设不得覆盖它。
        m_state->m_mobileWorkspace = {};
        if ( const auto mobile = j.find("mobileWorkspace"); mobile != j.end() )
            from_json(*mobile, m_state->m_mobileWorkspace);
        // 缺失或越界的旧配置采用隐藏。先比较范围再取整数，避免截断无效值。
        m_state->m_creatorAvatarPlacement = CreatorAvatarPlacement::Hidden;
        if ( const auto placement = j.find("creatorAvatarPlacement");
             placement != j.end() && placement->is_number_integer() &&
             *placement >= static_cast<int>(CreatorAvatarPlacement::Hidden) &&
             *placement <=
                 static_cast<int>(CreatorAvatarPlacement::ToolbarBottom) )
            m_state->m_creatorAvatarPlacement =
                static_cast<CreatorAvatarPlacement>(placement->get<int>());
        // 旧版本没有形状选择，只有显式布尔真值才启用圆形。
        const auto circular              = j.find("creatorAvatarCircular");
        m_state->m_creatorAvatarCircular = circular != j.end() &&
                                           circular->is_boolean() &&
                                           circular->get<bool>();
        // 升级时把现有全部键数布局收为默认项，不覆盖用户已有编辑结果。
        m_state->m_layoutPresets = LayoutPresets();

        if ( const auto presets = j.find("layoutPresets");
             presets != j.end() ) {
            // 损坏的预设集合保留刚捕获的旧布局，避免启动时重置现场。
            from_json(*presets, m_state->m_layoutPresets);
            // 已存在的用户方案以自身完整内容恢复；默认现场仍须检测旧版改动。
            if ( m_state->m_layoutPresets.m_selected != "默认" )
                applyLayoutPreset(m_state->m_layoutPresets.current(),
                                  m_state->m_editorConfig.visual);
        }
        // 旧版本仅有 visual：实际布局不同才创建用户项，未修改仍使用默认。
        m_state->m_layoutPresets.captureCurrent(m_state->m_editorConfig.visual);
        layoutMigrated =
            !j.contains("layoutPresets") ||
            j["layoutPresets"] != nlohmann::json(m_state->m_layoutPresets);
        // 旧配置迁移时保留用户已有音量，新配置以所选预设为准。
        m_state->m_audioPresets = AudioPresets();
        if ( const auto presets = j.find("audioPresets"); presets != j.end() ) {
            m_state->m_audioPresets = presets->get<AudioPresets>();
            applyAudioPreset(m_state->m_audioPresets.current(),
                             m_state->m_editorConfig.settings);
        } else {
            captureAudioPreset(m_state->m_audioPresets.current(),
                               m_state->m_editorConfig.settings);
            // 迁移后的实际分类音量也受新范围约束，避免显示与听感不一致。
            applyAudioPreset(m_state->m_audioPresets.current(),
                             m_state->m_editorConfig.settings);
        }
        if ( !generatedCollaborationParticipantId ) {
            // 有效持久化身份优先，确保跨启动与协作重连保持一致。
            m_collaborationParticipantId = collaborationParticipantId;
        } else if ( m_collaborationParticipantId.empty() ) {
            // 构造期通常已有身份；该分支防御未来清空状态后加载旧配置。
            m_collaborationParticipantId = makeCollaborationStableId();
        }
    }

    XINFO("Config loaded successfully from: {}", pathToUtf8(finalPath));
    // 旧路径或缺失身份需要迁移到当前默认文件；显式测试路径不自动改写。
    if ( useDefaultPath && (finalPath != getDefaultConfigPath() ||
                            generatedCollaborationParticipantId) ) {
        // save 失败已自行记录日志，已成功加载的内存配置仍可供本次会话使用。
        save();
    } else if ( layoutMigrated ) {
        // 首次迁移立即持久化到原配置路径，下一次启动不重复建立用户项。
        save(finalPath);
    }
    return true;
}

/// @brief 将当前配置快照写入指定或默认 JSON 文件。
/// @param path 显式输出路径；为空时使用 AppPaths 的用户配置文件。
/// @return 目录准备、临时文件写入和最终替换均成功时返回 true。
/// @warning 低频文件系统路径：执行目录创建和文件替换，不得从热路径调用。
bool AppConfig::save(const std::filesystem::path& path) const
{
    return saveConfigSnapshot(path.empty() ? getDefaultConfigPath() : path,
                              snapshotForSave());
}

/// @brief 从 UI 明确修改边沿收存当前方案，并异步保存最新完整配置。
/// @warning 仅在布局实际修改时调用；磁盘写入交给后台，空闲帧不调用。
/// @note 创建用户项和选中在本线程立即完成，写盘期间可继续拖动。
void AppConfig::saveLayoutChanges(const std::filesystem::path& path)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if ( !m_state->m_layoutPresets.captureCurrent(
                 m_state->m_editorConfig.visual) )
            return;
    }
    // 队列覆盖尚未写出的旧快照，绝不让旧请求覆盖新布局。
    queueConfigSnapshot(path.empty() ? getDefaultConfigPath() : path,
                        snapshotForSave());
}

/// @brief 生成配置的不可变保存快照，工作线程不读取实时配置引用。
/// @return 含客户端预设集合的完整持久化对象。
/// @warning 仅由低频保存或明确布局修改调用，不在空闲帧构造 JSON。
nlohmann::json AppConfig::snapshotForSave() const
{
    // 先在锁内生成完整 JSON 值快照，磁盘写入期间不阻塞配置读取。
    nlohmann::json j;
    {
        // 编辑器配置与稳定身份同时复制，磁盘文件不会混合两个时刻的值。
        std::lock_guard<std::mutex> lock(m_mutex);
        j = m_state->m_editorConfig;
        // 保存快照收取当前调整，只更新所选项，其他预设保持原样。
        // 音频使用副本收取混音；布局同步更新派生选择，保护代码默认基准。
        // 活动设置是音量的最新来源，保存前不能只序列化库内旧值。
        // 效果器字段不在 EditorSettings 中，因此捕获函数必须保留它们。
        // 布局集合留在客户端根节点，不写入谱面项目或导出数据。
        // 保存也是旧调用入口的兜底，默认被改动时先建立当前自定义项。
        m_state->m_layoutPresets.captureCurrent(m_state->m_editorConfig.visual);
        j["layoutPresets"] = m_state->m_layoutPresets;
        auto presets       = m_state->m_audioPresets;
        captureAudioPreset(presets.current(), m_state->m_editorConfig.settings);
        j["audioPresets"]    = presets;
        j["mobileWorkspace"] = m_state->m_mobileWorkspace;
        // 只保存本机位置；头像纹理和账号资料不进入配置。
        j["creatorAvatarPlacement"] =
            static_cast<int>(m_state->m_creatorAvatarPlacement);
        j["creatorAvatarCircular"]      = m_state->m_creatorAvatarCircular;
        j["collaborationParticipantId"] = m_collaborationParticipantId;
        // 只保存开关。实际绑定端口由运行时发布。
        j["mcpEnabled"] = mcpEnabled();
    }

    return j;
}

/// @brief 将 UTF-8 项目路径置于最近列表首位、去重并按上限裁剪。
/// @param path 用户刚成功打开的项目目录 UTF-8 文本。
/// @warning 低频项目操作路径：修改配置后会立即执行一次磁盘保存。
void AppConfig::addRecentProject(
    const std::string& path)  // path 必须为 UTF-8 编码
{
    {
        // 列表修改保持在单个临界区，读取方不会看到去重与插入之间的状态。
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& list = m_state->m_editorConfig.recentProjects;
        // 上限在同一锁内读取，列表裁剪与对应设置属于一致配置快照。
        int limit = m_state->m_editorConfig.settings.recentProjectsLimit;

        // 先移除全部相同路径，使重新打开的项目只在首位保留一次。
        list.erase(std::remove(list.begin(), list.end(), path), list.end());

        // 最新项目插入首位，现有项目相对顺序保持不变。
        list.insert(list.begin(), path);

        // 超出用户配置上限时只裁剪尾部最旧记录。
        if ( list.size() > static_cast<size_t>(limit) ) {
            // 配置解析已约束 limit 非负，此处转换为 size_t 后安全比较。
            list.resize(static_cast<size_t>(limit));
        }
    }

    // 释放锁后再保存；save 会自行获取互斥量生成快照，避免递归死锁。
    // 保存失败由内部日志记录，最近项目仍已在当前内存配置中生效。
    save();
}

/// @brief 获取当前平台和配置覆盖对应的默认用户配置路径。
/// @return AppPaths 解析的 user_config.json 路径。
std::filesystem::path AppConfig::getDefaultConfigPath() const
{
    // 路径策略集中在 AppPaths，配置管理器不复制环境覆盖与平台分支。
    return AppPaths::userConfigFilePath();
}

}  // namespace MMM::Config
