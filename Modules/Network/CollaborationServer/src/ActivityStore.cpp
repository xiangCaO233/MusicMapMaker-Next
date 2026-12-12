#include "ActivityStore.h"

// 预编译 Mbed TLS 的常量时间头不为 C++ 声明 C 链接，符号由 C 库提供。
extern "C" {
#include <mbedtls/constant_time.h>
}

#include <mbedtls/entropy.h>
#include <mbedtls/pkcs5.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MMM::Network::CollaborationServer
{
namespace
{
/// @brief 应用当前模式。每分钟使用 60 位整数容纳该分钟内的有效秒。
/// @details 初始布局保存开库所需的表，后续迁移统一应用当前用户名比较规则。
/// 账户仅在邮件验证成功时建立，未完成申请不占用用户名。
/// 活动表用自然键范围查询一周，里程碑独立聚合以避免扫描全部历史。
/// 邮件额度和短期挑战按服务时钟管理，退出后不丢失限流状态。
/// 密码记录和头像都关联已验证账户，旧行默认空值，保留已有统计和登录会话。
/// @par 持久化约束
/// 账户主键关联设备会话、活动和里程碑，外键级联保证这些记录不脱离账户存在。
/// 每个邮箱最多有一个待验证挑战，挑战摘要与设备会话摘要使用各自的主键。
/// 邮件发送尝试不依赖账户或挑战存在，限流也能覆盖未完成注册的邮箱。
/// 活动桶的主键顺序支持按账户加分钟范围扫描，同平台同分钟的活动只有一行。
/// 平台序号和里程碑的对应位都使用 ACTIVITY_PLATFORMS
/// 的协议顺序，扩展顺序时需同步演进模式。 使用有符号整数但仅保留低 60
/// 位，所有有效掩码都能直接参与 SQLite 的按位操作。
/// @note 模式版本保存在数据库中，备份恢复后仍按同一规则解释平台和秒位。
constexpr auto SCHEMA = R"sql(
CREATE TABLE IF NOT EXISTS account (
    id INTEGER PRIMARY KEY,
    username TEXT NOT NULL COLLATE NOCASE UNIQUE,
    email TEXT NOT NULL COLLATE NOCASE UNIQUE,
    password_hash TEXT NOT NULL DEFAULT '',
    avatar_base64 TEXT NOT NULL DEFAULT '',
    avatar_placement INTEGER NOT NULL DEFAULT 0 CHECK(avatar_placement BETWEEN 0 AND 4),
    avatar_circular INTEGER NOT NULL DEFAULT 0 CHECK(avatar_circular IN (0, 1))
);
CREATE TABLE IF NOT EXISTS challenge (
    id TEXT PRIMARY KEY NOT NULL,
    digest TEXT NOT NULL,
    email TEXT NOT NULL COLLATE NOCASE UNIQUE,
    username TEXT NOT NULL,
    signup INTEGER NOT NULL,
    expires INTEGER NOT NULL,
    attempts INTEGER NOT NULL DEFAULT 0,
    password_required INTEGER NOT NULL DEFAULT 0,
    password_reset INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS mail_attempt (
    email TEXT NOT NULL COLLATE NOCASE,
    sent_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS mail_attempt_sent ON mail_attempt(sent_at);
CREATE TABLE IF NOT EXISTS session (
    digest TEXT PRIMARY KEY NOT NULL,
    account_id INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    expires INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS session_expires ON session(expires);
CREATE TABLE IF NOT EXISTS activity (
    account_id INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    minute INTEGER NOT NULL,
    platform INTEGER NOT NULL CHECK(platform BETWEEN 0 AND 4),
    mask INTEGER NOT NULL CHECK(mask >= 0 AND mask < (1 << 60)),
    PRIMARY KEY(account_id, minute, platform)
) WITHOUT ROWID;
CREATE TABLE IF NOT EXISTS activity_milestones (
    account_id INTEGER PRIMARY KEY REFERENCES account(id) ON DELETE CASCADE,
    first_second INTEGER NOT NULL,
    platform_mask INTEGER NOT NULL CHECK(platform_mask BETWEEN 1 AND 31),
    total_seconds INTEGER NOT NULL DEFAULT 0
);
PRAGMA user_version=5;
)sql";

/// @brief 扩展已有库；空密码保留旧账户一次邮箱认证升级的能力。
/// @note 只增加列和模式版本，账户主键、统计、会话和待处理验证码均不重写。
/// @details 会话过期索引同时服务邮件和密码登录两条清理路径。
/// @note ALTER 与版本标记共用同一写事务，拒绝不完整的模式升级。
constexpr auto MIGRATE_PASSWORDS_AND_AVATARS = R"sql(
ALTER TABLE account ADD COLUMN password_hash TEXT NOT NULL DEFAULT '';
ALTER TABLE account ADD COLUMN avatar_base64 TEXT NOT NULL DEFAULT '';
ALTER TABLE challenge ADD COLUMN password_required INTEGER NOT NULL DEFAULT 0;
CREATE INDEX IF NOT EXISTS session_expires ON session(expires);
PRAGMA user_version=2;
)sql";

/// @brief 将已有验证码保留为原用途，独立标记此后签发的重置挑战。
/// @details 缺省零保证升级前签发的注册和旧登录验证码仍能按原流程兑换。
/// 模式只增加一个挑战列，账号、会话和已聚合写谱数据仍使用原主键。
constexpr auto MIGRATE_PASSWORD_RESET = R"sql(
ALTER TABLE challenge ADD COLUMN password_reset INTEGER NOT NULL DEFAULT 0;
PRAGMA user_version=3;
)sql";

/// @brief 历史总量存入既有里程碑行；旧分钟桶保持原格式。
/// @details 升级事务还需要从历史分钟桶回填并集秒数，完成前不发布新版标记。
constexpr auto MIGRATE_LIFETIME_ACTIVITY =
    "ALTER TABLE activity_milestones ADD COLUMN total_seconds INTEGER NOT NULL "
    "DEFAULT 0";

/// @brief 模式五只新增用户外观，不重建账号、会话和活动表。
/// @details 保持原会话的到期值；仍有效的令牌由下一次认证按新的闲置规则续期。
constexpr auto MIGRATE_AVATAR_DISPLAY = R"sql(
ALTER TABLE account ADD COLUMN avatar_placement INTEGER NOT NULL DEFAULT 0 CHECK(avatar_placement BETWEEN 0 AND 4);
ALTER TABLE account ADD COLUMN avatar_circular INTEGER NOT NULL DEFAULT 0 CHECK(avatar_circular IN (0, 1));
PRAGMA user_version=5;
)sql";

/// @brief 保留发布署名的归属，同时维持本机创作时间的原始命名空间。
/// @details 邮箱快照让后台手工删除后被复用的账号编号不能单独匹配旧名。
/// 插入顺序只在一个账号内用于定位首次名称；用户名唯一约束也保留旧名。
/// 表不复制已有账号行，只在第一次改名时为账号预留初始名称。
/// 现有账目继续通过主键查看，不重写历史活动、头像或设备令牌。
constexpr auto MIGRATE_USERNAME_HISTORY = R"sql(
CREATE TABLE account_username_history (
    id INTEGER PRIMARY KEY,
    account_id INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    owner_email TEXT NOT NULL,
    username TEXT NOT NULL COLLATE NOCASE UNIQUE
);
CREATE INDEX account_username_history_owner ON account_username_history(account_id,id);
PRAGMA user_version=6;
)sql";

/// @brief 当前用户名和历史用户名均按 UTF-8 字节区分大小写。
/// @details
/// 保留账号和历史记录主键。会话、活动、里程碑及展览仍按原账号编号关联，
/// 历史记录顺序继续决定客户端统计队列的固定名称。
/// 保留已存储名称的字节。旧版已转换成小写的名字须由用户重新改名。
/// 当前和历史名称须使用同一比较规则，以便注册和改名判定相同的占用范围。
/// 曾用名原本按记录编号确定先后，插入新表时必须保留该编号。
/// 保留的匹配范围也包括离线端使用的首个用户名，防止旧批次归给同拼写的新账号。
/// 邮箱继续沿用原来的唯一性规则，因为它仍是验证码和找回密码的身份凭据。
/// 旧账号表保留原名直至被替换，避免让 SQLite 把其他表的外键改写为临时表名。
/// 待兑换验证码本来就按字节保存用户名，无需重写其匹配值或到期时间。
/// @pre 调用方在事务前关闭外键以防删除旧账号表触发级联，并在提交前检查外键。
constexpr auto MIGRATE_CASE_SENSITIVE_USERNAMES = R"sql(
CREATE TABLE account_v7 (
    id INTEGER PRIMARY KEY,
    username TEXT NOT NULL COLLATE BINARY UNIQUE,
    email TEXT NOT NULL COLLATE NOCASE UNIQUE,
    password_hash TEXT NOT NULL DEFAULT '',
    avatar_base64 TEXT NOT NULL DEFAULT '',
    avatar_placement INTEGER NOT NULL DEFAULT 0 CHECK(avatar_placement BETWEEN 0 AND 4),
    avatar_circular INTEGER NOT NULL DEFAULT 0 CHECK(avatar_circular IN (0, 1))
);
INSERT INTO account_v7 (id,username,email,password_hash,avatar_base64,avatar_placement,avatar_circular)
SELECT id,username,email,password_hash,avatar_base64,avatar_placement,avatar_circular FROM account;
DROP TABLE account;
ALTER TABLE account_v7 RENAME TO account;

CREATE TABLE account_username_history_v7 (
    id INTEGER PRIMARY KEY,
    account_id INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    owner_email TEXT NOT NULL,
    username TEXT NOT NULL COLLATE BINARY UNIQUE
);
INSERT INTO account_username_history_v7 (id,account_id,owner_email,username)
SELECT id,account_id,owner_email,username FROM account_username_history;
DROP TABLE account_username_history;
ALTER TABLE account_username_history_v7 RENAME TO account_username_history;
CREATE INDEX account_username_history_owner ON account_username_history(account_id,id);
PRAGMA user_version=7;
)sql";

/// @brief 为旧账户和新账户提供同一类可公开的稳定标识。
/// @details 随机标识与内部编号分开，人为删除账号后重用编号不会复用公开链接。
/// 迁移一次回填旧账户，触发器随后覆盖注册及导入入口创建的空键。
/// 历史行、会话及同步数据继续使用各自的原主键。
constexpr auto MIGRATE_PUBLIC_CREATOR_IDS = R"sql(
ALTER TABLE account ADD COLUMN creator_id TEXT NOT NULL DEFAULT '';
UPDATE account SET creator_id=lower(hex(randomblob(16)));
CREATE UNIQUE INDEX account_creator_id ON account(creator_id);
CREATE TRIGGER account_assign_creator_id AFTER INSERT ON account
WHEN NEW.creator_id=''
BEGIN
    UPDATE account SET creator_id=lower(hex(randomblob(16))) WHERE id=NEW.id;
END;
PRAGMA user_version=8;
)sql";

/// @brief 沿用版本九的配对表。requester 表示单向关注的发起人，accepted
/// 表示互关。旧好友天然互关，原申请只保留发起方意愿，不会自动替收件人回关。
/// 两端编号排序仅用于唯一索引，与关注方向无关。
/// @details 在线状态绑定设备会话，任一设备退出或凭据被撤销时无需更改关注关系。
constexpr auto MIGRATE_CREATOR_CONTACTS = R"sql(
CREATE TABLE creator_friend (
    low_id INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    high_id INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    requester INTEGER NOT NULL CHECK(requester IN (low_id, high_id)),
    accepted INTEGER NOT NULL DEFAULT 0 CHECK(accepted IN (0, 1)),
    PRIMARY KEY(low_id, high_id),
    CHECK(low_id < high_id)
) WITHOUT ROWID;
CREATE INDEX creator_friend_reverse ON creator_friend(high_id, low_id);
CREATE TABLE creator_presence (
    session_digest TEXT PRIMARY KEY NOT NULL REFERENCES session(digest) ON DELETE CASCADE,
    last_seen INTEGER NOT NULL
) WITHOUT ROWID;
CREATE INDEX session_by_account ON session(account_id);
PRAGMA user_version=9;
)sql";

/// @brief 设置属于稳定账号，删除账户时一并撤下该私有文档。
/// @details 修订号单独保存。即使同一秒发生两次同步，旧确认也不能覆盖新版。
constexpr auto MIGRATE_CLOUD_CREATOR_SETTINGS = R"sql(
CREATE TABLE creator_cloud_settings (
    account_id INTEGER PRIMARY KEY REFERENCES account(id) ON DELETE CASCADE,
    revision INTEGER NOT NULL CHECK(revision>0),
    updated_at INTEGER NOT NULL,
    content TEXT NOT NULL
);
PRAGMA user_version=10;
)sql";

/// @brief 邀请交接以账号而不是可改名的显示身份组成，过期后停止公布凭据。
/// @details 发件人只有接受后才能开房，收件人要等原发件人公布房号才能加入。
constexpr auto MIGRATE_CREATOR_ROOM_INVITES = R"sql(
CREATE TABLE creator_room_invite (
    id TEXT PRIMARY KEY,
    sender INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    recipient INTEGER NOT NULL REFERENCES account(id) ON DELETE CASCADE,
    project_name TEXT NOT NULL,
    join_key TEXT NOT NULL,
    room_id TEXT NOT NULL DEFAULT '',
    state INTEGER NOT NULL DEFAULT 0 CHECK(state BETWEEN 0 AND 3),
    expires INTEGER NOT NULL,
    CHECK(sender<>recipient)
) WITHOUT ROWID;
CREATE INDEX creator_invite_sender ON creator_room_invite(sender,expires);
CREATE INDEX creator_invite_recipient ON creator_room_invite(recipient,expires);
CREATE INDEX creator_invite_expires ON creator_room_invite(expires);
PRAGMA user_version=11;
)sql";

/// @brief 已发布署名的归属校验，同时供头像和公开链接读取。
/// @details 旧名须仍属于同一个已验证邮箱；只复用内部编号不会关联到新账号。
constexpr char PUBLISHED_CREATOR_MATCH[] = R"sql(
FROM account a WHERE id=? AND
(a.username=? COLLATE BINARY OR EXISTS
(SELECT 1 FROM account_username_history h WHERE h.account_id=a.id
 AND h.owner_email=a.email AND h.username=? COLLATE BINARY))
)sql";

/// @brief PBKDF2-SHA256 记录的版本和派生轮数。旧版本匹配时不可改变含义。
constexpr std::string_view PASSWORD_PREFIX = "pbkdf2-sha256:600000:";
/// @brief 密码记录约定的 PBKDF2 轮数。
constexpr unsigned int PASSWORD_ITERATIONS = 600000;
/// @brief 随机盐的十六进制文本长度，代表 128 位熵。
constexpr std::size_t PASSWORD_SALT_LENGTH = 32;
/// @brief SHA-256 派生结果的十六进制文本长度。
constexpr std::size_t PASSWORD_DIGEST_LENGTH = 64;
/// @brief 不存在或尚未设置密码的账户使用同长度的虚拟盐执行检查。
constexpr std::string_view DUMMY_PASSWORD_SALT =
    "00000000000000000000000000000000";

/// @brief 将盐或密码派生结果编码为固定长度的小写十六进制。
/// @param bytes 熵源给出的盐，或派生函数给出的固定长度摘要。
/// @return 与原始随机位一一对应的文本表示。
/// @note 显示和存储不依赖数据库字节序。
std::string hexBytes(const auto& bytes)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string                hex;
    // 固定宽度能直接校验记录格式，盐文本本身可作为派生函数的参数。
    hex.reserve(bytes.size() * 2);
    for ( auto byte : bytes ) {
        // 每个字节保留两位，解读持久化记录时可按固定字段宽度切分。
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    return hex;
}

/// @brief 使用从数据库记录取出的独立盐派生密码摘要，不保存明文。
/// @param password 通过账户协议长度校验的原始 UTF-8，不裁剪空白。
/// @param salt 持久化表示中的固定宽度十六进制随机盐。
/// @return 派生失败时返回空值，调用方不得据此签发会话。
/// @note 调用方先检查长度并限制密码尝试频率，只在账户工作线程消耗 CPU。
std::string derivePassword(std::string_view password, std::string_view salt)
{
    // 固定 32 字节保持应用整个登录路径的摘要长度一致。
    std::array<unsigned char, 32> bytes{};
    // 使用盐的固定文本表示作为输入，每个不同的随机盐仍有独立派生空间。
    if ( mbedtls_pkcs5_pbkdf2_hmac_ext(
             MBEDTLS_MD_SHA256,
             reinterpret_cast<const unsigned char*>(password.data()),
             password.size(),
             reinterpret_cast<const unsigned char*>(salt.data()),
             salt.size(),
             PASSWORD_ITERATIONS,
             bytes.size(),
             bytes.data()) != 0 )
        return {};
    return hexBytes(bytes);
}

/// @brief 创建一个带独立随机盐的密码记录，不把明文交给 SQLite。
/// @details 前缀同时标记算法和轮数。其余字段宽度固定，不接受可变长度解析。
/// @return 适合 SQLite 文本列的独立记录。失败时不得消耗有效验证码。
std::string hashPassword(std::string_view password)
{
    mbedtls_entropy_context entropy;
    mbedtls_entropy_init(&entropy);
    // 账户之间不共用盐，选择相同密码也不会得到相同的持久化值。
    std::array<unsigned char, PASSWORD_SALT_LENGTH / 2> random{};
    const auto                                          status =
        mbedtls_entropy_func(&entropy, random.data(), random.size());
    // 随机数失败时不能使用重复盐，及时清理熵源并拒绝本次设置。
    mbedtls_entropy_free(&entropy);
    if ( status != 0 ) return {};
    const auto salt   = hexBytes(random);
    const auto digest = derivePassword(password, salt);
    return digest.empty() ? std::string{}
                          : std::string(PASSWORD_PREFIX) + salt + digest;
}

/// @brief 按版本比对固定长度摘要；不暴露正确前缀的位置。
/// @param stored 数据库密码记录，为空表示账户尚未设置密码。
/// @details 必须同时满足格式合法、派生成功和常量时间摘要比较。
bool matchesPassword(std::string_view password, std::string_view stored)
{
    const bool valid = stored.starts_with(PASSWORD_PREFIX) &&
                       stored.size() == PASSWORD_PREFIX.size() +
                                            PASSWORD_SALT_LENGTH +
                                            PASSWORD_DIGEST_LENGTH;
    // 空记录也执行相同轮数，避免通过有无密码的响应耗时枚举账户。
    const auto salt =
        valid ? stored.substr(PASSWORD_PREFIX.size(), PASSWORD_SALT_LENGTH)
              : DUMMY_PASSWORD_SALT;
    const auto digest = derivePassword(password, salt);
    // 损坏或旧版空记录仍执行派生。只有完整、同版本的记录可以通过比较。
    return valid && digest.size() == PASSWORD_DIGEST_LENGTH &&
           mbedtls_ct_memcmp(
               stored.data() + PASSWORD_PREFIX.size() + PASSWORD_SALT_LENGTH,
               digest.data(),
               PASSWORD_DIGEST_LENGTH) == 0;
}

/// @brief 执行固定 SQL，不把输入值拼入语句，也不输出含账户信息的诊断。
/// @param db 已打开且归当前线程操作的数据库连接。
/// @param sql 预先定义的完整 SQL，可以包含启动阶段执行的一组语句。
/// @return 整组语句执行成功时返回真。需要原子执行时由调用者提供事务。
bool execute(sqlite3* db, const char* sql)
{
    // 此接口用于不消费结果行的内部语句。查询实际生效值时走 Statement。
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

/// @brief 连接级事务守卫；任意提前返回都会撤销未提交的更新。
/// @details
/// 当前调用者在读前锁定写事务，读取的资格、限流计数或挑战状态在写入前保持有效。
/// @pre 同一连接上没有外层事务。守卫析构前连接须继续有效。
class Transaction
{
public:
    /// @brief 获取独占写事务，避免分步检查遇到另一进程的并发注册。
    /// @note IMMEDIATE 在检查前取得 SQLite 写权限，WAL
    /// 下在线备份仍可读取数据库。
    explicit Transaction(sqlite3* db)
        : m_db(execute(db, "BEGIN IMMEDIATE") ? db : nullptr)
    {
    }
    /// @brief 释放未提交事务。
    ~Transaction()
    {
        // 只有成功开启且仍由本对象管理的事务需要回滚。
        if ( m_db ) execute(m_db, "ROLLBACK");
    }
    /// @brief 是否成功取得写事务。
    explicit operator bool() const { return m_db != nullptr; }
    /// @brief 提交成功后撤销回滚职责。
    /// @pre 当前守卫成功开启事务且尚未提交。
    bool commit()
    {
        // COMMIT 失败后仍保留连接，离开作用域时尝试清理剩余事务。
        if ( !execute(m_db, "COMMIT") ) return false;
        m_db = nullptr;
        return true;
    }

private:
    /// @brief 仅在同一线程持有活动事务期间指向连接。
    sqlite3* m_db;
};

/// @brief 带类型绑定的临时 SQLite 语句，保证绑定值和实际 SQL 隔离。
/// @details 行读取保留 SQLite
/// 的返回状态，存在性检查需要区分查无记录和执行失败。 连接从准备语句到 finalize
/// 始终存活，且同一语句不在不同线程之间传递。
class Statement
{
public:
    /// @brief 准备语句并保持到作用域结束。
    /// @note 准备失败由后续 bind 报出，调用者可统一处理准备与参数错误。
    Statement(sqlite3* db, const char* sql)
    {
        sqlite3_stmt* stmt = nullptr;
        if ( sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK ) {
            m_stmt.reset(stmt);
        }
    }
    /// @brief 一次绑定整数和字符串参数；绑定失败禁止执行。
    /// @param args 按 SQL 问号顺序传入的参数。应覆盖语句要求的所有位置。
    /// @return 语句有效且所有参数绑定成功时返回真。
    template<typename... Args> bool bind(Args... args)
    {
        // SQLite 参数下标从 1 开始。无参数查询仍经这里检查准备是否成功。
        int index = 0;
        return m_stmt && (bindOne(++index, args) && ...);
    }
    /// @brief 执行或推进到下一行，保留 SQLite 的结束与错误区别。
    /// @pre 已成功绑定参数。读列之前应检查此次推进是否返回 SQLITE_ROW。
    int step() const { return sqlite3_step(m_stmt.get()); }
    /// @brief 读取整数列，调用者必须已经取得 SQLITE_ROW。
    /// @param index 从零开始的结果列下标，不使用绑定参数的下标规则。
    /// @note SQLite 把 NULL
    /// 转为零，额度查询借此处理没有历史发送记录的初始状态。
    std::int64_t number(int index) const
    {
        return sqlite3_column_int64(m_stmt.get(), index);
    }
    /// @brief 借用文本列直至当前语句推进或释放。
    /// @details
    /// 当前查询只读取模式标志、账户字段和摘要，调用者不持久保存此视图。
    std::string_view string(int index) const
    {
        // SQLite 保有这一行的文本内存。传给另一个语句时使用拷贝式绑定。
        const auto* text = sqlite3_column_text(m_stmt.get(), index);
        return text ? reinterpret_cast<const char*>(text) : "";
    }
    /// @brief 重用固定语句，调用者会覆盖全部绑定项。
    /// @note SQLite reset 只回到指令起点，上一轮绑定不会随之清空。
    bool reset() { return sqlite3_reset(m_stmt.get()) == SQLITE_OK; }

private:
    /// @brief 绑定有符号整数，时间戳和掩码在 SQLite 中均为 64 位。
    /// @note 秒级时间戳可能超过 32 位范围，掩码也最多占用 60 位。
    bool bindOne(int index, std::int64_t value)
    {
        return sqlite3_bind_int64(m_stmt.get(), index, value) == SQLITE_OK;
    }
    /// @brief 复制文本，确保 SQLite 不依赖调用者的缓冲生命周期。
    /// @pre 参数长度能放入 SQLite 的 int
    /// 长度参数，当前调用方只绑定短标识和邮箱。
    bool bindOne(int index, std::string_view value)
    {
        // 显式长度允许直接传入切出的 string_view，调用者无需补终止符。
        return sqlite3_bind_text(m_stmt.get(),
                                 index,
                                 value.data(),
                                 static_cast<int>(value.size()),
                                 SQLITE_TRANSIENT) == SQLITE_OK;
    }
    /// @brief 语句必须在其所属的连接关闭前释放。
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> m_stmt{
        nullptr, sqlite3_finalize
    };
};

/// @brief 执行不产生结果行的参数化语句。
/// @return SQLite
/// 完成语句时返回真。写入影响零行仍可能成功，数量由业务调用方判断。
template<typename... Args>
bool write(sqlite3* db, const char* sql, Args... args)
{
    Statement stmt(db, sql);
    // 参数出错时不推进语句；准备和绑定的失败由同一返回值交给事务调用者。
    return stmt.bind(args...) && stmt.step() == SQLITE_DONE;
}

/// @brief 返回一分钟内 [begin,end) 对应掩码，端点须位于 [0,60]。
/// @pre begin 不大于 end。偏移相对于活动分钟的 UTC 起点。
/// @param begin 首个计入统计的秒在分钟桶内的偏移。
/// @param end 不计入统计的右边界，允许恰好落在下一分钟。
/// @pre 起止均来自调用方和分钟区间的交集，最大位移为 60。
/// @return 低位对应较早的秒，可直接与该分钟任一平台的记录求交。
std::int64_t mask(int begin, int end)
{
    // 两个二次幂相减只置位半开区间内的秒，空区间自然得到零。
    // 用 64 位常量保证偏移取到整分钟边界 60 时仍可表示。
    return (std::int64_t{ 1 } << end) - (std::int64_t{ 1 } << begin);
}
/// @brief 将旧分钟桶聚合为每个账户的历史累计创作时间。
/// @details
/// 主键已经按账号、分钟、平台排序，回填只保留当前分钟位集和账号累加器。
/// 不为每次周报重扫历史，也不把跨平台同时写入的秒重复累计。
/// @param db 当前启动迁移使用的唯一连接，事务由调用者持有。
/// @return 完整扫描及每账号回填都成功时为真，任一步失败时调用者回滚。
/// @details 历史迁移与新活动入库必须遵循同一种并集口径。
/// 按行计数会把同一秒在不同平台的操作重复累计。
/// 迁移结果在公开主页上表现为全历史时长，与当前年度窗口无关。
/// @param db 正在执行账号模式迁移的数据库，调用者负责事务边界。
/// @return 任一账户的读取或更新失败时返回假，不发布部分迁移版本。
bool backfillLifetime(sqlite3* db)
{
    // 按账号主键、分钟、平台流式读取，数据库不必把所有历史搬进内存。
    Statement rows(db,
                   "SELECT account_id,minute,mask FROM activity "
                   "ORDER BY account_id,minute,platform");
    if ( !rows.bind() ) return false;
    // 空库不产生新的里程碑；只有读到账号活动后才可以写回。
    std::optional<std::int64_t> account;
    std::int64_t                minute  = 0;
    std::int64_t                total   = 0;
    std::uint64_t               merged  = 0;
    const auto                  publish = [&] {
        return !account ||
               write(db,
                     "UPDATE activity_milestones SET "
                     "total_seconds=? WHERE account_id=?",
                     // 补入当前分钟尚未结算的位图，不重复数上个完整分钟。
                     total + std::popcount(merged),
                     *account);
    };

    // 显式区分空表和读取故障，后者不能误判成零记录迁移成功。
    auto status = rows.step();
    for ( ; status == SQLITE_ROW; status = rows.step() ) {
        const auto id     = rows.number(0);
        const auto bucket = rows.number(1);
        // 切换账户时一次写出已完成总量；切换分钟只累计前一位集。
        // 账户切换同时关闭前一账户的最后一分钟。
        // 下一账户即使恰好从同一分钟开始也不能继承已合并的位集。
        // 首次进入时还没有历史账户需要提交。
        if ( account != id ) {
            if ( !publish() ) return false;
            account = id;
            total   = 0;
            merged  = 0;
            minute  = bucket;
        } else if ( minute != bucket ) {
            // 同一账户内，分钟改变意味着之前该分钟的所有平台已读完。
            // 先结算再清空，不能把本行的秒数并到上一分钟。
            total += std::popcount(merged);
            merged = 0;
            minute = bucket;
        }
        // 合并范围只限一个账号的一分钟。
        // 遇到空闲分钟时无须补行，因为没有任何位可贡献给总数。
        merged |= static_cast<std::uint64_t>(rows.number(2));
    }
    // 读失败必须放弃整个迁移事务，防止部分账户的总量被固定为零。
    // 最后账号没有后续行触发汇总，在确认游标到达末尾后单独发布。
    return status == SQLITE_DONE && publish();
}

/// @brief 在一个事务内把空库或旧版本升级到当前账户模式。
/// @param db 启动阶段由当前线程独占操作的 SQLite 连接。
/// @param version 当前持久化模式版本，零表示尚未初始化。
/// @pre 连接已暂时关闭外键，调用方须在本函数返回后恢复外键检查。
/// @return 所有迁移、外键校验和提交成功时返回真。
bool migrateSchema(sqlite3* db, int version)
{
    Transaction txn(db);
    if ( !txn ) return false;
    // 基础布局相当于 v5，空库从这一布局继续，旧库按原版本逐项补齐。
    if ( version == 0 ) {
        if ( !execute(db, SCHEMA) ) return false;
        version = 5;
    }
    // 保留旧账户一次邮件升级的能力，已签发的旧验证码继续使用缺省用途。
    if ( version == 1 && !execute(db, MIGRATE_PASSWORDS_AND_AVATARS) )
        return false;
    if ( version <= 2 && !execute(db, MIGRATE_PASSWORD_RESET) ) return false;
    // 仅尚未维护总量的旧库需要扫描历史分钟桶，v6 升级沿用已经聚合的总量。
    if ( version <= 3 &&
         (!execute(db, MIGRATE_LIFETIME_ACTIVITY) || !backfillLifetime(db)) )
        return false;
    if ( version <= 4 && !execute(db, MIGRATE_AVATAR_DISPLAY) ) return false;
    // v6 可能已有曾用名，复制后客户端才可继续用原归属同步未提交的统计。
    if ( version <= 5 && !execute(db, MIGRATE_USERNAME_HISTORY) ) return false;
    if ( version <= 6 && !execute(db, MIGRATE_CASE_SENSITIVE_USERNAMES) )
        return false;
    // 当前公开身份在原账户行上就地补齐，不需要再次重建曾用名和账户表。
    if ( version <= 7 && !execute(db, MIGRATE_PUBLIC_CREATOR_IDS) )
        return false;
    if ( version <= 8 && !execute(db, MIGRATE_CREATOR_CONTACTS) ) return false;
    if ( version <= 9 && !execute(db, MIGRATE_CLOUD_CREATOR_SETTINGS) )
        return false;
    if ( !execute(db, MIGRATE_CREATOR_ROOM_INVITES) ) return false;
    {
        // 有结果行意味着重建后存在失去所属账号的记录，提交前完整回滚。
        // 同时复核没有参与重建的设备会话和活动表仍引用到原账号编号。
        Statement foreignKeys(db, "PRAGMA foreign_key_check");
        if ( !foreignKeys.bind() || foreignKeys.step() != SQLITE_DONE )
            return false;
    }
    return txn.commit();
}

}  // namespace

/// @brief 由连接的 RAII 所有者调用，释放在线数据库句柄。
/// @pre 工作线程已结束使用连接，局部查询和事务守卫均已析构。
void ActivityStore::Close::operator()(sqlite3* db) const
{
    sqlite3_close(db);
}

/// @brief 打开持久化数据库，配置连接并在首次启动时创建模式。
/// @param path 部署端指定的数据文件路径，父目录须已存在且允许创建辅助文件。
/// @return 连接、日志模式、当前模式版本全部可用时返回真。
/// @details WAL 支持独立备份工具读取一致视图。
/// @note 模式版本未知时失败，旧程序不会覆盖新版本数据库布局。
/// @warning 仅在线程启动前调用，失败后不接受账户请求。
bool ActivityStore::open(const char* path)
{
    sqlite3* db = nullptr;
    // 冷启动完成后该连接由工作线程独占，SQLite 无需再串行化同一连接的访问。
    const auto status = sqlite3_open_v2(
        path,
        &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
        nullptr);
    // SQLite 可能在打开失败时交回可释放的句柄，统一由 RAII 接管。
    m_db.reset(db);
    // 给短暂锁竞争留重试窗口。外键和提交同步级别须设置到每次打开的连接。
    // FULL 要求 WAL 提交同步到存储，成功验证码兑换和活动写入据此对外确认。
    if ( status != SQLITE_OK || sqlite3_busy_timeout(db, 1000) != SQLITE_OK ||
         !execute(db, "PRAGMA foreign_keys=ON; PRAGMA synchronous=FULL;") ) {
        return false;
    }
    // 日志模式必须生效，避免把并发在线读取能力误报为可用。
    {
        // PRAGMA 返回实际状态。若数据库回落到其他模式，仍可能成功返回一行。
        Statement journal(db, "PRAGMA journal_mode=WAL");
        if ( !journal.bind() || journal.step() != SQLITE_ROW ||
             journal.string(0) != "wal" )
            return false;
    }
    int version = 0;
    {
        // 版本查询先结束并释放语句，再进入模式写事务。
        Statement schema(db, "PRAGMA user_version");
        if ( !schema.bind() || schema.step() != SQLITE_ROW ) return false;
        version = static_cast<int>(schema.number(0));
    }
    if ( version == 11 ) return true;
    if ( version < 0 || version > 11 ) return false;
    // DROP 旧账号表期间保留所有被引用的编号，避免 SQLite 执行级联删除。
    // 外键开关须在事务外设置，迁移返回后事务已经提交或回滚。
    // 只有迁移完成且恢复正常外键约束后，服务才对外接受账户操作。
    if ( !execute(db, "PRAGMA foreign_keys=OFF") ) return false;
    const bool migrated           = migrateSchema(db, version);
    const bool foreignKeysEnabled = execute(db, "PRAGMA foreign_keys=ON");
    return migrated && foreignKeysEnabled;
}

/// @brief 为注册、旧登录或密码重置预扣邮件额度并保存合格挑战。
/// @param username 协议层已校验、保留原始拼写的用户名。
/// @param email 域名已规范化、本地部分保持原始大小写的投递地址。
/// @param purpose 由协议入口指定用途，决定查询身份及后续认证权限。
/// @param passwordRequired 注册、密码重置或旧账户显式设密时必须提交密码。
/// @param challenge 随机挑战标识的摘要，用于后续定位记录。
/// @param digest 绑定该挑战的验证码摘要。
/// @param now 当前服务端 UTC 秒，用于限流和确定过期时间。
/// @details 资格检查、发送额度和挑战保存必须原子执行。SMTP 在事务外投递。
/// @return 可投递时返回空视图，重置邮箱未知时返回内部哨兵 no_recovery_email。
/// 该哨兵由协议层转换为同形应答，不向未验证的客户端公开邮箱注册状态。
std::string_view ActivityStore::beginChallenge(
    std::string_view username, std::string_view email,
    AccountChallengePurpose purpose, bool passwordRequired,
    std::string_view challenge, std::string_view digest, std::int64_t now)
{
    auto*       db = m_db.get();
    Transaction txn(db);
    if ( !txn ) return "storage_error";
    const bool signup = purpose == AccountChallengePurpose::Register;
    const bool resetPassword =
        purpose == AccountChallengePurpose::ResetPassword;
    std::string recoveryName;
    if ( resetPassword ) {
        // 仅用已验证邮箱查询，恢复流程允许用户忘记账号名。
        // SQLite 的 NOCASE
        // 用于唯一性；投递时仍须和已验证的邮箱本地部分精确匹配。
        Statement account(db,
                          "SELECT username,email FROM account WHERE email=?");
        if ( !account.bind(email) ) return "storage_error";
        const auto result = account.step();
        if ( result != SQLITE_ROW && result != SQLITE_DONE )
            return "storage_error";
        if ( result == SQLITE_ROW && account.string(1) == email )
            recoveryName = account.string(0);
    } else {
        // 注册阶段不预留用户名。只有取得邮件后才能占用名字，减少未验证注册抢占。
        // 注册时任一字段冲突即可拒绝，因此 OR 能利用两列各自的唯一约束。
        Statement account(db,
                          "SELECT username,email,password_hash FROM account "
                          "WHERE username=? OR email=?");
        if ( !account.bind(username, email) ) return "storage_error";
        const auto result = account.step();
        if ( result != SQLITE_ROW && result != SQLITE_DONE )
            return "storage_error";
        // 已验证的账户先于新注册请求，同邮箱或同名都不能覆盖旧记录。
        if ( signup && result == SQLITE_ROW ) return "account_unavailable";
        if ( signup ) {
            // 旧名仍用于离线创作时间和公开署名，不能由另一个账号注册。
            Statement reserved(
                db, "SELECT 1 FROM account_username_history WHERE username=?");
            if ( !reserved.bind(username) ) return "storage_error";
            const auto state = reserved.step();
            if ( state == SQLITE_ROW ) return "account_unavailable";
            if ( state != SQLITE_DONE ) return "storage_error";
        }
        // 旧版邮箱登录须精确匹配用户名和已验证邮箱的本地部分。
        // 这也阻止输入有效用户名配其他邮箱来取得账户会话。
        // 有密码账户不发旧版邮箱登录码，避免登录方式降级。
        if ( !signup &&
             (result != SQLITE_ROW || account.string(0) != username ||
              account.string(1) != email || !account.string(2).empty()) )
            return "account_unavailable";
    }
    // 每地址一分钟一次、每小时五次，并限制整个服务的投递量。
    {
        // 全局量、邮箱量和上次时间来自同一个滚动窗口，共用按发送时间的范围查询。
        // 邮箱比较沿用列的 NOCASE 排序规则，地址大小写变化不会重置额度。
        Statement rate(db,
                       "SELECT count(*),sum(email=?),"
                       "max(CASE WHEN email=? THEN sent_at ELSE 0 END) "
                       "FROM mail_attempt WHERE sent_at>?");
        if ( !rate.bind(email, email, now - 3600) || rate.step() != SQLITE_ROW )
            return "storage_error";
        // 新邮箱的最近发送时间按零处理，冷却时间以服务端接收时间为准。
        if ( rate.number(0) >= 60 || rate.number(1) >= 5 ||
             now - rate.number(2) < 60 )
            return "mail_rate_limited";
    }
    // 未匹配邮箱也消费同一限流额度，但不保存可兑换的挑战、不发送邮件。
    // 将两种情况统一计数，避免重复请求从冷却响应差异推断邮箱注册状态。
    if ( !write(db, "DELETE FROM mail_attempt WHERE sent_at<=?", now - 3600) ||
         !write(db,
                "INSERT INTO mail_attempt(email,sent_at) VALUES(?,?)",
                email,
                now) )
        return "storage_error";
    // 对未知邮箱只保留一次请求额度。没有挑战行就不能用短码兑换。
    if ( resetPassword && recoveryName.empty() )
        return txn.commit() ? "no_recovery_email" : "storage_error";

    // 额度与挑战先提交再投递。SMTP 失败也保留额度，避免故障期间反复重试。
    // 同邮箱新挑战替换此前生成的验证码，避免先后两封邮件交叉使用。
    // 数据库写入失败时不发邮件，用户不会收到服务端无法验证的验证码。
    // 挑战和会话读操作本身检查到期时间。这里顺带清理过期数据，无需独立扫描线程。
    const bool persisted =
        write(db,
              "DELETE FROM challenge WHERE expires<=? OR email=?",
              now,
              email) &&
        write(db, "DELETE FROM session WHERE expires<=?", now) &&
        write(db,
              "INSERT INTO challenge(id,digest,email,username,signup,expires,"
              "password_required,password_reset) VALUES(?,?,?,?,?,?,?,?)",
              challenge,
              digest,
              email,
              resetPassword ? std::string_view(recoveryName) : username,
              signup,
              now + 600,
              passwordRequired,
              resetPassword);
    return persisted && txn.commit() ? "" : "storage_error";
}

/// @brief 尽力清理投递失败的挑战。
/// @details SMTP 失败后删除不可交付的挑战。额度保持独立，使故障重试仍限频。
void ActivityStore::discardChallenge(std::string_view challenge)
{
    // 按本次摘要删除，以免误删同邮箱稍后保存的挑战。失败时该行仍会按原时间过期。
    write(m_db.get(), "DELETE FROM challenge WHERE id=?", challenge);
}

/// @brief 校验邮箱挑战，根据用途认证账户或仅更新密码并吊销会话。
/// @param challenge 协议层对客户端挑战标识计算的摘要。
/// @param digest 协议层对该挑战与用户所填验证码计算的摘要。
/// @param sessionDigest 新生成的设备凭据摘要，原始凭据只由协议层发给客户端。
/// @param password 校验验证码后才派生密码；仅旧版登录允许为空。
/// @param resetPassword 请求只能兑换对应的重置挑战，不可兑换注册或登录挑战。
/// @param now 用于验证挑战和建立会话期限的服务端 UTC 秒。
/// @param username 成功时回填本次认证账户的规范用户名。
/// @return 成功返回空视图，业务拒绝和底层写入失败使用不同的稳定错误码。
std::string_view ActivityStore::verifyChallenge(
    std::string_view challenge, std::string_view digest,
    std::string_view sessionDigest, std::string_view password,
    bool resetPassword, std::int64_t now, std::string& username)
{
    auto*       db = m_db.get();
    Transaction txn(db);
    if ( !txn ) return "storage_error";
    // 只用随机挑战摘要定位有效记录。过期、猜错过多和无记录共享返回码。
    Statement row(
        db,
        "SELECT email,username,signup,digest,password_required "
        "FROM challenge "
        "WHERE id=? AND expires>? AND attempts<5 AND password_reset=?");
    // 其他用途的挑战不可以交换，也不增加另一路径的错误计数。
    if ( !row.bind(challenge, now, resetPassword) ) return "storage_error";
    const auto result = row.step();
    // 查询没有符合条件的行时是正常的校验拒绝，其余非 ROW 状态视作故障。
    if ( result == SQLITE_DONE ) return "invalid_code";
    if ( result != SQLITE_ROW ) return "storage_error";
    // OTP 摘要以固定宽度比较，错误响应的耗时不暴露匹配前缀。
    const auto expected = row.string(3);
    if ( digest.size() != expected.size() ||
         mbedtls_ct_memcmp(digest.data(), expected.data(), digest.size()) !=
             0 ) {
        // 错误次数必须与验证结果一起提交，避免重试回滚掉计数。
        return write(db,
                     "UPDATE challenge SET attempts=attempts+1 WHERE id=?",
                     challenge) &&
                       txn.commit()
                   ? "invalid_code"
                   : "storage_error";
    }
    // 必填密码缺失时保留有效挑战。用户补填后无需额外请求一封邮件。
    // 先核对有效短码才派生密码，拒绝请求不会持有 SQLite 写权限执行大量计算。
    // 正确短码的派生保持在事务内，注册与消费仍一次提交，备份可从 WAL 并发读取。
    // 从旧库迁移的注册挑战也必须设置密码；只允许已存在的旧账户进行无密码登录。
    if ( (resetPassword || row.number(2) || row.number(4)) && password.empty() )
        return "invalid_password";
    // 每次合法验证最多派生一次。空值只用于保持旧账户的原有登录能力。
    const auto passwordHash =
        password.empty() ? std::string{} : hashPassword(password);
    if ( !password.empty() && passwordHash.empty() )
        return "service_unavailable";
    if ( resetPassword ) {
        // 绑定到签发时验证的账号和邮箱，不能把短码用于任意用户名。
        if ( !write(db,
                    "UPDATE account SET password_hash=? WHERE username=? AND "
                    "email=?",
                    passwordHash,
                    row.string(1),
                    row.string(0)) )
            return "storage_error";
        if ( sqlite3_changes(db) != 1 ) return "account_unavailable";
        // 密码变化、设备吊销和短码消费都受同一事务保护；失败不产生半完成状态。
        // 协作信令连接使用独立协议，账号会话失效不会关闭房间连接。
        if ( !write(db,
                    "DELETE FROM session WHERE account_id IN "
                    "(SELECT id FROM account WHERE username=? AND email=?)",
                    row.string(1),
                    row.string(0)) )
            return "storage_error";
    } else if ( row.number(2) != 0 ) {
        // UNIQUE 是最终裁决；两个待验证邮箱可能选择了相同用户名。
        // 验证期间的改名也会占用名称。这里复查曾用名，以覆盖已发送的注册邮件。
        if ( !write(db,
                    "INSERT INTO account(username,email,password_hash) "
                    "SELECT ?,?,? WHERE NOT EXISTS(SELECT 1 "
                    "FROM account_username_history WHERE username=?) "
                    "ON CONFLICT DO NOTHING",
                    row.string(1),
                    row.string(0),
                    passwordHash,
                    row.string(1)) ) {
            return "storage_error";
        }
        if ( sqlite3_changes(db) != 1 ) return "account_unavailable";
    } else {
        // 升级只允许填补空密码。已设置密码的账户不能用过期流程绕过密码登录。
        if ( !write(db,
                    "UPDATE account SET password_hash=? "
                    "WHERE username=? AND email=? AND password_hash=''",
                    passwordHash,
                    row.string(1),
                    row.string(0)) )
            return "storage_error";
        if ( sqlite3_changes(db) != 1 ) return "account_unavailable";
    }
    // 用挑战固定的账户字段解析主键。登录路径只为已验证且仍存在的账户签发会话。
    // INSERT SELECT 找不到匹配账户时不会触发 SQLite
    // 错误，所以还需核对写入行数。
    // 会话写入与挑战消费同事务提交，成功后同一验证码不能再次签发设备会话。
    if ( !resetPassword &&
         (!write(db,
                 "INSERT INTO session(digest,account_id,expires) "
                 "SELECT ?,id,? FROM account WHERE username=? AND email=?",
                 sessionDigest,
                 now + SESSION_IDLE_SECONDS,
                 row.string(1),
                 row.string(0)) ||
          sqlite3_changes(db) != 1) )
        return "storage_error";
    // 消费失败会回滚密码与会话变更，让客户端能够一致地重试。
    // 重置也必须消费挑战；成功应答只回填用户名，不签发设备令牌。
    if ( !write(db, "DELETE FROM challenge WHERE id=?", challenge) )
        return "storage_error";
    // 成功姓名由挑战中的规范值提供，不能用本次 verify 附带的任意显示名覆盖。
    // 提交后输出不再依赖 SQLite 当前行的借用指针。
    const std::string verifiedUsername(row.string(1));
    if ( !txn.commit() ) return "storage_error";
    username = verifiedUsername;
    return "";
}

/// @brief 比对密码摘要并为正确凭据签发新会话。
/// @details 口令派生期间不占用写事务，签发时已可复用规范用户名和账户主键。
/// @param canonical 仅在会话提交后写出，不允许调用者先用未验证的姓名更新 UI。
/// @return 错误凭据共享同一个业务错误码，存储问题仍可单独诊断。
std::string_view ActivityStore::loginWithPassword(
    std::string_view username, std::string_view password,
    std::string_view sessionDigest, std::int64_t now, std::string& canonical)
{
    auto*        db   = m_db.get();
    std::int64_t user = 0;
    std::string  name;
    std::string  stored;
    {
        // 复制后立即释放查询。较慢的派生过程不应让 SQLite WAL 保持读快照。
        Statement row(
            db,
            "SELECT id,username,password_hash FROM account WHERE username=?");
        if ( !row.bind(username) ) return "storage_error";
        const auto step = row.step();
        if ( step != SQLITE_ROW && step != SQLITE_DONE ) return "storage_error";
        // 不存在的用户保留空记录进入派生，不从账户状态提前暴露用户名。
        if ( step == SQLITE_ROW ) {
            user   = row.number(0);
            name   = row.string(1);
            stored = row.string(2);
        }
    }
    // 不存在、未升级和密码错误使用相同的派生过程与可见错误。
    if ( !matchesPassword(password, stored) ) return "invalid_credentials";
    Transaction txn(db);
    // 密码登录无需触发邮件，因此在成功签发时也低成本回收已过期的会话。
    if ( !txn || !write(db, "DELETE FROM session WHERE expires<=?", now) ||
         !write(db,
                "INSERT INTO session(digest,account_id,expires) VALUES(?,?,?)",
                sessionDigest,
                user,
                now + SESSION_IDLE_SECONDS) ||
         !txn.commit() )
        return "storage_error";
    // 认证和资料请求共用持久化姓名，客户端可以安全锁定署名。
    canonical = std::move(name);
    return "";
}

/// @brief 仅查找账户名，避免为密码检查读取头像等大字段。
/// @param user 已通过会话校验的账户主键。
/// @return 查询失败或已无此账户时返回空名称。
std::string ActivityStore::accountName(std::int64_t user) const
{
    // 从主键索引取名称，统一登录与变更密码的限额身份。
    Statement row(m_db.get(), "SELECT username FROM account WHERE id=?");
    if ( !row.bind(user) || row.step() != SQLITE_ROW ) return {};
    return std::string(row.string(0));
}

/// @brief 在同一查询快照内取得当前名和历史名，仅用于已验证的展览请求。
/// @param user 已完成会话认证的账户编号，访客不存在对应记录。
/// @return 规范名放在首位，调用者可直接用它作为新发布内容的署名。
std::vector<std::string> ActivityStore::accountNames(std::int64_t user) const
{
    // 未登录的展览请求直接使用公开视图，无需读取账号库。
    if ( user <= 0 ) return {};
    // 编号可能由人工删除后复用。旧名称还必须属于同一个已验证邮箱。
    // 当前账号没有历史行时，首条查询仍提供写入新发布内容所需的名称。
    // SQL 的排序把当前名放在首位，并保持多个曾用名的持久插入顺序。
    Statement row(
        m_db.get(),
        "SELECT username,0 FROM account WHERE id=? UNION ALL "
        "SELECT h.username,h.id FROM account_username_history h "
        "JOIN account a ON a.id=h.account_id AND a.email=h.owner_email "
        "WHERE h.account_id=? ORDER BY 2");
    if ( !row.bind(user, user) ) return {};
    std::vector<std::string> names;
    int                      status = SQLITE_OK;
    while ( (status = row.step()) == SQLITE_ROW )
        names.emplace_back(row.string(0));
    // 读取中途失败不能把部分结果当作完整的已认证身份。
    // 空结果无法通过展览作者权限校验，公开列表仍可按访客格式返回。
    if ( status != SQLITE_DONE ) return {};
    return names;
}

/// @brief 返回首次改名前的规范名，用于兼容以旧用户名分区的离线数据。
/// @param username 服务端刚确认的当前名，调用方只能在认证成功后使用。
/// @return 查询不到账号时为空；从未改名时返回当前名字。
std::string ActivityStore::activityName(std::string_view username) const
{
    // 按记录顺序取第一次改名前的名称，之后改回曾用名也不会改变此值。
    // 已有出站记录使用原名称做本机分区；这里保留其原始大小写和字节形式。
    // 当前名回退值只适用于没有符合归属条件的历史行的账户。
    // 该名称只从成功认证的协议路径返回，登录仍只核对当前用户名。
    Statement row(m_db.get(),
                  "SELECT coalesce((SELECT h.username "
                  "FROM account_username_history h "
                  "WHERE h.account_id=a.id AND h.owner_email=a.email "
                  "ORDER BY h.id LIMIT 1),a.username) "
                  "FROM account a WHERE a.username=?");
    if ( !row.bind(username) || row.step() != SQLITE_ROW ) return {};
    return std::string(row.string(0));
}

/// @brief 一次事务内验证新名的所有权、保留旧名并切换登录名。
/// @details 仅改账号表的名称字段，按账号编号关联的令牌和创作统计继续有效。
/// @param user 由已认证的令牌解析的账号编号。
/// @param username 按注册协议预检、保留原始拼写的新名称。
/// @return 成功时为空，其他账户占用当前名或旧名时返回冲突。
std::string_view ActivityStore::changeUsername(std::int64_t     user,
                                               std::string_view username)
{
    auto*       db = m_db.get();
    Transaction txn(db);
    if ( !txn ) return "storage_error";
    const auto previous = accountName(user);
    if ( previous.empty() ) return "storage_error";
    // 同名提交是一次成功的空更新，也覆盖改名已提交但回复丢失的重试。
    if ( previous == username ) return "";
    // 改回本人曾用名时复用该历史记录。已被其他账号占用的名称不能接管。
    // 当前名由 account 的唯一约束负责，历史名必须同时匹配账号编号和邮箱。
    // 在同一写事务内核对两处名称，注册或另一个改名不能插入竞争记录。
    if ( !write(db,
                "UPDATE OR IGNORE account SET username=? WHERE id=? "
                "AND NOT EXISTS(SELECT 1 FROM account_username_history h "
                "WHERE h.username=? AND (h.account_id<>account.id "
                "OR h.owner_email<>account.email))",
                username,
                user,
                username) )
        return "storage_error";
    if ( sqlite3_changes(db) != 1 ) return "username_unavailable";
    // 更新失败或历史写入失败都回滚，旧名继续标识此前累积的离线统计。
    // 记录的邮箱也参与归属校验，因为账号编号可能被人工删除后复用。
    // 改回历史名之后再离开它不会新增记录，从而保留首次使用的顺序。
    if ( !write(db,
                "INSERT INTO "
                "account_username_history(account_id,owner_email,username) "
                "SELECT id,email,? FROM account WHERE id=? "
                "ON CONFLICT(username) DO NOTHING",
                previous,
                user) )
        return "storage_error";
    // 已投递的找回码仍绑定同一邮箱和账号，只更新核对时使用的规范名称。
    // 注册挑战保持原名，兑换时仍会检查当前名和历史名的占用。
    // 挑战内容随改名事务一起提交，任何失败都保留改名前可用的找回码。
    if ( !write(
             db,
             "UPDATE challenge SET username=? WHERE password_reset=1 "
             "AND username=? AND email=(SELECT email FROM account WHERE id=?)",
             username,
             previous,
             user) )
        return "storage_error";
    return txn.commit() ? "" : "storage_error";
}

/// @brief 使用当前密码证明身份后更新已有账户。
/// @param user 会话认证得到的账户主键，不接受表单中的账户标识。
/// @param current 当前密码，已通过协议的长度和格式预检。
/// @param replacement 新密码，必须符合与注册相同的输入规则。
/// @return 成功返回空视图；失败时保持原密码、会话和挑战。
std::string_view ActivityStore::changePassword(std::int64_t     user,
                                               std::string_view current,
                                               std::string_view replacement)
{
    auto*       db = m_db.get();
    std::string stored;
    {
        // 读语句在派生前释放，不让耗时的密码验证持有 SQLite 快照。
        Statement row(db, "SELECT password_hash FROM account WHERE id=?");
        if ( !row.bind(user) || row.step() != SQLITE_ROW )
            return "storage_error";
        stored = row.string(0);
    }
    // 无密码的旧账户只能走邮箱找回，不能以空密码通过旧密码验证。
    if ( !matchesPassword(current, stored) ) return "invalid_current_password";
    // 验证通过后生成新盐和摘要，数据库始终只接收派生后的记录。
    const auto updated = hashPassword(replacement);
    if ( updated.empty() ) return "service_unavailable";

    Transaction txn(db);
    // 比对已验证的摘要，避免在派生期间发生的密码变化被旧请求覆盖。
    // 查不到匹配行时守卫回滚，不撤销别的进程随后建立的会话。
    if ( !txn || !write(db,
                        "UPDATE account SET password_hash=? "
                        "WHERE id=? AND password_hash=?",
                        updated,
                        user,
                        stored) )
        return "storage_error";
    if ( sqlite3_changes(db) != 1 ) return "invalid_current_password";
    // 已发的找回码和各设备令牌一起失效，避免重置后的旧凭据仍可使用。
    // 两个清理操作和写入摘要必须一次提交，保留其他账户和统计表。
    const bool revoked =
        write(db, "DELETE FROM session WHERE account_id=?", user) &&
        write(db,
              "DELETE FROM challenge WHERE password_reset=1 AND "
              "email=(SELECT email FROM account WHERE id=?)",
              user);
    return revoked && txn.commit() ? "" : "storage_error";
}

/// @brief 校验发来的凭据并在合理的粒度下延长闲置期限。
/// @param digest 客户端会话凭据的摘要。
/// @param now 服务端 UTC 秒，用于拒绝到期会话。
/// @param resume 启动时的资料请求可立即续期，无需等到常规节流边界。
/// @return 只有过期或已撤销的令牌返回 unauthorized，存储故障不要求重新登录。
std::expected<std::int64_t, std::string_view> ActivityStore::sessionUser(
    std::string_view digest, std::int64_t now, bool resume)
{
    auto*        db      = m_db.get();
    std::int64_t user    = 0;
    std::int64_t expires = 0;
    {
        // 读取语句在续期写入前释放。该连接由账户工作线程串行调用，
        // 无其它处理帧能在读写两条语句之间插入退出或改密。
        Statement stmt(db,
                       "SELECT account_id,expires FROM session WHERE digest=? "
                       "AND expires>?");
        if ( !stmt.bind(digest, now) ) return std::unexpected("storage_error");
        // 无匹配行的正常结束和 SQLite 执行失败必须区分。
        // 客户端收到执行失败仍保留凭据，以便稍后重试。
        const auto result = stmt.step();
        if ( result == SQLITE_DONE ) return std::unexpected("unauthorized");
        if ( result != SQLITE_ROW ) return std::unexpected("storage_error");
        user    = stmt.number(0);
        expires = stmt.number(1);
    }
    // 正常在线周报约一分钟一次；同一分钟内的头像分片和补传不重复写库。
    // 不更新已过期行，避免从检查到写入期间被撤销的会话重新生效。
    if ( expires < now + SESSION_IDLE_SECONDS &&
         (resume || expires <= now + SESSION_IDLE_SECONDS - 60) ) {
        if ( !write(db,
                    "UPDATE session SET expires=? WHERE digest=? AND expires>?",
                    now + SESSION_IDLE_SECONDS,
                    digest,
                    now) )
            return std::unexpected("storage_error");
        // 写入由摘要和仍有效的到期条件共同限定，无法续期即不允许本次访问。
        if ( sqlite3_changes(db) != 1 ) return std::unexpected("unauthorized");
    }
    return user;
}

/// @brief 按摘要撤销指定设备会话。
/// @details 在网络重试中重复删除同一会话不会改变其他设备的登录状态。
/// @return 语句成功执行时为真，已不存在的会话视为撤销完成。
bool ActivityStore::revoke(std::string_view digest)
{
    return write(m_db.get(), "DELETE FROM session WHERE digest=?", digest);
}

/// @brief 只读取指定账户的数据；不对其他账户暴露邮箱和头像。
/// @param user 从已经认证的令牌查出的真实账户主键。
/// @return 账户存在时返回当前姓名、邮箱和头像，无头像时 Base64 文本为空。
/// @note 输出不携带会话凭据或密码记录，避免网络层序列化内部身份。
/// @details 所有者资料与公开主页使用不同的返回类型。
/// 此处的身份绑定用于设置页和已有会话恢复，不用于展示其他账号。
/// @note 新增私人偏好无需同时更改公开查询的字段集合。
std::optional<AccountProfile> ActivityStore::profile(std::int64_t user) const
{
    Statement row(
        m_db.get(),
        "SELECT username,email,avatar_base64,avatar_placement,avatar_circular "
        "FROM account WHERE id=?");
    if ( !row.bind(user) || row.step() != SQLITE_ROW ) return std::nullopt;
    // 返回独立文本，确保 SQLite 释放本语句后仍可序列化应答。
    // 用户资料体积由上传上限限定。复制三个字段后即可释放本次查询。
    // 同一数据库读取快照涵盖资料和固定名，在并发改名时两者不会来自不同版本。
    auto stableName = activityName(row.string(0));
    if ( stableName.empty() ) return std::nullopt;
    return AccountProfile{ std::string(row.string(0)),
                           std::string(row.string(1)),
                           std::string(row.string(2)),
                           { static_cast<int>(row.number(3)),
                             row.number(4) != 0 },
                           std::move(stableName) };
}

/// @brief 只读取公开资料，避免把私有字段带入访客应答的构造范围。
/// @param creatorId 服务端分配的公开标识，不是可登录的用户名或凭据。
/// @return 不存在时为空。头像为空时仍会返回对应账户的规范名。
/// @details 公开身份有独立的读取频率。关注列表头像、聊天署名和头像续传
/// 都可能调用本接口，不能在这里隐式加载活动日历。
/// @note 先确定该 ID 的当前身份，再由端点按首段请求决定是否附加统计。
/// 未设置头像的账户同样可以有完整的年度活动。
std::optional<PublicCreatorProfile> ActivityStore::publicCreator(
    std::string_view creatorId) const
{
    // 专用索引以随机标识点查，无需通过可变用户名扫描账户。
    Statement row(
        m_db.get(),
        "SELECT username,avatar_base64 FROM account WHERE creator_id=?");
    if ( !row.bind(creatorId) || row.step() != SQLITE_ROW ) return std::nullopt;
    // SQLite 字段借用当前语句，跨工作线程发送前转成交付方自己的文本。
    return PublicCreatorProfile{ std::string(row.string(0)),
                                 std::string(row.string(1)) };
}

/// @brief 使用发布快照核验公开链接，避免把历史作品误归到新账户。
/// @warning 只在冷路径读取；调用者须先校验发布内容当前为实名。
/// @param user 已验证公开作品对应的账户编号，只在存储层参与匹配。
/// @param username 作品保存时的署名，可能早于创作者最近一次改名。
/// @return 仅在账号与署名同时匹配时交付主页地址，空串表示不可链接。
/// @note 只按当前用户名查找会将旧署名错误地指向后来使用该名称的人。
std::string ActivityStore::publishedCreatorId(std::int64_t     user,
                                              std::string_view username) const
{
    const auto query =
        std::string("SELECT creator_id ") + PUBLISHED_CREATOR_MATCH;
    Statement row(m_db.get(), query.c_str());
    // 只读标识不依赖头像是否设置。无图用户仍然可以从署名打开公开资料。
    if ( !row.bind(user, username, username) || row.step() != SQLITE_ROW )
        return {};
    return std::string(row.string(0));
}

/// @brief 搜索与分页均按同一列顺序读取本人可见的关注状态。
/// @param row 只有本人主动关注的关系才参与连接，未关注时关系两列为零。
/// @return 独立持有名称和公开编号，不跨语句保留 SQLite 的字符串视图。
static CreatorContact readContact(const Statement& row)
{
    // 单向关注同样可以看在线状态，互关只影响邀请权限。
    const auto state = row.number(2) == 0 ? CreatorContactState::None
                       : row.number(3)    ? CreatorContactState::Mutual
                                          : CreatorContactState::Following;
    return { std::string(row.string(0)),
             std::string(row.string(1)),
             state,
             state != CreatorContactState::None && row.number(4) != 0 };
}

/// @brief 区分大小写搜索当前用户名，仅主动关注者可见目标的心跳。
/// @details 反向单关注在左连接中表现为没有关系，避免意外公开关注者列表。
std::expected<CreatorContact, std::string_view> ActivityStore::findContact(
    std::int64_t user, std::string_view username, std::int64_t now,
    std::int64_t onlineSince) const
{
    // 通过用户名索引定位候选账号，再以排序后的主键配对关系；历史名称不参与搜索。
    Statement row(m_db.get(), R"sql(
        SELECT a.creator_id, a.username, f.requester, f.accepted,
            CASE WHEN f.requester IS NOT NULL THEN EXISTS(
                SELECT 1 FROM session s JOIN creator_presence p ON p.session_digest=s.digest
                WHERE s.account_id=a.id AND s.expires>?1 AND p.last_seen>=?2)
            ELSE 0 END
        FROM account a LEFT JOIN creator_friend f
            ON f.low_id=min(?3,a.id) AND f.high_id=max(?3,a.id)
            AND (f.requester=?3 OR f.accepted=1)
        WHERE a.username=?4 COLLATE BINARY AND a.id<>?3
    )sql");
    if ( !row.bind(now, onlineSince, user, username) )
        return std::unexpected("storage_error");
    const auto status = row.step();
    if ( status == SQLITE_DONE ) return std::unexpected("not_found");
    if ( status != SQLITE_ROW ) return std::unexpected("storage_error");
    return readContact(row);
}

/// @brief 刷新当前设备的在线状态，并取得按不变公开标识分页的关系列表。
/// @details 在分页之前过滤反向单关注，确保每页和续页游标只包含本人关注的账号。
std::expected<std::vector<CreatorContact>, std::string_view>
ActivityStore::contacts(std::int64_t user, std::string_view sessionDigest,
                        std::int64_t now, std::int64_t onlineSince,
                        std::string_view after)
{
    auto* db = m_db.get();
    // 心跳只能落到仍有效的认证会话。短时间重复刷新不额外写 WAL。
    if ( after.empty() && !write(db,
                                 R"sql(
        INSERT INTO creator_presence(session_digest,last_seen)
        SELECT digest,?2 FROM session WHERE digest=?1 AND account_id=?3 AND expires>?2
        ON CONFLICT(session_digest) DO UPDATE SET last_seen=excluded.last_seen
        WHERE creator_presence.last_seen < excluded.last_seen-5
    )sql",
                                 sessionDigest,
                                 now,
                                 user) )
        return std::unexpected("storage_error");

    // 按两个索引分别取出当前账号位于低端和高端的关系。
    // 两组记录由严格的 low_id < high_id 保证不相交，不需要去重。
    Statement rows(db, R"sql(
        WITH related(peer,requester,accepted) AS (
            SELECT high_id,requester,accepted FROM creator_friend WHERE low_id=?1
            UNION ALL
            SELECT low_id,requester,accepted FROM creator_friend WHERE high_id=?1)
        SELECT a.creator_id,a.username,f.requester,f.accepted,
            EXISTS(SELECT 1 FROM session s JOIN creator_presence p ON p.session_digest=s.digest
                   WHERE s.account_id=a.id AND s.expires>?2 AND p.last_seen>=?3)
        FROM related f JOIN account a ON a.id=f.peer
        WHERE (f.requester=?1 OR f.accepted=1) AND a.creator_id>coalesce(?4,'')
        ORDER BY a.creator_id LIMIT ?5
    )sql");
    // 多读一行仅用于决定是否公布续页游标，改名不会让已读记录跳页。
    if ( !rows.bind(
             user, now, onlineSince, after, CREATOR_CONTACT_PAGE_SIZE + 1) )
        return std::unexpected("storage_error");
    std::vector<CreatorContact> result;
    int                         status;
    while ( (status = rows.step()) == SQLITE_ROW )
        result.push_back(readContact(rows));
    if ( status != SQLITE_DONE ) return std::unexpected("storage_error");
    return result;
}

/// @brief 在同一事务内修改自己的关注、撤销失效邀请并取得联系人回执。
/// @param user 已认证的账号编号，绝不接受客户端指定发起方。
/// @param creatorId 稳定的目标编号，输入过的用户名可能已发生变化。
/// @param following 期望的最终状态，设备重试不应翻转已确认的选择。
/// @param now 服务器时钟，用来排除到期会话。
/// @param onlineSince 判断在线状态的下限，与列表和邀请校验一致。
/// @return 只返回当前方向可见的公开字段，失败时整笔关系变更回滚。
std::expected<CreatorContact, std::string_view> ActivityStore::setFollowing(
    std::int64_t user, std::string_view creatorId, bool following,
    std::int64_t now, std::int64_t onlineSince)
{
    auto*       db = m_db.get();
    Transaction txn(db);
    if ( !txn ) return std::unexpected("storage_error");
    std::int64_t peer;
    std::string  username;
    {
        // 排除本人；按公开编号确认当前名称，后续读回与改名操作不会交错。
        Statement row(
            db, "SELECT id,username FROM account WHERE creator_id=? AND id<>?");
        if ( !row.bind(creatorId, user) )
            return std::unexpected("storage_error");
        const auto status = row.step();
        if ( status == SQLITE_DONE ) return std::unexpected("not_found");
        if ( status != SQLITE_ROW ) return std::unexpected("storage_error");
        peer     = row.number(0);
        username = row.string(1);
    }
    const auto low  = std::min(user, peer);
    const auto high = std::max(user, peer);
    if ( following ) {
        // 同向重试不改变记录，只有补上另一方的意愿才升级为互关。
        if ( !write(db,
                    R"sql(
            INSERT INTO creator_friend(low_id,high_id,requester) VALUES(?,?,?)
            ON CONFLICT(low_id,high_id) DO UPDATE SET accepted=1
            WHERE requester<>excluded.requester AND accepted=0
        )sql",
                    low,
                    high,
                    user) )
            return std::unexpected("storage_error");
    } else {
        // 先删除本人的单向关注，再将互关降为对方单向关注。
        // 已经只有对方关注时两条语句都不会修改对方的记录。
        if ( !write(db,
                    "DELETE FROM creator_friend WHERE low_id=? AND high_id=? "
                    "AND requester=? AND accepted=0",
                    low,
                    high,
                    user) ||
             !write(db,
                    "UPDATE creator_friend SET requester=?,accepted=0 "
                    "WHERE low_id=? AND high_id=? AND accepted=1",
                    peer,
                    low,
                    high) )
            return std::unexpected("storage_error");

        // 双向邀请在互关解除时一并失效，包括已接受但还未交接的房间凭据。
        // 重新关注也不能恢复旧凭据。已进入的协作会话由房间自身管理。
        if ( !write(db,
                    R"sql(
            DELETE FROM creator_room_invite
            WHERE (sender=?1 AND recipient=?2) OR (sender=?2 AND recipient=?1)
        )sql",
                    user,
                    peer) )
            return std::unexpected("storage_error");
    }
    // 复用搜索投影，取消关注的回执不会泄露对方的在线状态。
    auto result = findContact(user, username, now, onlineSince);
    if ( !result || result->m_creatorId != creatorId || !txn.commit() )
        return std::unexpected("storage_error");
    return result;
}

/// @brief 通过认证账户的主键读取设置。版本和正文来自同一次快照。
/// @param includeContent 为假时不读取正文，便于在确认操作前比较时间。
std::expected<CloudCreatorSettings, std::string_view>
ActivityStore::cloudSettings(std::int64_t user, bool includeContent) const
{
    Statement row(m_db.get(),
                  includeContent ? "SELECT revision,updated_at,content FROM "
                                   "creator_cloud_settings WHERE account_id=?"
                                 : "SELECT revision,updated_at,'' FROM "
                                   "creator_cloud_settings WHERE account_id=?");
    if ( !row.bind(user) ) return std::unexpected("storage_error");
    const auto status = row.step();
    // 空文档和读取出错必须分开，只有前者可以作为首次上传的预期版本。
    if ( status == SQLITE_DONE ) return CloudCreatorSettings{};
    if ( status != SQLITE_ROW ) return std::unexpected("storage_error");
    return CloudCreatorSettings{ row.number(0),
                                 row.number(1),
                                 std::string(row.string(2)) };
}

/// @brief 使用乐观版本检查更新一份设置，SQL 成功与否决定客户端是否显示已同步。
/// @param expectedRevision 最后一次发给客户端确认的版本。零只允许初次创建。
/// @param settings 协议层校验过的有界 JSON 对象。
std::expected<CloudCreatorSettings, std::string_view>
ActivityStore::saveCloudSettings(std::int64_t     user,
                                 std::int64_t     expectedRevision,
                                 std::string_view settings, std::int64_t now)
{
    // 检查及更新在同一条 SQLite 语句内，避免两台设备都通过相同版本的检查。
    Statement row(m_db.get(), R"sql(
        INSERT INTO creator_cloud_settings(account_id,revision,updated_at,content)
        SELECT ?1,1,?2,?3 WHERE ?4=0 OR EXISTS(
            SELECT 1 FROM creator_cloud_settings WHERE account_id=?1 AND revision=?4)
        ON CONFLICT(account_id) DO UPDATE SET
            revision=revision+1,updated_at=excluded.updated_at,content=excluded.content
        WHERE revision=?4
        RETURNING revision,updated_at
    )sql");
    if ( !row.bind(user, now, settings, expectedRevision) )
        return std::unexpected("storage_error");
    const auto status = row.step();
    if ( status == SQLITE_DONE ) return std::unexpected("settings_changed");
    if ( status != SQLITE_ROW ) return std::unexpected("storage_error");
    const CloudCreatorSettings result{ row.number(0), row.number(1), {} };
    // RETURNING 第一行只代表语句已执行，提前离开还没确认最终提交是否成功。
    if ( row.step() != SQLITE_DONE ) return std::unexpected("storage_error");
    return result;
}

/// @brief 检查互关及有效在线会话，并短期保存一次受邀开房的授权交接。
std::string_view ActivityStore::createRoomInvite(
    std::int64_t user, std::string_view peer, std::string_view id,
    std::string_view key, std::string_view projectName, std::int64_t now,
    std::int64_t onlineSince)
{
    auto*       db = m_db.get();
    Transaction txn(db);
    if ( !txn ) return "storage_error";
    // 新建操作同时清理过期凭据，读取路径无需执行写事务。
    if ( !write(db, "DELETE FROM creator_room_invite WHERE expires<=?", now) )
        return "storage_error";
    // 只有 accepted=1 表示双方都已关注。单向的在线信息不等同于房间授权。
    // 资格检查、同账号发件限制和插入处在同一事务，防止并发窗口内重复邀请。
    if ( !write(db,
                R"sql(
        INSERT INTO creator_room_invite(id,sender,recipient,project_name,join_key,expires)
        SELECT ?1,?2,a.id,?4,?5,?6+180 FROM account a JOIN creator_friend f
            ON f.low_id=min(?2,a.id) AND f.high_id=max(?2,a.id) AND f.accepted=1
        WHERE a.creator_id=?3 AND EXISTS(
            SELECT 1 FROM session s JOIN creator_presence p ON p.session_digest=s.digest
            WHERE s.account_id=a.id AND s.expires>?6 AND p.last_seen>=?7
        ) AND NOT EXISTS(
            SELECT 1 FROM creator_room_invite WHERE sender=?2 AND state<2
        ) AND (SELECT count(*) FROM creator_room_invite WHERE recipient=a.id AND state<3)<16
    )sql",
                id,
                user,
                peer,
                projectName,
                key,
                now,
                onlineSince) )
        return "storage_error";
    if ( sqlite3_changes(db) != 1 ) return "friend_unavailable";
    return txn.commit() ? "" : "storage_error";
}

/// @brief 只向当事账号返回邀请及其当前阶段所需字段。
std::expected<std::vector<CreatorRoomInvitation>, std::string_view>
ActivityStore::roomInvites(std::int64_t user, std::int64_t now) const
{
    // 收件方在房间就绪前拿不到凭据，旁观者无法通过公共资料接口枚举邀请。
    Statement rows(m_db.get(), R"sql(
        WITH own AS (
            SELECT *,1 outgoing,recipient peer FROM creator_room_invite
                WHERE sender=?1 AND expires>?2
            UNION ALL
            SELECT *,0 outgoing,sender peer FROM creator_room_invite
                WHERE recipient=?1 AND expires>?2 AND state<3
        )
        SELECT i.id,a.creator_id,a.username,i.project_name,i.room_id,
            CASE WHEN (i.outgoing AND i.state=1) OR (NOT i.outgoing AND i.state=2)
                 THEN i.join_key ELSE '' END,
            i.outgoing,i.state
        FROM own i JOIN account a ON a.id=i.peer
        -- 优先交付仍影响本机操作的邀请，防止近期已结束的发件挤掉有效交接。
        -- 收件上限 16，等待中的发件上限 1，余量才用于发件历史。
        ORDER BY (i.outgoing=0 OR i.state<2) DESC,i.expires DESC LIMIT 20
    )sql");
    if ( !rows.bind(user, now) ) return std::unexpected("storage_error");
    std::vector<CreatorRoomInvitation> result;
    int                                status;
    while ( (status = rows.step()) == SQLITE_ROW ) {
        result.push_back({ std::string(rows.string(0)),
                           std::string(rows.string(1)),
                           std::string(rows.string(2)),
                           std::string(rows.string(3)),
                           std::string(rows.string(4)),
                           std::string(rows.string(5)),
                           rows.number(6) != 0,
                           static_cast<int>(rows.number(7)) });
    }
    if ( status != SQLITE_DONE ) return std::unexpected("storage_error");
    return result;
}

/// @brief 身份与过期条件直接随写入语句校验，发送者不能替对方接受。
std::string_view ActivityStore::respondRoomInvite(std::int64_t     user,
                                                  std::string_view id,
                                                  bool accept, std::int64_t now)
{
    auto* db = m_db.get();
    if ( !write(db,
                "UPDATE creator_room_invite SET state=? "
                "WHERE id=? AND recipient=? AND state=0 AND expires>?",
                accept ? 1 : 3,
                id,
                user,
                now) )
        return "storage_error";
    return sqlite3_changes(db) == 1 ? "" : "not_found";
}

/// @brief 将已接受的邀请与房主确认的房间编号绑定。
std::string_view ActivityStore::publishInviteRoom(std::int64_t     user,
                                                  std::string_view id,
                                                  std::string_view room,
                                                  std::int64_t     now)
{
    auto* db = m_db.get();
    // 同一请求重试可以确认相同的房号，但不能把来宾重定向到另一间房。
    if ( !write(db,
                "UPDATE creator_room_invite SET state=2,room_id=?1 "
                "WHERE id=?2 AND sender=?3 AND expires>?4 "
                "AND (state=1 OR (state=2 AND room_id=?1))",
                room,
                id,
                user,
                now) )
        return "storage_error";
    return sqlite3_changes(db) == 1 ? "" : "not_found";
}

/// @brief 通过已校验公开状态的展览用户查询头像正文。
/// @param user 展览记录中的账户主键。
/// @param username 该实名记录发表时冻结的规范名称。
/// @return 找到的头像文本，无头像时为空文本；无法关联到当前账号时为空值。
/// @details
/// 不读取邮箱、会话或工作区外观。调用方每次公开传输时须复核楼层匿名状态。
std::optional<std::string> ActivityStore::avatarForPublishedAuthor(
    std::int64_t user, std::string_view username) const
{
    // 逐字节核对发布时的署名；旧名命中后仍返回当前头像，历史表不存图像。
    const auto query =
        std::string("SELECT avatar_base64 ") + PUBLISHED_CREATOR_MATCH;
    Statement row(m_db.get(), query.c_str());
    if ( !row.bind(user, username, username) || row.step() != SQLITE_ROW )
        return std::nullopt;
    return std::string(row.string(0));
}

/// @brief 更新会话对应账户的头像文本，在单语句中完成替换。
/// @param avatar 已在协议端校验的 Base64 PNG，空值清除现有头像。
/// @note 使用单一账户主键和完整数据替换，文件读写不进入服务端调用路径。
/// @param user 由尚未过期的会话解析出的账户主键。
/// @return 实际找到目标账户且 SQLite 完成写入时为真。
bool ActivityStore::setAvatar(std::int64_t user, std::string_view avatar)
{
    // 检查受影响行，避免账户被移除后误确认一次头像更新。
    auto* db = m_db.get();
    return write(db,
                 "UPDATE account SET avatar_base64=? WHERE id=?",
                 avatar,
                 user) &&
           sqlite3_changes(db) == 1;
}

/// @brief 只读取外观标量，周期查询时不复制 Base64 图像。
/// @param user 由有效会话解析的账户编号，不接受客户端自由指定。
/// @return 查询不到账户，或 SQLite 错误时为空。
/// @details 与完整资料查询采用同一字段顺序，不携带邮箱、头像或其他身份。
std::optional<AvatarDisplay> ActivityStore::avatarDisplay(
    std::int64_t user) const
{
    Statement row(
        m_db.get(),
        "SELECT avatar_placement,avatar_circular FROM account WHERE id=?");
    if ( !row.bind(user) || row.step() != SQLITE_ROW ) return std::nullopt;
    return AvatarDisplay{ static_cast<int>(row.number(0)), row.number(1) != 0 };
}

/// @brief 原子保存请求涉及的属性，未提交的字段由数据库保留。
/// @param user 已认证账户。
/// @param placement 0 为隐藏，1 到 4 为四个靠边位置。空值保留旧位置。
/// @param circular 有值时改变形状，假值表示矩形。空值保留旧形状。
/// @return 只有目标账户的行存在且更新成功时为真。
/// @details 只保留部分变更的意图，避免两个设备先读完整设置再覆盖对方。
bool ActivityStore::setAvatarDisplay(std::int64_t        user,
                                     std::optional<int>  placement,
                                     std::optional<bool> circular)
{
    auto* db = m_db.get();
    // 参数顺序在一次写中分别描述缺失、禁用和有效位置三个状态。
    // 枚举范围和布尔取值也由表约束保护，迁移后的表具有相同约束。
    // 分开携带是否提供和值，零位置和矩形都不会被当成字段缺失。
    return write(db,
                 "UPDATE account SET avatar_placement=CASE WHEN ? THEN ? ELSE "
                 "avatar_placement END,"
                 "avatar_circular=CASE WHEN ? THEN ? ELSE avatar_circular END "
                 "WHERE id=?",
                 placement.has_value(),
                 placement.value_or(0),
                 circular.has_value(),
                 circular.value_or(false),
                 user) &&
           sqlite3_changes(db) == 1;
}

/// @brief 按同一账户合并一批创作区间并更新历史累计时间。
/// @param user 由设备会话解析的账户主键。
/// @param spans 经过协议校验的同批时段，可以乱序、重复或跨平台重叠。
/// @return 活动桶、总累计及历史里程碑全部成功提交时返回真。
/// @details 一次提交可能来自当前设备，也可能包含离线期间的补传。
/// 记录的到达顺序不能决定活动所属日期，归属只看原始 UTC 区间。
/// 日历从分钟桶查询，历史累计从里程碑查询，二者必须同时成功。
/// @note 公开主页没有平台分项，但一个平台上发生过的重叠仍须保留，
/// 否则所有者查看分平台统计时会丢失实际使用时长。
bool ActivityStore::record(std::int64_t                  user,
                           std::span<const ActivitySpan> spans)
{
    // 只有非空区间才改变最早创作时间和平台事实。
    if ( spans.empty() ) return false;
    auto*       db = m_db.get();
    Transaction txn(db);
    if ( !txn ) return false;
    // 一个批次复用查询和写入语句。查询只查当前账号分钟的五个平台。
    // 主键的账号和分钟前缀约束每次读取，单次最多访问五个平台的桶。
    // 重复补传只比较受影响分钟，与账号积累的总年数无关。
    // 写入只影响一个平台，计算新增量却必须读取同一分钟的所有平台。
    // 因此读取条件不带平台键，而更新冲突键必须包含平台。
    // 两个查询都在本次事务内复用，避免对每个秒段重新准备语句。
    Statement readMasks(
        db, "SELECT mask FROM activity WHERE account_id=? AND minute=?");
    // 位或保留服务端原有区间，不把迟到的记录用整行覆盖线上数据。
    Statement putMask(db,
                      "INSERT INTO activity(account_id,minute,platform,mask) "
                      "VALUES(?,?,?,?) ON CONFLICT(account_id,minute,platform) "
                      "DO UPDATE SET mask=activity.mask | excluded.mask");
    // 以首个真实时间初始化候选最早值。
    // 批次可能未排序，不能用上一批的结束时间推断本批的起点。
    auto first = spans.front().m_start;
    // 跨分钟累计的值只在写入全批成功后用于更新历史总时长。
    std::int64_t added         = 0;
    int          usedPlatforms = 0;
    for ( const auto& span : spans ) {
        // 先确认平台和端点，再做位移与分钟内偏移。坏记录会回滚同批已写的时段。
        if ( span.m_platform < 0 ||
             span.m_platform >= static_cast<int>(ACTIVITY_PLATFORMS.size()) ||
             span.m_start < 0 || span.m_end <= span.m_start ||
             span.m_end - span.m_start > 120 )
            return false;
        first = std::min(first, span.m_start);
        // 平台里程碑保留已使用事实，即使它的所有秒都与其他平台重叠。
        usedPlatforms |= 1 << span.m_platform;
        for ( auto start = span.m_start; start < span.m_end; ) {
            // 分钟边界只影响位图布局，不舍入来自客户端的剩余时间。
            const auto minute = start / 60 * 60;
            const auto next   = std::min(span.m_end, minute + 60);
            // 用半开区间表达恰好在分钟边界结束的记录。
            // 例如最后有效秒位为 59 时，右端点取 60，不多建一个空桶。
            const auto bits = mask(static_cast<int>(start - minute),
                                   static_cast<int>(next - minute));

            // 先取写前所有平台的并集，仅加首次出现的秒。
            // 查询在同一事务中可见本批较早写入的位集，保证批内也不会重复累加。
            if ( !readMasks.bind(user, minute) ) return false;
            std::uint64_t existing = 0;
            // 查询同一分钟的所有平台，刚写入的同批区间也能成为既有并集。
            auto status = readMasks.step();
            for ( ; status == SQLITE_ROW; status = readMasks.step() )
                existing |= static_cast<std::uint64_t>(readMasks.number(0));
            // 读到部分结果时不能计算增量。漏掉任何已有平台都可能把历史总量抬高，
            // 而之后按位合并得到的日历仍会去重，使两个读数失去一致性。
            if ( status != SQLITE_DONE || !readMasks.reset() ) return false;
            added +=
                // 平台内重复、平台间重叠与批次重试统一通过该增量去重。
                std::popcount(static_cast<std::uint64_t>(bits) & ~existing);

            // 每个平台仍保存自身位集，以便按平台看时长；历史总量独立跨平台去重。
            // 一个平台上的重复写入也必须是幂等的。
            // 即使整段都已出现在其他平台，该平台自己的分钟行仍要保存。
            if ( !putMask.bind(user, minute, span.m_platform, bits) ||
                 putMask.step() != SQLITE_DONE || !putMask.reset() )
                return false;
            // 复用已复位的读写语句，不把 SQLite 临时值保留到下一个时间桶。
            start = next;
        }
    }

    // 首次时间、平台里程碑和总量与实际区间一起提交。断线后重发只增加新出现的秒。
    return write(db,
                 "INSERT INTO "
                 "activity_milestones(account_id,first_second,platform_mask,"
                 "total_seconds) "
                 "VALUES(?,?,?,?) ON CONFLICT(account_id) DO UPDATE SET "
                 "first_second=min(activity_milestones.first_second,excluded."
                 "first_second),"
                 "platform_mask=activity_milestones.platform_mask | "
                 "excluded.platform_mask,"
                 "total_seconds=activity_milestones.total_seconds + "
                 // 事务中已累计过的秒不会再次加入；失败则与分钟桶一起回滚。
                 "excluded.total_seconds",
                 user,
                 first,
                 usedPlatforms,
                 added) &&
           txn.commit();
}


namespace
{
/// @brief 流式聚合已校验的本地日期范围，统计日历和周报使用同一秒级并集。
/// @pre 日界点严格递增，比输出的天数多一项；平台输出可省略。
/// @return 查询完整且所有输出可用时为真，部分结果由调用方丢弃。
/// @details 使用账号与分钟索引。只保留当前分钟，活动行数不影响额外内存。
/// @param db 由账号存储管理的连接，调用方可在已有的读取快照中使用。
/// @param user 经认证或通过公开标识查询得到的内部编号，不来自日期请求。
/// @param boundaries 递增的 UTC 端点序列，最后一个端点不属于本次统计。
/// @param days 与区间一一对应的零初始化计数。缺少活动行的日期保持为零。
/// @param platforms 可选的平台累加数组，公开查询必须留空。
/// @details 分钟内按平台求并集，不同分钟分处不相交的绝对区间。
/// 先做集合运算再计数，才能保留同一分钟里只部分重叠的活动。
/// @note 算法按传入的真实日界分配，不假设所有调用方都使用固定时区。
/// 因此本机夏令时与公开主页的固定日界可以使用同一条查询。
bool readActivityDays(sqlite3* db, std::int64_t user,
                      std::span<const std::int64_t> boundaries,
                      std::span<int> days, std::span<int> platforms = {})
{
    // 周报与年度图都沿同一索引向前读取，不为返回值保存原始平台行。
    Statement stmt(db,
                   "SELECT minute,platform,mask FROM activity "
                   "WHERE account_id=? AND minute>=? AND minute<? "
                   "ORDER BY minute");
    // SQL 按桶起点筛选，首个边界向下取整令跨界桶入选。
    // 末边界仍用精确秒值，边界处开始的新桶无需读取。
    if ( !stmt.bind(user, boundaries.front() / 60 * 60, boundaries.back()) ) {
        return false;
    }
    // 按分钟合并多平台，再按日界线统计。平台占比仍保留实际的交叠使用量。
    // 分钟游标保留的是绝对时间，不是当天的分钟序号。
    // 即使中间数月没有记录，下一行也可以直接跳到新的日期。
    // 零掩码标识尚无待结算的秒，不必专门查询窗口内的第一行。
    std::int64_t previousMinute = 0;
    std::int64_t unionMask      = 0;
    std::size_t  day            = 0;
    /// @brief 把当前分钟的跨平台并集按本地日分配到周报。
    /// @pre 当前分钟已收齐，且属于 SQL 选出的周范围。
    const auto addMinute = [&] {
        // 行按分钟递增，本地日游标也只向前跳过空白日期。
        // SQL 的末端严格小于最后一个边界，游标必能在有效日期中停下。
        // 首桶可能早于第一个边界，下面仍需裁掉窗口之外的位。
        // 用小于等于跳过已结束的日期，恰好午夜的记录落在新的一天。
        while ( boundaries[day + 1] <= previousMinute ) ++day;
        for ( auto index = day;
              index < days.size() && boundaries[index] < previousMinute + 60;
              ++index ) {
            // 与日边界取交集，跨午夜的同一分钟由两个本地日各取其有效秒。
            // 直接使用日界线可保留夏令时切换日的实际长度。
            // 先算绝对秒的交集，再转为分钟内偏移。
            // 即使调用者的边界未按分钟对齐，两个日期的掩码也不会重叠。
            const auto begin = std::max(boundaries[index], previousMinute);
            const auto end =
                std::min(boundaries[index + 1], previousMinute + 60);
            days[index] += std::popcount(static_cast<std::uint64_t>(
                unionMask & mask(static_cast<int>(begin - previousMinute),
                                 static_cast<int>(end - previousMinute))));
        }
    };
    for ( int status = stmt.step(); status != SQLITE_DONE;
          status     = stmt.step() ) {
        if ( status != SQLITE_ROW ) return false;
        const auto minute = stmt.number(0);
        // 当前行属于下一桶，必须先把旧掩码分配给各日。
        // 日期游标不随平台切换重置，整个窗口只需从前到后扫描一次。
        if ( minute != previousMinute ) {
            // 进入下一分钟即表示旧分钟的平台记录已全部消费。
            if ( unionMask != 0 ) addMinute();
            previousMinute = minute;
            unionMask      = 0;
        }
        // 首尾桶可能含有周外的有效位。先裁剪，再分别累加平台用量和跨平台并集。
        // 总查询范围可能只覆盖首末分钟的一部分。
        // 先剔除这两个桶的越界位，使平台分项也使用同一统计窗口。
        // 日期内部的细分留给结算函数，避免对每个平台分别推进日期游标。
        const auto begin = std::max(boundaries.front(), minute);
        const auto end   = std::min(boundaries.back(), minute + 60);
        const auto bits =
            stmt.number(2) & mask(static_cast<int>(begin - minute),
                                  static_cast<int>(end - minute));
        // 无论是否需要平台分项，都只把本行纳入同一分钟的并集。
        // 平台分项则使用原行的有效位，不扣除其他平台已经贡献的秒。
        // 公开查询不分配平台输出，也不需要对外解释平台编号。
        unionMask |= bits;
        // 历史日历只需要跨设备并集，不再累计各平台用量。
        if ( !platforms.empty() )
            platforms[static_cast<std::size_t>(stmt.number(1))] +=
                std::popcount(static_cast<std::uint64_t>(bits));
    }
    // 最后一个分钟没有后继行触发结算，由结束分支补上。
    if ( unionMask != 0 ) addMinute();
    return true;
}
}  // namespace

/// @brief 按用户给出的本地日界线汇总一周活动，并附加历史里程碑。
/// @param user 已认证的账户主键。
/// @param boundaries 八个严格递增的 UTC 秒；相邻界线围成一个本地日。
/// @return 查询成功时返回统计，包括没有活动的零值周。数据库错误时返回空。
/// @details 端点由协议层确保相邻且有序，此处允许首尾落在分钟内部。
/// @note 周范围按索引扫描，逐个归并，不需要为一周所有记录分配数组。
/// @note 公开主页只复用按日去重和历史累计的口径，不返回整份周报。
/// 最近一年的各日相加未必等于累计，因为旧记录可以早于图表首日。
/// 私人周报与公开主页的时区也可能不同，不能按星期几直接对齐。
std::optional<ActivityWeek> ActivityStore::summarize(
    std::int64_t user, const std::array<std::int64_t, 8>& boundaries) const
{
    ActivityWeek week;
    {
        // 历史里程碑独立于选择的这周和设备时区。
        // 平台位集和首次活动描述历史，不能从这一周有记录的平台倒推。
        // 主页累计与这里读取同一列，但不会输出另外两项个人里程碑。
        // 按账户定位单行，不把最近一周的日期条件附在此查询上。
        Statement milestones(m_db.get(),
                             "SELECT first_second,platform_mask,total_seconds "
                             "FROM activity_milestones WHERE account_id=?");
        if ( !milestones.bind(user) ) return std::nullopt;
        // 没有里程碑行与语句执行失败是两种情况。
        // 前者允许展示空周报，后者不能把已有累计时间重置成零。
        const auto status = milestones.step();
        if ( status == SQLITE_ROW ) {
            // 位集中每个平台只有一位，计数不受所选周的平台使用情况影响。
            week.m_firstActive = milestones.number(0);
            // 总量已在写入事务中跨平台去重，不是当前七天的聚合结果。
            // 无里程碑的空账号仍保持结构体默认的零值总量。
            week.m_lifetimeSeconds = milestones.number(2);
            // 平台位序服从活动记录的协议常量，不能依照平台名称排序。
            // 用无符号表示做位计数，结果与设备数量无关。
            week.m_usedPlatforms =
                std::popcount(static_cast<std::uint64_t>(milestones.number(1)));
        } else if ( status != SQLITE_DONE ) {
            return std::nullopt;
        }
    }
    // 周报额外保留每个平台的独立用量，日期输出仍按跨平台去重。
    if ( !readActivityDays(
             m_db.get(), user, boundaries, week.m_days, week.m_platforms) )
        return std::nullopt;
    return week;
}
/// @brief 仅查询日历覆盖的分钟，不访问里程碑或计算平台小计。
/// @pre 日界点已通过协议校验，不能跨到不受控的历史范围。
/// @param user 私人日历的拥有者，来源为已经确认的登录会话。
/// @param boundaries 当前设备的真实日长，和公开主页的固定区间分开构造。
/// @return 序号与请求日序一致，每一项只保留该日所有平台的并集秒数。
/// @note 即使窗口内没有记录也返回完整日序，不使用缺失日期表示零。
std::optional<std::array<int, ACTIVITY_CALENDAR_DAYS>> ActivityStore::calendar(
    std::int64_t                                                user,
    const std::array<std::int64_t, ACTIVITY_CALENDAR_DAYS + 1>& boundaries)
    const
{
    // 结果大小由协议限制，增长的活动行不会放大返回体或内存占用。
    std::array<int, ACTIVITY_CALENDAR_DAYS> days{};
    if ( !readActivityDays(m_db.get(), user, boundaries, days) )
        return std::nullopt;
    return days;
}
/// @brief 公开主页使用固定北京时间日界，访客不能移动窗口反推某分钟的操作。
/// @param creatorId 与公开头像相同的稳定随机标识，改名不改变创作记录归属。
/// @param now 服务端 UTC 秒。日期编号只用来标注图表，查询仍使用 UTC 秒。
/// @return 累计时长与最近一年的逐日总量。任何查询错误都丢弃整个统计结果。
/// @warning 只在用户显式打开主页时查询，不用于关注列表轮询或头像分片。
/// @details 数据来源分为固定大小的里程碑和按分钟索引的一段有界历史。
/// 里程碑提供所有时间的并集，年度窗口只用于展示每日分布。
/// 同一个账户可能有旧名称和多台设备，整个查询只用稳定标识定位。
/// @note 这个查询不触及设备会话，也不更新被查看账号的在线状态。
/// 在同一时刻由不同地区访问主页时，返回的首日和日期序列相同。
std::optional<PublicCreatorActivity> ActivityStore::publicActivity(
    std::string_view creatorId, std::int64_t now) const
{
    // 用主键关联里程碑。尚未创作的账户没有里程碑行，却仍有可查看的主页。
    // 保持查询语句存活到年度扫描完成，两个读操作共享同一 SQLite 读快照。
    Statement row(m_db.get(),
                  "SELECT a.id,COALESCE(m.total_seconds,0) FROM account a "
                  "LEFT JOIN activity_milestones m ON m.account_id=a.id "
                  "WHERE a.creator_id=?");
    if ( !row.bind(creatorId) || row.step() != SQLITE_ROW ) return std::nullopt;

    PublicCreatorActivity result;
    // 里程碑按账户唯一，不需要对分钟表和里程碑做多行连接。
    // 若把累计列连接到原始记录后再求和，会按活动行数重复累计。
    result.m_lifetimeSeconds = row.number(1);
    // 记录和里程碑在同一事务更新。空账号不必访问分钟表。
    // 固定窗口含今天和此前 364 个自然日，不按闰年的年初截断。
    constexpr std::int64_t DAY    = 86400;
    constexpr std::int64_t OFFSET = 8 * 3600;
    // 先把当前时刻映射到东八区的自然日，再按整日向前推算。
    // 对历史时间逐秒应用本机时区会让结果依赖服务器所在地区。
    // 返回的是日期序号，客户端应直接按公历展示，不能再次叠加时差。
    result.m_firstDay = (now + OFFSET) / DAY -
                        static_cast<std::int64_t>(ACTIVITY_CALENDAR_DAYS - 1);
    // 空日历与非空日历使用同一个首日。
    // 不能在计算日期之前提前返回，否则新账号会看到纪元起点。
    if ( result.m_lifetimeSeconds == 0 ) return result;
    // 最后一个端点为明日零点，左闭右开使相邻格子不重复计算午夜。
    // 只在生成边界时换算时区，数据库索引仍以绝对分钟起点定位。
    std::array<std::int64_t, ACTIVITY_CALENDAR_DAYS + 1> boundaries{};
    // 查询使用绝对秒，所以把公历午夜还原到 UTC 时要减去偏移。
    // 窗口的左端点与右端点使用相同规则，跨年也无需特殊分支。
    auto start = result.m_firstDay * DAY - OFFSET;
    for ( auto& bound : boundaries ) {
        bound = start;
        start += DAY;
    }
    // 与私人统计共享秒位并集算法。内部主键只在本次调用栈中使用，
    // 不经由公开 DTO 暴露平台构成、单次编辑的起止时刻或私人账号字段。
    if ( !readActivityDays(
             m_db.get(), row.number(0), boundaries, result.m_days) )
        return std::nullopt;
    return result;
}
}  // namespace MMM::Network::CollaborationServer
