#pragma once

#include "mmm/beatmap/BeatmapMutationObserver.h"
#include "network/collaboration/CollaborationDirectoryTypes.h"
#include "network/collaboration/CollaborationPeer.h"
#include "network/collaboration/CollaborationResourceTypes.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace MMM::Network::Collaboration
{
class WebRtcTransport;
struct WebRtcTransportEvent;

/// @brief 产品层协作房间生命周期状态。
enum class CollaborationRoomState {
    Idle,
    Hosting,
    Joining,
    AwaitingApproval,
    Connected,
    Error,
};

/// @brief 协作日志中的事件分类。
enum class CollaborationLogEventType {
    RoomStarted,
    SignalingConnected,
    ParticipantJoined,
    ParticipantLeft,
    HostDisconnected,
    OperationCommitted,
    ResourceManifest,
    ResourceCompleted,
    Disconnected,
    Error,
};

/// @brief 一条可由 UI 实时展示的结构化协作日志。
struct CollaborationLogEntry {
    /// @brief 房间内严格递增的日志序号。
    std::uint64_t sequence = 0;
    /// @brief 从本次房间启动起经过的毫秒数。
    std::uint64_t elapsedMilliseconds = 0;
    /// @brief 日志事件类型。
    CollaborationLogEventType type = CollaborationLogEventType::Error;
    /// @brief 事件关联 PeerId。
    PeerId peerId = 0;
    /// @brief 事件关联且不随 PeerId 复用变化的稳定协作者标识。
    ParticipantId participantId;
    /// @brief 事件关联 Creator。
    std::string creator;
    /// @brief 事件附加详情。
    std::string detail;
};

/// @brief 当前联机会话内一条可由 UI 展示的聊天记录。
struct CollaborationChatEntry {
    /// @brief 当前客户端接收记录时分配的严格递增序号。
    std::uint64_t sequence = 0;
    /// @brief 从本次房间启动起经过的毫秒数。
    std::uint64_t elapsedMilliseconds = 0;
    /// @brief 本机收到消息时的 Unix 毫秒时间，用于按固定 UTC+8 显示。
    std::int64_t receivedUnixMilliseconds = 0;
    /// @brief 原始发送者的临时路由槽位。
    PeerId peerId = 0;
    /// @brief 原始发送者的稳定协作者标识。
    ParticipantId participantId;
    /// @brief 原始发送者的 Creator 展示身份。
    std::string creator;
    /// @brief 已通过协议校验的单行 UTF-8 正文，纯图片消息可为空。
    std::string text;
    /// @brief 随当前房间聊天历史一起释放的压缩图片字节。
    ByteBuffer image;
    /// @brief 发送者消息序号，房主转发后仍可与发送端确认相同摘要。
    std::uint64_t senderSequence = 0;
    /// @brief 发送者的本次连接代次，隔离重连后重新使用的消息编号。
    OperationSessionId senderSession;
};

/// @brief 房主按稳定身份保留的成员编辑历史摘要。
struct CollaborationMemberHistory {
    /// @brief 成员持久身份，离线后仍可用于撤回和重做。
    ParticipantId participantId;
    /// @brief 最近一次提交时的展示名称。
    std::string creator;
    /// @brief 当前可撤回的操作数。
    std::size_t undoCount{ 0 };
    /// @brief 当前可重做的操作数。
    std::size_t redoCount{ 0 };
};

/// @brief 房主创建房间所需的产品层参数。
struct CollaborationHostRoomConfig {
    /// @brief 房主 Creator。
    std::string creator;
    /// @brief 房主应用配置持久化的稳定协作者标识。
    ParticipantId participantId;
    /// @brief 公网目录展示的房间名称。
    std::string roomName;
    /// @brief 公网目录卡片按需下发的 Base64 JPEG 封面缩略图。
    std::string roomCoverImage;
    /// @brief 中心服务器地址、信令端口与 TLS 配置。
    CollaborationServerEndpoint endpoint;
    /// @brief 是否拒绝主程序二进制 SHA-256 与房主不同的访客。
    bool requireMatchingBuildFingerprint{ true };
    /// @brief
    /// 可选的预计算构建指纹；为空时只读取已经就绪的全局缓存，不等待后台任务。
    std::string buildFingerprint;
    /// @brief 非空时建立不进入公开目录的双人房间。
    std::string inviteKey;
};

/// @brief 访客加入房间所需的产品层参数。
struct CollaborationJoinRoomConfig {
    /// @brief 访客 Creator。
    std::string creator;
    /// @brief 访客应用配置持久化的稳定协作者标识。
    ParticipantId participantId;
    /// @brief 从公网目录选择的房间标识。
    std::string roomId;
    /// @brief 目录中显示的房间名称。
    std::string roomName;
    /// @brief 中心服务器地址、信令端口与 TLS 配置。
    CollaborationServerEndpoint endpoint;
    /// @brief 访客内容寻址资源缓存根目录。
    std::filesystem::path resourceCacheRoot;
    /// @brief
    /// 可选的预计算构建指纹；为空时只读取已经就绪的全局缓存，不等待后台任务。
    std::string buildFingerprint;
    /// @brief 非空时随信令发送此次邀请的加入凭据，不传给其他 Peer。
    std::string inviteKey;
};

/// @brief 等待房主决定的访客加入请求。
struct CollaborationPendingJoinRequest {
    /// @brief 中心服务生成的短期请求标识。
    std::string requestId;
    /// @brief 访客提交并经过规范化的 Creator 展示身份。
    std::string creator;
    /// @brief 访客主程序二进制的 SHA-256 构建指纹。
    std::string buildFingerprint;
};

/// @brief 协调 WebRTC 传输、房主权威 Peer 与实时协作日志。
class CollaborationRoom : public ::MMM::IBeatmapMutationObserver
{
public:
    /// @brief 把房主已排序的谱面状态回灌到当前本地会话。
    using ApplyBeatmapCallback = std::function<void(
        std::shared_ptr<::MMM::BeatMap>, ::MMM::BeatmapMutationFlags,
        std::uint64_t, std::uint64_t, std::optional<std::vector<std::string>>,
        bool)>;
    /// @brief 通知逻辑线程本地变化已经进入房主权威文档。
    using LocalMutationAcknowledgedCallback =
        std::function<void(std::uint64_t)>;
    /// @brief 通知逻辑线程把房主补偿对应的本地动作移至另一历史栈。
    using HistoryCorrectedCallback = std::function<void(std::uint64_t, bool)>;
    /// @brief 访客资源完整校验后绑定到协作会话的入口。
    using ResourceBundleCallback =
        std::function<void(CollaborationResourceBundle)>;

    /// @brief 创建离线房间控制器。
    CollaborationRoom();
    /// @brief 断开房间并释放网络资源。
    ~CollaborationRoom();

    CollaborationRoom(const CollaborationRoom&)            = delete;
    CollaborationRoom& operator=(const CollaborationRoom&) = delete;
    CollaborationRoom(CollaborationRoom&&)                 = delete;
    CollaborationRoom& operator=(CollaborationRoom&&)      = delete;

    /// @brief 启动房主房间。
    /// @param config 房主参数。
    /// @return 信令服务成功启动时返回 true。
    [[nodiscard]] bool startHost(CollaborationHostRoomConfig config);

    /// @brief 连接房主房间。
    /// @param config 访客参数。
    /// @return 成功开始连接时返回 true。
    [[nodiscard]] bool join(CollaborationJoinRoomConfig config);

    /// @brief 房主批准一个等待中的访客加入请求。
    /// @param requestId 待批准请求标识。
    /// @return 当前为房主、请求仍有效且 P2P 信令开始建立时返回 true。
    [[nodiscard]] bool approveJoinRequest(std::string_view requestId);

    /// @brief 房主拒绝一个等待中的访客加入请求。
    /// @param requestId 待拒绝请求标识。
    /// @return 当前为房主且拒绝指令成功发出时返回 true。
    [[nodiscard]] bool rejectJoinRequest(std::string_view requestId);

    /// @brief 房主将一个已连接访客移出当前房间。
    /// @param peerId 待移出的非房主 PeerId。
    /// @return 目标是当前在线访客且已开始关闭 P2P 连接时返回 true。
    [[nodiscard]] bool removeParticipant(PeerId peerId);

    /// @brief 房主替换一名在线访客的完整权限集合。
    /// @param peerId 目标访客路由槽位。
    /// @param permissions 编辑总开关和各数据类别权限位。
    /// @return 当前为房主、目标在线且权限合法时返回 true。
    [[nodiscard]] bool setParticipantPermissions(
        PeerId peerId, CollaborationPermissionMask permissions);

    /// @brief 房主设置新成员默认权限，仅影响后续新加入的协助者。
    /// @param enabled 自动授权开关，默认关闭且不跨房间保存。
    /// @param permissions 完整权限选择，关闭开关时仍保留本房间选择。
    /// @return 当前房间的房主 Peer 接受合法配置时返回 true。
    bool setDefaultParticipantPermissions(
        bool enabled, CollaborationPermissionMask permissions);
    /// @brief 查询本房间是否启用新成员自动授权，离线时为 false。
    /// @warning UI 热路径：仅读取本地 Peer 固定大小状态，不等待网络。
    bool defaultParticipantPermissionsEnabled() const;
    /// @brief 查询新成员权限选择，离线时为零。
    /// @warning UI 热路径：只读固定大小状态，不访问可变谱面或文件系统。
    CollaborationPermissionMask defaultParticipantPermissions() const;

    /// @brief 设置离线房间浏览使用的中心服务器。
    /// @param endpoint 地址、信令端口和 TLS 配置。
    /// @return 当前未加入房间且配置有效时返回 true。
    [[nodiscard]] bool setServerEndpoint(CollaborationServerEndpoint endpoint);

    /// @brief 主动请求刷新公网房间目录。
    /// @return 目录连接可用且请求发送成功时返回 true。
    [[nodiscard]] bool refreshDirectory();

    /// @brief 设置远端提交谱面数据的本地逻辑命令入口。
    /// @param callback UI 线程调用的非阻塞回灌函数。
    void setApplyBeatmapCallback(ApplyBeatmapCallback callback);

    /// @brief 设置本地谱面变化的轻量权威确认入口。
    /// @param callback UI 线程调用的非阻塞逻辑命令入口。
    void setLocalMutationAcknowledgedCallback(
        LocalMutationAcknowledgedCallback callback);

    /// @brief 设置在线成员本地历史栈同步入口。
    void setHistoryCorrectedCallback(HistoryCorrectedCallback callback);

    /// @brief 设置访客资源完成回调。
    /// @param callback UI 线程消费的资源包回调。
    void setResourceBundleCallback(ResourceBundleCallback callback);

    /// @brief
    /// 异步准备当前谱面引用的项目资源；房主换谱时可再次调用并下发新清单。
    /// @param project 当前房主项目。
    /// @param beatmap 当前房间谱面。
    void prepareHostResources(const ::MMM::Project& project,
                              const ::MMM::BeatMap& beatmap);

    /// @brief 接收逻辑线程已经物化的本地谱面变化并排队发送。
    /// @return 成功编码并排队后的本地变化序号；拒绝或无净变化时返回 0。
    /// @warning 逻辑线程低频编辑分支调用；只执行内存编码和有界入队，
    /// 不直接访问 WebRTC 或等待 UI 线程。
    [[nodiscard]] std::uint64_t onBeatmapMutated(
        const ::MMM::BeatMap&       beatmap,
        ::MMM::BeatmapMutationFlags flags) override;

    /// @brief 接收逻辑线程已经合并远端提交后的本地编码基线。
    /// @warning 逻辑线程低频远端提交路径调用；仅执行内存编码并获取短期互斥锁。
    void onBeatmapSynchronized(const ::MMM::BeatMap& beatmap) override;

    /// @brief 安装逻辑线程已经应用的权威修订对应的后台物件编码基线。
    /// @param revision 已应用的权威文档修订号。
    /// @param includedLocalMutationSequence 该修订包含的最新本地变化序号。
    /// @warning 逻辑线程远端提交路径调用；只进行有界状态检查和容器移动。
    void onAuthoritativeBeatmapApplied(
        std::uint64_t revision,
        std::uint64_t includedLocalMutationSequence) override;

    /// @brief 主动离开并回到离线状态。
    void disconnect();

    /// @brief 驱动连接事件与协作协议消息。
    /// @warning UI 热路径：每帧调用一次，只执行有界非阻塞队列轮询；禁止加入
    /// 文件系统访问、等待或完整谱面遍历。
    void update();

    /// @brief 提交一条规范化增量操作。
    /// @param payload 与 UI/ECS 无关的操作负载。
    /// @return 当前未完成连接时返回 InvalidPeer。
    [[nodiscard]] SubmitOperationResult submitOperation(
        std::span<const std::uint8_t> payload);

    /// @brief 房主请求撤回指定成员最近一次仍可安全恢复的编辑。
    /// @param participantId 成员稳定身份，允许已离线或已变成只读。
    /// @return 请求成功排入权威文档消费者时返回 true。
    [[nodiscard]] bool requestMemberUndo(std::string_view participantId);

    /// @brief 房主请求重做指定成员最近一次由房主撤回的编辑。
    /// @param participantId 成员稳定身份，允许已离线或已变成只读。
    /// @return 请求成功排入权威文档消费者时返回 true。
    [[nodiscard]] bool requestMemberRedo(std::string_view participantId);

    /// @brief 获取后台已发布的成员历史摘要。
    [[nodiscard]] const std::vector<CollaborationMemberHistory>&
    memberHistories() const;

    /// @brief 获取最近一次成员历史请求的拒绝原因。
    [[nodiscard]] const std::string& memberHistoryError() const;

    /// @brief 向当前房间发送一条聊天消息。
    /// @param text 单行 UTF-8 正文，附带图片时可以为空。
    /// @param image 有界 PNG、JPEG 或 GIF 编码字节。
    /// @param publishedSequence 可选；发送成功时返回实际发送格式的序号。
    /// @return 房间未连接或消息不合法时返回对应失败原因。
    [[nodiscard]] SubmitChatMessageResult sendChatMessage(
        std::string text, ByteBuffer image = {},
        std::uint64_t* publishedSequence = nullptr);

    /// @brief 更新等待节流发布的本地主画布视口状态。
    /// @param viewport 当前主画布的时间范围和横向偏移比例。
    /// @param deferUntilCommitted 连续本地预览期间为 true；房间仅保留最新状态，
    /// 松手提交后才允许发送。
    /// @warning UI 热路径：主画布每帧调用；只覆盖一个固定大小内存状态，
    /// 实际网络发送由 update 按固定频率执行。
    void publishLocalViewport(ParticipantViewport viewport,
                              bool                deferUntilCommitted = false);

    /// @brief 设置 P2P 主画布状态的本地发送频率。
    /// @param rateHz 目标频率；房间层限制到 5～60 Hz。
    void setViewportPublishRateHz(std::uint32_t rateHz);

    /// @brief 设置用户列表选择的持续跟随目标。
    /// @param peerId 远端参与者标识；传入 0 停止跟随。
    /// @return 房主已接受或请求已发送时返回 true；访客等待确认期间暂停旧目标。
    bool setFollowedPeer(PeerId peerId);
    /// @brief 查询当前已确认图是否允许跟随目标，零表示取消且总是合法。
    /// @warning UI 每帧查询；只做有界成员链检查，不等待网络。
    [[nodiscard]] bool canFollowPeer(PeerId peerId) const;
    /// @brief 查询指定成员已由房主确认的直接跟随目标。
    [[nodiscard]] PeerId followTargetPeerId(PeerId peerId) const;

    /// @brief 获取当前房间状态。
    [[nodiscard]] CollaborationRoomState state() const;
    /// @brief 查询当前客户端是否为房主。
    [[nodiscard]] bool isHost() const;
    /// @brief 查询是否处于房间生命周期中。
    [[nodiscard]] bool isActive() const;
    /// @brief 获取当前公开房间标识。
    [[nodiscard]] const std::string& roomId() const;
    /// @brief 获取当前公开房间名称。
    [[nodiscard]] const std::string& roomName() const;
    /// @brief 获取当前中心服务器配置。
    [[nodiscard]] const CollaborationServerEndpoint& serverEndpoint() const;
    /// @brief 获取公网目录连接状态。
    [[nodiscard]] CollaborationDirectoryState directoryState() const;
    /// @brief 获取最近一次在线房间列表。
    [[nodiscard]] const std::vector<CollaborationDirectoryRoom>&
    directoryRooms() const;
    /// @brief 按需请求目录中指定房间的封面缩略图。
    /// @param roomId 当前目录快照中的公开房间标识。
    /// @return 请求首次成功发送或封面已缓存时返回 true。
    [[nodiscard]] bool requestDirectoryRoomCover(std::string_view roomId);
    /// @brief 返回已经取得的目录房间封面 Base64 JPEG 数据。
    /// @param roomId 当前目录快照中的公开房间标识。
    /// @return 尚未取得、房间无封面或房间已消失时返回空视图。
    [[nodiscard]] std::string_view directoryRoomCover(
        std::string_view roomId) const;
    /// @brief 获取最近目录连接错误。
    [[nodiscard]] const std::string& directoryError() const;
    /// @brief 获取当前客户端 PeerId。
    [[nodiscard]] PeerId localPeerId() const;
    /// @brief 获取当前已知参与者的稳定身份表。
    [[nodiscard]] const std::unordered_map<PeerId, ParticipantIdentity>&
    participants() const;
    /// @brief 获取房主发布的参与者权限表。
    [[nodiscard]] const std::unordered_map<PeerId, CollaborationPermissionMask>&
    participantPermissions() const;
    /// @brief 获取当前客户端的权限快照。
    /// @return 房主始终为完整权限；访客尚未收到房主快照时为零。
    [[nodiscard]] CollaborationPermissionMask localPermissions() const;
    /// @brief 获取当前客户端允许修改的谱面数据类别。
    [[nodiscard]] ::MMM::BeatmapMutationFlags localAllowedMutationFlags() const;
    /// @brief 查询当前客户端是否允许创建或修改批注。
    [[nodiscard]] bool canLocalAnnotate() const;
    /// @brief 获取等待房主批准或拒绝的访客请求。
    [[nodiscard]] const std::vector<CollaborationPendingJoinRequest>&
    pendingJoinRequests() const;
    /// @brief 获取已同步的各参与者主画布视口状态。
    /// @return 以 PeerId 索引的最新只读状态表。
    [[nodiscard]] const std::unordered_map<PeerId, ParticipantViewport>&
    participantViewports() const;
    /// @brief 获取实际驱动画布的已确认目标，最新请求等待期间暂停为零。
    /// @return 当前有效目标，取消、离线或待确认时为零。
    /// @warning UI 每帧读取；不等待网络，也不乐观启用新目标。
    [[nodiscard]] PeerId followedPeerId() const;
    /// @brief 返回列表最新选择，等待确认期间仍保留停止入口。
    /// @return 身份会话仍匹配的待确认目标，否则返回权威目标或零。
    /// @warning UI 每帧读取；只进行有界身份检查。
    [[nodiscard]] PeerId selectedFollowPeerId() const;
    /// @brief 设置当前房间是否跟随远端播放，默认关闭且不跨房间继承。
    void setFollowPlaybackEnabled(bool enabled);
    /// @brief 查询跟随播放开关；独立于视角跟随是否已有目标。
    [[nodiscard]] bool followPlaybackEnabled() const;
    /// @brief 对最新远端视口进行端到端延迟补偿后的时间外推。
    [[nodiscard]] double estimateFollowPlaybackTime(
        const ParticipantViewport& viewport) const;
    /// @brief 顺序取出跟随对象播放切换，普通视口不能覆盖这些边界。
    [[nodiscard]] std::optional<ParticipantViewport>
    popFollowPlaybackTransition();
    /// @brief 获取当前 P2P 主画布状态发送频率。
    /// @return 5～60 Hz 范围内的本地发送频率。
    [[nodiscard]] std::uint32_t viewportPublishRateHz() const;
    /// @brief 获取实时协作日志。
    [[nodiscard]] const std::vector<CollaborationLogEntry>& logs() const;
    /// @brief 获取当前联机会话内的有界聊天记录。
    [[nodiscard]] const std::vector<CollaborationChatEntry>&
    chatMessages() const;

    /// @brief 本地临时聊天历史的代次，切换房间、重新加入或关闭时失效。
    [[nodiscard]] std::uint64_t chatGeneration() const;
    /// @brief 获取最近错误；没有错误时为空。
    [[nodiscard]] const std::string& lastError() const;
    /// @brief 获取资源同步进度快照。
    [[nodiscard]] CollaborationResourceSyncProgress resourceProgress() const;

private:
    /// @brief 隔离无锁队列与后台任务生命周期的私有实现。
    class RemoteOperationPipeline;

    /// @brief 后台重放结果只在实现中组装和消费。
    struct RebasedLocalBeatmap;
    /// @brief 本地待确认增量与物件编码基线。
    struct LocalOperation;
    struct PendingObjectEncodingBaseline;

    /// @brief 记录结构化协作日志。
    void appendLog(CollaborationLogEventType type, PeerId peerId,
                   std::string creator, std::string detail,
                   ParticipantId participantId = {});
    /// @brief 处理传输层生命周期事件。
    void handleTransportEvent(const WebRtcTransportEvent& event);
    /// @brief 释放当前房间的在线状态，保留日志和最近错误供离线界面说明。
    /// @warning 房间生命周期低频阻塞点：仅在主动断开或房主链路终止时调用，
    /// 可能等待正在执行的纯内存后台任务结束。
    void resetOnlineSessionState();
    /// @brief 在访客取得 PeerId 后创建协作状态机。
    void ensureGuestPeer();
    /// @brief 将一条房主已排序的规范化谱面操作排入后台文档流水线。
    /// @warning UI 热路径：只整理常量级元数据并写入无锁队列，不得解压、物化
    /// 完整谱面或等待后台任务。
    void handleCommittedOperation(const CommittedOperation& operation);
    /// @brief 房主在分配 revision 前按规范负载类别强制校验访客权限。
    /// @param peerId 请求所属访客路由槽位。
    /// @param payload 待检查的规范化增量文档。
    /// @return 负载合法且目标拥有全部相关权限时返回 true。
    /// @warning UI 低频远端编辑路径；执行有界内存解压和 CBOR 解析，不访问
    /// 文件系统，也不会修改权威文档。
    [[nodiscard]] bool authorizeParticipantEdit(
        PeerId peerId, std::span<const std::uint8_t> payload) const;
    /// @brief 确保无锁远端操作队列已有一个后台消费者。
    /// @warning UI 热路径：每次远端提交调用；只在消费者空闲时向共享线程池提交
    /// 一个串行任务，不得等待任务结束。
    void scheduleRemoteOperationWorker();
    /// @brief 串行消费权威提交并生成可交给逻辑线程的谱面结果。
    /// @warning 后台任务路径：允许执行内存解压、JSON 合并和谱面物化，禁止访问
    /// UI、ECS 或直接调用本地谱面回调。
    void processRemoteOperations();
    /// @brief 在 UI 帧内有界消费后台协作文档结果。
    /// @warning UI 热路径：每帧最多处理固定数量结果，只移动智能指针并触发
    /// 非阻塞逻辑命令回调。
    void processRemoteOperationResults();

    /// @brief 消费后台历史建议并由房主提交为下一个权威修订。
    /// @warning UI 热路径：每帧只移动有界结果，不计算谱面差异。
    void processMemberHistoryProposals();
    /// @brief 在房主快照追上协议修订后登记等待中的新访客。
    /// @warning UI 热路径：每帧仅比较修订号；满足条件时才消费低频连接事件。
    void processPendingPeerConnections();
    /// @brief 停止并清空远端操作流水线，然后重置规范协作文档。
    /// @warning 房间生命周期低频阻塞点：仅在创建、加入、断开或析构时调用，
    /// 可能等待正在执行的纯内存后台任务结束。
    void resetRemoteOperationPipeline();
    /// @brief 向协作状态机提交逻辑线程排队的本地谱面操作。
    void submitQueuedLocalOperations();
    /// @brief 在权威文档上重放尚未提交的本地增量，构造本机可见谱面。
    /// @param committedLocalMutationSequence 当前权威提交已确认的本地变化序号。
    [[nodiscard]] std::optional<RebasedLocalBeatmap>
    materializeRebasedLocalBeatmap(
        std::uint64_t committedLocalMutationSequence);
    /// @brief 将已通过 Peer 身份与序号校验的聊天消息加入会话记录。
    /// @param message 已验证的聊天消息。
    void handleChatMessage(const CollaborationChatMessage& message);
    /// @brief 将后台资源事件转为 P2P 消息、回调和协作日志。
    void processResourceEvents();
    /// @brief 向指定访客发送当前资源清单。
    void sendResourceManifest(PeerId peerId);
    /// @brief 将当前连接切换为错误状态。
    void fail(std::string message);

    /// @brief 一次构造的目录、文档、资源与视口私有状态。
    struct Impl;
    /// @brief 析构先停止回调和文档消费者，随后释放各组件。
    std::unique_ptr<Impl> m_impl;

    /// @brief 当前房间状态。
    CollaborationRoomState m_state = CollaborationRoomState::Idle;
    /// @brief 当前角色是否为房主。
    bool m_isHost = false;
    /// @brief 服务端分配的公开房间标识。
    std::string m_roomId;
    /// @brief 公网目录展示的房间名称。
    std::string m_roomName;
    /// @brief 当前 Creator。
    std::string m_creator;
    /// @brief 当前应用配置持久化的稳定协作者标识。
    ParticipantId m_participantId;
    /// @brief 当前加入房间流程生成且不会复用的操作会话标识。
    OperationSessionId m_operationSessionId;
    /// @brief 当前主程序二进制的 SHA-256 构建指纹。
    std::string m_buildFingerprint;
    /// @brief 房主是否要求访客构建指纹与自己完全一致。
    bool m_requireMatchingBuildFingerprint{ true };
    /// @brief 只有通过专用受邀开房流程创建的房间会自动批准已验证的请求。
    bool m_invitedRoom = false;
    /// @brief 最近错误。
    std::string m_lastError;
    /// @brief 访客取得 PeerId 前暂存的传输所有权。
    std::unique_ptr<WebRtcTransport> m_pendingTransport;
    /// @brief 协作状态机持有传输后的稳定观察指针。
    WebRtcTransport* m_transport = nullptr;
    /// @brief 统一房主/访客协作状态机。
    std::unique_ptr<CollaborationPeer> m_peer;
    /// @brief 房间启动时钟，用于日志相对时间。
    std::chrono::steady_clock::time_point m_startedAt;
    /// @brief 下一日志序号。
    std::uint64_t m_nextLogSequence = 1;
    /// @brief 有界实时日志。
    std::vector<CollaborationLogEntry> m_logs;
    /// @brief 下一条本地聊天记录序号。
    std::uint64_t m_nextChatSequence = 1;
    /// @brief 当前联机会话内的有界聊天记录。
    std::vector<CollaborationChatEntry> m_chatMessages;
    /// @brief 每次房间历史复位时递增，让媒体缓存能区分重用的聊天序号。
    std::uint64_t m_chatGeneration = 0;
    /// @brief 尚未获准建立 P2P 连接的访客请求。
    std::vector<CollaborationPendingJoinRequest> m_pendingJoinRequests;
    /// @brief 无 Peer 时返回的空参与者表。
    std::unordered_map<PeerId, ParticipantIdentity> m_emptyParticipants;
    /// @brief 无 Peer 时返回的空权限表。
    std::unordered_map<PeerId, CollaborationPermissionMask> m_emptyPermissions;
    /// @brief 无 Peer 时返回的空视口状态表。
    std::unordered_map<PeerId, ParticipantViewport> m_emptyViewports;
};
}  // namespace MMM::Network::Collaboration
