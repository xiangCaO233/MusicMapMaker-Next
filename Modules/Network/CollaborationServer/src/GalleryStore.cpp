#include "GalleryStore.h"

#include "GalleryAssetStore.h"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace MMM::Network::CollaborationServer
{
namespace
{
/// @brief 元数据请求、响应和原始字段皆使用既有服务端 JSON 类型。
using Json = nlohmann::json;

/// @brief 元数据读写时借用的可信账号身份。无账户或规范名时不授予作者能力。
/// @details 账户表使用普通 INTEGER PRIMARY KEY，管理员删除行后编号可能被重用。
/// 将规范名作为第二道匹配条件，防止新账户继承同编号但使用其它名字的历史作品。
/// 账号改名后可使用服务端保存的旧名校验，匿名属性只控制最终呈现。
struct Actor {
    std::int64_t m_id;  ///< @brief 服务端验证得到的账户编号，访客为零。
    std::string_view
        m_username;  ///< @brief 账户库查出的规范名，只借用到请求结束。
    std::span<const std::string>
        m_names;  ///< @brief 当前名和可核验的历史名称，均来自服务端。
    std::string_view
        m_creatorId;  ///< @brief 用于记录不可被其他账号继承的互动身份。

    /// @brief 查看此身份是否同时取得账户库分配的编号与规范名。
    /// @return 填写两个非空身份值时才允许筛选和写入。
    [[nodiscard]] bool authenticated() const
    {
        return m_id > 0 && !m_username.empty();
    }

    /// @brief 对公开展示明确分离的拥有标志执行双字段匹配。
    /// @param ownerId 发表时持久化到展览库的账户编号。
    /// @param ownerName 发表时的规范名，比较不受内容匿名状态影响。
    /// @return 当前身份与当初提交的身份一致时为真。
    [[nodiscard]] bool owns(std::int64_t     ownerId,
                            std::string_view ownerName) const
    {
        return authenticated() && m_id == ownerId &&
               std::ranges::find(m_names, ownerName) != m_names.end();
    }

    /// @brief 将服务器确认的名称绑定成单个 SQL 参数，避免拼接动态查询条件。
    [[nodiscard]] std::string nameSet() const { return Json(m_names).dump(); }
};

/// @brief SQLite 展览库文件类型 MMMG，用于防止误将账户库作为展览库使用。
constexpr int APPLICATION_ID = 0x4D4D4D47;
/// @brief 当前展览库模式版本，评论互动和消息事件与展览共同提交。
constexpr int SCHEMA_VERSION = 8;
/// @brief 已经具备按展览静默与活动通知的版本，升级时不能再次重建收件箱。
constexpr int ACTIVITY_SCHEMA_VERSION = 7;
/// @brief 此版本已有回复与点赞表，后续迁移保留已读和交付状态。
constexpr int INTERACTION_SCHEMA_VERSION = 6;
/// @brief 该版本已保存评论及批注附件，不需重复创建图片表。
constexpr int COMMENT_IMAGE_SCHEMA_VERSION = 5;
/// @brief 该版本已安装回复串字段、索引和计数触发器，无需重新回填。
constexpr int THREAD_SCHEMA_VERSION = 4;
/// @brief 此版本已支持展览的条目修订号与匿名资产。
constexpr int ENTRY_REVISION_SCHEMA_VERSION = 3;
/// @brief 已上线的旧版模式。该版本已有资源摘要，可原地迁移。
constexpr int DIGEST_SCHEMA_VERSION = 2;
/// @brief 资源引用按帖聚合。二进制文件永远不进入 SQLite。
/// @note 仅限制已发表的引用数，大小、上传期限与并发额度由资源服务控制。
constexpr std::size_t MAX_ASSETS = 64;
/// @brief 单条评论最多携带四张图，投影和源上传各自遵守同一有界数量。
constexpr std::size_t MAX_COMMENT_IMAGES = 4;
/// @brief 列表每页最多十六条，另读取一条判断是否仍可翻页。
/// @note 此上限和标题、作者、封面 ID 的预算共同限制公开列表的帧大小。
constexpr std::size_t POST_PAGE_SIZE = 16;
/// @brief 标题按字节限制，给列表预留稳定的响应空间并兼容多字节 UTF-8。
constexpr std::size_t MAX_TITLE_BYTES = 192;
/// @brief 当前帐号系统允许的最大规范名称小于此容量。
/// @note 校验发生在建立署名快照时，避免后台调用者给定空身份。
constexpr std::size_t MAX_AUTHOR_BYTES = 192;
/// @brief 保存整条相对路径的预算，保持清单序列化与下载映射的成本有界。
constexpr std::size_t MAX_ASSET_PATH_BYTES = 255;
/// @brief 公开句柄长度与存储后端实现解耦，只约定有限的 ASCII 载荷。
/// @note 文件对象由真实存储授权，格式合法的句柄本身不赋予读取权限。
constexpr std::size_t MAX_ASSET_ID_BYTES = 128;
/// @brief SHA-256 的 32 字节按十六进制保存，一个字节对应两个字符。
constexpr std::size_t SHA256_HEX_BYTES = 64;
/// @brief 正文按 UTF-8 字节限长，允许提交换行的短文。
/// @details 单帖正文和条目共用容量。讨论批注使用与本地谱面批注相同的字节预算。
constexpr std::size_t MAX_BODY_BYTES = 8192;
/// @brief 八条回复加上主楼即使均达到正文上限并转义，仍低于 256 KiB。
constexpr std::size_t ENTRY_PAGE_SIZE = 8;
/// @brief 时间戳支持一周长作品，单位为毫秒；拒绝无法显示的荒谬数值。
/// @details UTC 发布时间始终为整数秒，批注时间点独立允许毫秒小数。
constexpr double MAX_TIMESTAMP_MS = 7.0 * 24.0 * 60.0 * 60.0 * 1000.0;

/// @brief 模式把稳定的匿名状态、帖子顺序与讨论顺序分别维护。
/// @details 作者的内部账户主键用于所有权过滤，作者名仅在非匿名时从快照公开。
/// 计数和最新活动由写入事务一起更新，列表无需按帖重复扫描批注与回复。
/// 外键要求父回复与子回复同帖同类型，且注释只能记录时间戳。
/// 部分唯一索引保证每帖最多一个封面，列表读取封面时无需枚举附件。
/// 同帖附件文件名按 ASCII 大小写去重，适应常用文件系统的路径规则。
/// 账户是另一个 SQLite 文件，展览库只记录当前服务分配的身份与显示名。
/// 这也允许删除账号后保留历史讨论，不会因为对外显示名改变而改写整帖。
/// 同一对象 ID 不允许二次发布，防止独立清理策略误删另一个帖子的附件。
/// 内容摘要随资源的引用一起原子提交，客户端缓存的对照依据跨重启保持有效。
/// gallery_entry 的联合约束同时用作全量浏览索引及同帖引用的外键目标。
/// 按本人筛选使用编号与规范名的第二个索引，代价与他人的回复数量无关。
/// 即使同一个账户编号被再次分配，查询也能在 B 树里直接隔离不同作者。
constexpr char SCHEMA[] = R"sql(
CREATE TABLE gallery_post (
    id INTEGER PRIMARY KEY,
    account_id INTEGER NOT NULL CHECK(account_id > 0),
    author TEXT NOT NULL,
    title TEXT NOT NULL,
    body TEXT NOT NULL,
    anonymous INTEGER NOT NULL CHECK(anonymous IN (0, 1)),
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL,
    comments INTEGER NOT NULL DEFAULT 0,
    annotations INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE gallery_entry (
    id INTEGER PRIMARY KEY,
    post_id INTEGER NOT NULL REFERENCES gallery_post(id) ON DELETE CASCADE,
    kind TEXT NOT NULL CHECK(kind IN ('comment', 'annotation')),
    account_id INTEGER NOT NULL CHECK(account_id > 0),
    author TEXT NOT NULL,
    body TEXT NOT NULL,
    anonymous INTEGER NOT NULL CHECK(anonymous IN (0, 1)),
    parent_id INTEGER,
    time_ms REAL,
    created_at INTEGER NOT NULL,
    UNIQUE(post_id, kind, id),
    FOREIGN KEY(post_id, kind, parent_id)
        REFERENCES gallery_entry(post_id, kind, id),
    CHECK((kind = 'comment' AND time_ms IS NULL)
        OR (kind = 'annotation' AND parent_id IS NULL AND time_ms >= 0 AND time_ms IS NOT NULL))
);
CREATE INDEX gallery_entry_author ON gallery_entry(post_id, kind, account_id, author, id);
)sql";

/// @brief 资产清单同时保留原件与匿名访客可读取的谱面副本。
/// @details 独立定义便于新建与迁移复用相同的索引、引用和校验约束。
/// 匿名谱面的旧原件保持原引用，可见性由查询选择可对外提供的谱面类型。
/// 每帖只能登记一个匿名副本。非匿名场景仍可按现有格式引用原始谱面。
constexpr char ASSET_SCHEMA[] = R"sql(
CREATE TABLE gallery_asset (
    id TEXT PRIMARY KEY NOT NULL,
    post_id INTEGER NOT NULL REFERENCES gallery_post(id) ON DELETE CASCADE,
    name TEXT NOT NULL COLLATE NOCASE,
    kind TEXT NOT NULL CHECK(kind IN ('chart','anonymous_chart','cover','audio','resource')),
    size INTEGER NOT NULL CHECK(size > 0),
    sha256 TEXT NOT NULL CHECK(length(sha256) = 64 AND sha256 NOT GLOB '*[^0-9a-f]*'),
    UNIQUE(post_id, name)
);
CREATE UNIQUE INDEX gallery_asset_cover ON gallery_asset(post_id)
    WHERE kind = 'cover';
CREATE UNIQUE INDEX gallery_asset_anonymous_chart ON gallery_asset(post_id)
    WHERE kind = 'anonymous_chart';
)sql";

/// @brief 匿名副本在清单中的名称前缀，与普通资源的可见名称隔离。
/// @details
/// 上传接口只接受没有起始斜线的相对名称，因此普通资源无权占用此名称空间。
constexpr char ANONYMOUS_ASSET_NAME_PREFIX = '/';

/// @brief 为已有展览和新库安装条目修订号。
/// @details 已存在的条目从修订零作为同步基线，既有条目及原始资产保持原样。
/// 插入和更新使用同一递增计数。触发器与条目写入共享事务，回滚时修订号一起回滚。
/// 帖子本身的匿名状态不属于讨论修订；条目的署名标志与正文使用同一个版本。
/// 序列化条目时只公开已提交的帖内计数，不能据此外推账户或跨帖活动。
constexpr char ENTRY_REVISION_SCHEMA[] = R"sql(
ALTER TABLE gallery_post ADD COLUMN entry_revision INTEGER NOT NULL DEFAULT 0
    CHECK(typeof(entry_revision) = 'integer' AND entry_revision >= 0);
CREATE TRIGGER gallery_entry_insert_revision AFTER INSERT ON gallery_entry
BEGIN
    UPDATE gallery_post SET entry_revision=entry_revision+1 WHERE id=NEW.post_id;
END;
CREATE TRIGGER gallery_entry_update_revision AFTER UPDATE OF body,time_ms,anonymous ON gallery_entry
BEGIN
    UPDATE gallery_post SET entry_revision=entry_revision+1 WHERE id=NEW.post_id;
END;
)sql";

/// @brief 一次回填历史回复归属，并为后续分页与楼层计数建立索引和同步触发器。
/// @details 旧版允许回复任意子回复。按帖号和父编号从根向下遍历，保留已有的
/// parent_id 供旧客户端使用，同时使新的回复串读取有统一索引。
/// 回填临时索引防止每个父节点查询扫描同一帖；完成后只保留按根分页的索引。
/// 旧写入要求父楼层先存在，且只支持删除整帖，因此合法记录的父链最终到根。
/// SQLite 物化回填表后按条目编号定位，每条旧回复只计算一次所属串。
/// 通过根与当前条目分别单独定位，按游标读取回复时无需运行递归查询或排序。
/// 计数随新建回复的同一事务更新；删除整个展览时条目和计数一并清理。
/// 把整串计数建在主楼上，轮询讨论列表的工作量与单个回复串的长度无关。
/// 这次模式迁移不改正文及匿名状态，也不会触发旧版条目修订计数。
constexpr char THREAD_SCHEMA[] = R"sql(
ALTER TABLE gallery_entry ADD COLUMN thread_root_id INTEGER
    CHECK(thread_root_id IS NULL OR (kind='comment' AND thread_root_id > 0));
ALTER TABLE gallery_entry ADD COLUMN thread_reply_count INTEGER NOT NULL DEFAULT 0
    CHECK(typeof(thread_reply_count) = 'integer' AND thread_reply_count >= 0);
CREATE INDEX gallery_thread_backfill_parent ON gallery_entry(post_id, parent_id)
    WHERE kind='comment';
WITH RECURSIVE threads(post_id, id, root_id) AS MATERIALIZED (
    SELECT post_id,id,id FROM gallery_entry WHERE kind='comment' AND parent_id IS NULL
    UNION ALL
    SELECT child.post_id,child.id,threads.root_id
    FROM threads JOIN gallery_entry child INDEXED BY gallery_thread_backfill_parent
      ON child.post_id=threads.post_id AND child.parent_id=threads.id
    WHERE child.kind='comment'
)
UPDATE gallery_entry SET thread_root_id=(SELECT root_id FROM threads WHERE threads.id=gallery_entry.id)
    WHERE kind='comment' AND parent_id IS NOT NULL;
DROP INDEX gallery_thread_backfill_parent;
CREATE INDEX gallery_thread_page ON gallery_entry(post_id, thread_root_id, id)
    WHERE kind='comment';
UPDATE gallery_entry SET thread_reply_count=(
    SELECT count(*) FROM gallery_entry child
    WHERE child.post_id=gallery_entry.post_id AND child.kind='comment'
      AND child.thread_root_id=gallery_entry.id
) WHERE kind='comment' AND thread_root_id IS NULL;
CREATE TRIGGER gallery_entry_insert_thread AFTER INSERT ON gallery_entry
WHEN NEW.kind='comment' AND NEW.thread_root_id IS NOT NULL
BEGIN
    UPDATE gallery_entry SET thread_reply_count=thread_reply_count+1
    WHERE id=NEW.thread_root_id AND post_id=NEW.post_id AND kind='comment';
END;
)sql";

/// @brief 保存评论、批注与对象后端的不可变绑定，原始文件名不会入库。
/// @details
/// 复合外键确保只能给同帖对应条目关联附件，并在整帖删除时解除所有引用。
/// 唯一顺序键也为列表读图提供索引。ID 主键供资产读取和暂存清理点查。
/// 这是独立附表，版本四已有正文、匿名和回复关系无需参与此次迁移。
/// 讨论及批注图片不进入谱面清单，恢复展览工程时不会复制到用户项目。
/// JPEG、PNG 和 GIF 都位于相同资产后端，表中不储存文件内容或可控制的 URL。
/// 引用在条目发布成功后保持不变，以免旧客户端编辑正文时孤立已经提交的对象。
/// 位置和大小的 SQL 约束对应应用层的发布上限，离线检查数据库也可发现违规引用。
constexpr char COMMENT_IMAGE_SCHEMA[] = R"sql(
CREATE TABLE gallery_comment_image (
    id TEXT PRIMARY KEY NOT NULL,
    post_id INTEGER NOT NULL,
    entry_id INTEGER NOT NULL,
    kind TEXT NOT NULL CHECK(kind IN ('comment', 'annotation')),
    position INTEGER NOT NULL CHECK(position BETWEEN 0 AND 3),
    size INTEGER NOT NULL CHECK(size > 0 AND size <= 8388608),
    sha256 TEXT NOT NULL CHECK(length(sha256)=64 AND sha256 NOT GLOB '*[^0-9a-f]*'),
    UNIQUE(entry_id,position),
    FOREIGN KEY(post_id,kind,entry_id)
        REFERENCES gallery_entry(post_id,kind,id) ON DELETE CASCADE
);
)sql";

/// @brief 互动状态与消息生命周期随同一条评论保存。
/// @details 同一账号在一条评论上只能保留一种反应。反应身份使用账户库的公开键，
/// 不会因用户名改变而重复，也不会在管理操作复用内部编号后被另一账号接管。
/// 消息的目标与来源楼层都由展览库约束。接收资格以发表时的账号编号和署名
/// 同时核验，与旧帖所有权检查一致。匿名回复在读取时重新评估是否可显示署名。
/// 已读和应用内提醒已交付分别保存。关闭应用后仍可查阅已读记录，
/// 也不会因为反复启动而重新显示同一提醒。
/// 建表时无需为过去的互动生成消息。既有楼层与附件无需在迁移中重新写入。
/// @par 回复与点赞的来源
/// 回复触发器只引用新楼层和直接父层。插入楼层时图片表尚未写入，
/// 在这里复制附件会漏掉刚提交的图片，且不能反映后续的正文修改。
/// 此处保留版本六的直接回复语义，版本七继续增加展览发布者的活动通知。
/// 点赞没有新楼层，来源和目标相同，唯一键中的操作者用于区分不同的赞。
/// 同一楼层的回复和点赞可以同时存在，取消点赞只删除对应种类的记录。
/// @par 分页与清理
/// 删除被引用的楼层时，任一外键都能级联移除失去上下文的通知。
/// 自增编号不会被撤销后的新赞复用，旧客户端持有的已读回执仍指向原消息。
/// 收件箱按类别翻页，后台提醒则跨类别计数，两个部分索引只覆盖待处理的行。
constexpr char INTERACTION_SCHEMA[] = R"sql(
CREATE TABLE gallery_reaction (
    entry_id INTEGER NOT NULL REFERENCES gallery_entry(id) ON DELETE CASCADE,
    creator_id TEXT NOT NULL,
    value INTEGER NOT NULL CHECK(value IN (-1,1)),
    changed_at INTEGER NOT NULL,
    PRIMARY KEY(entry_id,creator_id)
) WITHOUT ROWID;
CREATE INDEX gallery_reaction_list ON gallery_reaction(entry_id,value,creator_id);

CREATE TABLE gallery_notification (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    kind TEXT NOT NULL CHECK(kind IN ('reply','like')),
    recipient_id INTEGER NOT NULL,
    recipient_author TEXT NOT NULL,
    recipient_entry INTEGER NOT NULL REFERENCES gallery_entry(id) ON DELETE CASCADE,
    source_entry INTEGER NOT NULL REFERENCES gallery_entry(id) ON DELETE CASCADE,
    actor_creator TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    seen INTEGER NOT NULL DEFAULT 0 CHECK(seen IN (0,1)),
    delivered INTEGER NOT NULL DEFAULT 0 CHECK(delivered IN (0,1)),
    UNIQUE(kind,source_entry,actor_creator)
);
CREATE INDEX gallery_notification_inbox ON gallery_notification(recipient_id,kind,id);
CREATE INDEX gallery_notification_unread ON gallery_notification(recipient_id,id)
    WHERE seen=0;
CREATE INDEX gallery_notification_undelivered ON gallery_notification(recipient_id,id)
    WHERE delivered=0 AND seen=0;

CREATE TRIGGER gallery_notify_reply AFTER INSERT ON gallery_entry
WHEN NEW.kind='comment' AND NEW.parent_id IS NOT NULL
BEGIN
    INSERT INTO gallery_notification(
        kind,recipient_id,recipient_author,recipient_entry,source_entry,actor_creator,created_at)
    SELECT 'reply',p.account_id,p.author,p.id,NEW.id,'',NEW.created_at
    FROM gallery_entry p
    WHERE p.id=NEW.parent_id AND p.account_id<>NEW.account_id;
END;
)sql";

/// @brief 扩展展览动态消息并保存当前用户对每帖的分类静默设置。
/// @details 旧记录完整复制，来源和目标楼层仍由外键约束，不回放历史活动。
/// 收件身份加入唯一键，使被回复者与发布者能够同时收到同一动态。
/// 同一发布者也是被回复者时只保留直接回复，不产生双份提醒。
/// @note 活动通知的目标取来源自身；post_activity 区分是否有引用正文。
/// 静默使用账户编号和已核验署名，防止删除账户后重用编号继承设置。
/// 帖子删除时静默记录与消息均级联清理，不依赖客户端主动退订。
/// 三个位分别对应评论、批注和赞，只在产生新消息时检查。
/// 保留 sqlite_sequence 的删除高水位，防止迁移后新消息复用已撤销通知编号。
/// 直接回复的收件人与展览发布者以账户编号去重，历史改名不产生两条通知。
/// 读取资格仍核验收件署名，编号被另一账户复用时不开放旧记录。
/// 迁移使用普通 INSERT 保留原始主键，任一冲突都回滚整批升级。
/// 新表索引继续区分未读与未交付，周期提醒不需要扫描历史已读消息。
/// 静默索引的主键以帖子开头，写入触发器按已知帖和接收者做常量次点查。
/// 评论和批注均在插入事务内产生消息，客户端不会看见孤立或提前通知。
/// 同一通知可以包含后来更新的正文，读取时仍通过条目匿名状态过滤身份。
/// 已读、已交付和历史消息不会因修改静默设置而重新投递或消失。
constexpr char ACTIVITY_NOTIFICATION_SCHEMA[] = R"sql(
DROP TRIGGER gallery_notify_reply;
DROP INDEX gallery_notification_inbox;
DROP INDEX gallery_notification_unread;
DROP INDEX gallery_notification_undelivered;
ALTER TABLE gallery_notification RENAME TO gallery_notification_v6;
CREATE TABLE gallery_notification (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    kind TEXT NOT NULL CHECK(kind IN ('reply','like')),
    recipient_id INTEGER NOT NULL,
    recipient_author TEXT NOT NULL,
    recipient_entry INTEGER NOT NULL REFERENCES gallery_entry(id) ON DELETE CASCADE,
    source_entry INTEGER NOT NULL REFERENCES gallery_entry(id) ON DELETE CASCADE,
    actor_creator TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    seen INTEGER NOT NULL DEFAULT 0 CHECK(seen IN (0,1)),
    delivered INTEGER NOT NULL DEFAULT 0 CHECK(delivered IN (0,1)),
    post_activity INTEGER NOT NULL DEFAULT 0 CHECK(post_activity IN (0,1)),
    UNIQUE(kind,source_entry,actor_creator,recipient_id,recipient_author)
);
INSERT INTO gallery_notification(id,kind,recipient_id,recipient_author,
    recipient_entry,source_entry,actor_creator,created_at,seen,delivered)
SELECT id,kind,recipient_id,recipient_author,recipient_entry,source_entry,
    actor_creator,created_at,seen,delivered FROM gallery_notification_v6;
UPDATE sqlite_sequence SET seq=max(seq,coalesce((SELECT seq FROM sqlite_sequence
    WHERE name='gallery_notification_v6'),0)) WHERE name='gallery_notification';
DROP TABLE gallery_notification_v6;
CREATE INDEX gallery_notification_inbox ON gallery_notification(recipient_id,kind,id);
CREATE INDEX gallery_notification_unread ON gallery_notification(recipient_id,id) WHERE seen=0;
CREATE INDEX gallery_notification_undelivered ON gallery_notification(recipient_id,id)
    WHERE delivered=0 AND seen=0;
CREATE TABLE gallery_mute (
    post_id INTEGER NOT NULL REFERENCES gallery_post(id) ON DELETE CASCADE,
    account_id INTEGER NOT NULL,
    author TEXT NOT NULL,
    mask INTEGER NOT NULL CHECK(mask BETWEEN 1 AND 7),
    PRIMARY KEY(post_id,account_id,author)
) WITHOUT ROWID;
CREATE TRIGGER gallery_notify_reply AFTER INSERT ON gallery_entry
WHEN NEW.kind='comment' AND NEW.parent_id IS NOT NULL
BEGIN
    INSERT INTO gallery_notification(kind,recipient_id,recipient_author,
        recipient_entry,source_entry,actor_creator,created_at)
    SELECT 'reply',p.account_id,p.author,p.id,NEW.id,'',NEW.created_at
    FROM gallery_entry p
    WHERE p.id=NEW.parent_id AND p.account_id<>NEW.account_id
      AND NOT EXISTS(SELECT 1 FROM gallery_mute m WHERE m.post_id=NEW.post_id
          AND m.account_id=p.account_id AND m.author=p.author AND (m.mask & 1)<>0);
END;
CREATE TRIGGER gallery_notify_post_activity AFTER INSERT ON gallery_entry
BEGIN
    INSERT OR IGNORE INTO gallery_notification(kind,recipient_id,recipient_author,
        recipient_entry,source_entry,actor_creator,created_at,post_activity)
    SELECT 'reply',p.account_id,p.author,NEW.id,NEW.id,'',NEW.created_at,1
    FROM gallery_post p
    WHERE p.id=NEW.post_id AND p.account_id<>NEW.account_id
      AND NOT EXISTS(SELECT 1 FROM gallery_entry target WHERE target.id=NEW.parent_id
          AND target.account_id=p.account_id)
      AND NOT EXISTS(SELECT 1 FROM gallery_mute m WHERE m.post_id=p.id
          AND m.account_id=p.account_id AND m.author=p.author
          AND (m.mask & CASE WHEN NEW.kind='annotation' THEN 2 ELSE 1 END)<>0);
END;
)sql";

/// @brief 为可删除的展览及讨论保留永久递增的编号和持久化的回收队列。
/// @details 旧表主键没有 AUTOINCREMENT，删掉末行后 SQLite 会重新发放旧编号。
/// 在独立单行上分配两类序号，避免迟到的删除、编辑或点赞命中新发表的内容。
/// 不改写既有主键和外键，历史链接、缓存及通知可直接跨版本使用。
/// 分配与插入共享事务，失败回滚时也不会发布未经确认的序号。
/// 父指针和通知收件条目都是级联检查的反向路径，补索引避免整楼删除反复扫表。
/// 资产元数据的外键级联同时记录对象键，不在数据库写锁内调用文件或远端后端。
/// 队列只接受真实删除行的旧键，客户端没有提交回收路径的入口。
constexpr char DELETION_SCHEMA[] = R"sql(
CREATE TABLE gallery_sequence (
    slot INTEGER PRIMARY KEY CHECK(slot=1),
    post_id INTEGER NOT NULL, entry_id INTEGER NOT NULL
);
INSERT INTO gallery_sequence VALUES(1,coalesce((SELECT max(id) FROM gallery_post),0),
                                     coalesce((SELECT max(id) FROM gallery_entry),0));
CREATE INDEX gallery_parent ON gallery_entry(post_id,kind,parent_id);
CREATE INDEX gallery_recipient_entry ON gallery_notification(recipient_entry);
CREATE INDEX gallery_source_entry ON gallery_notification(source_entry);
CREATE TABLE gallery_reclaim(id TEXT PRIMARY KEY NOT NULL);
CREATE TRIGGER gallery_retire_asset AFTER DELETE ON gallery_asset BEGIN
    INSERT OR IGNORE INTO gallery_reclaim VALUES(OLD.id);
END;
CREATE TRIGGER gallery_retire_image AFTER DELETE ON gallery_comment_image BEGIN
    INSERT OR IGNORE INTO gallery_reclaim VALUES(OLD.id);
END;
)sql";

/// @brief 执行没有参数或结果行的固定 SQL。
/// @param db 当前工作线程操作的连接。
/// @param sql 编译期或配置入口提供的固定语句，不接收用户文本。
/// @return SQLite 成功完成命令时为真。
/// @note 只向上层返回状态，错误内容不携带文件名、账号名或请求正文。
bool execute(sqlite3* db, const char* sql)
{
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

/// @brief 作用域内开启写事务，失败或提前返回时撤销期间写入。
/// @details 发布时多个资源引用与帖同时提交；插楼时计数与楼层同时提交。
/// 可查询的发布 ID 不能引用仍处在暂存状态的文件，由调用方在入库前负责。
/// @pre 每个连接同一时刻只允许本模块开启一个事务，析构不能跨线程。
class Transaction
{
public:
    /// @brief 使用 IMMEDIATE 提前获取唯一写权限，避免检查与写入间出现竞态。
    /// @param db 归当前工作线程所有的连接，事务作为非拥有观察者。
    explicit Transaction(sqlite3* db)
        : m_db(execute(db, "BEGIN IMMEDIATE") ? db : nullptr)
    {
    }

    /// @brief 在连接仍处于活动事务时撤销未提交的记录。
    ~Transaction()
    {
        // 未取得写锁时无活动事务；写入失败的情况则删除事务产生的全部暂态。
        if ( m_db ) execute(m_db, "ROLLBACK");
    }

    /// @brief 查询写事务是否已成功开启。
    /// @return 未取得写权限时为假，调用者必须停止接下来的 SQL。
    [[nodiscard]] bool started() const { return m_db != nullptr; }

    /// @brief 只有 COMMIT 成功才释放回滚责任。
    /// @return 未开启、连接忙或写入失败时返回假。
    /// @note COMMIT 返回忙时事务可能仍活动，析构会继续用一条 ROLLBACK 收尾。
    [[nodiscard]] bool commit()
    {
        if ( !m_db || !execute(m_db, "COMMIT") ) return false;
        m_db = nullptr;
        return true;
    }

private:
    /// @brief 非空时观察同一工作线程独占的事务连接。
    sqlite3* m_db;
};

/// @brief 在固定 SQL 上绑定请求参数，禁止把用户填写的内容写入语句文本。
/// @details 字符串按长度绑定，SQLite 持有副本；读取的文本视图在当前行有效。
/// 查询不需要可变 SQL 文本。跨函数提取出的 DTO 应在 SQLite
/// 推进时保留独立字符串。 写入失败时，SQLite
/// 的状态由调用者映射为当前操作的公开错误。
class Statement
{
public:
    /// @brief 准备持久化或查询语句，SQLite 拒绝时保留空句柄。
    /// @param db 在语句整个生命周期内有效的展览连接。
    /// @param sql 不含外部文本的单条 NUL 终止 SQL。
    Statement(sqlite3* db, const char* sql)
    {
        sqlite3_stmt* stmt = nullptr;
        // 只有完成编译的语句进入所有权成员，step 保留准备失败后的查询错误。
        if ( sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK )
            m_stmt.reset(stmt);
    }

    /// @brief 按 SQL 参数顺序绑定全部值，首次失败后停止绑定。
    /// @param values 与占位符长度及次序一致的受校验参数。
    /// @return 句柄可用且每个参数成功绑定时为真。失败后主调不执行语句。
    [[nodiscard]] bool bind(const auto&... values)
    {
        // SQLite 参数编号从一开始。折叠式的逻辑与保持绑定顺序与短路语义。
        int index = 0;
        return m_stmt && (bindOne(++index, values) && ...);
    }

    /// @brief 推进查询，保留 SQLite 结果以区分无记录和读取失败。
    /// @return SQLite 原始状态。SQLITE_ROW 时才允许读取结果列。
    [[nodiscard]] int step()
    {
        return m_stmt ? sqlite3_step(m_stmt.get()) : SQLITE_ERROR;
    }

    /// @brief 结束当前绑定，以便同一页内的下一个楼层复用语句。
    /// @pre 语句已成功初始化，调用方已取走需要的所有列。
    /// @details 附件列表要读到 SQLITE_DONE，单行聚合取到结果后即可归位。
    /// 归位会使原行的文本视图失效，不能把这些视图直接存到消息快照中。
    /// @return 游标已归位且旧参数清除时为真。
    [[nodiscard]] bool reset()
    {
        // reset 仍可能报告上一轮执行错误，调用端不能继续拼接下一条结果。
        // 清除绑定会释放 SQLite 先前复制的文本，下一份资源只能使用新参数。
        return sqlite3_reset(m_stmt.get()) == SQLITE_OK &&
               sqlite3_clear_bindings(m_stmt.get()) == SQLITE_OK;
    }

    /// @brief 读取当前行的整数列。
    /// @param column 查询投影的零基列下标。
    /// @pre 查询产生了有效行且该列定义为非空整数。
    [[nodiscard]] std::int64_t number(int column) const
    {
        return sqlite3_column_int64(m_stmt.get(), column);
    }

    /// @brief 读取当前行中可空的父楼层值，不以零代替 SQL NULL。
    /// @param column 指向可空整数列。
    /// @return 适合直接放入公开 DTO 的 JSON null 或原整数。
    [[nodiscard]] Json nullableId(int column) const
    {
        return sqlite3_column_type(m_stmt.get(), column) == SQLITE_NULL
                   ? Json(nullptr)
                   : Json(number(column));
    }

    /// @brief 读取当前行中的时间戳。评论没有时间位置。
    /// @param column 指向可空 REAL 列。
    /// @return 有效注释位置保留小数毫秒，确保不改变当时记录的谱面位置。
    [[nodiscard]] Json nullableTime(int column) const
    {
        return sqlite3_column_type(m_stmt.get(), column) == SQLITE_NULL
                   ? Json(nullptr)
                   : Json(sqlite3_column_double(m_stmt.get(), column));
    }

    /// @brief 借用当前结果行的文本字节。构造响应时在推进查询前复制到 JSON。
    /// @param column 指向文本列。外连接中没有封面时会读到 SQL NULL。
    /// @return 包含准确长度的 UTF-8 视图，空列映射为空视图。
    /// @warning 视图的生命周期早于下一次 step、reset 或语句销毁。
    [[nodiscard]] std::string_view text(int column) const
    {
        // 先声明 UTF-8 表示再询问字节数，避免依赖 SQLite 隐式表示当前缓存。
        const auto* bytes = sqlite3_column_text(m_stmt.get(), column);
        if ( !bytes ) return {};
        return { reinterpret_cast<const char*>(bytes),
                 static_cast<std::size_t>(
                     sqlite3_column_bytes(m_stmt.get(), column)) };
    }

private:
    /// @brief 按值绑定签名身份、行号、计数和时间等整数。
    /// @param index SQLite 占位符的一基下标。
    /// @param value 与 SQLite INTEGER 位宽一致的已校验值。
    [[nodiscard]] bool bindOne(int index, std::int64_t value)
    {
        return sqlite3_bind_int64(m_stmt.get(), index, value) == SQLITE_OK;
    }

    /// @brief 将有界文本完整写入参数，空字符串保持为 TEXT。
    /// @param index SQLite 占位符的一基下标。
    /// @param value 可能为空而且不保证末尾有终止符的 UTF-8 字节视图。
    /// @details SQLITE_TRANSIENT 让绑定无需依赖请求 JSON 或配置字符串的存活。
    [[nodiscard]] bool bindOne(int index, std::string_view value)
    {
        // SQLite 把 null 指针解释为 SQL NULL；空的正文仍须映射为空文本。
        return sqlite3_bind_text64(m_stmt.get(),
                                   index,
                                   value.empty() ? "" : value.data(),
                                   value.size(),
                                   SQLITE_TRANSIENT,
                                   SQLITE_UTF8) == SQLITE_OK;
    }

    /// @brief 可空类型只用于父楼层和时间点。缺省值直接绑定为 SQL NULL。
    /// @tparam T 父楼层的整数或时间点的 double，选择相应的 SQLite 表示。
    /// @return SQLite 接受参数及当前值时返回真。
    template<typename T>
    [[nodiscard]] bool bindOne(int index, const std::optional<T>& value)
    {
        // 根楼层与无时间点是数据库关系状态，不能用数值零替代。
        if ( !value )
            return sqlite3_bind_null(m_stmt.get(), index) == SQLITE_OK;
        if constexpr ( std::is_same_v<T, double> )
            return sqlite3_bind_double(m_stmt.get(), index, *value) ==
                   SQLITE_OK;
        else
            return bindOne(index, *value);
    }

    /// @brief 析构时提前释放语句，始终由底层连接保活。
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> m_stmt{
        nullptr, &sqlite3_finalize
    };
};

/// @brief 返回可在客户端本地化的通用失败结构。
/// @param code 服务约定的稳定短标识，不传 SQLite 错误正文。
/// @return 总是仅包含一个错误字段，禁止附带账号或对象内部路径。
Json error(std::string_view code)
{
    return { { "error", code } };
}

/// @brief 借用字符串字段，不复制用户提交的正文。
/// @param value 已检查为对象的请求或清单项，生命周期覆盖结果使用期。
/// @param key 协议约定的字段名。
/// @return 类型错误或字段缺失时为空视图；必填项仍由业务层检查。
std::string_view textField(const Json& value, std::string_view key)
{
    const auto item = value.find(key);
    return item != value.end() && item->is_string()
               ? item->get_ref<const std::string&>()
               : std::string_view{};
}

/// @brief 读取非负且可安全写入 SQLite 的整数。
/// @details JSON 无符号整数可能大于 SQLite 有符号上界，转换前先拒绝。
/// 禁止浮点数、负数和布尔值转换为身份、游标或资源大小。
/// @param value 请求对象或附件记录。
/// @param key 目标协议字段。
/// @return 成功时返回原值，零的缺省语义由各操作解释。
std::optional<std::int64_t> numberField(const Json& value, std::string_view key)
{
    const auto item = value.find(key);
    if ( item == value.end() || !item->is_number_integer() ) return {};
    // 某些解析器为大正整数保持无符号类型，转换前不能允许其回绕。
    if ( item->is_number_unsigned() &&
         item->get<std::uint64_t>() >
             static_cast<std::uint64_t>(
                 std::numeric_limits<std::int64_t>::max()) )
        return {};
    // 负数不参与任何主键语义，避免与访客或缺省字段的哨兵冲突。
    const auto number = item->get<std::int64_t>();
    return number >= 0 ? std::optional(number) : std::nullopt;
}

/// @brief 读取同帖批注与讨论共享的同步基线。
/// @param db 当前展览连接。写入调用方已开启事务以固定读写间的版本。
/// @param id 展览帖 ID，不使用条目的全局 ID 查询。
/// @return 已提交或当前事务中可见的修订号，或者公开错误码。
std::expected<std::int64_t, std::string_view> entryRevision(sqlite3*     db,
                                                            std::int64_t id)
{
    Statement post(db, "SELECT entry_revision FROM gallery_post WHERE id=?");
    if ( !post.bind(id) ) return std::unexpected("storage_error");
    const int status = post.step();
    if ( status != SQLITE_ROW )
        return std::unexpected(status == SQLITE_DONE ? "not_found"
                                                     : "storage_error");
    return post.number(0);
}

/// @brief 检查待提交条目的客户端基线，允许未实现同步的旧客户端继续工作。
/// @param db 展览连接，所属写事务声明为 BEGIN IMMEDIATE。
/// @param request 写请求；若携带 baseRevision 则必须为非负整数。
/// @param id 目标展览帖。
/// @return 成功时返回写入前的版本；失败时返回完整业务应答。
/// @note 冲突响应仅包含公开可查询的修订号，不附带账户或正文。
/// 修订号不充当身份凭据，调用方仍须验证会话和目标作者。
/// 版本比较与最终写入位于同一事务，客户端无法用分开的读写绕过并发检查。
std::expected<std::int64_t, Json> checkEntryRevision(sqlite3*     db,
                                                     const Json&  request,
                                                     std::int64_t id)
{
    const auto current = entryRevision(db, id);
    if ( !current ) return std::unexpected(error(current.error()));
    // 缺少字段表示旧协议；显式 null、溢出和负数都不能绕过版本比较。
    if ( request.contains("baseRevision") ) {
        const auto base = numberField(request, "baseRevision");
        if ( !base ) return std::unexpected(error("invalid_revision"));
        if ( *base != *current )
            return std::unexpected(Json{ { "error", "revision_conflict" },
                                         { "revision", *current } });
    }
    // 防止计算应答修订号时出现有符号溢出，避免将 SQLite 整数提升为 REAL。
    if ( *current == std::numeric_limits<std::int64_t>::max() )
        return std::unexpected(error("storage_error"));
    return *current;
}

/// @brief 按批注时间轴约束读取毫秒位置。
/// @param request 新建或移动批注请求。
/// @return 有限且处于谱面容许范围的时间点，缺失或非法时返回空。
std::optional<double> entryTimestamp(const Json& request)
{
    const auto time = request.find("timeMs");
    // 文本或无限数无法定位，不能把非法输入静默归零。
    if ( time == request.end() || !time->is_number() ) return std::nullopt;
    const auto value = time->get<double>();
    if ( !std::isfinite(value) || value < 0 || value > MAX_TIMESTAMP_MS )
        return std::nullopt;
    return value;
}

/// @brief 对可选游标或回复父楼层兼容未填写、JSON null 和零。
/// @param value 请求对象。
/// @param key 游标或父楼层协议字段。
/// @return 非整数或超范围返回空值，合法缺省值返回整数零。
std::optional<std::int64_t> optionalId(const Json& value, std::string_view key)
{
    const auto item = value.find(key);
    // 对称接收响应中的空游标，允许客户端直接续传返回值。
    if ( item == value.end() || item->is_null() ) return 0;
    return numberField(value, key);
}

/// @brief 检查 UTF-8 文本字段在存储层占用的容量和可显示控制字符。
/// @pre 字符串字节由协议 JSON 解析器保证为合法 UTF-8。
/// @details 标题和文件名必须单行，正文允许制表符与换行。
/// 详情和分页响应的转义开销最多是原始受限文本的两倍。
/// @param value JSON 解码后的字节，不修改 Unicode 规范形式。
/// @param limit 单字段的原始字节限制；转义预留由分页策略统一处理。
/// @param multiline 仅正文允许制表符和行结束符。
/// @return 许用字符、长度皆满足时返回真。空文本是否有效由调用者决定。
bool validText(std::string_view value, std::size_t limit, bool multiline)
{
    if ( value.size() > limit ) return false;
    // 高位字节由上游 UTF-8 校验保证；这里仅处理影响填写或编码预算的 ASCII。
    return std::ranges::all_of(value, [multiline](unsigned char byte) {
        return (byte >= 32 && byte != 127) ||
               (multiline && (byte == '\r' || byte == '\n' || byte == '\t'));
    });
}

/// @brief 拒绝全部为空格或普通换行的必填输入。
/// @details 不裁剪用户提交的 Markdown，保留对排版有含义的首尾空白。
/// 此处只判断可见文本的基本下限，不覆盖各语言的显示规则。
bool hasContent(std::string_view value)
{
    return value.find_first_not_of(" \t\r\n") != value.npos;
}

/// @brief 验证匿名标志，不接受把数值或字符串隐式转换为布尔值。
/// @param request 创作或切换匿名操作对象。
/// @return 只有明确的 JSON 布尔值有效，防止调用方漏传后默认为公开。
std::optional<bool> anonymity(const Json& request)
{
    const auto item = request.find("anonymous");
    // 错误的调用应显式失败，否则缺失字段可能让预期匿名的帖子公开。
    if ( item == request.end() || !item->is_boolean() ) return {};
    return item->get<bool>();
}

/// @brief 验证资源对象的可公开句柄。路径、地址和身份信息不作为句柄格式。
/// @param value 服务资产传输生成的字符串。
/// @return 仅限单段 URL 可直接编码的受限格式；实际存在性由存储查询判断。
bool validAssetId(std::string_view value)
{
    if ( value.empty() || value.size() > MAX_ASSET_ID_BYTES ) return false;
    return std::ranges::all_of(value, [](unsigned char character) {
        return (character >= 'a' && character <= 'z') ||
               (character >= 'A' && character <= 'Z') ||
               (character >= '0' && character <= '9') || character == '-' ||
               character == '_';
    });
}

/// @brief 保存普通文件名或相对资源路径，禁止改变下载所处的路径根。
/// @details 不接受绝对路径、反斜线、盘符和空或可回退的路径段；
/// 文件系统操作仍由调用方以配置的资源根为准。
/// @param name 客户端用来展示的资源相对路径。
/// @return 合法的路径片段原样保存。对象后端寻址不使用此值。
bool validAssetName(std::string_view name)
{
    // Windows 读取这些标点时赋予路径或通配符含义，不放入跨平台资源清单。
    if ( !validText(name, MAX_ASSET_PATH_BYTES, false) ||
         name.find_first_of("\\:*?\"<>|") != name.npos )
        return false;
    // 逐个分段而不是搜索 ".."，允许歌曲和画师名内的连续点号。
    while ( true ) {
        const auto separator = name.find('/');
        const auto part      = name.substr(0, separator);
        // Windows 会折叠末尾的点或空格，防止同一路径在别的平台得到另一解释。
        if ( !hasContent(part) || part.ends_with('.') || part.ends_with(' ') )
            return false;
        // 分隔符终止时下一轮校验会拒绝空段，不默认解释为目录。
        if ( separator == name.npos ) return true;
        name.remove_prefix(separator + 1);
    }
}

/// @brief 验证 SHA-256 文本的固定长度和规范字符。
/// @param value 上传完成后由传输入口核对过的对象摘要。
/// @details 传输层保证摘要来自实际写入的对象，此处保证存入格式一致。
/// @return 只有六十四个小写十六进制字符才构成有效的摘要表示。
bool validAssetHash(std::string_view value)
{
    return value.size() == SHA256_HEX_BYTES &&
           std::ranges::all_of(value, [](unsigned char character) {
               return (character >= '0' && character <= '9') ||
                      (character >= 'a' && character <= 'f');
           });
}

/// @brief 校验资源引用清单的格式和数量，文件所有者及完成状态由传输层验证。
/// @param anonymous 为真时必须随稿保存可独立公开的匿名谱面。
/// @note 原谱与公开副本必须分别通过完整上传，不能用同一个存储键冒充两个版本。
/// @param assets 即将入库的已完成对象引用，顺序用于客户端呈现。
/// @return 一张谱面、任意允许附属项及零或一个封面时返回真。
/// @details
/// 文件数和名称长度与详情响应预算相配套，避免选择过多附件后无法打开帖子。
bool validAssets(const Json& assets, bool anonymous)
{
    if ( !assets.is_array() || assets.empty() || assets.size() > MAX_ASSETS )
        return false;
    std::size_t charts          = 0;
    std::size_t anonymousCharts = 0;
    std::size_t covers          = 0;
    // 按协议字段落库，避免透传未知的后端参数或用户数据到公开对象。
    for ( const auto& asset : assets ) {
        if ( !asset.is_object() ) return false;
        // 仅当上传阶段已测得非零字节数才有可下载的资源对象。
        const auto size = numberField(asset, "size").value_or(0);
        if ( size == 0 || !validAssetId(textField(asset, "id")) ||
             !validAssetName(textField(asset, "name")) ||
             !validAssetHash(textField(asset, "sha256")) )
            return false;
        const auto kind = textField(asset, "kind");
        // 类型属于服务存储路由协议，拒绝无法分配后端的自定义值。
        if ( kind == "chart" )
            ++charts;
        else if ( kind == "anonymous_chart" )
            ++anonymousCharts;
        else if ( kind == "cover" )
            ++covers;
        else if ( kind != "audio" && kind != "resource" )
            return false;
    }
    // 一份展览对应一个谱面版本。重复的对象标识和资源名由唯一索引隔离。
    // 新匿名帖必须有可独立读取的副本。旧匿名帖的原谱仍可保留在远端。
    return charts == 1 && covers <= 1 && anonymousCharts <= 1 &&
           (!anonymous || anonymousCharts == 1);
}

/// @brief 原谱与匿名副本共享同一套公开规则，用于列表清单、摘要和分片准入。
/// @details 私有对象仍属于持久化展览。匿名态绝不在公有协议中返回原谱 ID。
/// @note 历史匿名展览没有副本时只显示其他附件，保留原谱供迁移。
/// 同一次查询只允许一个谱面版本出现在该帖资源列表中。
constexpr auto PUBLIC_ASSET_SQL =
    " AND (a.kind NOT IN ('chart','anonymous_chart') "
    "OR (p.anonymous=0 AND a.kind='chart') "
    "OR (p.anonymous=1 AND a.kind='anonymous_chart'))";

/// @brief 资产授权和缓存清单共用公开查找，任一入口都不能读取未发表对象。
/// @details 所有评论是公共内容，匿名只隐藏署名与原始名称，不改变图片可见性。
/// 评论图片使用独立的对象键前缀，不会与帖子清单的同名资源冲突。
/// 两种引用按同一占位符查找，调用者不能分别指定匿名版本和评论的资源名。
/// 缓存摘要查询和分片授权使用这份投影，避免匿名谱面旧键经图片入口绕过权限检查。
/// 通知仅提供定位图片的键。读取图片时仍须匹配当前公开的引用，
/// 撤回点赞后不再有通知，但仍存在的评论和它的附件可以继续访问。
/// 反过来，若帖子已删除，旧消息缓存中的图片键也不能单独充当下载授权。
const std::string PUBLIC_ASSET_LOOKUP_SQL =
    std::string(
        "SELECT a.size,a.sha256,a.kind FROM gallery_asset a "
        "JOIN gallery_post p ON p.id=a.post_id WHERE a.id=?1") +
    PUBLIC_ASSET_SQL +
    " UNION ALL SELECT size,sha256,'comment_image' "
    "FROM gallery_comment_image WHERE id=?1";

/// @brief 优先返回明确登记的封面，旧帖只在恰有一张图片附件时使用该图片。
/// @details 列表和详情共享同一段投影。仅扫描当前帖受上限约束的普通资源，
/// 不把隐藏的谱面原件、音轨或多个可能的图片中的任意一张标记为封面。
/// 超过客户端图像解码上限的资源仍保留在附件清单，不触发封面请求。
/// @pre 外层查询的 p 是帖子行。用最终选中的同一行同时投影编号和摘要，
/// 保证旧帖单背景图与显式封面使用同一种内容键，不需要按帖子逐次请求清单。
constexpr char POST_COVER_SQL[] = R"sql(
 FROM gallery_post p
 LEFT JOIN gallery_asset c ON c.post_id=p.id AND c.kind='cover'
 LEFT JOIN gallery_asset preview ON preview.id=COALESCE(c.id, (
    SELECT CASE WHEN count(*) = 1 AND min(a.size) <= 16777216
        THEN min(a.id) END
    FROM gallery_asset a
    WHERE a.post_id = p.id AND a.kind = 'resource'
      AND (lower(a.name) LIKE '%.png'
        OR lower(a.name) LIKE '%.jpg'
        OR lower(a.name) LIKE '%.jpeg')
))
)sql";

/// @brief 以同一套字段读取列表和帖子详情，确保两处匿名显示一致。
/// @details 真实作者只在公开时放入响应；还未登录的读者不匹配任何已发表账户。
/// @param row 固定选择列顺序下的帖子行，末尾可附带详情需要的正文。
/// @param viewer 当前会话解析出的读取者，公开访问使用无身份值。
/// @return 只保留允许公开的投影，存储作者 ID 不进入 JSON 或客户端缓存键。
Json postRow(const Statement& row, Actor viewer)
{
    const bool anonymous = row.number(4) != 0;
    Json       post{ { "id", row.number(0) },
                     { "title", row.text(1) },
                     { "author", anonymous ? std::string_view{} : row.text(2) },
                     { "own", viewer.owns(row.number(3), row.text(2)) },
                     { "anonymous", anonymous },
                     { "createdAt", row.number(5) },
                     { "updatedAt", row.number(6) },
                     { "comments", row.number(7) },
                     { "annotations", row.number(8) } };
    // 无封面的展览没有对象引用，客户端可直接选用默认占位图。
    const auto cover = row.text(9);
    if ( !cover.empty() ) {
        // 不额外公开其他附件的信息，只有选为可见封面的资产参与预览。
        post["coverId"]     = cover;
        post["coverDigest"] = row.text(10);
    }
    return post;
}

/// @brief 从稳定的帖子主键向过去分页，不受回复和匿名切换影响。
/// @param db 展览线程连接；仅读取少量公开字段及可选封面索引。
/// @param request 可选上一页末尾 ID，零表示从最新发表帖开始。
/// @param viewer 当前查看者，用于每行的本人操作标识。
/// @return 至多 POST_PAGE_SIZE 项及下一页游标；尽头返回 JSON null。
Json listPosts(sqlite3* db, const Json& request, Actor viewer)
{
    const auto cursor = optionalId(request, "cursor");
    if ( !cursor ) return error("invalid_cursor");
    // 封面兼容查询只读取该帖子下的公开资源，不依赖客户端逐条请求详情。
    const auto query =
        std::string(
            "SELECT "
            "p.id,p.title,p.author,p.account_id,p.anonymous,p.created_at,"
            "p.updated_at,p.comments,p.annotations,preview.id,preview.sha256") +
        POST_COVER_SQL + "WHERE p.id<? ORDER BY p.id DESC LIMIT ?";
    Statement select(db, query.c_str());
    // 首屏也使用索引范围；插入新帖不会产生 OFFSET 分页带来的重复行。
    const auto before =
        *cursor == 0 ? std::numeric_limits<std::int64_t>::max() : *cursor;
    // 单一索引范围和固定上限约束每次跨页需要访问的数据库行。
    if ( !select.bind(before, static_cast<std::int64_t>(POST_PAGE_SIZE + 1)) )
        return error("storage_error");
    Json         items = Json::array();
    Json         next  = nullptr;
    std::int64_t last  = 0;
    // 多读的一条仅判断后续页，不返回它，也不占用响应字节额度。
    for ( int status = select.step(); status != SQLITE_DONE;
          status     = select.step() ) {
        if ( status != SQLITE_ROW ) return error("storage_error");
        if ( items.size() == POST_PAGE_SIZE ) {
            next = last;
            break;
        }
        last = select.number(0);
        items.push_back(postRow(select, viewer));
    }
    return { { "posts", std::move(items) }, { "nextCursor", std::move(next) } };
}

/// @brief 取帖子正文和已发布资源的清单，楼层与批注通过独立分页读取。
/// @param db 展览线程连接。
/// @param id 经验证的帖子 ID。
/// @param viewer 当前查看者，用于计算是否可显示作者本人的修改入口。
/// @return 详情含全部有界资源名和对象 ID，可用下一步的资源接口读取对应正文。
Json readPost(sqlite3* db, std::int64_t id, Actor viewer)
{
    // 正文列仍位于封面投影之后，与列表共享前十一列的解释顺序。
    const auto query =
        std::string(
            "SELECT "
            "p.id,p.title,p.author,p.account_id,p.anonymous,p.created_at,"
            "p.updated_at,p.comments,p.annotations,preview.id,preview.sha256,p."
            "body") +
        POST_COVER_SQL + "WHERE p.id=?";
    Statement select(db, query.c_str());
    if ( !select.bind(id) ) return error("storage_error");
    const int status = select.step();
    if ( status != SQLITE_ROW )
        return error(status == SQLITE_DONE ? "not_found" : "storage_error");
    // 列表和详情通过同一字段构造方式，匿名状态不能由旧实体字段覆盖。
    auto post    = postRow(select, viewer);
    post["body"] = select.text(11);

    // 在首条查询仍有当前行时读取附件，两个查询共享当前连接的读取快照。
    // 文件名和原谱摘要也可用于识别作者，隐藏行必须从 SQL 结果中排除。
    // 读取采用 SQLite 快照，使匿名标志和选择的资源版本属于同一帖状态。
    const auto assetQuery =
        std::string(
            "SELECT a.id,a.name,a.kind,a.size,a.sha256 FROM gallery_asset a "
            "JOIN gallery_post p ON p.id=a.post_id WHERE a.post_id=?") +
        PUBLIC_ASSET_SQL + " ORDER BY a.rowid";
    // SQL 由本地常量拼成。请求只能绑定帖子编号，不能改变筛选或排序。
    Statement assets(db, assetQuery.c_str());
    if ( !assets.bind(id) ) return error("storage_error");
    Json items = Json::array();
    // 查询行数违背已发布清单上限时，拒绝产生可能超出报文限制的响应。
    for ( int result = assets.step(); result != SQLITE_DONE;
          result     = assets.step() ) {
        if ( result != SQLITE_ROW || items.size() == MAX_ASSETS )
            return error("storage_error");
        // 两种公开投影在客户端都是同一用途的谱面，ID 和摘要始终相互独立。
        const auto kind = assets.text(2);
        auto       name = assets.text(1);
        // 副本在临时项目中仍使用标准文件名。旧版本写入的副本未带前缀，可直接读取。
        if ( kind == "anonymous_chart" &&
             name.starts_with(ANONYMOUS_ASSET_NAME_PREFIX) )
            name.remove_prefix(1);
        items.push_back(
            { { "id", assets.text(0) },
              { "name", name },
              { "kind", kind == "anonymous_chart" ? "chart" : kind },
              { "anonymousProjection", kind == "anonymous_chart" },
              { "size", assets.number(3) },
              { "sha256", assets.text(4) } });
    }
    post["assets"] = std::move(items);
    return { { "post", std::move(post) } };
}

/// @brief 读取公开的缓存校验清单，访问对象后端前即可按摘要确定是否已缓存。
/// @param db 展览数据库连接，整个请求由单工作线程处理。
/// @param id 资源对象的稳定标识，不能以名称或文件路径查询。
/// @return 已发布资源的 ID、字节长度与 SHA-256，其余情况返回错误。
/// @details
/// 仅访问已发布资源表，不会暴露暂存文件，也不会为缓存查询读取对象内容。
/// @note 公开清单由下载时的引用决定。消息摘要和原始讨论页可能已过期，
/// 客户端不能凭通知中的大小假定资源仍存在或沿用旧的缓存策略。
Json readAssetInfo(sqlite3* db, std::string_view id)
{
    if ( !validAssetId(id) ) return error("not_found");
    // 不复用 hasAsset，原谱未公开时仍有有效引用并应得到备份与回收保护。
    Statement asset(db, PUBLIC_ASSET_LOOKUP_SQL.c_str());
    if ( !asset.bind(id) ) return error("storage_error");
    const auto status = asset.step();
    if ( status != SQLITE_ROW )
        return error(status == SQLITE_DONE ? "not_found" : "storage_error");
    // 匿名评论附图与匿名谱面原件的公开规则不同。缓存策略由实际资产类型决定，
    // 避免仅因发送者隐藏了名称，就把普通 JPEG 当作匿名谱面处理。
    // 该清单不包含存储位置与上传者身份，可以在访客下载流程中直接使用。
    return { { "asset",
               { { "id", id },
                 { "size", asset.number(0) },
                 { "sha256", asset.text(1) },
                 { "encryptedCache", asset.text(2) == "anonymous_chart" } } } };
}

/// @brief 回复串和旧列表使用相同的列布局与匿名投影。
/// @details 末尾两个字段不参与普通批注的协议输出。
constexpr char ENTRY_COLUMNS[] =
    "id,author,account_id,anonymous,body,parent_id,time_ms,created_at,"
    "thread_root_id,thread_reply_count";

/// @brief 主楼预览借用每个回复串开头的两个可公开楼层。
/// @details SQLite substr 对 TEXT 按完整 UTF-8 字符截断，避免破坏 JSON 编码。
/// 每条最多 512 个字符。即使均为四字节字符或需要双字节转义，八个主楼及
/// 十六条预览也能留出充分的协议与头像摘要空间。详情页仍读取完整正文。
/// 固定评论类型配合分页部分索引；帖子和根楼层编号仍以参数传入。
constexpr char ENTRY_PREVIEW_SQL[] = R"sql(
SELECT id,author,account_id,anonymous,
    substr(body,1,512) || CASE WHEN length(body)>512 THEN char(8230) ELSE '' END,
    parent_id,time_ms,created_at,thread_root_id,thread_reply_count
FROM gallery_entry WHERE post_id=? AND kind='comment' AND thread_root_id=?
ORDER BY id LIMIT 2
)sql";

/// @brief 返回能显示被查看者权限的匿名楼层模型。
/// @param row 楼层查询返回的当前行。类型各自有一个空的位置字段。
/// @param viewer 当前查看者的内部身份，用来计算 own 而不公开作者账号。
/// @param comment 只有讨论包含回复串数据，批注沿用原有导出形状。
/// @return 原始正文与允许公开的有限字段。父楼层 ID 不携带署名。
Json entryRow(const Statement& row, Actor viewer, bool comment)
{
    // 即使查看者是作者自己也遮住匿名名字，避免共享客户端的对象缓存泄露署名。
    const bool anonymous = row.number(3) != 0;
    Json entry{ { "id", row.number(0) },
                { "author", anonymous ? std::string_view{} : row.text(1) },
                { "own", viewer.owns(row.number(2), row.text(1)) },
                { "anonymous", anonymous },
                { "body", row.text(4) },
                { "parentId", row.nullableId(5) },
                { "timeMs", row.nullableTime(6) },
                { "createdAt", row.number(7) } };
    if ( comment ) {
        // 分页根据根 ID 归组；parentId 继续保留用户实际回复的楼层。
        // 两者都是公开 ID，无须额外暴露被回复账号的内部身份即可展示引用。
        const auto thread     = row.number(8);
        entry["threadRootId"] = thread ? thread : row.number(0);
        if ( !thread ) entry["replyCount"] = row.number(9);
    }
    return entry;
}

/// @brief 消息与讨论共用同一个发表顺序，不能按对象键或上传完成时间排序。
/// @details entry_id 在全库中唯一。索引 (entry_id,position)
/// 同时限定楼层与遍历次序。
/// 绑定参数只来自已授权的楼层查询，不允许直接传入客户端给出的图片键。
/// 每行只读取公开引用所需的字段，不会返回临时目录、上传账号或本机文件名。
constexpr char ENTRY_IMAGES_SQL[] =
    "SELECT id,size,sha256 FROM gallery_comment_image "
    "WHERE entry_id=? ORDER BY position";

/// @brief 为当前快照的条目读取有界图片清单，预览只返回数量。
/// @param select 当前页共用的图片查询，按条目编号点查并按发表顺序排序。
/// @param entryId 归属于当前帖、即将进入公开投影的条目编号。
/// @param entry 待扩展的公开条目，不包含真实作者凭据或本地名称。
/// @param preview 预览不发布完整引用，避免展开之前加载隐藏的回复图像。
/// @param field 正文和引用各有独立的清单，计数模式不会写入这个字段。
/// @return 是否已清理查询状态并完整读取；失败时由调用方拒绝整页。
/// @details 当前游标所在的楼层查询仍活动，附件列表与正文来自同一读快照。
/// 图片均按声明顺序返回，因此摘要相同的不同对象也不改变作者选择的排序。
bool projectEntryImages(Statement& select, std::int64_t entryId, Json& entry,
                        bool preview = false, const char* field = "images")
{
    if ( !select.bind(entryId) ) return false;
    auto        images = Json::array();
    std::size_t count  = 0;
    // 复用现有游标的绑定状态，在推进主查询之前读完当前楼层的引用。
    for ( int result = select.step(); result != SQLITE_DONE;
          result     = select.step() ) {
        // 对损坏或人工改写的数据库维持线上同样的数量上限。投影只复制必要字段。
        if ( result != SQLITE_ROW || ++count > MAX_COMMENT_IMAGES )
            return false;
        if ( !preview )
            // 图片内容在上传阶段已经校验。此处按公开类型投影，不直接传递表中
            // 区分楼层与批注的 kind，否则客户端无法识别 comment_image。
            images.push_back({ { "id", select.text(0) },
                               { "size", select.number(1) },
                               { "sha256", select.text(2) },
                               { "kind", GALLERY_COMMENT_IMAGE_KIND } });
    }
    // 没有附件时维持旧版响应字段形状。编辑已发表正文不会移除绑定。
    if ( count != 0 ) {
        if ( preview )
            entry["imageCount"] = count;
        else
            entry[field] = std::move(images);
    }
    // 下一次绑定可能是本条回复的父楼层，也可能是下一条消息。
    // 无图片时同样要归位，不能让空结果截断后面的图片列表。
    return select.reset();
}

/// @brief 将聚合数量与当前会话自己的反应写入评论投影。
/// @details 查询限定到评论主键前缀，访客的空身份不会命中任何已保存反应。
/// 点踩只发布聚合数量；账户之间不能用这里的响应反查对方的选择。
/// @param query 按查看者与楼层绑定的聚合语句，调用后可供下一条复用。
/// @param entry 将附加两种计数与本人反应的公开楼层。
/// @param entryId 服务端已限定在当前帖内的楼层，不能使用通知编号代替。
/// @param viewer 查看者的公开键，独立于本条评论作者的匿名选项。
/// @return 读取和归位均成功时为真，否则整页或本次写入应放弃。
bool projectReaction(Statement& query, Json& entry, std::int64_t entryId,
                     std::string_view viewer)
{
    if ( !query.bind(viewer, entryId) || query.step() != SQLITE_ROW )
        return false;
    entry["likes"]    = query.number(0);
    entry["dislikes"] = query.number(1);
    entry["reaction"] = query.number(2);
    return query.reset();
}

/// @brief 使用同一投影处理楼层分页和反应提交后的回执。
/// @details 个人状态与聚合值来自一个 SQLite 快照，空集合统一返回零。
constexpr char REACTION_COUNTS[] = R"sql(
SELECT count(*) FILTER(WHERE value=1),count(*) FILTER(WHERE value=-1),
       coalesce(max(value) FILTER(WHERE creator_id=?),0)
FROM gallery_reaction WHERE entry_id=?
)sql";

/// @brief 按本人署名删除展览，由外键一并撤下讨论、批注、互动和资源索引。
/// @param db 展览工作线程独占的数据库连接，已经启用外键校验。
/// @param post 目录中确认的固定编号，不从当前排序或标题推算。
/// @details 仅删除展览库中的记录，不触碰独立账号库和用户本地工程。
/// 公开与匿名使用同一行，删除后两份谱面副本都不再可从公共路由读取。
/// @param actor 只信任服务端解析的账号及其历史署名，不接受客户端传来的作者。
/// @return 目标缺失和无权删除使用相同的响应，不能借此反查匿名发布者。
Json deletePost(sqlite3* db, std::int64_t post, Actor actor)
{
    if ( !post ) return error("invalid_id");
    // 单条语句及其触发器使用 SQLite 隐式事务；对象回收与撤下引用一起生效。
    Statement remove(db,
                     "DELETE FROM gallery_post WHERE id=? AND account_id=? "
                     "AND author IN (SELECT value FROM json_each(?))");
    if ( !remove.bind(post, actor.m_id, actor.nameSet()) ||
         remove.step() != SQLITE_DONE )
        return error("storage_error");
    // 这里只关心主表是否匹配，附件和楼层数量不会改变操作结果。
    if ( !sqlite3_changes(db) ) return error("not_found");
    return { { "deleted", true }, { "id", post } };
}

/// @brief
/// 删除本人发表的条目。只有主楼拥有整串的生命周期，展览作者没有额外管理权。
/// @param request 必须指明类别与稳定条目编号，不能用楼层显示序号代替。
/// @param post 限制作用域，防止从其他帖子跨帖操作。
/// @param actor 当前账号的已验证身份，匿名条目也检查原始署名。
/// @param now 服务端更新时间，不能被客户端倒置。
/// @return 成功时回传目标和新的讨论修订号，所有派生计数都已提交。
Json deleteEntry(sqlite3* db, const Json& request, std::int64_t post,
                 Actor actor, std::int64_t now)
{
    const auto entry = numberField(request, "entryId").value_or(0);
    const auto kind  = textField(request, "kind");
    if ( !post || !entry ) return error("invalid_id");
    if ( kind != "comment" && kind != "annotation" )
        return error("invalid_target");

    // 陈旧版本不能悄悄扩大确认范围，例如主楼确认期间刚刚收到其他访客的新回复。
    // 回复转接没有变动正文、匿名或时间戳，不会触发内容更新的修订触发器。
    // 校验、转接和移除必须处于同一个写事务，不能让新回复落到即将删除的父层。
    Transaction txn(db);
    if ( !txn.started() ) return error("storage_error");
    const auto revision = checkEntryRevision(db, request, post);
    if ( !revision ) return revision.error();
    std::int64_t root = 0;
    {
        // 从数据库判断是否为主楼，忽略请求中可能伪造的 parentId 或
        // threadRootId。
        Statement row(db,
                      "SELECT account_id,author,coalesce(thread_root_id,0) "
                      "FROM gallery_entry WHERE post_id=? AND kind=? AND id=?");
        if ( !row.bind(post, kind, entry) ) return error("storage_error");
        const auto status = row.step();
        if ( status != SQLITE_ROW )
            return error(status == SQLITE_DONE ? "not_found" : "storage_error");
        if ( !actor.owns(row.number(0), row.text(1)) )
            return error("not_found");
        root = row.number(2);
    }

    if ( root ) {
        // 单删子回复不能代删他人的后续发言。仅重挂直接子女，更深引用仍然有效。
        // 不重新插入条目，保留图片、时间和赞踩，也不会向主楼作者补发回复通知。
        // thread_root_id
        // 已经是稳定根，直接父指针变化不会改变这些子女的楼层归属。
        // 计数按整个串累计，不能把直接子女的个数也算作被移除的回复。
        Statement reparent(
            db,
            "UPDATE gallery_entry SET parent_id=? WHERE post_id=? "
            "AND kind='comment' AND parent_id=?");
        Statement count(
            db,
            "UPDATE gallery_entry SET thread_reply_count=thread_reply_count-1 "
            "WHERE id=? AND post_id=? AND thread_reply_count>0");
        if ( !reparent.bind(root, post, entry) ||
             reparent.step() != SQLITE_DONE || !count.bind(root, post) ||
             count.step() != SQLITE_DONE || sqlite3_changes(db) != 1 )
            return error("storage_error");
    }
    // 以主楼编号一次选中全部深度，外键在语句末检查时没有悬空父指针。
    // 批注和叶回复即便编号与请求中的其他标识重合，也只移除选中的一行。
    const bool comment = kind == "comment";
    Statement  remove(
        db,
        comment && !root
            ? "DELETE FROM gallery_entry WHERE post_id=?1 AND kind='comment' "
              "AND "
              "id IN (SELECT id FROM gallery_entry WHERE post_id=?1 AND "
              "kind='comment' AND thread_root_id=?2 UNION ALL SELECT ?2)"
            : "DELETE FROM gallery_entry WHERE post_id=?1 AND id=?2");
    if ( !remove.bind(post, entry) || remove.step() != SQLITE_DONE )
        return error("storage_error");
    // changes 只包括直接删除的楼层，不包括触发器处理的通知、图片和反应。
    // 一次操作只推进一次修订，讨论列表和画布共享该失效信号。
    // 计数不足代表历史数据不一致，回滚整个事务而非向客户端发送负数。
    // 使用 max 保持活动时间不倒退，服务时钟回拨也不能重排为更早的活动。
    const std::int64_t removed = sqlite3_changes(db);
    Statement          update(
        db,
        comment
            ? "UPDATE gallery_post SET "
              "comments=comments-?1,entry_revision=entry_revision+1,updated_at="
              "max(updated_at,?2) WHERE id=?3 AND comments>=?1"
            : "UPDATE gallery_post SET "
              "annotations=annotations-?1,entry_revision=entry_revision+1,"
              "updated_at=max(updated_at,?2) WHERE id=?3 AND annotations>=?1");
    if ( !removed || !update.bind(removed, now, post) ||
         update.step() != SQLITE_DONE || sqlite3_changes(db) != 1 ||
         !txn.commit() )
        return error("storage_error");
    return { { "deleted", true },
             { "id", post },
             { "entryId", entry },
             { "revision", *revision + 1 } };
}

/// @brief 设置当前登录账号对一条公开评论的绝对反应。
/// @details 0 撤销，1 点赞，-1
/// 点踩。显式目标动作可安全重发，不在服务端翻转状态。
/// 关注方消息与反应在同一事务里新增或撤回。能够定位评论不代表能跨帖写入。
/// @param db 写入连接，事务包含定位楼层、改变反应和同步收件箱。
/// @param request 携带楼层编号及期望的最终值，不接收用户指定的收件人。
/// @param post 由请求入口解析的帖子范围。
/// @param actor 当前会话对应的创作者，公开键用于定位已有反应。
/// @param now 本次状态变化的服务端时间，同时用作新通知时间。
/// @return 提交成功后返回个人状态和总数，失败时不发布中间结果。
Json setReaction(sqlite3* db, const Json& request, std::int64_t post,
                 Actor actor, std::int64_t now)
{
    const auto entry = numberField(request, "entryId").value_or(0);
    const auto value = request.find("reaction");
    if ( post == 0 || entry == 0 ) return error("invalid_id");
    if ( value == request.end() || !value->is_number_integer() ||
         (*value != -1 && *value != 0 && *value != 1) )
        return error("invalid_reaction");
    const auto  desired = value->get<std::int64_t>();
    Transaction txn(db);
    if ( !txn.started() ) return error("storage_error");

    // 评论与批注使用同一反应边。匿名只影响展示，消息仍归原作者。
    Statement target(db,
                     "SELECT account_id,author FROM gallery_entry "
                     "WHERE id=? AND post_id=?");
    if ( !target.bind(entry, post) ) return error("storage_error");
    const auto targetStatus = target.step();
    if ( targetStatus != SQLITE_ROW )
        return error(targetStatus == SQLITE_DONE ? "not_found"
                                                 : "storage_error");
    // 批注与评论共用三态反应。只有切换到赞才产生通知，点踩不暴露身份。
    const auto recipient = target.number(0);
    const auto author    = target.text(1);

    // 相同请求不改动时间，也不会重开已确认的消息。切换时才更新这条边。
    Statement write(
        db,
        desired == 0
            ? "DELETE FROM gallery_reaction WHERE entry_id=? AND creator_id=?"
            : "INSERT INTO "
              "gallery_reaction(entry_id,creator_id,value,changed_at) "
              "VALUES(?,?,?,?) ON CONFLICT(entry_id,creator_id) DO UPDATE "
              "SET value=excluded.value,changed_at=excluded.changed_at "
              "WHERE value<>excluded.value");
    if ( !(desired == 0 ? write.bind(entry, actor.m_creatorId)
                        : write.bind(entry, actor.m_creatorId, desired, now)) ||
         write.step() != SQLITE_DONE )
        return error("storage_error");
    // 必须紧跟写入读取影响行数，后面的通知和修订更新会覆盖这个连接状态。
    // 评论和批注共同推进 entry_revision，客户端可以使用同一轻量轮询入口。
    // 仅反应真正变化时递增，重发绝对值不会让其他用户重复刷新批注表。
    // 重试相同动作应返回最新计数，同时保留通知的原编号及其阅读进度。
    const bool changed = sqlite3_changes(db) != 0;
    if ( changed ) {
        // 点赞产生一条未读记录。取消或改成点踩删除对应项，包括已读历史，
        // 因为失效的赞不再出现在接收方的消息列表中。
        // 静默只抑制新建的赞消息，取消反应仍清理旧记录。
        Statement muted(db,
                        "SELECT 1 FROM gallery_mute WHERE post_id=? "
                        "AND account_id=? AND author=? AND (mask & 4)<>0");
        if ( !muted.bind(post, recipient, author) )
            return error("storage_error");
        // 读取失败不能当成未静默继续发通知，整项反应应回滚。
        // 只有明确未命中才允许新增，已存在的消息仍由撤销流程处理。
        const auto muteStatus = muted.step();
        if ( muteStatus != SQLITE_ROW && muteStatus != SQLITE_DONE )
            return error("storage_error");
        const bool notify = desired == 1 && !actor.owns(recipient, author) &&
                            muteStatus == SQLITE_DONE;
        Statement  notification(
            db,
            notify ? "INSERT INTO gallery_notification(kind,recipient_id,"
                     "recipient_author,recipient_entry,source_entry,actor_"
                     "creator,created_at) "
                     "VALUES('like',?,?,?,?,?,?)"
                   : "DELETE FROM gallery_notification WHERE kind='like' "
                     "AND source_entry=? AND actor_creator=?");
        // 通知的两列楼层引用都指向被赞评论，点赞人的身份另存为公开键。
        // 读取时才能用点赞人的头像配合收件人自己的评论内容和图片。
        if ( !(notify ? notification.bind(recipient,
                                          author,
                                          entry,
                                          entry,
                                          actor.m_creatorId,
                                          now)
                      : notification.bind(entry, actor.m_creatorId)) ||
             notification.step() != SQLITE_DONE )
            return error("storage_error");

        // 现有轮询会在修订推进后刷新同帖视图，未更改的重复请求不能触发刷新。
        Statement touch(db,
                        "UPDATE gallery_post SET "
                        "entry_revision=entry_revision+1 WHERE id=?");
        if ( !touch.bind(post) || touch.step() != SQLITE_DONE )
            return error("storage_error");
    }
    Statement counts(db, REACTION_COUNTS);
    Json      result{ { "entryId", entry } };
    if ( !projectReaction(counts, result, entry, actor.m_creatorId) ||
         !txn.commit() )
        return error("storage_error");
    return result;
}

/// @brief 只有评论或批注作者能展开赞的来源。访客及其他账户只能查看数量。
/// @details 以随机账户键为字节游标，不受改名影响。结果不包含点踩用户。
/// @param db 展览库连接，提供评论作者和反应关系，不保存当前昵称。
/// @param request 指定被赞楼层以及上页末尾的公开键。
/// @param post 当前展览编号，必须与评论归属匹配。
/// @param actor 用于确认原作者的登录身份，匿名评论也有内部归属。
/// @return 一页可解析为公开资料的创作者键，或不披露作者身份的错误。
Json listLikers(sqlite3* db, const Json& request, std::int64_t post,
                Actor actor)
{
    const auto entry = numberField(request, "entryId").value_or(0);
    if ( post == 0 || entry == 0 ) return error("invalid_id");
    const auto cursor = textField(request, "afterCreatorId");
    if ( request.contains("afterCreatorId") &&
         (cursor.size() != 32 || cursor.find_first_not_of("0123456789abcdef") !=
                                     std::string_view::npos) )
        return error("invalid_cursor");

    Statement owner(db,
                    "SELECT account_id,author FROM gallery_entry "
                    "WHERE id=? AND post_id=?");
    if ( !owner.bind(entry, post) ) return error("storage_error");
    const auto status = owner.step();
    if ( status != SQLITE_ROW && status != SQLITE_DONE )
        return error("storage_error");
    // 不能从查看公开图片的权限推导出查看点赞名单的权限。
    // 非作者和未知楼层使用相同错误，不提供猜测匿名作者的额外结果。
    if ( status == SQLITE_DONE || !actor.owns(owner.number(0), owner.text(1)) )
        return error("not_found");

    // 多查一个键确认还有下一页。结果经端点用账号库投影当前名称。
    Statement rows(db,
                   "SELECT creator_id FROM gallery_reaction "
                   "WHERE entry_id=? AND value=1 AND creator_id>? ORDER BY "
                   "creator_id LIMIT 17");
    if ( !rows.bind(entry, cursor.empty() ? std::string_view("") : cursor) )
        return error("storage_error");
    Json people = Json::array();
    Json next;
    for ( int state = rows.step(); state != SQLITE_DONE; state = rows.step() ) {
        if ( state != SQLITE_ROW ) return error("storage_error");
        if ( people.size() == 16 ) {
            next = people.back();
            break;
        }
        people.push_back(rows.text(0));
    }
    return { { "creatorIds", std::move(people) },
             { "nextCreatorId", std::move(next) } };
}

/// @brief 依接收者身份读取回复或点赞记录，包含已读和未读。
/// @details ID 按接收顺序单调分配，取消点赞删除记录不会让分页重复。
/// 通知单独携带主楼和目标评论编号，客户端不必遍历之前的评论页。
/// 回复者是否实名由来源条目当前状态决定，匿名的信息不使用旧的身份快照。
/// @param db 收件人和楼层共用的展览连接，不在遍历中请求账号服务。
/// @param request 选择单个类别和可选的排他上界，不接受目标用户或附件键。
/// @param actor 已认证的收件人，历史署名允许改名后继续阅读原有消息。
/// @return 按新到旧排列的通知与下一页游标。查询失败不发布部分清单。
/// @par 附件与身份
/// images 与 body 同源，targetImages 与 targetBody 同源，两个字段分别可选。
/// 旧版已保存的通知可通过楼层引用补齐图片，无需回填或重置未读状态。
/// @par 查询上限
/// 每页最多十六条。每条最多读取两组、每组四个图片引用，
/// 只返回附件元数据，图像字节不占用消息列表的响应空间。
Json listNotifications(sqlite3* db, const Json& request, Actor actor)
{
    const auto kind = textField(request, "kind");
    if ( kind != "reply" && kind != "like" ) return error("invalid_kind");
    const auto cursor = optionalId(request, "cursor");
    if ( !cursor ) return error("invalid_cursor");
    // 回复的发送者由端点根据来源楼层的公开性解析，不能用原评论作者填充。
    // 只有点赞没有独立的发送楼层，才直接取反应人的账号公开键。
    // 目标楼层必须与来源同帖，防止异常关联把另一篇展览的图片附在该消息中。
    constexpr auto SQL = R"sql(
SELECT n.id,n.kind,n.created_at,n.seen,s.post_id,s.id,coalesce(s.thread_root_id,s.id),
       p.title,substr(s.body,1,240),substr(t.body,1,240),
       CASE WHEN n.kind='like' THEN n.actor_creator ELSE '' END,t.id,
       s.kind,n.post_activity,s.time_ms
FROM gallery_notification n
JOIN gallery_entry s ON s.id=n.source_entry
JOIN gallery_entry t ON t.id=n.recipient_entry AND t.post_id=s.post_id
JOIN gallery_post p ON p.id=s.post_id
WHERE n.recipient_id=? AND n.recipient_author IN (SELECT value FROM json_each(?))
  AND n.kind=? AND n.id<?
ORDER BY n.id DESC LIMIT 17
)sql";
    Statement      query(db, SQL);
    // 整页复用同一条索引查询。不要把两个附件集合直接 JOIN 到分页语句，
    // 否则回复和原文各有四张图片时，一条通知就能占满十六行。
    Statement  images(db, ENTRY_IMAGES_SQL);
    const auto before =
        *cursor ? *cursor : std::numeric_limits<std::int64_t>::max();
    // 游标只限定编号范围，每一页都重新核对收件资格。
    // 采用严格小于上页末项的条件，即使该项已撤销也不会跳过后一条。
    if ( !query.bind(actor.m_id, actor.nameSet(), kind, before) )
        return error("storage_error");
    Json rows = Json::array();
    Json next;
    for ( int status = query.step(); status != SQLITE_DONE;
          status     = query.step() ) {
        if ( status != SQLITE_ROW ) return error("storage_error");
        // 多取的一行只承担游标判断。正文按 SQLite 的 Unicode 字符边界截断，
        // 无需让消息页下载完整评论或附件。
        if ( rows.size() == 16 ) {
            next = rows.back()["id"];
            break;
        }
        // 先复制当前行，保持外层 SELECT 活动，直到两组附件读取完成。
        // 列 11 只用于关联原图，不将收件人的内部标识加入公开响应。
        rows.push_back({ { "id", query.number(0) },
                         { "kind", query.text(1) },
                         { "createdAt", query.number(2) },
                         { "seen", query.number(3) != 0 },
                         { "postId", query.number(4) },
                         { "entryId", query.number(5) },
                         { "threadRootId", query.number(6) },
                         { "title", query.text(7) },
                         { "body", query.text(8) },
                         { "targetBody", query.text(9) },
                         { "creatorId", query.text(10) },
                         { "entryKind", query.text(12) },
                         { "postActivity", query.number(13) != 0 } });
        // 对回复，来源是回复者的新楼层，目标是收件人被直接回复的楼层。
        // 主楼只用于导航。拿它代替目标会把嵌套回复的图片张冠李戴。
        // 新字段由服务器从来源条目推导，客户端不能指定活动类型或目标。
        // 旧客户端可忽略新增字段，继续以原帖和条目编号导航。
        auto& message = rows.back();
        // 发布者动态没有“被回复正文”，批注导航按原时间点定位。
        if ( query.number(13) != 0 ) message.erase("targetBody");
        if ( query.text(12) == "annotation" )
            message["timeMs"] = query.nullableTime(14);
        if ( !projectEntryImages(images, query.number(5), message) )
            return error("storage_error");
        // 点赞指向同一条评论，客户端只需一份 images。无图时沿用旧协议。
        // 即使摘要文字为空也要查询附件，纯图片评论仍是有效消息。
        if ( kind == "reply" && query.number(13) == 0 &&
             !projectEntryImages(
                 images, query.number(11), message, false, "targetImages") )
            return error("storage_error");
    }
    return { { "notifications", std::move(rows) },
             { "nextCursor", std::move(next) } };
}

/// @brief 返回未读总数，并持久确认此前未展示的应用内提醒。
/// @details 确认和计数在同一事务，两个设备同时上线时只会一个取到交付数量。
/// 列表阅读状态不因交付提醒而改变，重新进入列表仍可找到未读项。
/// @param db 交付标记与总数必须使用同一连接。
/// @param actor 通过认证的当前接收者，不在轮询中展开其他用户的资料。
/// @return 本次首次交付量和当前未读量，两者均跨消息类别统计。
Json claimNotifications(sqlite3* db, Actor actor)
{
    Transaction txn(db);
    if ( !txn.started() ) return error("storage_error");
    const auto names = actor.nameSet();
    Statement  update(
        db,
        "UPDATE gallery_notification SET delivered=1 "
        "WHERE recipient_id=? AND recipient_author IN "
        "(SELECT value FROM json_each(?)) AND seen=0 AND delivered=0");
    if ( !update.bind(actor.m_id, names) || update.step() != SQLITE_DONE )
        return error("storage_error");
    // 提醒只关心新交付数量。后台轮询不应复用消息页的楼层和附件查询，
    // 否则未展开收件箱的用户也会反复读取同一批图片元数据。
    const auto delivered = sqlite3_changes(db);
    Statement  count(
        db,
        "SELECT count(*),count(*) FILTER(WHERE kind='reply'),"
        "count(*) FILTER(WHERE kind='like') FROM gallery_notification WHERE "
        "recipient_id=? "
        "AND recipient_author IN (SELECT value FROM json_each(?)) AND seen=0");
    if ( !count.bind(actor.m_id, names) || count.step() != SQLITE_ROW )
        return error("storage_error");
    // 分类数量与总数来自同一条聚合语句，界面蓝点不会跨快照相互矛盾。
    // 已交付但未读的消息继续计数，避免弹窗消费状态意外清掉分类标记。
    const auto unread  = count.number(0);
    const auto replies = count.number(1);
    const auto likes   = count.number(2);
    if ( !count.reset() || !txn.commit() ) return error("storage_error");
    return { { "delivered", delivered },
             { "unread", unread },
             { "unreadReplies", replies },
             { "unreadLikes", likes } };
}

/// @brief 确认一条消息已读，只接受会话确实有权访问的接收记录。
/// @details 可安全重试。若赞已撤回，不重新创建记录或返回其它账户的消息状态。
/// @param db 持有目标通知的展览库。
/// @param request
/// 只按通知主键确认，图片键与评论编号都不能区分针对同一楼层的多个赞。
/// @param actor 从登录会话解析的收件人，用于约束本次更新。
/// @return seen 表示仍能确认目标通知，不能用于判断其他账户是否已读。
Json readNotification(sqlite3* db, const Json& request, Actor actor)
{
    const auto id = numberField(request, "notificationId").value_or(0);
    if ( id == 0 ) return error("invalid_id");
    // 用户可能先点开列表，再等到下一轮后台提醒。两种状态须一并写入，
    // 避免已主动阅读的消息随后又收到一次弹窗。图片下载本身不走这个入口。
    Statement update(db,
                     "UPDATE gallery_notification SET seen=1,delivered=1 "
                     "WHERE id=? AND recipient_id=? AND recipient_author IN "
                     "(SELECT value FROM json_each(?))");
    if ( !update.bind(id, actor.m_id, actor.nameSet()) ||
         update.step() != SQLITE_DONE )
        return error("storage_error");
    return { { "seen", sqlite3_changes(db) != 0 } };
}

/// @brief 分类确认实际已呈现的通知范围，避免把刷新后才出现的消息一并清掉。
/// @param db 当前请求独占的数据库连接。
/// @param request kind 为 reply 或 like，throughId 为已呈现的最大通知编号。
/// @param actor 认证收件身份，不能从请求指定其他收件人。
/// @return 成功返回 read，即使范围内记录已经已读也可安全重试。
/// @note 零水位表示空页，不可把零解释为“清除未来所有消息”。
Json readNotifications(sqlite3* db, const Json& request, Actor actor)
{
    const auto kind = textField(request, "kind");
    if ( kind != "reply" && kind != "like" ) return error("invalid_kind");
    const auto through = numberField(request, "throughId");
    if ( !through ) return error("invalid_id");
    // 本接口不依赖条目是否仍存在，已撤销的赞和已删除内容不会被重新创建。
    // 重试相同范围是幂等操作，断线后可继续提交尚未确认的类别水位。
    // 只清理服务器已返回范围，分页水位和类别均参与约束。
    // 跳过已读历史行，反复进入同一区域时无需重写整份历史和索引。
    Statement update(
        db,
        "UPDATE gallery_notification SET seen=1,delivered=1 "
        "WHERE recipient_id=? AND recipient_author IN "
        "(SELECT value FROM json_each(?)) AND seen=0 AND kind=? AND id<=?");
    if ( !update.bind(actor.m_id, actor.nameSet(), kind, *through) ||
         update.step() != SQLITE_DONE )
        return error("storage_error");
    return { { "read", true } };
}

/// @brief 读取账号对当前帖的分类静默，访客无持久偏好。
/// @param db 当前后台线程的展览库。
/// @param id 由详情查询验证存在的帖子。
/// @param actor 用已核验历史署名确认偏好归属。
/// @return 三位静默掩码；无记录时为零，查询失败返回空值。
std::optional<std::int64_t> readMute(sqlite3* db, std::int64_t id, Actor actor)
{
    Statement query(db,
                    "SELECT coalesce(max(mask),0) FROM gallery_mute "
                    "WHERE post_id=? AND account_id=? AND author IN "
                    "(SELECT value FROM json_each(?))");
    if ( !query.bind(id, actor.m_id, actor.nameSet()) ||
         query.step() != SQLITE_ROW )
        return std::nullopt;
    // 每个历史署名保存相同掩码，聚合仅用于兼容没有任何记录的零结果。
    // 不从访客公开投影推断该设置，也不对其他人的偏好提供查询入口。
    return query.number(0);
}

/// @brief 原子保存评论、批注和赞三种静默开关，不改变已存在的消息。
/// @param db 独占写连接，使用短事务保存所有历史署名的同一偏好。
/// @param request 仅接受 0 到 7 的整数 muteMask。
/// @param id 已由客户端指定的展览编号，数据库再次验证其存在。
/// @param actor 认证账户；客户端不能指定设置归属。
/// @return 已保存的 muteMask，零表示全部接收。
Json setMute(sqlite3* db, const Json& request, std::int64_t id, Actor actor)
{
    const auto mask = request.find("muteMask");
    if ( id <= 0 ) return error("invalid_id");
    if ( mask == request.end() || !mask->is_number_integer() || *mask < 0 ||
         *mask > 7 )
        return error("invalid_mute");
    // 删除旧偏好和重建当前别名集合须属于一次事务，失败时保留原设置。
    // 外键继续约束展览存在性，不能对猜测的帖子编号制造孤立设置。
    Transaction txn(db);
    if ( !txn.started() ) return error("storage_error");
    Statement post(db, "SELECT 1 FROM gallery_post WHERE id=?");
    if ( !post.bind(id) ) return error("storage_error");
    const auto status = post.step();
    if ( status != SQLITE_ROW )
        return error(status == SQLITE_DONE ? "not_found" : "storage_error");
    // 所有旧名写入同一偏好，触发器才能用历史帖子或楼层署名命中设置。
    Statement clear(db,
                    "DELETE FROM gallery_mute WHERE post_id=? AND account_id=? "
                    "AND author IN (SELECT value FROM json_each(?))");
    if ( !clear.bind(id, actor.m_id, actor.nameSet()) ||
         clear.step() != SQLITE_DONE )
        return error("storage_error");
    // 全部接收用无记录表示，避免为浏览过的每帖永久保留零值行。
    // 写入所有验证过的名称后，旧帖子和新回复均命中同一份账号偏好。
    if ( *mask != 0 ) {
        Statement write(
            db,
            "INSERT INTO gallery_mute(post_id,account_id,author,mask) "
            "SELECT ?,?,value,? FROM json_each(?)");
        if ( !write.bind(
                 id, actor.m_id, mask->get<std::int64_t>(), actor.nameSet()) ||
             write.step() != SQLITE_DONE )
            return error("storage_error");
    }
    if ( !txn.commit() ) return error("storage_error");
    return { { "muteMask", *mask } };
}

/// @brief 分页读楼层或批注，作者过滤使用已认证用户自己的账户编号和规范名。
/// @param db 展览线程连接。
/// @param request 类型、可选本人筛选与游标。评论可选择主楼列表或单个回复串。
/// @param id 要分页查看的帖子。
/// @param viewer 当前请求的可信身份，访客没有规范名。
/// @return 返回最多 ENTRY_PAGE_SIZE 个条目，可以根据当前游标继续追加。
/// @note 帖内楼层 ID 与回复层级的全局标识保持一致，翻页不会重编号。
/// 指定回复串时主楼使用独立字段，游标始终以该页最后一个子项为准。
/// 作用域可与本人条件同时查询，楼层计数仍反映全串公开条目数量。
/// 主楼页另外为每项返回一小段预览，预览属于该串的公开内容上下文。
Json listEntries(sqlite3* db, const Json& request, std::int64_t id,
                 Actor viewer)
{
    const auto kind    = textField(request, "kind");
    const bool comment = kind == "comment";
    if ( !comment && kind != "annotation" ) return error("invalid_kind");
    const auto filter = textField(request, "filter");
    if ( request.contains("filter") && filter != "all" && filter != "mine" )
        return error("invalid_filter");
    // 客户端不能按任意作者查找匿名内容，只能通过会话验证自己的发表记录。
    const bool mine = filter == "mine";
    if ( mine && !viewer.authenticated() ) return error("unauthorized");
    const auto cursor = optionalId(request, "cursor");
    if ( !cursor ) return error("invalid_cursor");
    // 讨论筛选明确区分根列表与串内回复，零 ID 不能意外退回旧版全量查询。
    // 未指定讨论筛选的客户端继续沿用全量顺序和此前的游标语义。
    const auto rootsFlag    = request.find("rootsOnly");
    const bool hasRootsFlag = rootsFlag != request.end();
    const bool hasThread    = request.contains("threadId");
    if ( (!comment && (hasRootsFlag || hasThread)) ||
         (hasRootsFlag && !rootsFlag->is_boolean()) )
        return error("invalid_thread");
    const bool rootsOnly = hasRootsFlag && rootsFlag->get<bool>();
    const auto thread    = numberField(request, "threadId").value_or(0);
    if ( hasThread && (thread == 0 || rootsOnly) )
        return error("invalid_thread");

    // 将该语句保持在当前行直到分页读取结束，在同一 SQLite
    // 快照内观察修订号与内容。
    // 已删除或从未发布的帖不能混同成暂时没有讨论的有效帖。
    Statement post(db, "SELECT entry_revision FROM gallery_post WHERE id=?");
    if ( !post.bind(id) ) return error("storage_error");
    const int postStatus = post.step();
    if ( postStatus != SQLITE_ROW )
        return error(postStatus == SQLITE_DONE ? "not_found" : "storage_error");

    // 每页只准备一次语句。评论和批注使用相同的全局条目编号与附件查询。
    Statement images(db, ENTRY_IMAGES_SQL);
    // 评论和批注都带反应状态，与正文共享读快照，避免计数和本人选择不一致。
    std::optional<Statement> reactions;
    reactions.emplace(db, REACTION_COUNTS);

    // 条目编号在展览间共享，回复和批注也会占号。楼层只看本帖主评论的发布顺序。
    // 普通首屏从一开始累加；翻页、通知直达和串详情仅在首个主楼校准一次。
    // 使用与正文相同的读快照，避免客户端根据不连续的 ID 猜测楼层。
    std::int64_t             floor        = 0;
    std::int64_t             previousRoot = 0;
    std::optional<Statement> countRoots;
    const auto projectFloor = [&](Json& item, std::int64_t current) {
        // 按作者筛选会跳过别人的主楼。按升序只数两次命中之间的新区间，
        // 避免同一页从头反复统计，也不会把筛选结果误编号成个人发表顺序。
        if ( mine || (previousRoot == 0 && (hasThread || *cursor > 0)) ) {
            // 固定部分索引谓词，在 gallery_thread_page 上只读本帖的根节点。
            if ( !countRoots )
                countRoots.emplace(
                    db,
                    "SELECT COUNT(*) FROM gallery_entry WHERE post_id=? "
                    "AND kind='comment' AND thread_root_id IS NULL AND id>? "
                    "AND id<=?");
            if ( !countRoots->bind(id, previousRoot, current) ||
                 countRoots->step() != SQLITE_ROW )
                return false;
            floor += countRoots->number(0);
            if ( !countRoots->reset() ) return false;
        } else {
            // 未筛选的升序页不会跳过主楼，穿插多少条回复都只递增一次。
            ++floor;
        }
        previousRoot  = current;
        item["floor"] = floor;
        return true;
    };

    // 详情每页带同一快照的主楼。主键点查同时限定帖号、类型与根状态，避免用
    // 其他帖的楼层 ID 读取正文，也不会把子楼层当成另一条可展开的回复串。
    Json root;
    if ( hasThread ) {
        const auto query = std::string("SELECT ") + ENTRY_COLUMNS +
                           " FROM gallery_entry WHERE id=? AND post_id=? "
                           "AND kind='comment' AND thread_root_id IS NULL";
        Statement  selectRoot(db, query.c_str());
        if ( !selectRoot.bind(thread, id) ) return error("storage_error");
        const auto status = selectRoot.step();
        if ( status != SQLITE_ROW )
            return error(status == SQLITE_DONE ? "not_found" : "storage_error");
        root = entryRow(selectRoot, viewer, true);
        // 回复翻页时游标指向串内条目，根楼层始终按自己的编号定位。
        if ( !projectFloor(root, thread) ) return error("storage_error");
        if ( !projectReaction(*reactions, root, thread, viewer.m_creatorId) )
            return error("storage_error");
        // 主楼作为完整评论显示，与随后分页的子评论采用同样的图片投影。
        if ( !projectEntryImages(images, thread, root) )
            return error("storage_error");
    }

    // 只拼固定谓词，让普通遍历和回复串分别使用各自复合索引。
    // 部分索引需要固定评论类型谓词；ID 与作者等数据仍统一绑定。
    auto query = std::string("SELECT ") + ENTRY_COLUMNS +
                 " FROM gallery_entry WHERE post_id=? AND id>? AND ";
    if ( hasThread )
        query += "kind='comment' AND thread_root_id=?";
    else if ( rootsOnly )
        query += "kind='comment' AND thread_root_id IS NULL";
    else
        query += "kind=?";
    if ( mine )
        query +=
            " AND account_id=? AND author IN (SELECT value FROM json_each(?))";
    query += " ORDER BY id LIMIT ?";
    Statement select(db, query.c_str());
    // 查询只取固定页长加一，可区分刚好满页与后面还有内容。
    constexpr auto limit       = static_cast<std::int64_t>(ENTRY_PAGE_SIZE + 1);
    const auto     authorNames = mine ? viewer.nameSet() : std::string{};
    const auto     bind        = [&](const auto&... scope) {
        // 作用域参数在游标和作者参数之间，可能是楼层编号、类型或省略。
        return mine
                   ? select.bind(
                         id, *cursor, scope..., viewer.m_id, authorNames, limit)
                   : select.bind(id, *cursor, scope..., limit);
    };
    if ( !(hasThread ? bind(thread) : rootsOnly ? bind() : bind(kind)) )
        return error("storage_error");
    // 复用同一预览语句逐根索引读取。旧列表和回复详情不需要再次查询子项。
    std::optional<Statement> preview;
    if ( rootsOnly ) preview.emplace(db, ENTRY_PREVIEW_SQL);
    Json         items = Json::array();
    Json         next  = nullptr;
    std::int64_t last  = 0;
    // 升序回复在各页内保留楼层顺序，追加新回复不会使已读页发生位移。
    for ( int status = select.step(); status != SQLITE_DONE;
          status     = select.step() ) {
        if ( status != SQLITE_ROW ) return error("storage_error");
        if ( items.size() == ENTRY_PAGE_SIZE ) {
            next = last;
            break;
        }
        last = select.number(0);
        items.push_back(entryRow(select, viewer, comment));
        // 第八列是 thread_root_id，只有主评论为 NULL。预览与串内回复均不编号。
        if ( comment && !select.number(8) && !projectFloor(items.back(), last) )
            return error("storage_error");
        if ( reactions &&
             !projectReaction(
                 *reactions, items.back(), last, viewer.m_creatorId) )
            return error("storage_error");
        if ( !projectEntryImages(images, last, items.back()) )
            return error("storage_error");
        if ( preview ) {
            Json children = Json::array();
            // 零计数的主楼直接附加空数组。这里读取的计数与预览同属一个读快照。
            if ( select.number(9) > 0 ) {
                if ( !preview->bind(id, last) ) return error("storage_error");
                for ( int child = preview->step(); child != SQLITE_DONE;
                      child     = preview->step() ) {
                    if ( child != SQLITE_ROW ) return error("storage_error");
                    // 仍走正常公开投影，预览不会额外返回匿名作者的身份。
                    children.push_back(entryRow(*preview, viewer, true));
                    if ( !projectReaction(*reactions,
                                          children.back(),
                                          preview->number(0),
                                          viewer.m_creatorId) )
                        return error("storage_error");
                    if ( !projectEntryImages(images,
                                             preview->number(0),
                                             children.back(),
                                             true) )
                        return error("storage_error");
                }
                if ( !preview->reset() ) return error("storage_error");
            }
            items.back()["previews"] = std::move(children);
        }
    }
    Json result{ { "entries", std::move(items) },
                 { "nextCursor", std::move(next) },
                 { "revision", post.number(0) } };
    if ( hasThread ) result["root"] = std::move(root);
    return result;
}

/// @brief 将标题、正文和资源引用作为一个已发表的公开帖提交。
/// @pre 二进制对象完成状态与请求者归属由传输入口核对。
/// @param db 展览线程连接。
/// @param request 帖子标题、正文、匿名设置与装配完成后的资源引用。
/// @param user 经过认证的创建者。
/// @param username 创建时的服务端规范名，匿名时仍内部保留。
/// @param now 服务端对外显示的发表秒数。
/// @return 只有所有引用一起提交之后才返回新帖 ID。
Json publish(sqlite3* db, const Json& request, std::int64_t user,
             std::string_view username, std::int64_t now)
{
    const auto title     = textField(request, "title");
    const auto body      = textField(request, "body");
    const auto anonymous = anonymity(request);
    const auto assets    = request.find("assets");
    // 正文可省略。传了非文本时拒绝，不把其他类型转换为可见帖子内容。
    const auto bodyField = request.find("body");
    if ( !validText(title, MAX_TITLE_BYTES, false) || !hasContent(title) ||
         (bodyField != request.end() && !bodyField->is_string()) ||
         !validText(body, MAX_BODY_BYTES, true) || !anonymous ||
         assets == request.end() || !validAssets(*assets, *anonymous) )
        return error("invalid_post");
    // 服务端至少保证清单包含一份已上传的音频，旧客户端也不能发布无声展览。
    // 具体格式的主音轨引用在客户端按谱面校验，音频类型不能由普通附件替代。
    if ( std::ranges::none_of(*assets, [](const auto& asset) {
             return textField(asset, "kind") == "audio";
         }) )
        return error("missing_main_audio");

    Transaction transaction(db);
    if ( !transaction.started() ) return error("storage_error");
    // 序列在同一事务中分配，已删除的展览编号不再出现在目录。
    if ( !execute(db, "UPDATE gallery_sequence SET post_id=post_id+1") )
        return error("storage_error");
    Statement post(db,
                   "INSERT INTO gallery_post(id,account_id,author,title,body,"
                   "anonymous,created_at,updated_at) VALUES((SELECT post_id "
                   "FROM gallery_sequence),?,?,?,?,?,?,?)");
    // 时间由服务端决定，创建首行时最新活动与发表时间相等。
    if ( !post.bind(user,
                    username,
                    title,
                    body,
                    static_cast<std::int64_t>(*anonymous),
                    now,
                    now) ||
         post.step() != SQLITE_DONE )
        return error("storage_error");
    // 主键在同一连接内获得，附件不能使用请求者预先指定的帖子标识。
    const auto id = static_cast<std::int64_t>(sqlite3_last_insert_rowid(db));
    // 所有附件共用一个预编译 INSERT，重复名称和句柄由库内唯一约束兜底。
    Statement asset(
        db,
        "INSERT INTO gallery_asset(id,post_id,name,kind,size,sha256) "
        "VALUES(?,?,?,?,?,?)");
    for ( const auto& input : *assets ) {
        const auto kind = textField(input, "kind");
        auto       name = std::string(textField(input, "name"));
        // 原谱与匿名副本互斥地投影成同一张谱面，允许共享用户可见名称。
        // 只改数据库内名称，资产对象键仍用上传时的
        // ID；普通附件的重名保护保持有效。
        // 前缀是普通资源校验拒绝的字符位置，SQLite
        // 的不区分大小写索引仍有确定结果。
        if ( kind == "anonymous_chart" )
            name.insert(name.begin(), ANONYMOUS_ASSET_NAME_PREFIX);
        // 大小与摘要在发布前已由传输入口核对，这里一并纳入回滚边界。
        if ( !asset.bind(textField(input, "id"),
                         id,
                         name,
                         kind,
                         numberField(input, "size").value_or(0),
                         textField(input, "sha256")) )
            return error("storage_error");
        const int status = asset.step();
        // 外层协议只公开资源重复，SQLite 原始诊断可能含文件名，不能直接返回。
        if ( status != SQLITE_DONE )
            return error(status == SQLITE_CONSTRAINT ? "asset_conflict"
                                                     : "storage_error");
        if ( !asset.reset() ) return error("storage_error");
    }
    // 只在引用全部登记后公布帖子 ID；失败时析构撤回前面插入的所有行。
    return transaction.commit() ? Json{ { "id", id } } : error("storage_error");
}

/// @brief 向谱面添加时间点批注或楼层回复，和帖子计数同时生效。
/// @param db 展览线程连接。
/// @param request 新条目的正文、匿名状态及可选的回复父项或谱面位置。
/// @param kind 上层分派固定的评论或批注类型，不接受客户端覆盖。
/// @param id 目标展览帖 ID。
/// @param user 已验证的实际作者身份。
/// @param username 作者在发表时的规范名字。
/// @param now 服务端 UTC 秒，与谱面内部时间轴独立。
/// @param names 账户库确认的历史署名，改名后发表时继承本帖静默设置。
/// @return 新楼层或批注 ID，或者后续可本地化的错误。
/// @details 允许匿名与实名的回复处于同一串。对任意层的回复均归入主楼，
/// 同时保留用户实际选中的直接引用，用于显示被回复内容或跳到原楼层。
/// 根归属由服务端同帖数据算出，不采信客户端提供的根编号。
Json addEntry(sqlite3* db, const Json& request, std::string_view kind,
              std::int64_t id, std::int64_t user, std::string_view username,
              std::int64_t now, std::span<const std::string> names)
{
    const bool comment = kind == "comment";
    const auto images  = request.find("images");
    // 批注附件沿用楼层草稿机制，仍必须通过独立的时间坐标验证。
    if ( images != request.end() && !GalleryStore::validCommentImages(*images) )
        return error("invalid_images");
    const auto bodyField = request.find("body");
    const auto body      = textField(request, "body");
    const auto anonymous = anonymity(request);
    // 纯图片允许省略正文；显式提交非字符串不能被转换为清空正文。
    if ( (bodyField != request.end() && !bodyField->is_string()) ||
         !validText(body, MAX_BODY_BYTES, true) ||
         (!hasContent(body) && (images == request.end() || images->empty())) ||
         !anonymous )
        return error("invalid_entry");

    std::optional<std::int64_t> parent;
    std::optional<std::int64_t> thread;
    std::optional<double>       timestamp;
    if ( comment ) {
        // 楼层使用同帖父项，省略时是主帖的直接回复。
        const auto value = optionalId(request, "parentId");
        if ( !value ) return error("invalid_parent");
        if ( *value > 0 ) parent = *value;
    } else {
        timestamp = entryTimestamp(request);
        if ( !timestamp ) return error("invalid_time");
    }

    Transaction transaction(db);
    if ( !transaction.started() ) return error("storage_error");
    const auto revision = checkEntryRevision(db, request, id);
    if ( !revision ) return revision.error();
    // 新署名第一次在此帖发表时，把经账号库核验的旧名偏好复制到新名。
    // 只查询当前帖和当前账号，不扫描所有展览，也不接受请求正文中的别名。
    // 发表和偏好扩充属于同一事务，新条目的收件检查立即使用完整别名集合。
    Statement inherit(
        db,
        "INSERT OR IGNORE INTO gallery_mute(post_id,account_id,author,mask) "
        "SELECT post_id,account_id,?,mask FROM gallery_mute WHERE post_id=? "
        "AND account_id=? AND author IN (SELECT value FROM json_each(?)) LIMIT "
        "1");
    // 已有当前名时保持原设置，没有旧记录时不创建默认零值行。
    // 编号复用但无相同历史名的账户不会继承已删除用户的设置。
    if ( !inherit.bind(username, id, user, Json(names).dump()) ||
         inherit.step() != SQLITE_DONE )
        return error("storage_error");
    // 先更新确定存在的帖子。后续任意校验或插入失败都会回滚这次计数。
    // 评论与批注分别维护展示数量，但它们读写同一个同步基线。
    Statement update(db,
                     comment
                         ? "UPDATE gallery_post SET comments=comments+1,"
                           "updated_at=max(updated_at,?) WHERE id=?"
                         : "UPDATE gallery_post SET annotations=annotations+1,"
                           "updated_at=max(updated_at,?) WHERE id=?");
    if ( !update.bind(now, id) || update.step() != SQLITE_DONE )
        return error("storage_error");
    if ( sqlite3_changes(db) == 0 ) return error("not_found");

    if ( parent ) {
        // 必须引用同一个帖的评论。直接目标为主楼时自身就是根；
        // 对已有子回复，借助已保存的根编号，一次点查即可归并。
        Statement check(db,
                        "SELECT coalesce(thread_root_id,id) FROM gallery_entry "
                        "WHERE id=? AND post_id=? AND kind='comment'");
        if ( !check.bind(*parent, id) ) return error("storage_error");
        const int status = check.step();
        if ( status != SQLITE_ROW )
            return error(status == SQLITE_DONE ? "invalid_parent"
                                               : "storage_error");
        thread = check.number(0);
    }

    // 评论、回复和批注共享编号空间，不能按主帖分别从零开始。
    if ( !execute(db, "UPDATE gallery_sequence SET entry_id=entry_id+1") )
        return error("storage_error");
    Statement insert(
        db,
        "INSERT INTO gallery_entry(id,post_id,kind,account_id,author,"
        "body,anonymous,parent_id,time_ms,created_at,thread_root_id) "
        "VALUES((SELECT entry_id FROM gallery_sequence),?,?,?,?,?,?,?,?,?,?)");
    // 主楼和批注的根留空，不触发子回复计数。直接父编号独立保留作串内引用。
    // 将时间点和父楼层写为各自的原始类型，外键再次检查帖内引用关系。
    if ( !insert.bind(id,
                      kind,
                      user,
                      username,
                      body,
                      static_cast<std::int64_t>(*anonymous),
                      parent,
                      timestamp,
                      now,
                      thread) ||
         insert.step() != SQLITE_DONE )
        return error("storage_error");
    // 计数、活动时间与楼层一并提交，避免列表出现无法查看的回复。
    // 回复触发器也会插入通知。触发器返回后 SQLite 恢复外层插入编号，
    // 必须在写入第一行图片之前取出该编号，防止绑定到图片表自身的行号。
    const auto entryId =
        static_cast<std::int64_t>(sqlite3_last_insert_rowid(db));
    if ( images != request.end() && !images->empty() ) {
        Statement    attach(db,
                            "INSERT INTO gallery_comment_image"
                            "(id,post_id,entry_id,kind,position,size,sha256) "
                            "VALUES(?,?,?,?,?,?,?)");
        std::int64_t position = 0;
        // 图片引用和修订、计数均归同一个事务。任何一个对象写不进去都不会留下半条评论。
        // 不存客户端填写的文件名。匿名评论的关联和公开清单不会因此泄露本地路径。
        for ( const auto& image : *images ) {
            // 到这里类型和容量已通过检查，位置仅由顺序生成，不受客户端索引控制。
            if ( !attach.bind(textField(image, "id"),
                              id,
                              entryId,
                              kind,
                              position++,
                              *numberField(image, "size"),
                              textField(image, "sha256")) ||
                 attach.step() != SQLITE_DONE || !attach.reset() )
                return error("storage_error");
        }
    }
    // 触发器已建立收件人与楼层的引用，但其他连接尚不可见。
    // 在最后一张图绑定成功后才提交，避免纯图片回复短暂呈现为空消息。
    if ( !transaction.commit() ) return error("storage_error");
    Json result{ { "id", entryId }, { "revision", *revision + 1 } };
    // 新发布的主楼返回自身编号，客户端可以立即定位；子项返回已验证的主楼。
    if ( comment ) result["threadRootId"] = thread.value_or(entryId);
    return result;
}

/// @brief 更新自己发表的楼层正文，或修改批注的正文和时间。
/// @param db 展览线程连接。调用者尚未开启事务。
/// @param request 类型、条目编号、新正文与可选批注时间和同步基线。
/// @param id 展览帖稳定编号。条目 ID 必须属于同一帖子和同一类型。
/// @param actor 经账户服务验证后的身份，不依赖公开署名。
/// @param now 服务端 UTC 秒，供列表显示这次内容更新。
/// @return 写入成功后的修订号；找不到或不属于本人均返回同一错误。
/// @details 父楼层、匿名状态、图片引用和发表时间不随正文修改。
/// 发布人和其他作者适用同一所有权规则。
Json editEntry(sqlite3* db, const Json& request, std::int64_t id, Actor actor,
               std::int64_t now)
{
    const auto entry = numberField(request, "entryId").value_or(0);
    const auto kind  = textField(request, "kind");
    const auto body  = textField(request, "body");
    if ( entry == 0 ) return error("invalid_id");
    if ( kind != "comment" && kind != "annotation" )
        return error("invalid_kind");
    // 旧协议只更新正文。忽略陌生的更新字段会导致误认为图片已经移除或替换。
    if ( request.contains("images") ) return error("invalid_images");
    const auto bodyField = request.find("body");
    // 编辑仍要求提交合法的字符串，兼容旧客户端只变更文字的请求形状。
    if ( bodyField == request.end() || !bodyField->is_string() ||
         !validText(body, MAX_BODY_BYTES, true) )
        return error("invalid_entry");

    // 仅编辑文字时继续使用数据库中已有的时间，不依赖客户端重新编码浮点值。
    std::optional<double> timestamp;
    if ( request.contains("timeMs") ) {
        timestamp = entryTimestamp(request);
        if ( kind != "annotation" || !timestamp ) return error("invalid_time");
    }
    Transaction transaction(db);
    if ( !transaction.started() ) return error("storage_error");
    const auto revision = checkEntryRevision(db, request, id);
    if ( !revision ) return revision.error();
    if ( !hasContent(body) ) {
        // 已发表的图片仍是正文内容的一部分。没有附图的条目不能借此被清空。
        Statement attachment(db,
                             "SELECT 1 FROM gallery_comment_image "
                             "WHERE entry_id=? AND post_id=? LIMIT 1");
        if ( !attachment.bind(entry, id) ) return error("storage_error");
        const auto status = attachment.step();
        // 编辑纯图片仍须经过下方属主检查。附件存在只说明该条目可含空正文。
        if ( status != SQLITE_ROW )
            return error(status == SQLITE_DONE ? "invalid_entry"
                                               : "storage_error");
    }
    // 原子校验条目归属，展览发布者也不能改写其他参与者的内容。
    Statement update(
        db,
        "UPDATE gallery_entry SET body=?,time_ms=coalesce(?,time_ms) "
        "WHERE post_id=? AND id=? AND kind=? AND account_id=? AND "
        "author IN (SELECT value FROM json_each(?))");
    if ( !update.bind(
             body, timestamp, id, entry, kind, actor.m_id, actor.nameSet()) ||
         update.step() != SQLITE_DONE )
        return error("storage_error");
    if ( sqlite3_changes(db) == 0 ) return error("not_found");
    // 内容发生更新才改变主帖活动时间，和修订号在同一事务生效。
    Statement touch(db,
                    "UPDATE gallery_post SET updated_at=max(updated_at,?) "
                    "WHERE id=?");
    if ( !touch.bind(now, id) || touch.step() != SQLITE_DONE )
        return error("storage_error");
    return transaction.commit()
               ? Json{ { "updated", true }, { "revision", *revision + 1 } }
               : error("storage_error");
}

/// @brief 变更一条由当前账户发表的帖、批注或回复的公开署名状态。
/// @param db 展览线程连接。
/// @param request 目标类型、新匿名状态。条目额外需要自己的稳定标识。
/// @param id 目标所在的展览帖。
/// @param actor 会话验证过的请求者，请求不得自行选择内容所有者。
/// @return 只有原作者找到其可变更对象时才确认成功。变更条目同时返回新版修订号。
/// @details 编号与规范名在同一条 UPDATE 核对，保护人为删除并重建时的归属。
/// @note 切换只改展示标志，不移动讨论位置，也不重写另一个人的回复引用。
Json setAnonymous(sqlite3* db, const Json& request, std::int64_t id,
                  Actor actor)
{
    const auto flag   = anonymity(request);
    const auto target = textField(request, "target");
    if ( !flag ||
         (target != "post" && target != "comment" && target != "annotation") )
        return error("invalid_target");
    // 标志入库为 INTEGER，与两个数据表的 CHECK 约束一致。
    const auto value = static_cast<std::int64_t>(*flag);
    // 帖子和条目的数字 ID 独立分配，必须通过目标类型选择正确的表。
    // 旧帖需已有匿名副本才允许从公开切到匿名，避免切换后画布立即不可打开。
    const bool post  = target == "post";
    const auto entry = post ? 0 : numberField(request, "entryId").value_or(0);
    if ( !post && entry == 0 ) return error("invalid_id");

    Transaction transaction(db);
    if ( !transaction.started() ) return error("storage_error");
    std::int64_t updatedRevision = 0;
    if ( !post ) {
        // 帖子有独立的署名设置；仅条目更新参与讨论与批注同步。
        const auto revision = checkEntryRevision(db, request, id);
        if ( !revision ) return revision.error();
        updatedRevision = *revision + 1;
    }
    // 判断归属与更新以一条 UPDATE 完成。错误不区分未找到或权限不足，
    // 防止请求者利用匿名切换入口枚举其它人的作者归属。
    Statement  update(db,
                      post ? "UPDATE gallery_post SET anonymous=? "
                             "WHERE id=? AND account_id=? AND "
                             "author IN (SELECT value FROM json_each(?)) AND "
                             "(?=0 OR EXISTS(SELECT 1 FROM gallery_asset a "
                             "WHERE a.post_id=gallery_post.id "
                             "AND a.kind='anonymous_chart'))"
                           : "UPDATE gallery_entry SET anonymous=? "
                             "WHERE post_id=? AND account_id=? AND "
                             "author IN (SELECT value FROM json_each(?)) AND "
                             "id=? AND kind=?");
    const auto authorNames = actor.nameSet();
    if ( !(post ? update.bind(value, id, actor.m_id, authorNames, value)
                : update.bind(
                      value, id, actor.m_id, authorNames, entry, target)) ||
         update.step() != SQLITE_DONE )
        return error("storage_error");
    // 只有实际匹配该账户已有记录才公开成功；条目触发器在同一事务记录更新。
    // 匿名切换从不改写条目作者和时间，便于随后继续验证所有权或保持谱面锚点。
    if ( sqlite3_changes(db) == 0 ) return error("not_found");
    if ( !transaction.commit() ) return error("storage_error");
    if ( post ) return { { "updated", true } };
    return { { "updated", true }, { "revision", updatedRevision } };
}

/// @brief 验证展览数据库标识和版本，空库时准备初始模式。
/// @details 专用标识确保旧的账户库也绝不会被当成新库初始化。
/// @param db 新打开的 SQLite 连接，未对外服务。
/// @return 已有受支持结构或完成初始化时返回真。
/// @note 独立检查文件身份和模式版本，两者都准确匹配才继续使用。
bool prepareSchema(sqlite3* db)
{
    // 外层在识别成功后才设置 WAL，误传其它库的路径只进行只读查询。
    std::int64_t application = 0;
    std::int64_t version     = 0;
    {
        // 两个只读 PRAGMA 必须在准备写事务前释放语句，避免遗留读游标。
        Statement readApplication(db, "PRAGMA application_id");
        Statement readVersion(db, "PRAGMA user_version");
        if ( readApplication.step() != SQLITE_ROW ||
             readVersion.step() != SQLITE_ROW )
            return false;
        application = readApplication.number(0);
        version     = readVersion.number(0);
    }
    // 仅已知版本允许顺序迁移。其它应用或未来版本均保持原样。
    if ( application == APPLICATION_ID && version == SCHEMA_VERSION )
        return true;
    const bool fresh = application == 0 && version == 0;
    if ( !fresh &&
         (application != APPLICATION_ID || version < DIGEST_SCHEMA_VERSION ||
          version > ACTIVITY_SCHEMA_VERSION) )
        return false;

    Transaction transaction(db);
    if ( !transaction.started() ) return false;
    if ( fresh ) {
        Statement existing(db,
                           "SELECT 1 FROM sqlite_schema "
                           "WHERE substr(name,1,7) <> 'sqlite_' LIMIT 1");
        // 无标识且有既有用户表时拒绝初始化，避免改动其他模块的数据库。
        if ( existing.step() != SQLITE_DONE ) return false;
        if ( !execute(db, SCHEMA) ) return false;
    } else if ( version == DIGEST_SCHEMA_VERSION ) {
        // SQLite 不支持原地扩展 CHECK
        // 的取值。先改旧清单表名，再通过同一模板重建。
        // 旧版只有帖子表作为资产的外键目标，资产表自身没有其它外键引用。
        if ( !execute(db,
                      "ALTER TABLE gallery_asset RENAME TO gallery_asset_v2;"
                      "DROP INDEX gallery_asset_cover;") )
            return false;
    }
    // 只有新库和版本二需要准备匿名资产与修订号；版本三原有修订继续使用。
    if ( version < ENTRY_REVISION_SCHEMA_VERSION &&
         (!execute(db, ASSET_SCHEMA) ||
          (!fresh &&
           !execute(
               db,
               "INSERT INTO gallery_asset(id,post_id,name,kind,size,sha256) "
               "SELECT id,post_id,name,kind,size,sha256 FROM gallery_asset_v2;"
               "DROP TABLE gallery_asset_v2;")) ||
          !execute(db, ENTRY_REVISION_SCHEMA)) )
        return false;
    // 清单、修订、回复串、附件以及文件标识单次提交，启动中断也不会留下半套表。
    // 版本三已启用同步触发器，此处只回填新字段，不产生虚假的讨论变更通知。
    // 迁移失败时仍保留旧应用标识与原有资产键，数据库可按旧版本继续识别。
    // PRAGMA 赋值不支持绑定参数，文本只由编译期常量生成。
    const auto identity =
        std::string("PRAGMA application_id=") + std::to_string(APPLICATION_ID) +
        "; PRAGMA user_version=" + std::to_string(SCHEMA_VERSION);
    // 版本四已安装这些列和触发器，升级只创建附件表，历史回复无需再次回填。
    if ( version < THREAD_SCHEMA_VERSION && !execute(db, THREAD_SCHEMA) )
        return false;
    // 已有附件的库只增加反应和消息表，避免把旧内容误当成新消息。
    if ( version < COMMENT_IMAGE_SCHEMA_VERSION &&
         !execute(db, COMMENT_IMAGE_SCHEMA) )
        return false;
    if ( version < INTERACTION_SCHEMA_VERSION &&
         !execute(db, INTERACTION_SCHEMA) )
        return false;
    // 所有旧版本先升级到互动表，再执行唯一一次通知表重建。
    // 中断或 SQL 失败由事务析构回滚，原模式版本不提前推进。
    // 新触发器只作用于以后插入的条目，不向用户补发过去全部展览活动。
    if ( version < ACTIVITY_SCHEMA_VERSION &&
         !execute(db, ACTIVITY_NOTIFICATION_SCHEMA) )
        return false;
    // 序号取当前最大值，迁移和新写入由同一写锁隔离。
    return execute(db, DELETION_SCHEMA) && execute(db, identity.c_str()) &&
           transaction.commit();
}
}  // namespace

/// @brief 在连接 RAII 所有权释放时调用 SQLite。
/// @param db SQLite 返回且现在由 Close 拥有的非空句柄。
/// @details 常规路径先销毁语句。close_v2 也覆盖打开后初始化失败的情况。
void GalleryStore::Close::operator()(sqlite3* db) const
{
    sqlite3_close_v2(db);
}

/// @brief 验证配置路径后开启存储，初始化成功才发布连接成员。
/// @param database 来自运营者配置的数据库路径，不处理客户端传来的文件名。
/// @return 状态可接收请求时返回真；连接失败会释放候选句柄。
/// @details 只有一个展览线程使用连接。短忙等待仅发生在启动或后台处理。
bool GalleryStore::open(const std::filesystem::path& database)
{
    if ( m_db || database.empty() ) return false;
    sqlite3* raw = nullptr;
    // 即使打开失败，SQLite 也可能返回应关闭的句柄，用局部所有权收尾。
    const int status = sqlite3_open_v2(
        database.string().c_str(),
        &raw,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
        nullptr);
    // 文件身份确认之前不修改连接的日志模式，避免碰到误配置的其它服务库。
    std::unique_ptr<sqlite3, Close> candidate(raw);
    if ( status != SQLITE_OK || sqlite3_busy_timeout(raw, 1000) != SQLITE_OK ||
         !prepareSchema(raw) || !execute(raw, "PRAGMA foreign_keys=ON") ||
         !execute(raw, "PRAGMA journal_mode=WAL") )
        return false;
    // 备份读与写事务共享 WAL 快照；外键保持讨论和附件不脱离帖子。
    m_db = std::move(candidate);
    return true;
}

/// @brief 检查已上传图片的待发表清单，不消费客户端文件名、路径或外部地址。
/// @details 每项对象类型固定，单个 ID 只能在本次清单出现一次。
/// @note 此处不读取文件，实际草稿归属、类型、字节数和 SHA-256 由端点复核。
/// 对象的实际内容来自服务端已经完成的上传，合法清单仍无法直接取得公开读取权限。
/// 文件名可以由旧版上传器附带，但对存储与投影没有任何影响。
/// @param images 按用户选择顺序排列的草稿描述，空数组是否适用取决于正文。
/// @return 所有引用满足格式与容量限制时为真，不代表已经发表或允许下载。
bool GalleryStore::validCommentImages(const nlohmann::json& images)
{
    if ( !images.is_array() || images.size() > MAX_COMMENT_IMAGES )
        return false;
    // 按对象键而非摘要判重。两个不同的上传可以具有相同内容，
    // 发布后的图片次序仍须与作者预览时一致，不能依赖哈希去重重排。
    std::array<std::string_view, MAX_COMMENT_IMAGES> previous{};
    std::size_t                                      count = 0;
    for ( const auto& image : images ) {
        if ( !image.is_object() ) return false;
        const auto id   = textField(image, "id");
        const auto size = numberField(image, "size").value_or(0);
        // 使用固定集排除重复。清单引用数有界，不为外部请求分配集合或访问文件。
        if ( !validAssetId(id) || size == 0 ||
             static_cast<std::uint64_t>(size) >
                 GALLERY_COMMENT_IMAGE_MAX_BYTES ||
             textField(image, "kind") != GALLERY_COMMENT_IMAGE_KIND ||
             !validAssetHash(textField(image, "sha256")) ||
             std::ranges::find(previous, id) != previous.end() )
            return false;
        // 借用已确认字段。数组在验证期间不会修改，不需要为四条句柄跨阶段保存副本。
        previous[count++] = id;
    }
    return true;
}

/// @brief 将有限协议操作交给查询或事务入口。
/// @param request 解析成功的外层对象，动态字段仍需按类型取值。
/// @param user 由账户服务验证的当前身份。匿名展示不清空此身份。
/// @param names 经过账户库校验的当前名和历史名，用于署名和归属校验。
/// @param now 后台线程获得的 UTC 时间，与录谱的本地时间无关。
/// @return 入库结果或不泄露真实身份的公开表示。
Json GalleryStore::handle(const Json& request, std::int64_t user,
                          std::span<const std::string> names, std::int64_t now,
                          std::string_view creatorId)
{
    if ( !m_db ) return error("gallery_unavailable");
    if ( !request.is_object() ) return error("invalid_request");
    auto*      db     = m_db.get();
    const auto action = textField(request, "type");
    const auto username =
        names.empty() ? std::string_view{} : std::string_view(names.front());
    const Actor actor{ user, username, names, creatorId };
    // 只识别协议中规定的操作，正文允许忽略未来新增字段以便独立演进入口。

    // 访客只能读取，已登录身份只用于自己的过滤和响应中的 own 标志。
    if ( action == "gallery_list" ) return listPosts(db, request, actor);
    if ( action == "gallery_asset_info" )
        return readAssetInfo(db, textField(request, "assetId"));
    const auto id = numberField(request, "id").value_or(0);
    if ( action == "gallery_entry_revision" ) {
        // 轮询修订只能取得变化标记，不需要读正文、编解码附件或扩展账户查询。
        if ( id == 0 ) return error("invalid_id");
        const auto revision = entryRevision(db, id);
        if ( !revision ) return error(revision.error());
        return { { "id", id }, { "revision", *revision } };
    }
    if ( action == "gallery_get" || action == "gallery_entries" ) {
        if ( id == 0 ) return error("invalid_id");
        if ( action == "gallery_entries" )
            return listEntries(db, request, id, actor);
        auto response = readPost(db, id, actor);
        if ( actor.authenticated() && !response.contains("error") ) {
            // 偏好只发给本人，不加入公共列表或匿名身份投影。
            const auto mask = readMute(db, id, actor);
            if ( !mask ) return error("storage_error");
            response["post"]["muteMask"] = *mask;
        }
        return response;
    }

    // 认证后端冻结署名快照，不读取请求的 username、owner 或 author 字段。
    if ( !actor.authenticated() ) return error("unauthorized");
    // 仅本人可删除，访客不会到达归属查询。
    if ( action == "gallery_delete_post" ) return deletePost(db, id, actor);
    if ( action == "gallery_delete_entry" )
        return deleteEntry(db, request, id, actor, now);
    if ( action == "gallery_set_reaction" ) {
        if ( actor.m_creatorId.empty() ) return error("unauthorized");
        return setReaction(db, request, id, actor, now);
    }
    if ( action == "gallery_set_mute" ) return setMute(db, request, id, actor);
    if ( action == "gallery_likers" ) return listLikers(db, request, id, actor);
    if ( action == "gallery_notifications" )
        return listNotifications(db, request, actor);
    if ( action == "gallery_claim_notifications" )
        return claimNotifications(db, actor);
    if ( action == "gallery_read_notifications" )
        return readNotifications(db, request, actor);
    if ( action == "gallery_read_notification" )
        return readNotification(db, request, actor);
    if ( action == "gallery_publish" || action == "gallery_add_comment" ||
         action == "gallery_add_annotation" ) {
        if ( !hasContent(username) ||
             !validText(username, MAX_AUTHOR_BYTES, false) )
            return error("unauthorized");
        if ( action == "gallery_publish" )
            return publish(db, request, user, username, now);
        if ( id == 0 ) return error("invalid_id");
        // 评论和批注共享署名与事务模型，具体位置字段由各自的类型确定。
        const auto kind =
            action == "gallery_add_comment" ? "comment" : "annotation";
        return addEntry(db, request, kind, id, user, username, now, names);
    }
    if ( action == "gallery_edit_entry" ) {
        if ( id == 0 ) return error("invalid_id");
        return editEntry(db, request, id, actor, now);
    }
    // 变更可见性只需要存储的所有者匹配。名称快照不随改名或会话更新而改写。
    if ( action == "gallery_set_anonymous" ) {
        if ( id == 0 ) return error("invalid_id");
        return setAnonymous(db, request, id, actor);
    }
    return error("unknown_action");
}

/// @brief 读取实时匿名状态并取得公开署名，头像查询不能用旧列表跳过校验。
/// @param post 访客当前阅读的展览。
/// @param entry 评论及批注共用的稳定标识。零查询展览发布者。
/// @return 仅供进程内部匹配账号库的主键和名称快照。
/// @details 按楼层主键点查并核对帖编号，不读取楼层正文或父楼层。
/// 匿名记录和其他帖的记录外部行为一致，不通过错误码区分存在性。
std::expected<GalleryStore::PublicEntryAuthor, std::string_view>
GalleryStore::publicEntryAuthor(std::int64_t post, std::int64_t entry) const
{
    if ( !m_db ) return std::unexpected("gallery_unavailable");
    // 父帖和楼层均按主键定位。没有实名投影时不能返回账号查询条件。
    // 两张表分别分配编号，因此必须先按请求类型选择作用域。
    Statement row(m_db.get(),
                  entry == 0 ? "SELECT account_id,author FROM gallery_post "
                               "WHERE id=? AND anonymous=0"
                             : "SELECT account_id,author FROM gallery_entry "
                               "WHERE post_id=? AND id=? AND anonymous=0");
    if ( !(entry == 0 ? row.bind(post) : row.bind(post, entry)) )
        return std::unexpected("storage_error");
    const auto status = row.step();
    if ( status == SQLITE_DONE ) return std::unexpected("not_found");
    if ( status != SQLITE_ROW ) return std::unexpected("storage_error");
    // SQLite 文本视图随语句释放，账号库匹配必须使用独立的发表时署名。
    return PublicEntryAuthor{ row.number(0), std::string(row.text(1)) };
}

/// @brief 把已提交的回收意图移交给对象存储的持久化期刊。
/// @param assets 与当前库配对的暂存区，负责恢复本地或 HTTP 后端的删除操作。
/// @warning 仅在展览工作线程的低频巡检中执行，不能从协议回调持锁调用。
/// @note 即使数据库中没有剩余队列项，磁盘上仍可能存在等待重试的期刊。
/// @details 每轮只读取一小批，服务重启或期刊写入失败仍能从数据库恢复。
/// 先关闭扫描游标再逐条确认，避免遍历期间更改同一张表导致遗漏。
void GalleryStore::stageRemovals(GalleryAssetStore& assets)
{
    if ( !m_db ) return;
    std::array<std::string, 64> ids;
    std::size_t                 count = 0;
    {
        Statement pending(
            m_db.get(),
            "SELECT id FROM gallery_reclaim ORDER BY rowid LIMIT 64");
        // text() 借用的是当前行，推进之前须保留独立的短对象键。
        while ( count < ids.size() && pending.step() == SQLITE_ROW )
            ids[count++] = pending.text(0);
    }
    if ( !count ) return;
    Statement done(m_db.get(), "DELETE FROM gallery_reclaim WHERE id=?");
    for ( std::size_t i = 0; i < count; ++i ) {
        // 先记期刊后移除队列项，崩溃最多导致再次移交，不能丢失回收任务。
        if ( !assets.queueRemoval(ids[i]) ) continue;
        if ( !done.bind(ids[i]) || done.step() != SQLITE_DONE || !done.reset() )
            return;
    }
}

/// @brief 确认存储对象已随帖子提交，可供外层下载。
/// @param id 不依赖文件名或帐号的对象句柄。
/// @return 查到引用为真、确定不存在为假，异常为空。
/// @details 读取错误不能证明文件未发布，外层清理只能消费确定的假值。
/// 该接口描述持久引用，即使原谱当前处于匿名隐藏状态也要保护。
std::optional<bool> GalleryStore::hasAsset(std::string_view id) const
{
    if ( !m_db ) return std::nullopt;
    // 非法句柄不能通过发布校验，因此确实不可能在合法清单中。
    if ( !validAssetId(id) ) return false;
    // 使用主键做常量响应的存在性检查，不尝试读取实际附件内容。
    // 评论与帖子分表，已发表的图片也必须保护崩溃残留的上传日志。
    Statement asset(
        m_db.get(),
        "SELECT 1 FROM gallery_asset WHERE id=?1 "
        "UNION ALL SELECT 1 FROM gallery_comment_image WHERE id=?1");
    if ( !asset.bind(id) ) return std::nullopt;
    const int result = asset.step();
    if ( result == SQLITE_ROW ) return true;
    if ( result == SQLITE_DONE ) return false;
    // 例如并发维护或磁盘错误，不得以查询失败推断孤儿对象。
    return std::nullopt;
}
/// @brief 校验当前公开版本。旧的原谱 ID 不能绕过发表者的匿名切换。
/// @param id 来自分片请求的不透明对象标识。
/// @return 允许读取为真，隐藏或不存在为假，数据库错误为空。
/// @details 评论附图属于已发表正文，是否展示作者身份不会影响其下载授权。
std::optional<bool> GalleryStore::hasPublicAsset(std::string_view id) const
{
    if ( !m_db ) return std::nullopt;
    if ( !validAssetId(id) ) return false;
    Statement row(m_db.get(), PUBLIC_ASSET_LOOKUP_SQL.c_str());
    if ( !row.bind(id) ) return std::nullopt;
    // 只有确认可见后才请求文件后端；数据库失败按拒绝处理。
    const auto status = row.step();
    if ( status == SQLITE_ROW ) return true;
    if ( status == SQLITE_DONE ) return false;
    return std::nullopt;
}

}  // namespace MMM::Network::CollaborationServer
