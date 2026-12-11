#pragma once

#include "common/AutoSaveTypes.h"
#include "common/EditTool.h"
#include "common/LogicCommandFwd.h"
#include "event/project/ProjectOpenOrigin.h"
#include "logic/ProjectTypes.h"
#include "logic/SessionTypes.h"
#include <atomic>
#include <filesystem>
#include <glm/vec2.hpp>
#include <glm/vec4.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace MMM
{
class Project;
class BeatMap;
}  // namespace MMM

namespace MMM::Config
{
struct EditorConfig;
struct AutoBackupConfig;
struct VisualConfig;
}  // namespace MMM::Config

namespace MMM::Common
{
struct AsciiFontAtlasMetrics;
struct UnicodeFontMetrics;
struct EditorGestureState;
}  // namespace MMM::Common

namespace MMM::Common::Render
{
class RenderSnapshotBuffer;
}

namespace MMM::Common
{
struct EditorTrackLayout;
struct EditorPlaybackState;
}  // namespace MMM::Common

namespace MMM::Logic
{

struct ActiveAnnotationTableRead;
struct ActiveBeatmapSettingsState;
struct TimingTableSnapshot;

class BeatmapSession;
struct ClipboardItem;
struct SampleClipboardItem;
struct TimelineClipboardItem;
using BeatmapSyncBuffer = Common::Render::RenderSnapshotBuffer;
class ProjectController;
struct StagedGalleryProject;
struct SessionContext;

/**
 * @brief 编辑器逻辑引擎 (全局单例)
 *
 * 负责管理后台逻辑线程的生命周期，以及分发指令给当前活动的 BeatmapSession。
 * 支持多画布并行编辑，每个画布对应一个独立的 SessionEntry。
 */
class EditorEngine
{
public:
    static EditorEngine& instance();

    EditorEngine();
    ~EditorEngine();

    // 禁用拷贝与移动
    EditorEngine(EditorEngine&&)                 = delete;
    EditorEngine(const EditorEngine&)            = delete;
    EditorEngine& operator=(EditorEngine&&)      = delete;
    EditorEngine& operator=(const EditorEngine&) = delete;

    /**
     * @brief 启动逻辑线程
     */
    void start();

    /**
     * @brief 停止逻辑线程
     */
    void stop();

    /// @brief 获取当前项目。
    /// @return 未打开项目时返回 nullptr。
    Project* getCurrentProject();

    /// @brief 获取当前项目的只读指针。
    /// @return 未打开项目时返回 nullptr。
    const Project* getCurrentProject() const;

    /// @brief 当前是否打开了临时只读项目。
    /// @return 当前项目为临时项目时返回 true。
    bool isTemporaryProjectOpen() const;

    /// @brief 临时工程拒绝已判定为写入的命令，并发布统一的只读提示。
    /// @return 当前项目为临时工程时返回 true，调用者须停止执行写入。
    /// @warning 低频命令入口，调用方须与项目生命周期串行访问。
    bool rejectTemporaryProjectEdit() const;

    /// @brief 获取当前临时项目的运行时路径信息。
    /// @return 当前临时项目源包与缓存目录；非临时项目时返回默认值。
    TemporaryProjectInfo currentTemporaryProjectInfo() const;

    /// @brief 正在浏览的展览帖子编号；非展览项目返回零。
    /// @warning UI 每帧只读已发布的编号，不取得会话锁。
    [[nodiscard]] std::int64_t currentGalleryPostId() const;

    /// @brief 按命令类型路由到项目、编辑器或活动会话。
    /// @param cmd 待转移给对应队列的命令。
    /// @param playbackGeneration 移动控件绑定的活动目标代次，空值走原有路由。
    /// @warning 播放和连续导航使用已发布的目标；通用命令保留原有会话锁。
    void pushCommand(
        LogicCommand&&               cmd,
        std::optional<std::uint64_t> playbackGeneration = std::nullopt);

    /// @brief 捕获普通项目关闭确认所需的谱面名。
    /// @return 所有会话均已保存时为空，否则返回活动谱面名；无活动谱面时返回
    /// Unknown。
    /// @warning 只在窗口收到关闭请求时调用；会短暂等待会话更新并复制名称。
    [[nodiscard]] std::optional<std::string> captureUnsavedExitMapName() const;

    /// @brief 处理新建谱面指令 (向导/项目管理)
    void handleCreateBeatmap(const CmdCreateBeatmap& cmd);

    /**
     * @brief 同步文件系统变更到当前项目 (如另存为后刷新列表)
     * @param mapPath 新保存的谱面文件路径
     */
    void syncProjectWithFile(const std::filesystem::path& mapPath);

    /**
     * @brief 更新项目内谱面的文件路径关联 (例如将 .imd 强制保存为 .mmm
     * 后更新关联)
     * @param oldPath 旧的谱面文件路径
     * @param newPath 新的谱面文件路径
     */
    void updateBeatmapFilePathInProject(const std::filesystem::path& oldPath,
                                        const std::filesystem::path& newPath);

    /// @brief 在文件系统操作前验证外部谱面的音频引用可安全保持。
    /// @param oldPath 计划移动的文件或目录路径。
    /// @param newPath 计划移动到的文件或目录路径。
    /// @return 允许移动时为空；否则返回可直接展示的阻止原因。
    /// @warning 低频文件操作路径：会读取项目中的 osu! 谱面并检查全部
    /// RM/IMD 隐式音频关联。
    std::string validateAudioResourceMove(const std::filesystem::path& oldPath,
                                          const std::filesystem::path& newPath);

    /// @brief 文件或目录移动后同步项目音频路径和已打开会话引用。
    /// @param oldPath 移动前的文件或目录路径。
    /// @param newPath 移动后的文件或目录路径。
    /// @param errorMessage 失败时接收面向用户的错误和回滚状态。
    /// @return 路径发生变化的项目音频资源数量。
    /// @warning 低频文件操作路径：会同步全部打开会话并扫描项目谱面文件。
    std::size_t remapAudioResourcePathsAfterMove(
        const std::filesystem::path& oldPath,
        const std::filesystem::path& newPath,
        std::string*                 errorMessage = nullptr);

    /// @brief 处理导入音频指令
    void handleImportAudio(const CmdImportAudio& cmd);

    /// @brief 重新登记当前项目中按需加载的 Effect 音频资源。
    /// @warning 低频资源重载路径：皮肤热切换清空音效池后调用；只访问项目
    /// 资源表并更新内存描述，不执行音频解码。
    void registerCurrentProjectEffectSoundEffects();

    /// @brief 更新音轨资源信息
    void handleUpdateAudioResource(const CmdUpdateAudioResource& cmd);

    /// @brief 增量重命名项目音频文件、资源 ID 和全部内存引用。
    /// @param cmd 旧资源 ID 与新文件名。
    /// @param errorMessage 可选的失败原因输出；成功时清空。
    /// @warning 低频项目资源路径：执行文件系统改名、谱面引用事务写回和
    /// 已打开会话增量同步，禁止从每帧热路径调用。
    void handleRenameAudioResource(const CmdRenameAudioResource& cmd,
                                   std::string* errorMessage = nullptr);

    /// @brief 重命名项目中的封面图片或图片、视频背景并更新谱面引用。
    /// @param oldPath 当前项目内资源的绝对路径或项目相对路径。
    /// @param newFileName 不含目录的新文件名；省略扩展名时沿用原扩展名。
    /// @return 成功时为空，失败时为可直接展示的原因。
    /// @warning 用户触发的低频路径：会同步改名文件、项目谱面和全部打开会话。
    std::string renameBeatmapVisualResource(
        const std::filesystem::path& oldPath, const std::string& newFileName);

    /// @brief 更新音频资源的完整持久化 DSP 配置并使引用它的时间线失效。
    /// @param cmd 目标资源 ID 与替换配置。
    /// @warning 低频项目资源路径：会保存项目并标记受影响的已打开谱面。
    void handleUpdateAudioResourceConfig(
        const CmdUpdateAudioResourceConfig& cmd);

    /// @brief 移除项目音轨资源
    void handleRemoveAudioResource(const CmdRemoveAudioResource& cmd);

    /// @brief 从项目中移除谱面
    void handleRemoveBeatmap(const CmdRemoveBeatmap& cmd);

    /// @brief 将当前临时项目保存到正式项目目录。
    /// @param cmd 保存临时项目指令。
    void handleSaveTemporaryProject(const CmdSaveTemporaryProject& cmd);

    /// @brief 更新编辑器级剪贴板。
    void setClipboard(std::vector<ClipboardItem> items,
                      const SessionContext* sourceContext, bool isCut);

    /// @brief 更新编辑器级混合谱面物件剪贴板。
    /// @param notes 音符剪贴板条目。
    /// @param samples 自动采样剪贴板条目。
    /// @param sourceContext 来源会话，仅用于身份比较。
    /// @param isCut 是否为剪切内容。
    void setChartObjectClipboard(std::vector<ClipboardItem>       notes,
                                 std::vector<SampleClipboardItem> samples,
                                 const SessionContext*            sourceContext,
                                 bool                             isCut);

    /// @brief 更新编辑器级 Timeline 剪贴板。
    void setTimelineClipboard(std::vector<TimelineClipboardItem> items,
                              const SessionContext* sourceContext, bool isCut);

    /// @brief 获取目标会话可访问的编辑器级剪贴板副本。
    std::vector<ClipboardItem> getClipboard(
        const SessionContext* targetContext) const;

    /// @brief 获取目标会话可访问的编辑器级自动采样剪贴板副本。
    std::vector<SampleClipboardItem> getSampleClipboard(
        const SessionContext* targetContext) const;

    /// @brief 获取目标会话可访问的编辑器级 Timeline 剪贴板副本。
    std::vector<TimelineClipboardItem> getTimelineClipboard(
        const SessionContext* targetContext) const;

    /// @brief 判断当前剪贴板是否为指定会话的剪切内容。
    bool isClipboardCutFrom(const SessionContext* context) const;

    /// @brief 若剪贴板为其他会话剪切内容，则删除源会话原物件。
    void consumeCrossSessionCutClipboard(const SessionContext* pasteContext);

    /// @brief 将当前剪切剪贴板标记为已消费。
    void markCutClipboardConsumed();

    /// @brief 消费需要由 UI 线程发布到系统剪贴板的文本载荷。
    /// @return 编辑器复制或剪切变化后待发布的系统剪贴板文本。
    std::optional<std::string> consumePendingSystemClipboardText();

    /// @brief 将 MMM 系统剪贴板载荷导入编辑器剪贴板。
    /// @param text 待解析的系统剪贴板文本。
    /// @return 文本属于 MMM 剪贴板载荷时返回 true。
    bool importSystemClipboardText(std::string_view text);

    /// @brief 清除由指定会话写入的编辑器级剪贴板内容。
    /// @param context 即将退出协作隔离范围的会话上下文。
    void clearClipboardForContext(const SessionContext* context);

    // ========== 多 Session 管理 API ==========

    /**
     * @brief 创建新的画布 Session
     * @param beatmap 要加载的谱面（可为 nullptr 表示空白占位）
     * @param displayName 显示名称
     * @param isLogoPlaceholder 是否为初始 Logo 画布
     * @param preferredCameraId 工作区恢复时希望复用的稳定画布 ID。
     * @param restoreDockFromWorkspace 是否让 UI 使用项目 ini 中的原停靠状态。
     *
     * @return 新 Session 在会话注册表中的索引
     */
    int32_t createSession(std::shared_ptr<MMM::BeatMap> beatmap       = nullptr,
                          const std::string&            displayName   = "",
                          bool               isLogoPlaceholder        = false,
                          const std::string& preferredCameraId        = "",
                          bool               restoreDockFromWorkspace = false);

    /// @brief 从指定展览画布创建一张独立的本机可编辑对比谱面。
    /// @param sourceCameraId 原展览画布的稳定相机 ID。
    /// @param displayPrefix 当前语言的临时对比标题前缀。
    /// @return 仍在展览中且原谱面已载入时成功。
    bool createGalleryComparisonSession(std::string_view sourceCameraId,
                                        std::string_view displayPrefix);

    /// @brief 按相机身份区分临时对比标签与展览原谱面标签。
    /// @param cameraId 即将关闭的主画布相机 ID。
    /// @return 关闭此标签无需离开展览项目时返回 true。
    [[nodiscard]] bool isGalleryComparisonSession(
        std::string_view cameraId) const;

    /**
     * @brief 关闭指定索引的画布 Session
     * @param index 要关闭的 Session 索引
     * @param updateWorkspace 是否在关闭后刷新项目工作区中的打开谱面列表
     */
    void closeSession(int32_t index, bool updateWorkspace = true);

    /// @brief 将指定 Session 原地重置为 Logo 占位画布。
    /// @param index 要重置的 Session 索引。
    /// @param displayName Logo 占位画布的显示名称。
    /// @param updateWorkspace 是否在重置后刷新项目工作区中的打开谱面列表。
    void resetSessionToLogoPlaceholder(int32_t            index,
                                       const std::string& displayName,
                                       bool updateWorkspace = true);

    /**
     * @brief 设置当前活跃（前台）的 Session 索引
     * @param index 目标 Session 索引
     */
    void setActiveSessionIndex(int32_t index);

    /// @brief 请求切换到指定画布，后到的焦点请求覆盖此前请求。
    /// @warning UI 热路径：只更新独立邮箱，禁止获取会话锁或准备音频。
    void requestActiveCanvas(std::string_view cameraId);

    /// @brief 为当前活动谱面提交一次跨线程自动保存与自动备份事件。
    /// @param trigger 需要由逻辑线程按软件级和项目级配置筛选的事件来源。
    /// @warning UI/原生窗口低频回调路径：只短暂持有 SessionRegistry 锁并
    /// 设置单个原子位，不执行谱面同步或文件 I/O。
    void requestAutoSaveForActiveSession(AutoSaveTrigger trigger);

    /// @brief 请求 UI 线程将指定 Session 对应的画布窗口聚焦到前台。
    /// @param index 目标 Session 索引。
    /// @warning 逻辑/UI 热路径原子：低频写入，UI 同步阶段读取；只传递索引。
    void requestSessionFocus(int32_t index);

    /// @brief 消费一次待聚焦 Session 请求。
    /// @return 目标 Session 索引；无请求时返回 -1。
    /// @warning UI 热路径原子：CanvasTabManager
    /// 每帧读取；只承载一次性焦点请求。
    int32_t consumePendingFocusSessionIndex();

    /**
     * @brief 获取当前活跃 Session 索引
     */
    int32_t getActiveSessionIndex() const;

    /**
     * @brief 获取 Session 总数
     */
    int32_t getSessionCount() const;

    /// @brief 获取结构变更时发布的画布标签元数据。
    /// @return 持有本轮 UI 访问期间稳定的索引和相机 ID。
    /// @warning UI 热路径每帧复制一次 shared_ptr；并发删除标签时必须保持
    /// 快照拥有权，避免持有贯穿逻辑 update 的注册表锁。
    std::shared_ptr<const PublishedSessionUiSnapshot>
    getSessionUiSnapshot() const;

    /**
     * @brief 获取指定索引的 SessionEntry (只读)
     */
    const SessionEntry* getSessionEntry(int32_t index) const;

    /**
     * @brief 获取所有 Session 条目的只读快照
     */
    std::vector<SessionEntry> getSessionEntries() const;

    /**
     * @brief 获取当前激活的谱面会话 (兼容旧接口)
     */
    std::shared_ptr<BeatmapSession> getActiveSession();

    /// @brief 获取当前激活且已经载入谱面的会话。
    /// @return 当前激活项不是 Logo 占位画布时返回会话，否则返回 nullptr。
    /// @warning UI 低频绑定路径：仅用于项目或协作会话切换时绑定观察者。
    std::shared_ptr<BeatmapSession> getActiveNonLogoSession();

    /**
     * @brief 获取当前激活画布的 cameraId
     */
    std::string getActiveCameraId() const;

    /// @brief 为外部谱面路径生成与 Session 条目一致的稳定路径键。
    /// @param beatmapPath 待规范化的谱面路径。
    /// @return 规范化绝对路径键；空路径返回空字符串。
    /// @warning
    /// 低频路径：可能访问文件系统解析规范路径，只能在文件选择、打开或打包流程调用。
    std::string makeBeatmapPathKeyForPath(
        const std::filesystem::path& beatmapPath) const;

    /// @brief 文件工作者从不可变工程投影生成与会话一致的路径键。
    /// @warning 低频文件路径，允许解析磁盘链接，不访问编辑器或会话状态。
    static std::string makeBeatmapPathKeyForPath(
        const Project& project, const std::filesystem::path& beatmapPath);

    /// @brief 更新指定主画布窗口在 UI 中的可见状态。
    /// @param cameraId 目标主画布 cameraId。
    /// @param isVisible 当前 ImGui 窗口是否真实可见。
    /// @warning UI 热路径：Basic2DCanvas 每帧写入；只更新 SessionEntry
    /// 中的可见脏状态，供逻辑线程裁剪隐藏 tab 快照。
    void setSessionCanvasVisible(const std::string& cameraId, bool isVisible);

    /// @brief 视口从会话摘除后释放注册表中的对比缓冲及图集缓存。
    void releaseComparisonCanvasBuffer(const std::string& cameraId);

    /// @brief 获取会话保护递归锁，以同步访问会话内部状态。
    /// @return 逻辑线程 Session update 与 UI 低频直接读取共用的递归锁。
    /// @warning UI 直接访问 SessionContext 或 ECS 的整个期间必须持锁；逻辑线程
    /// 会在每次 Session update 期间持有同一把锁，UI 持锁范围禁止等待和 I/O。
    std::recursive_mutex& getSessionMutex() const;


    /**
     * @brief 获取指定摄像机/画布的同步缓冲区
     * @warning
     * 逻辑热路径/共享指针：返回 shared_ptr
     * 是为了保证画布关闭并擦除注册表时，本次快照发布仍持有缓冲区生命周期。

     */
    std::shared_ptr<BeatmapSyncBuffer> getSyncBuffer(
        const std::string& cameraId);

    /**
     * @brief 设置全局图集 UV 映射 (由 UI 线程在构建图集后调用)
     */
    void setAtlasUVMap(const std::string&                             cameraId,
                       const std::unordered_map<uint32_t, glm::vec4>& uvMap);

    /// @brief 发布带 ASCII 度量的图集，Unicode 度量沿用空值语义。
    /// @note 缺省度量在实现文件构造，不迫使只转发 UV 的调用方包含字体定义。
    void setAtlasUVMap(
        const std::string&                             cameraId,
        const std::unordered_map<uint32_t, glm::vec4>& uvMap,
        const Common::AsciiFontAtlasMetrics&           asciiFontAtlasMetrics);

    /// @brief 一次发布 UV 与配套字体度量，保持同一注册表修订。
    void setAtlasUVMap(
        const std::string&                             cameraId,
        const std::unordered_map<uint32_t, glm::vec4>& uvMap,
        const Common::AsciiFontAtlasMetrics&           asciiFontAtlasMetrics,
        const Common::UnicodeFontMetrics&              unicodeFontMetrics);

    /// @brief 获取当前全局图集 UV 映射共享读取句柄。
    /// @param cameraId 目标画布 cameraId。
    /// @return 保证图集快照在本轮交互计算中有效的 UV 映射句柄。
    std::shared_ptr<const std::unordered_map<uint32_t, glm::vec4>>
    getAtlasUVMap(const std::string& cameraId) const;

    /// @brief 按修订号将指定画布的图集 UV 映射同步到快照缓存。
    /// @param cameraId 目标画布 cameraId。
    /// @param target 目标快照中的 UV 映射表。
    /// @param targetRevision 目标快照当前持有的 UV 修订号。
    /// @param targetAsciiFontAtlasMetrics 目标快照中的多档 ASCII 字体度量。
    /// @param targetUnicodeFontMetrics 目标快照中的按需 Unicode 字体度量。
    /// @warning 逻辑/渲染热路径：每个快照生成时调用；只有图集变化时才复制 UV
    /// 表，普通路径只做锁内查找和 revision 比较。
    void updateSnapshotAtlasUVMap(
        const std::string&                       cameraId,
        std::unordered_map<uint32_t, glm::vec4>& target,
        std::uint64_t&                           targetRevision,
        Common::AsciiFontAtlasMetrics&           targetAsciiFontAtlasMetrics,
        Common::UnicodeFontMetrics& targetUnicodeFontMetrics) const;

    /// @brief 获取当前编辑器配置的线程安全值快照。
    /// @return 调用时完整且自洽的配置副本。
    /// @warning UI 热路径：会短暂持有配置互斥锁并复制配置；单帧内应复用返回值，
    /// 禁止在物件循环中重复调用。
    Config::EditorConfig getEditorConfig() const;

    /// @brief 按修订号刷新调用方持有的编辑器配置快照。
    /// @param target 接收稳定配置的本地对象。
    /// @param targetRevision 本地对象对应的修订号，成功同步后更新。
    /// @return 配置修订变化并完成复制时返回 true。
    /// @warning 逻辑/UI 热路径：未变化时只读取一次 acquire 原子；
    /// 变化时短暂加锁并复制完整配置，不得在物件循环中逐项调用。
    bool refreshEditorConfigSnapshot(Config::EditorConfig& target,
                                     std::uint64_t& targetRevision) const;

    /**
     * @brief 获取当前工具类型
     * @warning 逻辑/UI
     * 热路径原子：只读取工具枚举状态，使用 relaxed。
     */
    EditTool getCurrentTool() const;

    /// @brief 获取最近一次逻辑更新发布的活动会话播放状态。
    /// @return 活动会话正在控制全局播放时为 true。
    /// @warning UI 热路径每帧读取 relaxed 原子；逻辑线程每 update 发布，
    /// 会话切换与关闭路径也写入。必须避免在此等待覆盖整轮 update 的会话锁。
    bool isPlaybackPlaying() const;

    /// @brief 查询最近一次发布的活动会话是否已载入谱面。
    /// @warning UI 菜单每帧读取 relaxed 原子；逻辑更新及会话切换写入，
    /// 只供 UI 可用状态判定，不承诺与后续编辑命令构成事务。
    bool hasActiveBeatmap() const;

    /// @brief 获取活动谱面的玩家轨道数，未载谱时为零。
    /// @warning 工具栏每帧读取 relaxed 原子；逻辑更新和会话切换发布该值，
    /// 避免为显示键数等待整个会话更新。
    int32_t activeBeatmapTrackCount() const;

    /// @brief 读取活动谱面的玩家、草稿和 BGM 同代布局。
    /// @warning 音效弹层开启时每帧读取。独立短锁只复制标量，
    /// 与会话更新锁无关，内部不得借用会话或谱面对象。
    Common::EditorTrackLayout activeTrackLayout() const;

    /// @brief 读取同一活动目标的播放状态、键数与代次。
    /// @warning 移动工具栏每帧读取。短锁只复制标量，不等会话更新或音频准备。
    Common::EditorPlaybackState activePlaybackState() const;

    /// @brief 同时获取代次和轨道数量，使步进交互独立于文件任务完成时间。
    /// @warning 设置页每帧调用；只在独立发布槽内复制标量。
    std::optional<ActiveBeatmapSettingsState>
    activeBeatmapSettingsState() const;

    /// @brief 判断当前活跃 Session 是否存在已选谱面物件。
    /// @return 玩家物件或自动采样至少有一个被选中时返回 true。
    /// @warning UI 菜单每帧读取 relaxed 原子；逻辑 update 发布最终状态，
    /// 菜单可用性允许至多一轮逻辑更新的延迟，编辑命令仍由会话自身校验。
    bool hasActiveChartObjectSelection() const;

    /// @brief 读取最近发布的活动会话手势状态。
    /// @warning UI 热路径：只做一次 relaxed 原子读取，不获取会话锁。
    [[nodiscard]] Common::EditorGestureState activeGestureState() const;

    /**
     * @brief 获取逻辑线程实时刷新率 (UPS - Updates Per Second)

     */
    /// @warning UI 热路径/原子：状态栏可每帧读取；只用于统计展示，使用
    /// relaxed。
    float getLogicUps() const
    {
        return m_logicUps.load(std::memory_order_relaxed);
    }

    /// @brief 全局逻辑更新预算，单位为微秒，对应最高 10000 UPS。
    static constexpr int LOGIC_UPDATE_BUDGET_US = 100;

    /// @brief 获取半秒窗口内每次逻辑迭代的平均业务耗时，单位为微秒。
    /// @warning UI 热路径：逻辑线程低频写入，渲染线程每帧 relaxed 读取。
    /// 此值只供展示，无需与其他逻辑状态同步，也不应为此读取会话锁。
    float getLogicTpuUs() const noexcept
    {
        return m_logicTpuUs.load(std::memory_order_relaxed);
    }

    /// @brief 发布主渲染线程实时帧率。
    /// @param fps ImGui 或渲染循环统计出的当前 FPS。
    /// @warning UI/逻辑热路径原子：UI 线程每帧写入，逻辑线程每 update
    /// 读取；只承载自适应 RenderSnapshot 预算，使用 relaxed。
    void publishRenderFps(float fps);

    /// @brief 获取主渲染线程实时帧率。
    /// @return 最近发布的 FPS；尚未发布时返回 0。
    /// @warning
    /// UI/逻辑热路径原子：状态栏和逻辑线程可每帧读取；只用于统计和快照预算。
    float getRenderFps() const
    {
        return m_renderFps.load(std::memory_order_relaxed);
    }

    /// @brief 根据实时 UPS/FPS 计算 RenderSnapshot 最小生成间隔。
    /// @param config 当前编辑器配置。
    /// @param secondaryCamera 是否为 Preview/Timeline 等辅助视图。
    /// @return 当前建议的最小快照间隔，单位秒。
    /// @warning 逻辑热路径：每 update 或每辅助相机执行；仅读取 relaxed
    /// 原子并做常量级数学运算，禁止访问 ECS 或同步缓冲区。
    double adaptiveRenderSnapshotMinInterval(const Config::EditorConfig& config,
                                             bool secondaryCamera) const;

    /// @brief 获取逻辑线程发布的软件光标 BPM 同步烟雾寿命。
    /// @return 当前 BPM 对应的一拍时长；无有效谱面或 BPM 时返回 -1。
    /// @warning UI 热路径约束如下。
    /// 热路径/原子：主渲染循环每帧读取；只承载逻辑线程发布的显示状态， 使用
    /// relaxed，避免渲染线程访问 Session 锁和谱面数据。
    float getCursorSmokeLifeOverride() const
    {
        return m_cursorSmokeLifeOverride.load(std::memory_order_relaxed);
    }

    /// @brief 设置同主音轨多画布时间同步开关。
    /// @warning 逻辑/UI 热路径原子：只写入同步开关状态，使用 relaxed。
    void setSyncSameMainAudioCanvases(bool enabled);

    /// @brief 获取同主音轨多画布时间同步开关。
    /// @warning 逻辑热路径/原子：逻辑循环同步判断读取；只表示开关状态，使用
    /// relaxed。
    bool isSyncSameMainAudioCanvasesEnabled() const
    {
        return m_syncSameMainAudioCanvases.load(std::memory_order_relaxed);
    }

    /// @brief 发布已打开 Session 缓存的复合音频时间线指纹。
    /// @warning 低频路径：仅在描述符重建或 Session 结构变化后调用。
    void refreshAudioTimelineFingerprints();

    /**
     * @brief 设置编辑器配置 (同时分发指令给 Session)
     */
    void setEditorConfig(const Config::EditorConfig& config);

    /// @brief 将画布当前相机参数发布给逻辑侧投影与厚度补偿。
    /// @param visual UI 已更新的观察配置；其它视觉字段不参与发布。
    /// @note 由 UI 线程在实际变化时调用，不更新 AppConfig 或广播会话命令。
    /// @warning 相机交互路径：只短持配置值锁，不等待会话更新或访问文件系统。
    void updateCanvasCameraConfig(const Config::VisualConfig& visual);
    /// @brief 发布手势最终时间线缩放，仅更新配置值与修订，不等待会话。
    /// @param zoom UI 已写入 AppConfig 的有限倍率，限制为 0.1 到 10。
    /// @warning 释放边沿低频调用；只短持配置值锁，不取得会话注册表锁。
    void updateTimelineZoom(float zoom);
    /// @brief 只发布预览范围标量，不广播完整配置或等待会话更新锁。
    /// @warning 触控导航释放时调用；短配置锁不跨会话更新或文件访问。
    void updatePreviewAreaRatio(float ratio);

    /// @brief 更新当前项目对软件级谱面自动备份配置的可选覆盖。
    /// @param config 项目级配置；空值表示继承软件配置。
    /// @warning
    /// UI/逻辑低频配置路径：只复制轻量配置并发布配置修订，不访问文件系统。
    void setProjectAutoBackupOverride(
        std::optional<Config::AutoBackupConfig> config);

    /**
     * @brief 持久化当前项目配置到 .mmm 隐藏目录中的职责分片。
     */
    void saveProject();

    /// @brief 立即完成全部已打开会话中等待空闲期的元数据自动保存。
    /// @return 所有待保存会话都成功落盘时返回 true。
    /// @warning 低频阻塞路径：仅允许逻辑线程在打包或关闭项目前调用；会持有
    /// Session 注册表锁并可能同步写入多个谱面。
    bool flushPendingMetadataAutoSaves();

    /// @brief 在打包前保存所有已打开会话的完整未落盘谱面修改。
    /// @return 所有脏会话均成功保存时返回 true。
    /// @warning
    /// 低频阻塞路径：仅允许逻辑线程在打包前调用；会持有 Session
    /// 注册表锁并同步写入多个谱面。
    bool saveDirtyBeatmapsForPackaging();

    /// @brief 使用指定持久化策略注册一个画布会话。
    /// @param galleryComparison 仅展览的独立可编辑副本为 true。
    int32_t createSessionImpl(std::shared_ptr<MMM::BeatMap> beatmap,
                              const std::string&            displayName,
                              bool                          isLogoPlaceholder,
                              const std::string&            preferredCameraId,
                              bool restoreDockFromWorkspace,
                              bool galleryComparison);

private:
    /// @brief 从已稳定的活动上下文发布三个手势位，空指针清空状态。
    /// @pre 调用者持有会话注册表锁。
    /// @warning 逻辑热路径：每次活动会话更新后调用，只在变化时发布 relaxed
    /// 原子。
    void publishGestureStateUnsafe(const SessionContext* context);

    /// @brief 发布同一活动谱面的播放与轨道状态。
    /// @param target 当前活动会话；空句柄表示没有会话可接收命令。
    /// @param loading 会话已选中但仍在载入或切换，暂时撤回播放展示值。
    /// @pre 调用者持有会话注册表锁。
    /// @warning 每轮逻辑调用，值或目标变化时才取得独立短锁。
    void publishActiveEditorStateUnsafe(
        const std::shared_ptr<BeatmapSession>& target, bool loading = false);

    /// @brief 把播放控制命令投给发布时的活动会话。
    /// @param cmd 播放、定位、倍速或音高指令。
    /// @param generation 弹层绑定的目标代次；普通播放入口使用提交时的目标。
    /// @warning 连续拖动只在短锁内核对目标并保活一次会话，锁外才入队。
    void pushPlaybackCommand(LogicCommand&&               cmd,
                             std::optional<std::uint64_t> generation);

    /// @brief 消费画布切换请求并在资源准备完毕后提交。
    /// @warning 每轮逻辑调用，只有待办或已完成结果才进入低频提交路径。
    void processActiveCanvasRequest();

    /// @brief 切换会话并提交可用的时间线准备结果。
    /// @warning 低频逻辑事务；异步入口只能提交已准备资源或复用现有图。
    void applyActiveSessionIndex(int32_t index, bool allowSynchronousPrepare);

    /// @brief 将编辑器级画笔配色恢复到指定会话。
    /// @param session 接收当前画笔配色的会话。
    /// @warning 调用者必须持有 SessionRegistry 互斥锁；仅用于会话创建、复用、
    /// 重置或切换等低频路径。
    void restoreBrushNoteColorsUnsafe(BeatmapSession& session) const;

    /// @brief 将编辑器级项目音频选择恢复到指定会话。
    /// @param session 接收当前资源选择的会话。
    /// @warning 调用者必须持有 SessionRegistry 互斥锁；仅用于会话创建、复用、
    /// 重置或切换等低频路径。
    void restoreBrushAudioResourceUnsafe(BeatmapSession& session) const;

    /// @brief 捕获当前打开谱面、播放进度和主音轨运行时配置到项目设置。
    /// @param queryFilesystem 是否将路径相对化时解析符号链接；后台刷新传
    /// false。
    void captureProjectWorkspaceState(bool queryFilesystem = true);

    /// @brief 根据当前项目的工作区状态恢复上次打开的谱面和播放进度。
    /// @param explicitBeatmapPath 本次打开项目时用户显式指定的谱面路径。
    void restoreProjectWorkspace(
        const std::filesystem::path& explicitBeatmapPath);

    /**
     * @brief 逻辑线程的主循环
     * @warning
     * 逻辑热路径：独立逻辑线程按 UPS 频率执行；禁止每 update
     * 文件系统操作、完整
     * entt 遍历、完整排序、try/catch 和可避免的
     * shared_ptr 拷贝。
     */
    void loop();

    /// @brief 打开项目目录并加载其中的所有资源。
    /// @param projectPath 要打开的项目目录或谱面文件路径。
    void openProject(
        const std::filesystem::path&                 projectPath,
        const std::optional<ProjectCreationOptions>& creationOptions =
            std::nullopt,
        Event::ProjectOpenOrigin origin = Event::ProjectOpenOrigin::Unknown);

    /// @brief 打开谱面包为临时只读项目。
    /// @param packagePath 需要临时阅览的谱面包路径。
    void openTemporaryProjectPackage(
        const std::filesystem::path& packagePath,
        Event::ProjectOpenOrigin origin = Event::ProjectOpenOrigin::Unknown);

    /// @brief 切换到已准备的展览项目，沿用旧项目的保存确认结果。
    /// @param staged 由项目请求持有的暂存目录。
    /// @warning 仅逻辑线程低频调用，校验和加载包含文件访问。
    void openGalleryProject(std::unique_ptr<StagedGalleryProject> staged);

    /// @brief 应用项目控制器打开项目后的逻辑副作用。
    /// @param openResult 项目控制器返回的打开结果。
    /// @return 指定的谱面成功创建会话时返回 true。
    bool finishOpenProject(const OpenProjectResult& openResult);

    /// @brief 在逻辑线程提交就绪的目录差异，不等待文件任务。
    /// @return 同一工程已编辑，需要发起新一轮扫描时为真。
    bool applyProjectDirectoryScan();

    /// @brief 清理当前已打开的项目并卸载项目音频状态。
    /// @return 没有当前项目或项目成功关闭时返回 true。
    bool closeProject();

    /// @brief 将使用同一主音轨的非活跃会话同步到当前活跃会话时间。
    /// @warning 逻辑热路径/原子：每次 Session update
    /// 后可能执行；读取同步开关后会短暂持有 SessionRegistry 递归锁并遍历当前
    /// 会话列表。
    void syncSameMainAudioCanvases();

    /// @brief 从指定源 Session 同步同主音轨的其他画布时间。
    /// @param sourceIndex 源 Session 在注册表中的索引。
    /// @warning 逻辑热路径：每次 Session update 后可能执行；同步开关读取使用
    /// relaxed，并短暂持有 SessionRegistry 递归锁，只同步
    /// mainAudioSyncFingerprint 相同的 Session。
    void syncSameMainAudioCanvasesFromIndex(int32_t sourceIndex);

    /// @brief 发布已打开 Session 的完整时间线和 Main 同步指纹。
    /// @warning 低频路径：只读取各会话已构建的 descriptor。
    void refreshAudioTimelineFingerprintsUnsafe();

    /// @brief 标记全部或引用指定资源的已打开谱面描述符需要低频重建。
    /// @param resourceId 为空时标记全部；否则只标记已引用该资源的谱面。
    /// @warning 调用者必须持有 SessionRegistry 互斥锁。
    void markAudioTimelineDescriptorsDirtyUnsafe(
        std::string_view resourceId = {});

    /// @brief 刷新同主音轨候选并清理与活动源不兼容的 follower。
    /// @warning 低频路径：只在 Session 增删或主音轨路径变化后调用。
    void refreshMainAudioSyncPeerStateUnsafe();

    /// @brief 判断打开新项目前是否需要先关闭当前谱面画布。
    bool needsCanvasCloseBeforeProjectOpen() const;

    /// @brief 仅允许批注表窄接口访问已发布的注册表快照。
    friend std::optional<ActiveAnnotationTableRead> readActiveAnnotationTable();

    /// @brief 时间点表格只通过不可变注册表快照查找本轮活动会话。
    friend std::optional<std::shared_ptr<const TimingTableSnapshot>>
    readActiveTimingTable();

    /// @brief 隔离注册表、配置缓存和线程生命周期的稳定私有状态。
    struct Impl;
    /// @brief 只在构造时分配，stop 完成后随引擎销毁，不在 update 中替换。
    const std::unique_ptr<Impl> m_impl;

    /// @brief 借用私有状态；常量外壳继续约束内部注册表的重载选择。
    /// @warning 热路径内联访问：仅解引用稳定指针，不复制所有权或申请内存。
    Impl& impl() noexcept { return *m_impl; }

    /// @brief 借用只读私有状态，保持隔离前成员访问的 const 语义。
    /// @warning 热路径内联访问：不加锁，具体字段继续遵循原有同步协议。
    const Impl& impl() const noexcept { return *m_impl; }

    /// @brief 逻辑线程实时刷新率 (UPS)
    /// @warning 逻辑/UI 热路径/原子：逻辑线程低频写入、UI
    /// 可每帧读取；仅用于展示，使用 relaxed。
    std::atomic<float> m_logicUps{ 0.0f };

    /// @brief 逻辑线程发布的平均单轮业务耗时，单位为微秒。
    /// @warning 逻辑线程每个统计窗口写入，UI 每帧读取；relaxed 只传播展示值。
    /// 零表示线程尚未完成统计窗口。
    std::atomic<float> m_logicTpuUs{ 0.0f };

    /// @brief 主渲染线程实时刷新率 (FPS)。
    /// @warning UI/逻辑热路径/原子：UI 线程每帧写入、逻辑线程每 update
    /// 读取；仅用于展示和 RenderSnapshot 自适应预算，使用 relaxed。
    std::atomic<float> m_renderFps{ 0.0f };

    /// @brief 逻辑线程发布给渲染线程的软件光标烟雾寿命覆盖值。
    /// @warning 逻辑/UI 热路径/原子：逻辑线程每 update
    /// 写入，渲染线程每帧读取；只承载 当前 BPM 对应的一拍时长或 -1，使用
    /// relaxed 以避免主渲染线程锁竞争。
    std::atomic<float> m_cursorSmokeLifeOverride{ -1.0f };

    /// @brief 是否强制同步使用同一主音轨的画布时间。
    /// @warning 逻辑热路径/原子：多会话同步分支读取；只传递开关状态，使用
    /// relaxed。
    std::atomic<bool> m_syncSameMainAudioCanvases{ true };
};

}  // namespace MMM::Logic
