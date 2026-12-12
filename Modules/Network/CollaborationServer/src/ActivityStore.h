#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace MMM::Network::CollaborationServer
{
/// @brief 连续未使用会话的有效期限，账号请求会滚动延长此期限。
inline constexpr std::int64_t SESSION_IDLE_SECONDS = 30 * 86400;
/// @brief 限制单页好友数，使公开名称全部转义时也能装进单个 TLS 记录。
inline constexpr std::int64_t CREATOR_CONTACT_PAGE_SIZE = 32;

/// @brief 已认证账户的头像展示偏好，默认隐藏工作区头像并采用矩形。
struct AvatarDisplay {
    int  m_placement = 0;      ///< @brief 0 表示隐藏，1 至 4 对应客户端四角。
    bool m_circular  = false;  ///< @brief 真值表示圆形裁剪。
};
/// @brief 声明客户端平台的协议顺序；数据库保存该顺序对应的整数。
inline constexpr std::array<std::string_view, 5> ACTIVITY_PLATFORMS{
    "Windows", "Linux", "macOS", "Android", "iOS"
};
/// @brief 活跃日历包含今天和之前的 364 个当地日。
inline constexpr std::size_t ACTIVITY_CALENDAR_DAYS = 365;

/// @brief 同一平台上的活动半开区间，长度和平台顺序与现有账户协议一致。
struct ActivitySpan {
    int          m_platform;  ///< @brief ACTIVITY_PLATFORMS 对应的下标。
    std::int64_t m_start;     ///< @brief 首个计入统计的 UTC 秒。
    std::int64_t m_end;       ///< @brief 区间结束的 UTC 秒，不包含该秒。
};

/// @brief 周活动、历史累计和里程碑的同一次创作统计快照。
struct ActivityWeek {
    /// @brief 每天对重叠设备活动取并集后的秒数。
    std::array<int, 7> m_days{};
    /// @brief 每个平台独立去重后的周秒数；同时使用不同平台会分别显示。
    std::array<int, ACTIVITY_PLATFORMS.size()> m_platforms{};
    /// @brief 历史首次写谱的 UTC 秒，没有记录时为空。
    std::optional<std::int64_t> m_firstActive;
    /// @brief 有写谱记录的平台数，包括当前周之外的记录。
    int m_usedPlatforms = 0;
    /// @brief 全部历史活动取并集后的总秒数，跨设备和平台重叠只计一次。
    std::int64_t m_lifetimeSeconds = 0;
};

/// @brief 由已认证会话所属账户提供的个人资料。
struct AccountProfile {
    /// @brief 数据库中的规范用户名，也是客户端默认谱师名。
    std::string m_username;
    /// @brief 完成验证的邮箱，保留投递所需的本地部分大小写。
    std::string m_email;
    /// @brief 有界的 PNG Base64 文本，空值表示使用占位头像。
    std::string m_avatarBase64;
    /// @brief 布局与头像图像独立保存，供账号在各设备恢复。
    AvatarDisplay m_avatarDisplay;
    /// @brief 账号首次使用的名称，用于恢复本机未同步的创作时间。
    std::string m_activityName;
};

/// @brief 可由访客读取的创作者资料，仅包含公开身份及头像。
/// @details 类型不携带登录邮箱、工作区头像位置或创作活动明细。
struct PublicCreatorProfile {
    std::string m_username;      ///< @brief 当前规范用户名，保留原始大小写。
    std::string m_avatarBase64;  ///< @brief 当前公开头像，空值代表占位图。
};

/// @brief 公开主页的只读聚合，与包含平台和时间点的私人周报隔离。
/// @details 日期从服务端确定的固定午夜开始，访客不能选择秒级查询边界。
struct PublicCreatorActivity {
    /// @brief 首个公历日期距 1970 年元旦的天数，不是 UTC 时间戳。
    std::int64_t m_firstDay = 0;
    /// @brief 按自然日从早到晚排列的跨平台去重秒数。
    std::array<int, ACTIVITY_CALENDAR_DAYS> m_days{};
    /// @brief 历史累计包括窗口开始之前的创作时间。
    std::int64_t m_lifetimeSeconds = 0;
};

/// @brief 从当前账号的视角解释好友记录。
enum class CreatorContactState {
    None,      ///< @brief 尚未建立关系。
    Incoming,  ///< @brief 正在等待当前账号处理的申请。
    Outgoing,  ///< @brief 正在等待对方处理的申请。
    Accepted,  ///< @brief 双方已建立好友关系。
};

/// @brief 好友列表和精确用户名查找共享的公开身份及关系快照。
struct CreatorContact {
    std::string         m_creatorId;  ///< @brief 改名后保持不变的公开标识。
    std::string         m_username;   ///< @brief 当前规范用户名。
    CreatorContactState m_state;      ///< @brief 从请求方角度计算的关系。
    bool                m_online;     ///< @brief 仅向已确认的好友提供。
};

/// @brief 私有设置快照，版本号用于确认时的并发保护，时间用于界面比对。
struct CloudCreatorSettings {
    std::int64_t m_revision  = 0;  ///< @brief 零表示尚未创建云端副本。
    std::int64_t m_updatedAt = 0;  ///< @brief 服务器实际写入时的 UTC 秒。
    std::string  m_content;        ///< @brief 独立设置文档，仅认证本人能读取。
};

/// @brief 已认证账户可见的写谱邀请，凭据仅在该侧能够推进流程时出现。
struct CreatorRoomInvitation {
    std::string m_id;           ///< @brief 不可预测的邀请编号。
    std::string m_peerId;       ///< @brief 对方创作者的稳定公开身份。
    std::string m_peerName;     ///< @brief 对方创作者的当前名字。
    std::string m_projectName;  ///< @brief 邀请发出时的项目显示标题。
    std::string m_roomId;       ///< @brief 房主已建立私有房间时发布。
    std::string m_key;          ///< @brief 当前侧可以使用的临时加入凭据。
    bool        m_outgoing;     ///< @brief 请求者是当前会话的账户。
    int m_state;  ///< @brief 待决定、已接受、房间就绪、已拒绝依次为零至三。
};

/// @brief 邮件挑战签发时冻结的账户操作，验证只能执行同一用途。
enum class AccountChallengePurpose {
    LegacyLogin,    ///< @brief 邮箱登录与旧账户首次设密。
    Register,       ///< @brief 创建新的已验证账户。
    ResetPassword,  ///< @brief 重置已验证邮箱绑定账户的密码。
};

/// @brief 保存已验证账户、邮件挑战、会话及写谱区间。
/// @note 实例由服务工作线程独占，SQLite 连接无需额外互斥量。
class ActivityStore
{
public:
    /// @brief 在服务接收请求前打开在线库、校验模式版本并准备持久化。
    [[nodiscard]] bool open(const char* path);

    /// @brief 保存一次邮件发送额度和挑战，或返回可公开的业务原因。
    [[nodiscard]] std::string_view beginChallenge(
        std::string_view username, std::string_view email,
        AccountChallengePurpose purpose, bool passwordRequired,
        std::string_view challenge, std::string_view digest, std::int64_t now);
    /// @brief 删除投递失败的挑战，同时保留其发送额度。
    void discardChallenge(std::string_view challenge);
    /// @brief 验证并消费邮件挑战。密码重置撤销会话，其他认证流程建立会话。
    /// @param resetPassword 请求是否只能兑换密码重置挑战，与签发用途核对。
    [[nodiscard]] std::string_view verifyChallenge(
        std::string_view challenge, std::string_view digest,
        std::string_view sessionDigest, std::string_view password,
        bool resetPassword, std::int64_t now, std::string& username);
    /// @brief 验证用户名和密码并创建会话，成功后回填规范用户名。
    [[nodiscard]] std::string_view loginWithPassword(
        std::string_view username, std::string_view password,
        std::string_view sessionDigest, std::int64_t now,
        std::string& canonical);
    /// @brief 读取已认证账户的规范名称，供密码重试限流使用。
    [[nodiscard]] std::string accountName(std::int64_t user) const;
    /// @brief 返回当前用户名及可用于核验历史展览归属的旧名，当前名排在首位。
    [[nodiscard]] std::vector<std::string> accountNames(
        std::int64_t user) const;
    /// @brief 按已经认证的当前名读取本机创作时间所属的固定名称。
    [[nodiscard]] std::string activityName(std::string_view username) const;
    /// @brief 保留当前名的历史归属，并在同一事务中启用新用户名。
    [[nodiscard]] std::string_view changeUsername(std::int64_t     user,
                                                  std::string_view username);
    /// @brief 验证旧密码，原子更新密码并吊销该账号的设备会话与找回码。
    [[nodiscard]] std::string_view changePassword(std::int64_t     user,
                                                  std::string_view current,
                                                  std::string_view replacement);
    /// @brief 验证会话，按使用时间续期并返回归属账号。
    [[nodiscard]] std::expected<std::int64_t, std::string_view> sessionUser(
        std::string_view digest, std::int64_t now, bool resume);
    /// @brief 吊销当前设备的会话。
    [[nodiscard]] bool revoke(std::string_view digest);
    /// @brief 读取会话所属账户的个人资料，调用者须已完成认证。
    [[nodiscard]] std::optional<AccountProfile> profile(
        std::int64_t user) const;
    /// @brief 按稳定公开标识读取资料；改名不会改变该标识。
    [[nodiscard]] std::optional<PublicCreatorProfile> publicCreator(
        std::string_view creatorId) const;
    /// @brief 只按公开标识查询主页统计，不接受内部主键或用户提供的时间范围。
    /// @param now 由账号端点统一读取的服务器 UTC 秒。
    /// @return 用户不存在或数据查询失败时为空，没有活动的账号返回合法全零统计。
    [[nodiscard]] std::optional<PublicCreatorActivity> publicActivity(
        std::string_view creatorId, std::int64_t now) const;
    /// @brief 核对已公开的署名与内部账户编号后返回公开标识。
    /// @param user 来自已校验为实名的展览记录。
    /// @param username 发布时冻结的用户名，允许归属已确认的曾用名。
    [[nodiscard]] std::string publishedCreatorId(
        std::int64_t user, std::string_view username) const;
    /// @brief 精确查找一名其他创作者，沿用登录的区分大小写规则。
    [[nodiscard]] std::expected<CreatorContact, std::string_view> findContact(
        std::int64_t user, std::string_view username, std::int64_t now,
        std::int64_t onlineSince) const;
    /// @brief 延长设备的在线状态并读取当前账号的申请及好友。
    /// @param onlineSince 早于此时间的设备心跳视为过期。
    [[nodiscard]] std::expected<std::vector<CreatorContact>, std::string_view>
    contacts(std::int64_t user, std::string_view sessionDigest,
             std::int64_t now, std::int64_t onlineSince,
             std::string_view after);
    /// @brief 为当前账号申请好友，重复申请保留原来的方向和状态。
    [[nodiscard]] std::string_view requestFriend(std::int64_t     user,
                                                 std::string_view creatorId);
    /// @brief 仅允许待处理申请的收件人接受或拒绝。
    [[nodiscard]] std::string_view respondFriend(std::int64_t     user,
                                                 std::string_view creatorId,
                                                 bool             accept);
    /// @brief 读取本人云端设置的当前版本，查看确认页时可仅取时间和版本号。
    [[nodiscard]] std::expected<CloudCreatorSettings, std::string_view>
    cloudSettings(std::int64_t user, bool includeContent) const;
    /// @brief
    /// 仅在版本与用户确认时一致的情况下替换设置，防止覆盖其他设备的写入。
    [[nodiscard]] std::expected<CloudCreatorSettings, std::string_view>
    saveCloudSettings(std::int64_t user, std::int64_t expectedRevision,
                      std::string_view settings, std::int64_t now);
    /// @brief 只向在线好友发出有时限的项目邀请；未接受前不共享凭据。
    [[nodiscard]] std::string_view createRoomInvite(
        std::int64_t user, std::string_view peer, std::string_view id,
        std::string_view key, std::string_view projectName, std::int64_t now,
        std::int64_t onlineSince);
    /// @brief 查询本人当前邀请，已拒绝的邀请只需通知原发件人。
    [[nodiscard]] std::expected<std::vector<CreatorRoomInvitation>,
                                std::string_view>
    roomInvites(std::int64_t user, std::int64_t now) const;
    /// @brief 仅收件人能处理自己尚未过期且未经处理的邀请。
    [[nodiscard]] std::string_view respondRoomInvite(std::int64_t     user,
                                                     std::string_view id,
                                                     bool             accept,
                                                     std::int64_t     now);
    /// @brief 接受后只允许原邀请者在指定房间就绪时发布一次房间编号。
    [[nodiscard]] std::string_view publishInviteRoom(std::int64_t     user,
                                                     std::string_view id,
                                                     std::string_view room,
                                                     std::int64_t     now);
    /// @brief 读取一条实名发布所关联的头像，调用前须重新确认公开状态。
    /// @param user 展览记录中的账号主键，与公开署名共同确认归属。
    /// @param username 发布时的规范署名，使用逐字节匹配。
    /// @return 头像 Base64，当前或历史名称无法证明归属时无结果。
    [[nodiscard]] std::optional<std::string> avatarForPublishedAuthor(
        std::int64_t user, std::string_view username) const;
    /// @brief 将服务端已校验的 Base64 PNG 按账户主键写入；空值删除头像。
    [[nodiscard]] bool setAvatar(std::int64_t user, std::string_view avatar);
    /// @brief 只更新请求涉及的外观属性，保留其他设备已修改的字段。
    [[nodiscard]] bool setAvatarDisplay(std::int64_t        user,
                                        std::optional<int>  placement,
                                        std::optional<bool> circular);
    /// @brief 读取头像外观，周期同步无需加载图片。
    [[nodiscard]] std::optional<AvatarDisplay> avatarDisplay(
        std::int64_t user) const;

    /// @brief 在同一事务合并本批时段，并增量更新历史累计时间。
    /// @details 传输重试或同一个时段在多个平台出现不会抬高历史总量。
    [[nodiscard]] bool record(std::int64_t                  user,
                              std::span<const ActivitySpan> spans);
    /// @brief 按客户端本地日界线计算一周统计，允许夏令时切换日。
    [[nodiscard]] std::optional<ActivityWeek> summarize(
        std::int64_t user, const std::array<std::int64_t, 8>& boundaries) const;
    /// @brief 用周报相同的跨平台并集口径汇总一整年的每日秒数。
    /// @param boundaries 本地午夜对应的 UTC 秒，含首日与末日之后的边界。
    [[nodiscard]] std::optional<std::array<int, ACTIVITY_CALENDAR_DAYS>>
    calendar(std::int64_t user,
             const std::array<std::int64_t, ACTIVITY_CALENDAR_DAYS + 1>&
                 boundaries) const;

private:
    /// @brief 在定义可见的实现文件释放数据库连接。
    struct Close {
        /// @brief 关闭 SQLite 连接。
        void operator()(sqlite3* db) const;
    };

    /// @brief 独立服务实例持有的在线数据库句柄。
    std::unique_ptr<sqlite3, Close> m_db;
};
}  // namespace MMM::Network::CollaborationServer
