#include "CollaborationPeer_Impl.h"
#include "config/CreatorIdentity.h"
#include "network/collaboration/ICollaborationTransport.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace MMM::Network::Collaboration
{
/// @brief 按修订顺序保存操作，新访客仍可从最近完整快照恢复。
/// @details 常规编辑和历史补偿已经在本地应用，进入日志后共享同一保留窗口。
/// @param operation 已应用的规范操作。日志保存其值，调用方继续用原值广播。
/// @param limit 本 Peer 构造时确认的正常补发窗口长度。
void CollaborationPeer::Impl::CommitLog::record(
    const CommittedOperation& operation, std::size_t limit)
{
    // 先保留刚刚提交的操作，再淘汰日志中最老且已超出窗口的记录。
    // 复制负载保证请求或广播对象释放后仍可按修订补发。
    // 窗口只在 UI 网络更新线程修改，读者使用同一串行协议处理路径。
    m_journal.push_back(operation);
    while ( m_journal.size() > limit ) {
        m_journal.pop_front();
    }
}

/// @brief 创建房主或访客的权威增量同步状态机。
/// @param config 身份、角色和所有有界处理参数。
/// @param transport 当前 Peer 独占的可靠有序传输端点。
/// @param applyCallback 已提交操作的本地应用入口。
/// @param resourceCallback 已校验资源消息的产品层入口。
/// @param chatCallback 已校验聊天消息的产品层入口。
/// @param authorizeEditCallback 房主提交前的细分编辑授权入口。
CollaborationPeer::CollaborationPeer(
    CollaborationPeerConfig                  config,
    std::unique_ptr<ICollaborationTransport> transport,
    ApplyOperationCallback                   applyCallback,
    ResourceMessageCallback resourceCallback, ChatMessageCallback chatCallback,
    AuthorizeEditCallback authorizeEditCallback)
    : m_impl(std::make_unique<Impl>())
    , m_config(std::move(config))
    , m_transport(std::move(transport))
    , m_applyCallback(std::move(applyCallback))
    , m_resourceCallback(std::move(resourceCallback))
    , m_chatCallback(std::move(chatCallback))
    , m_authorizeEditCallback(std::move(authorizeEditCallback))
{
    // 房间容量先钳制到协议支持范围，避免配置绕过 2～8 人约束。
    m_config.maxParticipants = std::clamp(m_config.maxParticipants,
                                          MIN_COLLABORATION_PARTICIPANTS,
                                          MAX_COLLABORATION_PARTICIPANTS);
    // 单操作上限同时约束编辑、快照和资源协议帧。
    // 所有每次更新及队列上限至少为一，防止状态机永久停止推进。
    m_config.limits.maxOperationBytes =
        std::max<std::size_t>(1, m_config.limits.maxOperationBytes);
    // 每轮消息上限限制传输接收和解码工作量。
    m_config.limits.maxMessagesPerUpdate =
        std::max<std::size_t>(1, m_config.limits.maxMessagesPerUpdate);
    // 每轮请求上限限制房主授权、应用和广播工作量。
    m_config.limits.maxRequestsPerUpdate =
        std::max<std::size_t>(1, m_config.limits.maxRequestsPerUpdate);
    // 待处理上限为接收洪泛提供固定内存边界。
    m_config.limits.maxPendingRequests =
        std::max<std::size_t>(1, m_config.limits.maxPendingRequests);
    // 日志上限决定最远可通过纯增量补发恢复的窗口。
    m_config.limits.maxJournalOperations =
        std::max<std::size_t>(1, m_config.limits.maxJournalOperations);
    // 展示身份和两个稳定标识在进入任何状态表前统一规范化。
    m_config.creator = Config::normalizeCreatorIdentity(m_config.creator);
    m_config.participantId =
        Config::normalizeCollaborationStableId(m_config.participantId);
    m_config.sessionId =
        Config::normalizeCollaborationStableId(m_config.sessionId);

    // 身份完整性与角色拓扑分别验证，便于保持 hostPeerId 不变量。
    const bool identityValid =
        m_config.peerId != 0 && m_config.hostPeerId != 0 &&
        !m_config.participantId.empty() && !m_config.sessionId.empty() &&
        !m_config.creator.empty();
    const bool roleValid = m_config.isHost
                               ? m_config.peerId == m_config.hostPeerId
                               : m_config.peerId != m_config.hostPeerId;
    // 有效 Peer 还必须拥有传输端点；回调可按功能选择为空。
    m_valid = identityValid && roleValid && m_transport != nullptr;
    if ( m_valid ) {
        // 本地身份始终进入镜像身份表，后续消息可统一按 peerId 查询。
        m_participantIdentities.emplace(
            m_config.peerId,
            ParticipantIdentity{ m_config.peerId,
                                 m_config.participantId,
                                 m_config.sessionId,
                                 m_config.creator });
        // 房主固定拥有全部权限；访客等待房主广播其正式权限快照。
        m_participantPermissions.emplace(
            m_config.peerId,
            m_config.isHost ? COLLABORATION_PERMISSION_ALL : 0U);
    }
}

/// @brief 释放 Peer 及其独占传输端点和回调对象。
CollaborationPeer::~CollaborationPeer() = default;

/// @brief 返回构造时身份、角色和传输是否满足前置条件。
/// @return 可处理消息时返回 true。
/// @warning 逻辑热路径可调用，只读取固定布尔值。
bool CollaborationPeer::isValid() const
{
    return m_valid;
}

/// @brief 返回本 Peer 是否承担房主权威排序职责。
/// @return 构造配置中的角色值。
/// @warning 逻辑热路径可调用，只读取不可变配置。
bool CollaborationPeer::isHost() const
{
    return m_config.isHost;
}

/// @brief 返回本连接的临时路由槽位。
/// @return 非零 PeerId；无效对象可能保留原配置值。
PeerId CollaborationPeer::localPeerId() const
{
    return m_config.peerId;
}

/// @brief 返回规范化的持久参与者标识。
/// @return 与当前 Peer 生命周期相同的只读引用。
const ParticipantId& CollaborationPeer::localParticipantId() const
{
    return m_config.participantId;
}

/// @brief 返回规范化的本次操作会话标识。
/// @return 用于客户端序号去重的只读会话 ID。
const OperationSessionId& CollaborationPeer::localSessionId() const
{
    return m_config.sessionId;
}

/// @brief 返回已经连续应用的最高权威修订号。
/// @return 初始为零，提交或快照应用后单调增加。
/// @warning 逻辑热路径可调用，不执行同步或容器访问。
std::uint64_t CollaborationPeer::appliedRevision() const
{
    return m_impl->m_commits.m_appliedRevision;
}

/// @brief 返回累计的协议与传输诊断计数。
/// @return 由当前逻辑线程维护的只读统计引用。
const CollaborationPeerStats& CollaborationPeer::stats() const
{
    return m_stats;
}

/// @brief 返回 PeerId 到规范化协作者身份的当前镜像。
/// @return 只读身份表引用。
/// @warning 引用仅在下一次可能修改身份表的 update 或成员操作前稳定。
const std::unordered_map<PeerId, ParticipantIdentity>&
CollaborationPeer::participantIdentities() const
{
    return m_participantIdentities;
}

/// @brief 返回每名参与者最近接受的视口状态。
/// @return 以 PeerId 索引的只读状态表。
/// @warning 引用仅供当前逻辑帧观察，不得跨 update 缓存元素地址。
const std::unordered_map<PeerId, ParticipantViewport>&
CollaborationPeer::participantViewports() const
{
    return m_impl->m_followPlayback.m_participantViewports;
}

/// @brief 返回房主发布并由访客镜像的权限状态。
/// @return 以 PeerId 索引的只读权限表。
/// @warning 引用会在成员变更或权限消息处理时失效。
const std::unordered_map<PeerId, CollaborationPermissionMask>&
CollaborationPeer::participantPermissions() const
{
    return m_participantPermissions;
}

/// @brief 房主登记新访客并同步既有身份、视口、权限和快照。
/// @param peerId 新连接的临时路由槽位。
/// @param participantId 跨重连稳定的参与者标识。
/// @param sessionId 本次加入流程独有的操作会话标识。
/// @param creator 访客展示身份。
/// @return 身份合法、容量允许且不存在冲突时返回 true。
bool CollaborationPeer::addParticipant(PeerId             peerId,
                                       ParticipantId      participantId,
                                       OperationSessionId sessionId,
                                       std::string        creator)
{
    // 所有外部身份先规范化，比较与存储都使用唯一表示。
    creator       = Config::normalizeCreatorIdentity(creator);
    participantId = Config::normalizeCollaborationStableId(participantId);
    sessionId     = Config::normalizeCollaborationStableId(sessionId);
    // 仅有效房主能登记非自身、非零且身份完整的访客。
    if ( !m_valid || !m_config.isHost || peerId == 0 ||
         peerId == m_config.peerId || participantId.empty() ||
         sessionId.empty() || creator.empty() ) {
        return false;
    }
    // 相同 PeerId 的重复登记只有在全部身份字段一致时才幂等成功。
    if ( m_participants.contains(peerId) ) {
        const auto identity = m_participantIdentities.find(peerId);
        return identity != m_participantIdentities.end() &&
               identity->second.participantId == participantId &&
               identity->second.sessionId == sessionId &&
               identity->second.creator == creator;
    }
    // m_participants 只含访客，因此加一计入房主自身后检查总容量。
    if ( (m_participants.size() + 1) >= m_config.maxParticipants ) {
        return false;
    }
    // ParticipantId 与 SessionId 都必须在当前房间内唯一。
    const bool stableIdentityConflict =
        std::any_of(m_participantIdentities.begin(),
                    m_participantIdentities.end(),
                    [&participantId, &sessionId](const auto& entry) {
                        // 任一稳定维度重复都可能破坏来源识别或请求去重。
                        return entry.second.participantId == participantId ||
                               entry.second.sessionId == sessionId;
                    });
    if ( stableIdentityConflict ) return false;

    // 在把访客加入广播集合前，先向它发送所有既有身份。
    for ( const auto& [knownPeerId, identity] : m_participantIdentities ) {
        // map 键与消息内 peerId 一致，此循环只需发送值对象。
        static_cast<void>(knownPeerId);
        static_cast<void>(sendMessage(peerId, identity));
    }
    // 跟随图依赖身份表，必须先发完全部身份再同步既有边。
    for ( const auto& [source, target] :
          m_impl->m_followPlayback.m_participantFollowTargets ) {
        static_cast<void>(
            sendMessage(peerId, makeFollowState(source, target, 0)));
    }
    // 同步发送失败会进入 sendFailures，但成员登记仍继续保持拓扑收敛。
    // 已发布视口作为初始在线状态一并补给新访客。
    for ( const auto& [knownPeerId, viewport] :
          m_impl->m_followPlayback.m_participantViewports ) {
        static_cast<void>(knownPeerId);
        static_cast<void>(sendMessage(peerId, viewport));
    }
    // 未发布视口的成员不会产生占位消息。
    // 权限快照必须先于访客开始提交编辑，避免短暂采用错误默认值。
    for ( const auto& [knownPeerId, permissions] : m_participantPermissions ) {
        static_cast<void>(sendMessage(
            peerId, ParticipantPermissions{ knownPeerId, permissions }));
    }
    // 初始同步顺序固定为身份、视口、权限，最后才可能发送状态快照。

    // 完成初始单播后再登记参与者，使后续广播包含新访客。
    m_participants.insert(peerId);
    // 新访客尚未确认任何修订，从零开始跟踪。
    m_impl->m_commits.m_lastAcknowledgedRevision.try_emplace(peerId, 0);
    // 移动规范化字符串进入权威身份记录，避免额外分配。
    const ParticipantIdentity identity{ peerId,
                                        std::move(participantId),
                                        std::move(sessionId),
                                        std::move(creator) };
    m_participantIdentities.emplace(peerId, identity);
    // 只在首次登记时应用房主显式配置；重复登记不会覆盖单独授权结果。
    // 未启用仍保持只读，新权限与身份一起广播，不等待 UI 事后补发。
    const auto initialPermissions =
        m_defaultPermissionsEnabled ? m_defaultPermissions : 0U;
    m_participantPermissions.emplace(peerId, initialPermissions);
    // 向所有访客广播新身份与权限，新访客也会收到自身权威镜像。
    for ( const PeerId participantId : m_participants ) {
        static_cast<void>(sendMessage(participantId, identity));
        static_cast<void>(
            sendMessage(participantId,
                        ParticipantPermissions{ peerId, initialPermissions }));
    }
    // 两条广播各自独立，部分发送失败不会撤销已发送或本地登记。
    // 若房主已有可独立恢复快照，新访客可跳过日志起点限制直接追平。
    if ( m_impl->m_commits.m_stateSnapshot ) {
        static_cast<void>(
            sendMessage(peerId, *m_impl->m_commits.m_stateSnapshot));
    }
    // 单次发送失败由统计记录，不回滚已建立的房间成员身份。
    return true;
}

/// @brief 用当前已应用修订保存房主状态快照。
/// @param payload 可独立恢复的完整文档字节。
/// @return 转发到显式修订重载后的结果。
bool CollaborationPeer::setStateSnapshot(ByteBuffer payload)
{
    // 捕获调用时的权威修订，避免快照声明未来版本。
    return setStateSnapshot(m_impl->m_commits.m_appliedRevision,
                            std::move(payload));
}

/// @brief 保存指定权威修订对应的最新完整状态快照。
/// @param revision 快照实际物化时的修订号。
/// @param payload 可独立恢复且受操作上限约束的文档字节。
/// @return 仅有效房主、非回退修订和合法负载时返回 true。
bool CollaborationPeer::setStateSnapshot(std::uint64_t revision,
                                         ByteBuffer    payload)
{
    // 快照不能来自访客、未来修订、旧于已有快照或空/超限负载。
    if ( !m_valid || !m_config.isHost || revision == 0 ||
         revision > m_impl->m_commits.m_appliedRevision ||
         (m_impl->m_commits.m_stateSnapshot &&
          revision < m_impl->m_commits.m_stateSnapshot->revision) ||
         payload.empty() ||
         payload.size() > m_config.limits.maxOperationBytes ) {
        return false;
    }
    // 按值移动替换旧快照，使新加入和日志缺口访客只收到最新恢复点。
    m_impl->m_commits.m_stateSnapshot =
        StateSnapshot{ revision, std::move(payload) };
    return true;
}

/// @brief 房主移除访客并清理其会话相关的全部状态。
/// @param peerId 待移除访客的临时路由槽位。
/// @warning 成员生命周期低频路径，会线性清理待处理请求并向访客广播。
void CollaborationPeer::removeParticipant(PeerId peerId)
{
    // 非房主或未知访客不产生广播和状态变化。
    if ( !m_config.isHost || !m_participants.contains(peerId) ) {
        return;
    }
    // 先从广播集合移除，离开通知不会再尝试发送给已退役端点。
    m_participants.erase(peerId);
    const auto identity = m_participantIdentities.find(peerId);
    if ( identity != m_participantIdentities.end() ) {
        // 清除该加入会话尚未排序的请求，避免离线访客操作稍后被提交。
        const auto sessionId = identity->second.sessionId;
        std::erase_if(m_impl->m_commits.m_pendingRequests,
                      [&sessionId](const EditRequest& request) {
                          // 只移除精确会话请求，不影响同一人未来重连的新会话。
                          return request.sessionId == sessionId;
                      });
        // 去重水位随会话退役，新的唯一 SessionId 从零开始。
        m_impl->m_commits.m_lastAcceptedSequence.erase(sessionId);
    }
    // 确认、视口、聊天序号和权限均以临时 PeerId 为生命周期边界。
    clearParticipantFollowState(peerId);
    m_impl->m_followPlayback.m_lastFollowRequestSequence.erase(peerId);
    m_impl->m_commits.m_lastAcknowledgedRevision.erase(peerId);
    m_impl->m_followPlayback.m_participantViewports.erase(peerId);
    // 断开后清除同一槽位的时钟偏移，重连必须重新校准。
    if ( m_impl->m_followPlayback.m_playbackClockPeer == peerId )
        probePlaybackClock(0);
    m_lastChatSequence.erase(peerId);
    m_participantPermissions.erase(peerId);
    // 身份已经缺失说明状态不完整，此时不再广播重复离开通知。
    if ( m_participantIdentities.erase(peerId) == 0 ) {
        return;
    }
    // 只向仍在线访客广播已离开的路由槽位。
    const ParticipantLeft participantLeft{ peerId };
    for ( const PeerId participantId : m_participants ) {
        // 离开通知发送失败不恢复已删除成员，其他客户端可由连接层重同步。
        static_cast<void>(sendMessage(participantId, participantLeft));
    }
}

/// @brief 房主替换在线访客权限并广播完整掩码。
/// @param peerId 目标访客。
/// @param permissions 只含当前协议已知位的新权限集合。
/// @return 目标与掩码合法且广播已启动时返回 true。
/// @warning 管理操作低频路径，广播量受最多八名参与者限制。
bool CollaborationPeer::setParticipantPermissions(
    PeerId peerId, CollaborationPermissionMask permissions)
{
    // 房主自身权限固定为全部，不允许通过访客管理入口修改。
    if ( !m_valid || !m_config.isHost || peerId == m_config.peerId ||
         !m_participants.contains(peerId) ||
         !isCollaborationPermissionMaskValid(permissions) ) {
        return false;
    }
    // 先更新权威表，再构造广播消息，确保本地查询立即一致。
    m_participantPermissions.insert_or_assign(peerId, permissions);
    const ParticipantPermissions message{ peerId, permissions };
    // 广播消息携带完整值，访客无需依赖旧权限计算增量。
    for ( const PeerId participantId : m_participants ) {
        // 广播包含目标本人，所有访客镜像相同完整权限表。
        static_cast<void>(sendMessage(participantId, message));
    }
    return true;
}

/// @brief 更新房主的入房授权策略，不广播或改写既有成员权限。
/// @param enabled 是否让之后的新成员获得指定权限。
/// @param permissions 房主保存的完整选择，必须只包含协议已知位。
/// @return 非房主或非法掩码返回 false，旧策略保持不变。
/// @warning UI 低频操作：与 addParticipant 同线程执行，只更新两个值。
bool CollaborationPeer::setDefaultParticipantPermissions(
    bool enabled, CollaborationPermissionMask permissions)
{
    // 不接受访客配置，也不能把未知权限位带入后续权限广播。
    if ( !m_valid || !m_config.isHost ||
         !isCollaborationPermissionMaskValid(permissions) )
        return false;
    // 关闭只阻止后续授权，已有成员仍由单人权限管理入口负责。
    m_defaultPermissionsEnabled = enabled;
    m_defaultPermissions        = permissions;
    return true;
}

/// @brief 把本地增量操作提交给房主权威排序路径。
/// @param payload 与 UI/ECS 状态解耦的规范操作字节。
/// @return 入队、发送或输入失败的精确结果。
/// @warning 交互提交路径调用；只复制有界负载并非阻塞入队或发送。
SubmitOperationResult CollaborationPeer::submitOperation(
    std::span<const std::uint8_t> payload,
    std::uint64_t*                acceptedClientSequence)
{
    // 构造无效对象不能产生序号或传输副作用。
    if ( !m_valid ) {
        return SubmitOperationResult::InvalidPeer;
    }
    // 空操作没有可应用语义，单独报告给调用方。
    if ( payload.empty() ) {
        return SubmitOperationResult::EmptyOperation;
    }
    // 在复制前应用配置上限，避免交互输入驱动无界分配。
    if ( payload.size() > m_config.limits.maxOperationBytes ) {
        return SubmitOperationResult::OperationTooLarge;
    }
    // 身份和会话来自已规范化配置，序号只在接受成功后递增。
    EditRequest request;
    request.participantId  = m_config.participantId;
    request.sessionId      = m_config.sessionId;
    request.clientSequence = m_impl->m_commits.m_nextClientSequence;
    // span 仅在调用期间有效，进入队列或传输前复制到消息所有权。
    request.payload.assign(payload.begin(), payload.end());

    if ( m_config.isHost ) {
        // 房主本地操作也走相同有界请求队列，保持统一 revision 顺序。
        if ( !enqueueHostRequest(std::move(request)) ) {
            return SubmitOperationResult::QueueFull;
        }
    } else if ( !sendMessage(m_config.hostPeerId, request) ) {
        // 访客只向权威房主发送，失败时保留当前序号供调用方重试。
        return SubmitOperationResult::TransportUnavailable;
    }

    // 只有请求已进入房主队列或传输层后才消费本地序号。
    if ( acceptedClientSequence ) {
        *acceptedClientSequence = m_impl->m_commits.m_nextClientSequence;
    }
    ++m_impl->m_commits.m_nextClientSequence;
    return SubmitOperationResult::Accepted;
}

/// @brief 在房主验证历史补偿后立即分配修订并广播。
/// @param payload 已在后台按当前规范文档完成冲突校验的增量。
/// @param correction 原作者、原会话和原客户端序号及补偿方向。
/// @return 房主和负载有效时返回 Accepted。
/// @details 补偿必须像普通谱面编辑一样进入房主修订日志并广播给全部成员。
///         这里直接分配修订，避免已验证的旧文档补丁在待处理请求后面排队。
///         调用者需先比对 Peer 已应用修订与后台建议的 expectedRevision。
///         访客无法调用此入口，补偿也不能伪装成原成员的网络来源。
///
/// @par 身份协议
/// 外层 committed 使用房主身份表示权威提交；historyCorrection 中的
/// 三元组只表示被补偿的原始操作，供在线原作者同步本地动作栈。
/// 不能以显示名或短期 PeerId 定位，二者在离线后均可能变化。
///
/// @warning 房主 UI 低频入口，不在渲染循环中构造或广播修订。
SubmitOperationResult CollaborationPeer::commitHostCorrection(
    std::span<const std::uint8_t>  payload,
    CollaborationHistoryCorrection correction)
{
    if ( !m_valid || !m_config.isHost ) {
        return SubmitOperationResult::InvalidPeer;
    }
    if ( correction.clientSequence == 0 || correction.participantId.empty() ||
         correction.sessionId.empty() ||
         Config::normalizeCollaborationStableId(correction.participantId) !=
             correction.participantId ||
         Config::normalizeCollaborationStableId(correction.sessionId) !=
             correction.sessionId ) {
        return SubmitOperationResult::InvalidPeer;
    }
    if ( payload.empty() ) return SubmitOperationResult::EmptyOperation;
    if ( payload.size() > m_config.limits.maxOperationBytes ) {
        return SubmitOperationResult::OperationTooLarge;
    }
    if ( !m_impl->m_commits.m_pendingRequests.empty() ) {
        // 请求队列中已有尚未分配修订的编辑，交还调用方重新校验最新文档。
        return SubmitOperationResult::QueueFull;
    }
    // 此入口由房主 UI 独占，先立即提交再处理队列中的新访客请求，
    // 避免已通过旧文档冲突校验的补丁被随后分配的修订插队。
    CommittedOperation committed;
    committed.revision       = m_impl->m_commits.m_nextRevision++;
    committed.participantId  = m_config.participantId;
    committed.sessionId      = m_config.sessionId;
    committed.clientSequence = m_impl->m_commits.m_nextClientSequence++;
    committed.payload.assign(payload.begin(), payload.end());
    committed.historyCorrection = std::move(correction);
    // 先让房主自身收到相同修订，再记录重同步日志并广播其他成员。
    applyCommittedOperation(committed);
    // 补偿操作和常规编辑共享窗口，避免前者绕开修订补发预算。
    m_impl->m_commits.record(committed, m_config.limits.maxJournalOperations);
    broadcastCommittedOperation(committed);
    return SubmitOperationResult::Accepted;
}

/// @brief 校验并提交本地文字或图片聊天消息。
/// @param text 用户输入的单行 UTF-8 正文。
/// @param image 已由界面预检的附件，无图片时为空。
/// @return 接受、无效或传输失败结果。
/// @warning 仅在用户提交时编码有界负载，不读取本地图片文件。
SubmitChatMessageResult CollaborationPeer::submitChatMessage(
    std::string text, ByteBuffer image, std::uint64_t* publishedSequence)
{
    // 无效 Peer 不触发协议编码，保持聊天序号不变。
    if ( !m_valid ) return SubmitChatMessageResult::InvalidPeer;

    // 本地身份与当前待消费序号覆盖调用方不可控字段。
    CollaborationMessage message(CollaborationChatMessage{ m_config.peerId,
                                                           m_nextChatSequence,
                                                           std::move(text),
                                                           std::move(image) });
    // 复用正式编码器执行 UTF-8、控制字符和长度的完整校验。
    auto encoded =
        encodeCollaborationMessage(message, m_config.limits.maxOperationBytes);
    if ( !encoded ) return SubmitChatMessageResult::InvalidMessage;

    if ( m_config.isHost ) {
        // 房主消息复用统一的身份绑定、回调和广播语义。
        handleChatMessage(m_config.peerId,
                          std::get<CollaborationChatMessage>(message),
                          *encoded);
    } else if ( !m_transport->send(m_config.hostPeerId, *encoded) ) {
        // 发送失败时不消费序号，允许上层重试原消息。
        ++m_stats.sendFailures;
        return SubmitChatMessageResult::TransportUnavailable;
    }
    // 接受后递增，保证同一 Peer 的聊天序号单调。
    if ( publishedSequence ) *publishedSequence = m_nextChatSequence;
    ++m_nextChatSequence;
    return SubmitChatMessageResult::Accepted;
}

/// @brief 发布本地最新视口，并按房主星型拓扑转发。
/// @param viewport 不含可信 peerId 和 sequence 的本地视口值。
/// @return 输入有限且目标发送均成功时返回 true。
/// @warning 高频交互路径；禁止增加等待、文件 I/O 或全表排序。
bool CollaborationPeer::publishViewport(ParticipantViewport viewport)
{
    // 本地入口先拒绝所有非有限浮点值，范围细校验由协议编码器完成。
    if ( !m_valid || !std::isfinite(viewport.playbackTime) ||
         !std::isfinite(viewport.visualTime) ||
         !std::isfinite(viewport.visibleTimeStart) ||
         !std::isfinite(viewport.visibleTimeEnd) ||
         !std::isfinite(viewport.horizontalOffsetRatio) ) {
        return false;
    }

    // 路由身份和单调序号始终由 Peer 覆盖，调用方不能伪造。
    viewport.peerId   = m_config.peerId;
    viewport.sequence = m_impl->m_followPlayback.m_nextViewportSequence++;
    // 非 UI 发布者可省略采样时刻；产品入口提供实际快照采样时间。
    if ( viewport.sampledAt == 0.0 )
        viewport.sampledAt = playbackSteadySeconds();
    viewport.receivedAt = playbackSteadySeconds();
    m_impl->m_followPlayback.m_participantViewports.insert_or_assign(
        m_config.peerId, viewport);
    if ( m_config.isHost ) {
        // 房主向全部访客广播，并累计而不因单个失败停止其他发送。
        bool sent = true;
        for ( const PeerId participantId : m_participants ) {
            sent = sendMessage(participantId, viewport) && sent;
        }
        return sent;
    }
    // 访客只把视口发给房主，由房主验证来源并转发。
    return sendMessage(m_config.hostPeerId, viewport);
}

/// @brief 检查从指定来源添加目标边是否保持无环。
/// @param source 欲修改出边的在线参与者。
/// @param target 欲添加的直接目标，零表示移除该出边。
/// @return 目标链不会回到来源且所有端点在线时返回 true。
/// @details 检查图只包含房主已接受的边，不能把尚待确认的请求当成事实。
/// @warning UI 查询与低频请求路径；只访问最多八个在线成员，禁止等待。
bool CollaborationPeer::canFollowTarget(PeerId source, PeerId target) const
{
    // 取消只会减少边，任何缓存状态下都不会产生新的环。
    if ( target == 0 ) return true;
    if ( !m_valid || !m_participantIdentities.contains(source) ||
         !m_participantIdentities.contains(target) )
        return false;
    // 每个节点最多一条出边，因此沿目标链走到零即可证明不会闭环。
    // 八步仍未结束意味着命中异常已有环；保守拒绝，避免无限遍历。
    for ( std::size_t step = 0; step < MAX_COLLABORATION_PARTICIPANTS;
          ++step ) {
        if ( target == source ) return false;
        target = followTargetPeerId(target);
        if ( target == 0 ) return true;
    }
    return false;
}

/// @brief 检查当前本地跟随选择是否保持已确认图无环。
/// @param peerId 新目标；零值取消无需在线目标。
/// @return 返回本地镜像上的预检结果，房主收包时仍须重新检查。
/// @warning UI 每帧查询路径；禁止引入阻塞、锁或按谱面规模增长的工作。
bool CollaborationPeer::canFollowPeer(PeerId peerId) const
{
    return canFollowTarget(m_config.peerId, peerId);
}

/// @brief 查询在线参与者的权威直接目标，离线边永远不向调用方暴露。
/// @param peerId 来源成员的当前路由槽位。
/// @return 已确认在线直接目标；无边或任一端点离线时为零。
/// @warning UI 每帧查询路径；仅进行固定数量的哈希查询。
PeerId CollaborationPeer::followTargetPeerId(PeerId peerId) const
{
    // 同时验证来源和目标生命周期，不能把表内旧路由值暴露给画布。
    const auto found =
        m_impl->m_followPlayback.m_participantFollowTargets.find(peerId);
    return found != m_impl->m_followPlayback.m_participantFollowTargets.end() &&
                   m_participantIdentities.contains(peerId) &&
                   m_participantIdentities.contains(found->second)
               ? found->second
               : 0;
}

/// @brief 比较路由槽位与双身份，旧会话消息不能命中新连接。
/// @param peerId 需要验证的在线路由槽位。
/// @param participantId 消息声明的稳定参与者身份。
/// @param sessionId 消息声明的单次加入身份。
/// @return 两个身份均精确匹配当前槽位时返回 true。
bool CollaborationPeer::followIdentityMatches(
    PeerId peerId, const ParticipantId& participantId,
    const OperationSessionId& sessionId) const
{
    const auto identity = m_participantIdentities.find(peerId);
    // 传输发送者仍需另行验证，稳定身份不能代替端点认证。
    return identity != m_participantIdentities.end() &&
           identity->second.participantId == participantId &&
           identity->second.sessionId == sessionId;
}

/// @brief 用当前在线端点构造完整跟随状态，零目标明确留空目标身份。
/// @param source 已登记的来源；调用方先验证成员生命周期。
/// @param target 已登记目标或表示取消的零值。
/// @param sequence 请求序号，零仅用于无请求的权威快照。
/// @param accepted 是否接受该请求；拒绝时仍传回原权威目标。
/// @return 与当前身份表一致的完整状态值。
ParticipantFollowState CollaborationPeer::makeFollowState(
    PeerId source, PeerId target, std::uint64_t sequence, bool accepted) const
{
    const auto sourceIdentity = m_participantIdentities.find(source);
    // 调用者已校验来源；缺失时仍返回不可编码空值，不用抛异常索引。
    if ( sourceIdentity == m_participantIdentities.end() ) return {};
    const auto&            identity = sourceIdentity->second;
    ParticipantFollowState result{ .peerId          = source,
                                   .targetPeerId    = target,
                                   .requestSequence = sequence,
                                   .participantId   = identity.participantId,
                                   .sessionId       = identity.sessionId,
                                   .accepted        = accepted };
    if ( target != 0 ) {
        // 身份随状态复制，后续移除成员也不能改变这份确认的含义。
        const auto targetIdentity = m_participantIdentities.find(target);
        // 同线程状态正常不会消失，防御分支仍保持显式失败值语义。
        if ( targetIdentity == m_participantIdentities.end() ) return {};
        result.targetParticipantId = targetIdentity->second.participantId;
        result.targetSessionId     = targetIdentity->second.sessionId;
    }
    return result;
}

/// @brief 提交本地跟随请求；访客在等待期间暂停旧边且不提前启用新边。
/// @param peerId 在线直接目标或取消标识零。
/// @return 请求通过本地预检且进入权威处理或发送队列时返回 true。
/// @details 请求序号只属于当前 Peer 生命周期，不随文档 revision 增长。
bool CollaborationPeer::requestFollowPeer(PeerId peerId)
{
    if ( !m_valid || !canFollowPeer(peerId) ) return false;
    const auto request =
        makeFollowState(m_config.peerId,
                        peerId,
                        m_impl->m_followPlayback.m_nextFollowRequestSequence++);
    // 只有成功入发送队列才暂停旧边，失败保留此前仍有效的选择。
    if ( !m_config.isHost && !sendMessage(m_config.hostPeerId, request) )
        return false;
    // 只保留最新意图的结果；旧确认仍可更新权威图，不能完成新的等待。
    // 旧确认已不代表最新用户意图，必须在新请求提交时清除。
    // 新请求发送成功后替代旧选择，旧确认不能污染新目标状态。
    m_impl->m_followPlayback.m_followConfirmation.reset();
    m_impl->m_followPlayback.m_pendingFollowRequestSequence =
        request.requestSequence;
    m_impl->m_followPlayback.m_pendingFollowRequest = request;
    if ( m_config.isHost ) {
        // 房主本地操作与访客收包共用同一串行校验和确认快照入口。
        handleParticipantFollowState(m_config.peerId, request);
        return followTargetPeerId(m_config.peerId) == peerId;
    }
    return true;
}

/// @brief 查询最新请求是否尚未收到房主的对应确认。
/// @return 只有最新一次成功发送的请求尚未回应时返回 true。
/// @warning UI 每帧查询路径；只读取同线程维护的序号，不等待网络。
bool CollaborationPeer::followRequestPending() const
{
    return m_impl->m_followPlayback.m_pendingFollowRequestSequence != 0;
}

/// @brief 返回 UI 最新选择，等待期间仍可显示停止按钮。
/// @return 待确认在线目标或已确认目标；取消或目标已换会话时为零。
/// @warning UI 每帧读取；仅访问当前线程状态和固定数量身份索引。
PeerId CollaborationPeer::selectedFollowPeerId() const
{
    if ( !followRequestPending() ) return followTargetPeerId(m_config.peerId);
    // 只展示最新请求，旧确认即使先到也不能把停止入口切回旧目标。
    // 展示目标也检查加入会话，防止停止按钮误关联到新占位者。
    const auto& request = m_impl->m_followPlayback.m_pendingFollowRequest;
    return request && followIdentityMatches(request->targetPeerId,
                                            request->targetParticipantId,
                                            request->targetSessionId)
               ? request->targetPeerId
               : 0;
}

/// @brief 返回实际有效的跟随目标，等待期间把旧边从有效图暂时移除。
/// @return 最新请求尚待确认时为零，其余情况返回权威直接目标。
/// @warning UI 每帧读取；不改变权威图，不等待跨客户端的确认进度。
PeerId CollaborationPeer::followedPeerId() const
{
    // 各客户端可能只消费了权威日志的不同前缀；先停旧边避免形成临时反馈环。
    return followRequestPending() ? 0 : followTargetPeerId(m_config.peerId);
}

/// @brief 消费请求匹配时保存的身份快照，不能根据当前图重建确认。
/// @return 最新匹配确认或空值；被消费后不重复返回。
/// @warning 房间每帧调用；无结果时只检查 optional，不做分配或等待。
std::optional<ParticipantFollowState> CollaborationPeer::popFollowConfirmation()
{
    // 移动有界身份字符串；清理图时不会修改已经匹配的确认结果。
    // UI 只消费一次确认，即使同一轮还收到同槽位离开事件。
    return std::exchange(m_impl->m_followPlayback.m_followConfirmation,
                         std::nullopt);
}

/// @brief 串行验证跟随请求，或应用来自房主的完整权威边。
/// @param senderId 由可靠传输提供的真实直接发送者。
/// @param follow 请求方向携带意图，房主方向携带已经确认的目标。
/// @details 来源双身份检查必须先于请求水位更新，目标过期仍消耗合法来源的意图。
/// @warning 低频选择消息路径；最多检查八人图，禁止等待其它线程。
void CollaborationPeer::handleParticipantFollowState(
    PeerId senderId, const ParticipantFollowState& follow)
{
    if ( m_config.isHost ) {
        if ( senderId != follow.peerId || follow.requestSequence == 0 ||
             !follow.accepted ||
             (senderId != m_config.peerId &&
              !m_participants.contains(senderId)) ||
             !followIdentityMatches(
                 follow.peerId, follow.participantId, follow.sessionId) ) {
            // 旧来源会话不得回复给占据同一槽位的新会话，也不能推进其水位。
            ++m_stats.invalidMessages;
            return;
        }
        // 来源验证先完成，目标缺失随后才作为正常生命周期竞争处理。
        // 旧来源包不能借目标过期触发回复，更不能影响新来源等待的序号。
        const bool targetMatches =
            follow.targetPeerId == 0
                ? follow.targetParticipantId.empty() &&
                      follow.targetSessionId.empty()
                : followIdentityMatches(follow.targetPeerId,
                                        follow.targetParticipantId,
                                        follow.targetSessionId);
        // 水位属于已验证的来源会话，退房时会与其图状态一起清理。
        // 目标过期被拒绝也要消耗意图序号，避免旧包在以后重新生效。
        auto& sequence =
            m_impl->m_followPlayback.m_lastFollowRequestSequence[senderId];
        if ( follow.requestSequence <= sequence ) return;
        // 来源双身份验证后即可消费意图序号；目标过期或闭环拒绝也不能被旧包回滚。
        sequence = follow.requestSequence;
        // 目标刚离开或重连属于正常竞争，拒绝回应但不记为伪造消息。
        const bool accepted =
            targetMatches &&
            canFollowTarget(follow.peerId, follow.targetPeerId);
        if ( accepted ) {
            // 先改权威图，后续同轮请求看到最新已确认边，不能同时闭环。
            if ( follow.targetPeerId == 0 )
                m_impl->m_followPlayback.m_participantFollowTargets.erase(
                    follow.peerId);
            else
                m_impl->m_followPlayback.m_participantFollowTargets
                    .insert_or_assign(follow.peerId, follow.targetPeerId);
        }
        // 确认复制当时目标双身份与接受结果，不引用后续可变身份表。
        // 本次更新内随后发生的退房只改图，不能改变这份确认的含义。
        const auto confirmed =
            makeFollowState(follow.peerId,
                            followTargetPeerId(follow.peerId),
                            follow.requestSequence,
                            accepted);
        // 房主本地操作也产生确认快照，Room 不需要按角色猜测恢复意图。
        if ( senderId == m_config.peerId ) {
            m_impl->m_followPlayback.m_followConfirmation           = confirmed;
            m_impl->m_followPlayback.m_pendingFollowRequestSequence = 0;
            m_impl->m_followPlayback.m_pendingFollowRequest.reset();
        }
        if ( !accepted ) {
            // 目标已换会话或闭环时，明确回复原权威边与拒绝结果。
            if ( senderId != m_config.peerId )
                static_cast<void>(sendMessage(senderId, confirmed));
            return;
        }
        for ( const PeerId participant : m_participants )
            static_cast<void>(sendMessage(participant, confirmed));
        return;
    }
    const bool targetMatches =
        follow.targetPeerId == 0
            ? follow.targetParticipantId.empty() &&
                  follow.targetSessionId.empty()
            : followIdentityMatches(follow.targetPeerId,
                                    follow.targetParticipantId,
                                    follow.targetSessionId);
    if ( senderId != m_config.hostPeerId ||
         !followIdentityMatches(
             follow.peerId, follow.participantId, follow.sessionId) ||
         !targetMatches ||
         !canFollowTarget(follow.peerId, follow.targetPeerId) ) {
        // 即使来源是房主，也拒绝已退役端点的过期状态快照。
        ++m_stats.invalidMessages;
        return;
    }
    if ( follow.targetPeerId == 0 )
        m_impl->m_followPlayback.m_participantFollowTargets.erase(
            follow.peerId);
    else
        m_impl->m_followPlayback.m_participantFollowTargets.insert_or_assign(
            follow.peerId, follow.targetPeerId);
    // 零序号清理不能匹配本地待确认请求。
    // 较早回复也不能完成最新请求，避免覆盖快速取消或换目标。
    if ( follow.peerId == m_config.peerId &&
         m_impl->m_followPlayback.m_pendingFollowRequestSequence != 0 &&
         follow.requestSequence ==
             m_impl->m_followPlayback.m_pendingFollowRequestSequence ) {
        // 在确认生效瞬间保存身份；本轮后续退房清理不能抹掉恢复目标。
        m_impl->m_followPlayback.m_followConfirmation           = follow;
        m_impl->m_followPlayback.m_pendingFollowRequestSequence = 0;
        m_impl->m_followPlayback.m_pendingFollowRequest.reset();
    }
}

/// @brief 清理退房成员的全部相关边，防止旧路由槽位污染新会话。
/// @param peerId 已经退出成员广播集合的路由槽位。
/// @details 稳定身份恢复由 Room 重新提交请求，不能直接复活旧边。
/// @warning 成员生命周期低频路径；最多处理八条边，不触碰文档实体。
void CollaborationPeer::clearParticipantFollowState(PeerId peerId)
{
    // 来源的离开通知将使所有镜像删除出边；入边额外发送明确取消状态。
    m_impl->m_followPlayback.m_participantFollowTargets.erase(peerId);
    for ( auto iterator =
              m_impl->m_followPlayback.m_participantFollowTargets.begin();
          iterator !=
          m_impl->m_followPlayback.m_participantFollowTargets.end(); ) {
        if ( iterator->second != peerId ) {
            ++iterator;
            continue;
        }
        const PeerId source = iterator->first;
        iterator =
            m_impl->m_followPlayback.m_participantFollowTargets.erase(iterator);
        // 只有房主发权威清理；访客收到离开通知也执行相同幂等清理。
        if ( m_config.isHost ) {
            for ( const PeerId participant : m_participants )
                static_cast<void>(
                    sendMessage(participant, makeFollowState(source, 0, 0)));
        }
    }
}

/// @brief 按角色白名单发送已经由资源状态机构造的消息。
/// @param recipientId 资源消息目标。
/// @param message 允许的清单、请求或分块变体。
/// @return 角色、目标、类型、编码与发送均通过时返回 true。
/// @warning 资源后台路径调用，函数本身不执行文件 I/O。
bool CollaborationPeer::sendResourceMessage(PeerId recipientId,
                                            const CollaborationMessage& message)
{
    if ( !m_valid ) return false;
    if ( m_config.isHost ) {
        // 房主只能向已登记访客发送清单或资源分块。
        if ( !m_participants.contains(recipientId) ||
             (!std::holds_alternative<ResourceManifest>(message) &&
              !std::holds_alternative<ResourceChunk>(message)) ) {
            return false;
        }
    } else if ( recipientId != m_config.hostPeerId ||
                !std::holds_alternative<ResourceRequest>(message) ) {
        // 访客只能向房主发送资源请求，不能伪造清单或分块。
        return false;
    }
    return sendMessage(recipientId, message);
}

/// @brief 有界接收消息并在房主端有界提交待处理请求。
/// @warning 每次逻辑 update 调用；禁止等待、文件系统访问和无界容器遍历。
void CollaborationPeer::update()
{
    // 无效构造对象保持完全惰性，不访问空传输端点。
    if ( !m_valid ) {
        return;
    }

    // 每轮最多消费配置数量的传输包，限制网络洪泛占用逻辑帧。
    for ( std::size_t index = 0; index < m_config.limits.maxMessagesPerUpdate;
          ++index ) {
        TransportPacket packet;
        // 非阻塞传输无可用消息时立即结束本轮。
        if ( !m_transport->receive(packet) ) {
            break;
        }
        // 线协议解析在分派前应用统一操作负载上限。
        auto message = decodeCollaborationMessage(
            packet.payload, m_config.limits.maxOperationBytes);
        if ( !message.has_value() ) {
            // 无效消息只累计诊断并丢弃，不改变房间状态。
            ++m_stats.invalidMessages;
            continue;
        }
        // 分派器再根据当前角色和真实 senderId 验证消息方向。
        // payload 借用范围止于本轮处理，只有已验证的聊天沿同一帧立即转发。
        handleMessage(packet.senderId, message.value(), packet.payload);
    }

    if ( m_config.isHost ) {
        // 房主在接收完成后提交有界请求，形成确定的本轮全局顺序。
        processHostRequests();
    }
}

/// @brief 将已验证编辑请求加入房主有界队列。
/// @param request 拥有负载的请求值。
/// @return 队列尚有容量时返回 true。
bool CollaborationPeer::enqueueHostRequest(EditRequest request)
{
    // 队列只由逻辑线程访问，不需要锁或跨线程所有权同步。
    // 入队前检查硬上限，避免接收速度超过处理速度时无界增长。
    if ( m_impl->m_commits.m_pendingRequests.size() >=
         m_config.limits.maxPendingRequests ) {
        return false;
    }
    // 移动负载所有权，避免大型操作额外复制。
    m_impl->m_commits.m_pendingRequests.push_back(std::move(request));
    return true;
}

/// @brief 根据本地角色和传输确认的发送者分派消息。
/// @param senderId 不能由消息负载伪造的直接发送方。
/// @param message 已通过线协议解码的类型安全消息。
void CollaborationPeer::handleMessage(PeerId                        senderId,
                                      const CollaborationMessage&   message,
                                      std::span<const std::uint8_t> frame)
{
    // 跟随状态按角色区分请求和确认，不能落入普通视口转发路径。
    if ( const auto* follow = std::get_if<ParticipantFollowState>(&message) ) {
        handleParticipantFollowState(senderId, *follow);
        return;
    }
    // 时钟探测有独立的源与目标校验，房主和访客复用同一个中继处理器。
    if ( const auto* probe = std::get_if<PlaybackClockProbe>(&message) ) {
        handlePlaybackClockProbe(senderId, *probe);
        return;
    }
    // 分派过程不复制消息变体，可变负载仅在后续入队时按需复制。
    if ( m_config.isHost ) {
        // 房主只接受请求、确认、补发、视口、聊天和访客资源请求。
        if ( const auto* request = std::get_if<EditRequest>(&message) ) {
            handleEditRequest(senderId, *request);
        } else if ( const auto* ack = std::get_if<RevisionAck>(&message) ) {
            handleRevisionAck(senderId, *ack);
        } else if ( const auto* resync =
                        std::get_if<ResyncRequest>(&message) ) {
            handleResyncRequest(senderId, *resync);
        } else if ( const auto* viewport =
                        std::get_if<ParticipantViewport>(&message) ) {
            handleParticipantViewport(senderId, *viewport);
            // 房主处理器负责把最新视口继续广播给其他访客。
        } else if ( const auto* chat =
                        std::get_if<CollaborationChatMessage>(&message) ) {
            handleChatMessage(senderId, *chat, frame);
            // 房主处理器在去重后统一触发聊天回调与广播。
        } else if ( std::holds_alternative<ResourceRequest>(message) &&
                    m_participants.contains(senderId) && m_resourceCallback ) {
            // 资源请求必须来自已登记访客且产品层已安装处理回调。
            m_resourceCallback(senderId, message);
        } else {
            // 方向错误、未知参与者或缺少必需回调均计为无效消息。
            ++m_stats.invalidMessages;
        }
        return;
    }

    // 访客只接受房主提交、成员状态、快照和房主资源数据。
    if ( const auto* committed = std::get_if<CommittedOperation>(&message) ) {
        // 访客提交应用器会验证房主来源与连续 revision。
        handleCommittedOperation(senderId, *committed);
    } else if ( const auto* identity =
                    std::get_if<ParticipantIdentity>(&message) ) {
        handleParticipantIdentity(senderId, *identity);
    } else if ( const auto* participantLeft =
                    std::get_if<ParticipantLeft>(&message) ) {
        handleParticipantLeft(senderId, *participantLeft);
    } else if ( const auto* snapshot = std::get_if<StateSnapshot>(&message) ) {
        // 快照仅用于日志不足时直接追平，不进入普通增量队列。
        handleStateSnapshot(senderId, *snapshot);
    } else if ( const auto* viewport =
                    std::get_if<ParticipantViewport>(&message) ) {
        handleParticipantViewport(senderId, *viewport);
    } else if ( const auto* chat =
                    std::get_if<CollaborationChatMessage>(&message) ) {
        handleChatMessage(senderId, *chat, frame);
    } else if ( const auto* permissions =
                    std::get_if<ParticipantPermissions>(&message) ) {
        handleParticipantPermissions(senderId, *permissions);
    } else if ( (std::holds_alternative<ResourceManifest>(message) ||
                 std::holds_alternative<ResourceChunk>(message)) &&
                senderId == m_config.hostPeerId && m_resourceCallback ) {
        // 清单与分块必须直接来自权威房主，随后交给资源同步器。
        m_resourceCallback(senderId, message);
    } else {
        // 访客收到请求类消息或非房主资源消息时丢弃并计数。
        ++m_stats.invalidMessages;
    }
}

/// @brief 房主核对传输身份与稳定身份后接收编辑请求。
/// @param senderId 传输层确认的访客 PeerId。
/// @param request 待进入权威队列的请求。
void CollaborationPeer::handleEditRequest(PeerId             senderId,
                                          const EditRequest& request)
{
    // 本函数不执行权限检查；授权留到队列出队，保持统一请求顺序。
    // senderId 必须同时存在于访客集合和权威身份表。
    const auto identity = m_participantIdentities.find(senderId);
    if ( m_participants.find(senderId) == m_participants.end() ||
         identity == m_participantIdentities.end() ||
         request.participantId != identity->second.participantId ||
         request.sessionId != identity->second.sessionId ||
         request.clientSequence == 0 || request.payload.empty() ||
         request.payload.size() > m_config.limits.maxOperationBytes ) {
        // 负载身份不匹配可防止访客冒用另一会话的去重序号。
        ++m_stats.invalidMessages;
        return;
    }
    // 队列满是有效请求的容量丢弃，与协议无效消息分开统计。
    if ( !enqueueHostRequest(request) ) {
        ++m_stats.droppedRequests;
    }
}

/// @brief 访客只按连续修订应用房主提交，并在缺口时请求补发。
/// @param senderId 直接发送方。
/// @param committed 待验证的权威提交。
void CollaborationPeer::handleCommittedOperation(
    PeerId senderId, const CommittedOperation& committed)
{
    // 接收路径不缓存未来提交，可靠补发负责按连续顺序重新送达。
    // 来源、修订、稳定身份、序号和非空负载构成提交基本合法性。
    if ( senderId != m_config.hostPeerId || committed.revision == 0 ||
         Config::normalizeCollaborationStableId(committed.participantId) !=
             committed.participantId ||
         Config::normalizeCollaborationStableId(committed.sessionId) !=
             committed.sessionId ||
         committed.clientSequence == 0 || committed.payload.empty() ) {
        ++m_stats.invalidMessages;
        return;
    }
    // 已应用或更旧提交属于可靠重传重复，不再次调用业务回调。
    if ( committed.revision <= m_impl->m_commits.m_appliedRevision ) {
        ++m_stats.duplicateCommits;
        return;
    }
    // 观察到未来修订时不缓存乱序操作，只请求从当前下一版补发。
    if ( committed.revision != m_impl->m_commits.m_appliedRevision + 1 ) {
        requestResync(committed.revision);
        return;
    }

    // 唯一连续提交先更新本地模型与修订水位。
    applyCommittedOperation(committed);
    // 追到触发缺口时观察的目标修订后结束当前补发抑制窗口。
    // 同一缺口只发送一次补发请求，直到已知目标修订再次前移。
    if ( m_impl->m_commits.m_resyncTargetRevision.has_value() &&
         m_impl->m_commits.m_appliedRevision >=
             m_impl->m_commits.m_resyncTargetRevision.value() ) {
        m_impl->m_commits.m_resyncTargetRevision.reset();
    }
    // 每次连续应用后向房主确认最新水位。
    sendRevisionAck();
}

/// @brief 房主单调更新访客已确认的连续修订水位。
/// @param senderId 发送确认的访客。
/// @param ack 访客当前已应用修订。
void CollaborationPeer::handleRevisionAck(PeerId             senderId,
                                          const RevisionAck& ack)
{
    // Ack 仅用于诊断和后续清理策略，不影响当前 appliedRevision。
    // 只接受在线访客且不能确认房主尚未提交的未来修订。
    const auto participantIt = m_participants.find(senderId);
    if ( participantIt == m_participants.end() ||
         ack.revision > m_impl->m_commits.m_appliedRevision ) {
        ++m_stats.invalidMessages;
        return;
    }
    // 迟到 Ack 不得降低已有确认水位。
    // 确认水位属于补发状态并与访客槽位同寿命，退房会移除对应记录。
    auto& acknowledged = m_impl->m_commits.m_lastAcknowledgedRevision[senderId];
    acknowledged       = std::max(acknowledged, ack.revision);
}

/// @brief 房主从有界日志补发访客缺失修订或回退到完整快照。
/// @param senderId 请求补发的访客。
/// @param request 从哪一修订开始补发。
void CollaborationPeer::handleResyncRequest(PeerId               senderId,
                                            const ResyncRequest& request)
{
    // 补发只读取有界日志，不修改房主自身修订水位。
    // 起点必须处于 [1, applied+1]，且请求方仍在房间内。
    if ( m_participants.find(senderId) == m_participants.end() ||
         request.fromRevision == 0 ||
         request.fromRevision > m_impl->m_commits.m_appliedRevision + 1 ) {
        ++m_stats.invalidMessages;
        return;
    }
    // applied+1 表示访客已经追平，无需发送任何历史数据。
    if ( request.fromRevision == m_impl->m_commits.m_appliedRevision + 1 ) {
        return;
    }
    // 日志为空或起点早于最老保留项时无法增量补发。
    // 日志只记录连续提交，窗口外的起点需要一个独立完整恢复点。
    if ( m_impl->m_commits.m_journal.empty() ||
         request.fromRevision < m_impl->m_commits.m_journal.front().revision ) {
        ++m_stats.resyncUnavailable;
        if ( m_impl->m_commits.m_stateSnapshot ) {
            // 有快照时发送最近恢复点，让访客直接跳过已淘汰日志。
            static_cast<void>(
                sendMessage(senderId, *m_impl->m_commits.m_stateSnapshot));
        }
        return;
    }

    // 日志按 revision 排序，向请求方发送起点及之后全部保留操作。
    for ( const auto& committed : m_impl->m_commits.m_journal ) {
        if ( committed.revision >= request.fromRevision ) {
            // 保留日志顺序逐条发送，使访客能继续执行连续性检查。
            static_cast<void>(sendMessage(senderId, committed));
        }
    }
}

/// @brief 访客接受房主广播并维护稳定身份镜像。
/// @param senderId 必须为权威房主。
/// @param identity 待校验参与者身份。
void CollaborationPeer::handleParticipantIdentity(
    PeerId senderId, const ParticipantIdentity& identity)
{
    // 身份表包含本地、房主和所有已知访客，是后续权限/聊天校验基础。
    // 所有文本字段重新规范化，防止绕过本地身份唯一表示。
    const auto creator = Config::normalizeCreatorIdentity(identity.creator);
    const auto participantId =
        Config::normalizeCollaborationStableId(identity.participantId);
    const auto sessionId =
        Config::normalizeCollaborationStableId(identity.sessionId);
    // 本地自身身份若被广播，必须与构造配置完全一致。
    if ( senderId != m_config.hostPeerId || identity.peerId == 0 ||
         participantId.empty() || sessionId.empty() || creator.empty() ||
         (identity.peerId == m_config.peerId &&
          (participantId != m_config.participantId ||
           sessionId != m_config.sessionId || creator != m_config.creator)) ) {
        ++m_stats.invalidMessages;
        return;
    }
    // 不同 PeerId 不能共享 ParticipantId 或 SessionId。
    const bool stableIdentityConflict =
        std::any_of(m_participantIdentities.begin(),
                    m_participantIdentities.end(),
                    [&identity, &participantId, &sessionId](const auto& entry) {
                        return entry.first != identity.peerId &&
                               (entry.second.participantId == participantId ||
                                entry.second.sessionId == sessionId);
                    });
    if ( stableIdentityConflict ) {
        ++m_stats.invalidMessages;
        return;
    }
    // 同一 PeerId 的更新按房主权威值整体替换。
    m_participantIdentities.insert_or_assign(
        identity.peerId,
        ParticipantIdentity{
            identity.peerId, participantId, sessionId, creator });
}

/// @brief 访客根据房主通知删除参与者的临时状态。
/// @param senderId 通知直接发送方。
/// @param participantLeft 待删除的 PeerId。
void CollaborationPeer::handleParticipantLeft(
    PeerId senderId, const ParticipantLeft& participantLeft)
{
    // 未知 PeerId 的合法房主通知仍可幂等清理各镜像表。
    // 只能由房主移除其他访客，不能通过消息移除房主或当前本地 Peer。
    if ( senderId != m_config.hostPeerId || participantLeft.peerId == 0 ||
         participantLeft.peerId == m_config.hostPeerId ||
         participantLeft.peerId == m_config.peerId ) {
        ++m_stats.invalidMessages;
        return;
    }
    // 跟随图先清除入边和出边，不能让新身份复用旧路由关系。
    clearParticipantFollowState(participantLeft.peerId);
    // 身份、视口、聊天水位和权限共享同一 PeerId 生命周期。
    m_participantIdentities.erase(participantLeft.peerId);
    m_impl->m_followPlayback.m_participantViewports.erase(
        participantLeft.peerId);
    if ( m_impl->m_followPlayback.m_playbackClockPeer ==
         participantLeft.peerId )
        probePlaybackClock(0);
    m_lastChatSequence.erase(participantLeft.peerId);
    m_participantPermissions.erase(participantLeft.peerId);
    // 访客不维护 m_participants 或请求队列，因此无需额外清理。
}

/// @brief 访客接受房主发布的完整参与者权限掩码。
/// @param senderId 必须为权威房主。
/// @param permissions 目标 PeerId 与完整权限集合。
void CollaborationPeer::handleParticipantPermissions(
    PeerId senderId, const ParticipantPermissions& permissions)
{
    // 权限消息只改变镜像掩码，不 retroactively 应用或撤销旧操作。
    // 目标必须已有身份，掩码只能含已知位，房主权限不可被收窄。
    if ( senderId != m_config.hostPeerId || permissions.peerId == 0 ||
         !m_participantIdentities.contains(permissions.peerId) ||
         !isCollaborationPermissionMaskValid(permissions.permissions) ||
         (permissions.peerId == m_config.hostPeerId &&
          permissions.permissions != COLLABORATION_PERMISSION_ALL) ) {
        ++m_stats.invalidMessages;
        return;
    }
    // 完整快照按 PeerId 插入或替换，不执行增量位运算。
    m_participantPermissions.insert_or_assign(permissions.peerId,
                                              permissions.permissions);
}

/// @brief 验证并收敛最新视口，再由房主转发给其他访客。
/// @param senderId 直接发送方。
/// @param viewport 声明原始发布者和序号的视口状态。
/// @warning 高频消息路径；只做固定校验、哈希查找和有界参与者广播。
void CollaborationPeer::handleParticipantViewport(
    PeerId senderId, const ParticipantViewport& viewport)
{
    // 视口状态与谱面 revision 解耦，只按每个发布者自己的 sequence 收敛。
    // 协议编码器已做范围检查，此处再次拒绝非有限值保护直接调用边界。
    const bool valuesValid = viewport.peerId != 0 && viewport.sequence != 0 &&
                             std::isfinite(viewport.playbackTime) &&
                             std::isfinite(viewport.visualTime) &&
                             std::isfinite(viewport.visibleTimeStart) &&
                             std::isfinite(viewport.visibleTimeEnd) &&
                             std::isfinite(viewport.horizontalOffsetRatio);
    if ( !valuesValid ) {
        ++m_stats.invalidMessages;
        return;
    }

    if ( m_config.isHost ) {
        // 访客只能发布自己的视口，senderId 与 payload peerId 必须一致。
        if ( !m_participants.contains(senderId) ||
             viewport.peerId != senderId ) {
            ++m_stats.invalidMessages;
            return;
        }
    } else if ( senderId != m_config.hostPeerId ||
                !m_participantIdentities.contains(viewport.peerId) ||
                viewport.peerId == m_config.peerId ) {
        // 访客只接受房主转发的其他已知成员视口。
        ++m_stats.invalidMessages;
        return;
    }

    // 每名参与者只接受严格更大的序号，迟到和重复状态静默丢弃。
    const auto existing =
        m_impl->m_followPlayback.m_participantViewports.find(viewport.peerId);
    if ( existing != m_impl->m_followPlayback.m_participantViewports.end() &&
         viewport.sequence <= existing->second.sequence ) {
        return;
    }
    // 最新状态整体替换，避免历史视口队列增长。
    ParticipantViewport received = viewport;
    // 此时间属于当前接收端，绝不能替换原始 sampledAt 后转发。
    received.receivedAt = playbackSteadySeconds();
    // 仅状态边界进入队列；普通连续播放位置仍只保留最新值。
    // 先比较旧缓存再替换，连续收到播放、暂停、播放也能保留全部边界。
    if ( viewport.peerId == m_impl->m_followPlayback.m_playbackClockPeer &&
         (existing == m_impl->m_followPlayback.m_participantViewports.end() ||
          existing->second.playing != viewport.playing ||
          existing->second.playbackRate != viewport.playbackRate) ) {
        // 三十二次未消费切换说明接收端长期未推进，保留最近状态限制内存。
        if ( m_impl->m_followPlayback.m_playbackTransitions.size() == 32U )
            m_impl->m_followPlayback.m_playbackTransitions.pop_front();
        m_impl->m_followPlayback.m_playbackTransitions.push_back(received);
    }
    m_impl->m_followPlayback.m_participantViewports.insert_or_assign(
        viewport.peerId, received);

    if ( m_config.isHost ) {
        // 房主转发给除原发送方外的所有访客，避免无意义回显。
        for ( const PeerId participantId : m_participants ) {
            if ( participantId != senderId ) {
                static_cast<void>(sendMessage(participantId, viewport));
            }
        }
    }
}

/// @brief 校验聊天来源与序号，通知产品层并由房主广播。
/// @param senderId 直接发送方。
/// @param chat 声明原始发送者、序号和正文的已验证消息。
/// @param frame 对应完整线协议帧，可靠传输立即复制数据。
void CollaborationPeer::handleChatMessage(PeerId senderId,
                                          const CollaborationChatMessage& chat,
                                          std::span<const std::uint8_t>   frame)
{
    // 聊天正文已由线协议验证，本层只验证拓扑来源和去重水位。
    // 房主可处理自身或在线访客消息；访客只接受房主转发。
    const bool senderValid =
        m_config.isHost
            ? (senderId == m_config.peerId || m_participants.contains(senderId))
            : senderId == m_config.hostPeerId;
    if ( !senderValid || (m_config.isHost && chat.peerId != senderId) ||
         !m_participantIdentities.contains(chat.peerId) ) {
        // 房主要求 payload 身份等于传输发送方，阻止冒用他人聊天身份。
        ++m_stats.invalidMessages;
        return;
    }

    // 序号水位按原始 chat.peerId 跟踪，可靠重传不重复展示。
    const auto lastSequence = m_lastChatSequence.find(chat.peerId);
    if ( lastSequence != m_lastChatSequence.end() &&
         chat.sequence <= lastSequence->second ) {
        ++m_stats.duplicateChatMessages;
        return;
    }
    // 在调用 UI 回调前更新水位，重入路径也不会重复接受同一消息。
    m_lastChatSequence.insert_or_assign(chat.peerId, chat.sequence);
    if ( m_chatCallback ) m_chatCallback(chat);
    // 回调按同步逻辑线程执行，不跨线程保留 chat 引用。

    if ( m_config.isHost ) {
        // 广播包括原发送访客，使其也以房主权威顺序显示消息。
        for ( const PeerId participantId : m_participants ) {
            // 转发原始可信帧，图片不因访客数量而重复分配或编码。
            if ( !m_transport->send(participantId, frame) )
                ++m_stats.sendFailures;
        }
    }
}

/// @brief 访客用房主完整快照跳过无法补齐的日志缺口。
/// @param senderId 必须为权威房主。
/// @param snapshot 非回退修订与完整文档负载。
void CollaborationPeer::handleStateSnapshot(PeerId               senderId,
                                            const StateSnapshot& snapshot)
{
    // 快照应用会跃迁 appliedRevision，因此必须保证不低于当前水位。
    // 快照必须来自房主、非空、受限且不能回退已应用修订。
    if ( senderId != m_config.hostPeerId || snapshot.revision == 0 ||
         snapshot.payload.empty() ||
         snapshot.payload.size() > m_config.limits.maxOperationBytes ||
         snapshot.revision < m_impl->m_commits.m_appliedRevision ) {
        ++m_stats.invalidMessages;
        return;
    }
    // 相同修订已在本地体现，重复快照无需再次应用或确认。
    if ( snapshot.revision == m_impl->m_commits.m_appliedRevision ) return;

    // 复用提交应用回调承载完整负载，并以快照修订直接推进水位。
    CommittedOperation committed;
    committed.revision      = snapshot.revision;
    const auto hostIdentity = m_participantIdentities.find(m_config.hostPeerId);
    if ( hostIdentity == m_participantIdentities.end() ) {
        // 缺少房主稳定身份时无法构造可追踪的提交来源。
        ++m_stats.invalidMessages;
        return;
    }
    // 快照归因于房主身份，clientSequence 使用修订号构造稳定非零值。
    committed.participantId  = hostIdentity->second.participantId;
    committed.sessionId      = hostIdentity->second.sessionId;
    committed.clientSequence = snapshot.revision;
    committed.payload        = snapshot.payload;
    // 应用成功语义由回调负责，状态机随后结束补发并确认新水位。
    applyCommittedOperation(committed);
    m_impl->m_commits.m_resyncTargetRevision.reset();
    sendRevisionAck();
}

/// @brief 房主有界去重、授权并为请求分配全局修订号。
/// @warning 每次逻辑 update 调用；最多处理 maxRequestsPerUpdate 个请求。
void CollaborationPeer::processHostRequests()
{
    // 队列顺序就是房主全局排序输入，不执行额外排序或全表扫描。
    // 双重条件同时限制单帧工作量并在队列提前耗尽时结束。
    for ( std::size_t index = 0; index < m_config.limits.maxRequestsPerUpdate &&
                                 !m_impl->m_commits.m_pendingRequests.empty();
          ++index ) {
        // 先移动队首再弹出，后续所有分支都消费该请求一次。
        EditRequest request =
            std::move(m_impl->m_commits.m_pendingRequests.front());
        m_impl->m_commits.m_pendingRequests.pop_front();

        // 去重键使用 SessionId，重连后的新会话可从序号一重新开始。
        auto& lastSequence =
            m_impl->m_commits.m_lastAcceptedSequence[request.sessionId];
        if ( request.clientSequence <= lastSequence ) {
            // 重复或倒序请求不分配 revision，也不调用业务授权。
            ++m_stats.duplicateRequests;
            continue;
        }
        // 先推进去重水位，即使请求越权也不能用同序号重复尝试。
        lastSequence = request.clientSequence;

        // 权限与产品层细分授权在 revision 分配前执行，拒绝不产生缺口。
        if ( !isEditRequestAuthorized(request) ) {
            ++m_stats.unauthorizedEditRequests;
            continue;
        }

        // 仅授权请求获得下一个连续全房间 revision。
        CommittedOperation committed;
        committed.revision       = m_impl->m_commits.m_nextRevision++;
        committed.participantId  = request.participantId;
        committed.sessionId      = request.sessionId;
        committed.clientSequence = request.clientSequence;
        // 移动操作负载进入提交，待处理请求不再保留副本。
        committed.payload = std::move(request.payload);

        // 房主先在本地应用，再写入补发日志并广播相同提交。
        applyCommittedOperation(committed);
        // 只保留已经应用的修订，日志裁剪不改变权威提交水位。
        m_impl->m_commits.record(committed,
                                 m_config.limits.maxJournalOperations);
        broadcastCommittedOperation(committed);
        // 广播完成与否不改变 revision 已提交事实，失败通过统计暴露。
    }
}

/// @brief 判断请求是否具有整体编辑权限和可选的负载级授权。
/// @param request 已通过来源身份校验的队首请求。
/// @return 房主自身请求或远端权限及回调均允许时返回 true。
/// @warning 房主逻辑更新路径调用，回调不得阻塞或修改 Peer 容器。
bool CollaborationPeer::isEditRequestAuthorized(
    const EditRequest& request) const
{
    // 调用时请求身份已经由接收或本地构造路径完成规范化校验。
    // 房主本地会话天然具有编辑权限，不需要在访客表中查找。
    if ( request.participantId == m_config.participantId &&
         request.sessionId == m_config.sessionId ) {
        return true;
    }
    // 远端请求用 ParticipantId 与 SessionId 组合定位当前在线 PeerId。
    const auto identity = std::find_if(
        m_participantIdentities.begin(),
        m_participantIdentities.end(),
        [&request](const auto& entry) {
            return entry.second.participantId == request.participantId &&
                   entry.second.sessionId == request.sessionId;
        });
    if ( identity == m_participantIdentities.end() ) return false;

    // 缺少权限快照或 Edit 位未开启时直接拒绝，不调用产品回调。
    const auto permissions = m_participantPermissions.find(identity->first);
    if ( permissions == m_participantPermissions.end() ||
         !hasCollaborationPermission(permissions->second,
                                     CollaborationPermission::Edit) ) {
        return false;
    }
    // 未提供细分回调时整体 Edit 权限即足够，否则交由产品检查负载。
    // 回调只观察有界 payload span，不取得请求所有权。
    return !m_authorizeEditCallback ||
           m_authorizeEditCallback(identity->first, request.payload);
}

/// @brief 更新连续修订水位并通知本地文档应用层。
/// @param committed 已证明可应用的权威提交或快照包装。
/// @warning 逻辑更新路径同步调用，应用回调不得阻塞或递归推进网络状态。
void CollaborationPeer::applyCommittedOperation(
    const CommittedOperation& committed)
{
    // 状态机不解释操作负载，业务层回调负责文档语义和持久化边界。
    // 先发布水位，再调用回调，使回调查询状态时观察到新修订。
    m_impl->m_commits.m_appliedRevision = committed.revision;
    if ( m_applyCallback ) {
        // 回调借用 committed 仅限调用期间，不能跨帧保存引用。
        m_applyCallback(committed);
    }
}

/// @brief 编码并通过独占传输端点发送一条协议消息。
/// @param recipientId 目标临时路由槽位。
/// @param message 已由调用分支进行角色校验的消息。
/// @return 编码和传输均成功时返回 true。
/// @warning 逻辑热路径调用，传输实现必须非阻塞并立即复制帧字节。
bool CollaborationPeer::sendMessage(PeerId                      recipientId,
                                    const CollaborationMessage& message)
{
    // encoded 缓冲只活到同步 send 返回，传输实现必须复制或立即消费。
    // 所有消息共用相同操作负载上限，避免不同入口产生不一致帧。
    auto encoded =
        encodeCollaborationMessage(message, m_config.limits.maxOperationBytes);
    if ( !encoded.has_value() ||
         !m_transport->send(recipientId, encoded.value()) ) {
        // 编码失败和传输拒绝统一计入发送失败，但不会改变本地提交状态。
        ++m_stats.sendFailures;
        return false;
    }
    return true;
}

/// @brief 房主向当前全部访客广播同一权威提交。
/// @param committed 已在房主本地应用并写入日志的操作。
/// @warning 广播最多覆盖协议允许的七名访客，不得扩展为无界目标集合。
void CollaborationPeer::broadcastCommittedOperation(
    const CommittedOperation& committed)
{
    // m_participants 不包含房主自身，本地应用已经在广播前完成。
    // 单个发送失败不会阻止其他访客，失败计数由 sendMessage 累计。
    for ( const PeerId participantId : m_participants ) {
        static_cast<void>(sendMessage(participantId, committed));
    }
}

/// @brief 访客确认当前已经连续应用的最高修订。
/// @warning 每次连续提交后调用，只允许一次非阻塞发送。
void CollaborationPeer::sendRevisionAck()
{
    // m_appliedRevision 在连续提交或快照应用后已经更新。
    // Ack 只发给权威房主；传输失败由统一发送统计记录。
    static_cast<void>(
        sendMessage(m_config.hostPeerId,
                    RevisionAck{ m_impl->m_commits.m_appliedRevision }));
}

/// @brief 访客在观察到修订缺口时请求从下一连续版本补发。
/// @param observedRevision 触发缺口的未来修订。
/// @warning 缺口路径低频调用，已有覆盖请求时必须保持静默。
void CollaborationPeer::requestResync(std::uint64_t observedRevision)
{
    // observedRevision 只定义抑制范围，实际请求起点始终来自本地水位。
    // 已有请求覆盖相同或更早观察目标时不重复发送。
    if ( m_impl->m_commits.m_resyncTargetRevision.has_value() &&
         observedRevision <=
             m_impl->m_commits.m_resyncTargetRevision.value() ) {
        return;
    }
    // 保存最新追赶目标用于抑制重复请求，并累计实际请求次数。
    m_impl->m_commits.m_resyncTargetRevision = observedRevision;
    ++m_stats.resyncRequests;
    // 始终从当前连续水位的下一修订开始，避免留下本地缺口。
    static_cast<void>(
        sendMessage(m_config.hostPeerId,
                    ResyncRequest{ m_impl->m_commits.m_appliedRevision + 1 }));
}
}  // namespace MMM::Network::Collaboration
