#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace MMM::Network::Collaboration
{
/// @brief 协作房间内一次连接使用的临时路由槽位。
using PeerId = std::uint64_t;

/// @brief 不随 PeerId 复用或重连变化的协作者稳定标识。
using ParticipantId = std::string;

/// @brief 单次加入房间期间保持不变的操作来源会话标识。
using OperationSessionId = std::string;

/// @brief 协作协议传输的原始字节序列。
using ByteBuffer = std::vector<std::uint8_t>;

/// @brief 单个协作房间允许的最小客户端数。
inline constexpr std::size_t MIN_COLLABORATION_PARTICIPANTS = 2;
/// @brief 单个协作房间允许的最大客户端数。
inline constexpr std::size_t MAX_COLLABORATION_PARTICIPANTS = 8;
/// @brief 单条协作聊天消息允许的最大 UTF-8 字节数。
inline constexpr std::size_t MAX_COLLABORATION_CHAT_MESSAGE_BYTES = 1024;
/// @brief 限制单条聊天附件在可靠 DataChannel 中占用的字节数。
/// @details 只计算压缩图片，不含说明文字、路由信息及协议头。
inline constexpr std::size_t MAX_COLLABORATION_CHAT_IMAGE_BYTES =
    16U * 1024U * 1024U;

/// @brief 房主可分配给协作者的权限位。
enum class CollaborationPermission : std::uint32_t {
    Edit         = 1U << 0U,
    Objects      = 1U << 1U,
    Timelines    = 1U << 2U,
    AudioSamples = 1U << 3U,
    Metadata     = 1U << 4U,
    Annotations  = 1U << 5U,
};

/// @brief 一组可序列化的协作权限位。
using CollaborationPermissionMask = std::uint32_t;

/// @brief 协议允许房主显式授予的完整权限集合。
inline constexpr CollaborationPermissionMask COLLABORATION_PERMISSION_ALL =
    static_cast<CollaborationPermissionMask>(CollaborationPermission::Edit) |
    static_cast<CollaborationPermissionMask>(CollaborationPermission::Objects) |
    static_cast<CollaborationPermissionMask>(
        CollaborationPermission::Timelines) |
    static_cast<CollaborationPermissionMask>(
        CollaborationPermission::AudioSamples) |
    static_cast<CollaborationPermissionMask>(
        CollaborationPermission::Metadata) |
    static_cast<CollaborationPermissionMask>(
        CollaborationPermission::Annotations);

/// @brief 判断权限集合是否包含指定权限位。
[[nodiscard]] constexpr bool hasCollaborationPermission(
    CollaborationPermissionMask permissions, CollaborationPermission permission)
{
    return (permissions &
            static_cast<CollaborationPermissionMask>(permission)) != 0U;
}

/// @brief 判断权限集合是否只包含协议支持的权限位。
[[nodiscard]] constexpr bool isCollaborationPermissionMaskValid(
    CollaborationPermissionMask permissions)
{
    return (permissions & ~COLLABORATION_PERMISSION_ALL) == 0U;
}

/// @brief 单条规范化增量编辑请求。
struct EditRequest {
    /// @brief 发起请求的协作者稳定标识。
    ParticipantId participantId;
    /// @brief 发起请求的单次加入会话标识。
    OperationSessionId sessionId;
    /// @brief 发起会话内严格递增的请求序号。
    std::uint64_t clientSequence = 0;
    /// @brief 与渲染和进程内实体无关的规范化操作负载。
    ByteBuffer payload;
};

/// @brief 房主对原成员操作作出的权威历史调整。
struct CollaborationHistoryCorrection {
    /// @brief 原编辑者的稳定身份。
    ParticipantId participantId;
    /// @brief 原编辑所属加入会话，防止重连后序号复用。
    OperationSessionId sessionId;
    /// @brief 原编辑在其会话中的请求序号。
    std::uint64_t clientSequence{ 0 };
    /// @brief true 表示重做，false 表示撤回。
    bool redo{ false };
};

/// @brief 房主已经排序并分配版本的增量编辑操作。
struct CommittedOperation {
    /// @brief 房间内严格连续递增的谱面版本。
    std::uint64_t revision = 0;
    /// @brief 原始请求的协作者稳定标识。
    ParticipantId participantId;
    /// @brief 原始请求的单次加入会话标识。
    OperationSessionId sessionId;
    /// @brief 原始请求在该加入会话内的序号。
    std::uint64_t clientSequence = 0;
    /// @brief 可直接应用到本地谱面模型的规范化操作负载。
    ByteBuffer payload;
    /// @brief 非空时本修订由房主历史操作生成，接收端需同步本地动作栈。
    std::optional<CollaborationHistoryCorrection> historyCorrection;
};

/// @brief 房间内可展示的客户端 Creator 身份。
struct ParticipantIdentity {
    /// @brief 当前连接用于传输路由的临时槽位。
    PeerId peerId = 0;
    /// @brief 不随路由槽位复用而变化的协作者稳定标识。
    ParticipantId participantId;
    /// @brief 当前连接提交编辑时使用的会话标识。
    OperationSessionId sessionId;
    /// @brief 展示给全部参与者的 Creator。
    std::string creator;
};

/// @brief 通知访客移除一个已经离开的展示身份。
struct ParticipantLeft {
    /// @brief 已离开连接的临时路由槽位。
    PeerId peerId = 0;
};

/// @brief 协作参与者在主画布中的轻量视口状态。
struct ParticipantViewport {
    /// @brief 发布该状态的连接路由槽位。
    PeerId peerId = 0;
    /// @brief 发布客户端内严格递增的视口状态序号。
    std::uint64_t sequence = 0;
    /// @brief 可直接传给 CmdSeek 的原始谱面播放时间，单位为秒。
    double playbackTime = 0.0;
    /// @brief 主画布判定线对应的视觉时间，单位为秒。
    double visualTime = 0.0;
    /// @brief 发布端主画布轨道区下边界对应的视觉时间，单位为秒。
    double visibleTimeStart = 0.0;
    /// @brief 发布端主画布轨道区上边界对应的视觉时间，单位为秒。
    double visibleTimeEnd = 0.0;
    /// @brief 主画布横向像素偏移除以发布端视口宽度后的比例。
    double horizontalOffsetRatio = 0.0;
    /// @brief 音频实际播放状态，暂停时不能仅根据视口移动推断为播放。
    bool playing = false;
    /// @brief 发布端播放倍率，用于远端音频与时间外推。
    double playbackRate = 1.0;
    /// @brief 播放时间采样对应的发布端单调时钟秒数。
    double sampledAt = 0.0;
    /// @brief 接收端记录的本地单调时间，不进入线协议或转发负载。
    double receivedAt = 0.0;
};

/// @brief 访客的跟随请求或房主确认的跟随边，不参与谱面修订。
/// @details 同一类型按传输方向区分请求与权威状态；访客不得乐观应用请求。
struct ParticipantFollowState {
    /// @brief 跟随边的来源；访客请求必须与传输发送者一致。
    PeerId peerId = 0;
    /// @brief 被跟随的在线路由槽位；零表示取消跟随。
    PeerId targetPeerId = 0;
    /// @brief 请求方的递增序号；零仅用于初始状态及离线清理广播。
    std::uint64_t requestSequence = 0;
    /// @brief 来源稳定身份，防止排队消息命中复用槽位的新参与者。
    ParticipantId participantId;
    /// @brief 来源加入会话，重连不能继承旧请求及水位。
    OperationSessionId sessionId;
    /// @brief 目标稳定身份；取消时必须为空。
    ParticipantId targetParticipantId;
    /// @brief 目标加入会话；槽位相同也必须精确匹配。
    OperationSessionId targetSessionId;
    /// @brief 房主是否接受该请求；请求和无请求快照必须为 true。
    bool accepted = true;
};

/// @brief 沿房主星型拓扑路由的单调时钟探测，不依赖系统日期一致。
struct PlaybackClockProbe {
    /// @brief 原始发送方，房主必须校验其与直接连接身份一致。
    PeerId source = 0;
    /// @brief 最终接收方；访客之间由房主转发。
    PeerId target = 0;
    /// @brief 请求为 false，应答为 true。
    bool reply = false;
    /// @brief 请求方发送时刻，兼作本轮请求的匹配标识。
    double sentAt = 0.0;
    /// @brief 被探测方收到请求时刻。
    double receivedAt = 0.0;
    /// @brief 被探测方发出应答时刻。
    double repliedAt = 0.0;
};

/// @brief 由房主验证并转发的单条协作聊天消息。
struct CollaborationChatMessage {
    /// @brief 原始发送者的临时路由槽位。
    PeerId peerId = 0;
    /// @brief 原始发送者在本次连接内严格递增的消息序号。
    std::uint64_t sequence = 0;
    /// @brief 单行 UTF-8 正文，附图片时允许为空。
    std::string text;
    /// @brief 独立聊天图片帧承载的有界 PNG、JPEG 或 GIF。
    /// @details 空缓冲表示普通文字消息，继续使用原有 wire 格式。
    ByteBuffer image{};
};

/// @brief 房主发布的一名参与者权限快照。
struct ParticipantPermissions {
    /// @brief 权限所属参与者的临时路由槽位。
    PeerId peerId = 0;
    /// @brief 房主当前分配的完整权限位集合。
    CollaborationPermissionMask permissions = 0;
};

/// @brief 协作 Peer 的有界处理参数。
struct CollaborationPeerLimits {
    /// @brief 单条增量操作允许的最大字节数。
    std::size_t maxOperationBytes = 1024U * 1024U;
    /// @brief 每次 update 最多读取的传输消息数。
    std::size_t maxMessagesPerUpdate = 256;
    /// @brief 每次 update 最多提交的房主请求数。
    std::size_t maxRequestsPerUpdate = 256;
    /// @brief 房主待处理请求队列的最大长度。
    std::size_t maxPendingRequests = 4096;
    /// @brief 房主保留的增量操作日志长度。
    std::size_t maxJournalOperations = 4096;
};

/// @brief 创建统一房主或访客 Peer 所需的身份配置。
struct CollaborationPeerConfig {
    /// @brief 当前连接的临时路由槽位。
    PeerId peerId = 0;
    /// @brief 当前房间的房主路由槽位。
    PeerId hostPeerId = 0;
    /// @brief 当前协作者持久化的稳定标识。
    ParticipantId participantId;
    /// @brief 当前加入房间流程生成的操作来源会话标识。
    OperationSessionId sessionId;
    /// @brief 当前客户端的 Creator 展示身份；为空时禁止进入联机。
    std::string creator;
    /// @brief 当前客户端是否承担权威排序职责。
    bool isHost = false;
    /// @brief 房间允许的总客户端数，构造时限制到 2～8。
    std::size_t maxParticipants = MAX_COLLABORATION_PARTICIPANTS;
    /// @brief 有界队列和消息大小限制。
    CollaborationPeerLimits limits;
};
}  // namespace MMM::Network::Collaboration
