/// @file EditorActivityOutbox.cpp
/// @brief 持久化离线创作时间并协调批次归属与确认。
/// @details 每批按目录发布，写入目标位于账号和服务地址的稳定摘要下。
/// 匿名记录另存，认证后以同卷重命名认领，避免并行实例把一份记录转给不同账号。
/// 目录中只保存平台和半开 UTC 区间，无令牌、谱面内容或账号明文。
/// 收到服务端整批确认才清理目录；请求中断时允许重放保存的原端点。
/// 网络层负责取得可信时间基线，文件层只接受完成确认后的清理请求。
/// 文件 I/O 在后台进行，帧循环只修改其独占的内存草稿。
#include "EditorActivityOutbox.h"

#include "config/StagedFile.h"
#include "log/colorful-log.h"

#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <fstream>
#include <future>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace MMM::UI
{
namespace
{
using Path     = std::filesystem::path;
using Batch    = EditorActivityOutbox::Batch;
using Interval = EditorActivityClock::Interval;

/// @brief 离线段不足一批时也要周期性落盘，正常退出时立即落盘。
/// @details 同时用作磁盘故障退避；草稿没有新数据时不会重写现有文件。
constexpr double SAVE_DELAY = 5.0;
/// @brief 与批量同步协议一致；紧凑 JSON 必须低于账户控制帧上限。
/// @details 同一限制用于单文件和一次批量读取，不切开无法整组确认的文件。
constexpr std::size_t BATCH_SIZE = 32;
/// @brief 限制每段长度，避免长时间拖动合并为一个无界区间。
/// @details 单位秒，对应服务端为每项分配的最多三个分钟桶。
constexpr std::int64_t MAX_SPAN = 120;
/// @brief 尚未登录用户的本机批次。只有成功认证才可把文件转入账号目录。
/// @details 独立于所有账号摘要目录，任一时刻只有已认证账号可以执行移交。
constexpr auto UNASSIGNED = "unassigned";
/// @brief 每批以目录为原子发布和归属转移的单位。
/// @details 读取只访问已经正式发布的子目录，不会走入临时目录或用户项目。
constexpr auto CONTENT = "intervals.json";

/// @brief 从后台交还已落盘内容及确认时要删除的准确路径。
struct StoredBatch {
    /// @brief 已验证账号目录下的全部来源文件。
    std::vector<Path> m_paths;
    /// @brief 已校验结构、平台和时间端点。
    Batch m_batch;
};

/// @brief 排队写出的内容；每批保留其采集或认领时的归属。
struct DraftBatch {
    /// @brief 空值表示尚未绑定账号。
    std::string m_owner;
    /// @brief 未落盘区间，成功发布才释放。
    std::vector<Interval> m_intervals;
};

/// @brief 先写入独占暂存目录，用同卷重命名一次发布完整批次。
/// @details 崩溃时其他实例只看得到已完成的批次。错误返回后调用方仍拥有原数据。
/// @param root 共用持久化根，暂存和正式位置必须在同一文件系统。
/// @param platform 采集当时所在设备的平台，上传时不能按另一设备重新解释。
/// @param draft 已冻结的端点及采集时归属，任务持有值副本。
/// @return 文件关闭且目录发布均成功后为真；失败保留调用方的待写队列。
/// @warning 只在后台文件任务和正常退出执行，不能从操作帧直接调用。
bool save(const Path& root, std::string_view platform, const DraftBatch& draft)
{
    const auto destination =
        root / (draft.m_owner.empty() ? UNASSIGNED : draft.m_owner);
    std::error_code error;
    std::filesystem::create_directories(destination, error);
    if ( error ) return false;
    // 排他目录名也是最终批次名，不覆盖已存在的任何未确认文件。
    // 若写出中断，正式目录看不到不完整的 JSON，暂存对象负责当前进程的清理。
    Config::ScopedTemporaryDirectory stage(root, "write-");
    if ( stage.path().empty() ) return false;

    // 秒数以两个整型端点编码，精确表示实际计时范围，避免舍入显示值。
    // 文件内共享平台；将不同平台合并为一个平台会破坏远端的各平台汇总。
    nlohmann::json intervals = nlohmann::json::array();
    for ( const auto& span : draft.m_intervals )
        intervals.push_back({ span.m_start, span.m_end });
    std::ofstream output(stage.path() / CONTENT, std::ios::binary);
    if ( !output.is_open() ) return false;
    output << nlohmann::json{
        { "platform", platform }, { "intervals", std::move(intervals) }
    }.dump();
    // 关闭流之后才能发布，Windows 上目录中不能遗留正在写的打开句柄。
    output.close();
    if ( !output ) return false;
    std::filesystem::rename(
        stage.path(), destination / stage.path().filename(), error);
    return !error;
}

/// @brief 将尚未归属的已落盘批次原子移动到已认证账号下。
/// @details 多实例同时认领时每个源路径最多移动一次；失败时保留在原目录。
/// @param root 同时持有匿名和已绑定记录的配置根。
/// @param owner 只有成功认证后才能构造的账号与服务摘要。
/// @return 当前发现的文件均已转交，或者它们已被另一登录实例认领时为真。
/// @warning 这是低频文件读取，不能因窗口悬停或搜索结果更新而触发。
bool claim(const Path& root, const std::string& owner)
{
    const auto      source      = root / UNASSIGNED;
    const auto      destination = root / owner;
    std::error_code error;
    if ( !std::filesystem::exists(source, error) ) return !error;
    std::filesystem::create_directories(destination, error);
    if ( error ) return false;

    // 文件从匿名目录移动而非复制，下一位登录者不能再次领到同一个批次。
    // 只从匿名目录建立路径清单。之前已绑定的目录不会在这一步重新归属。
    // 读取结果不带任何用户标识，只有目标路径承载认证后的新所有者。
    std::vector<Path> paths;
    for ( std::filesystem::directory_iterator it(source, error), end;
          !error && it != end;
          it.increment(error) ) {
        if ( std::filesystem::is_directory(it->symlink_status(error)) )
            paths.push_back(it->path());
    }
    if ( error ) return false;
    // 先固定本次认领的列表，避免挪目录同时迭代而跳过文件；
    // 另一进程先认领某一路径时，源不存在是正常结果。
    for ( const auto& path : paths ) {
        std::filesystem::rename(path, destination / path.filename(), error);
        if ( error && error != std::errc::no_such_file_or_directory )
            return false;
    }
    return true;
}

/// @brief 读一个已经发布的批次，拒绝超长输入和无效区间。
/// @details 失败仅表示无法上传该批，原文件保留供恢复或以后排查。
/// @param path 原子发布后的批次目录，来自拍板确认的账号。
/// @return 文件完整且满足当前协议边界时给出区间；否则保留原档供恢复。
/// @warning 文件读操作由后台任务完成。
std::optional<Batch> load(const Path& path)
{
    std::error_code error;
    // 此文件由发布阶段完整写出；如果被外部改坏，不移除其备份来源。
    const auto bytes = std::filesystem::file_size(path / CONTENT, error);
    if ( error || bytes > 4096 ) return std::nullopt;
    std::ifstream input(path / CONTENT, std::ios::binary);
    if ( !input.is_open() ) return std::nullopt;
    const auto data = nlohmann::json::parse(input, nullptr, false);
    if ( !data.is_object() ) return std::nullopt;
    const auto platform  = data.find("platform");
    const auto intervals = data.find("intervals");
    constexpr std::array<std::string_view, 5> PLATFORMS = {
        "Windows", "Linux", "macOS", "Android", "iOS"
    };
    if ( platform == data.end() || !platform->is_string() ||
         intervals == data.end() || !intervals->is_array() ||
         intervals->empty() || intervals->size() > BATCH_SIZE )
        return std::nullopt;
    // 原始平台随磁盘快照保存，配置目录即使在不同操作系统复用也不改平台。
    Batch batch{ platform->get<std::string>(), {} };
    if ( std::ranges::find(PLATFORMS, batch.m_platform) == PLATFORMS.end() )
        return std::nullopt;
    // 段数先经文件头约束；在确定上限后一次分配载荷空间。
    batch.m_intervals.reserve(intervals->size());
    for ( const auto& span : *intervals ) {
        // 已持久化内容也要在发包前校验，损坏的批次不能阻塞所有其他文件。
        if ( !span.is_array() || span.size() != 2 ||
             !span[0].is_number_integer() || !span[1].is_number_integer() )
            return std::nullopt;
        const auto start = span[0].get<std::int64_t>();
        const auto end   = span[1].get<std::int64_t>();
        if ( start < 0 || end <= start || end - start > MAX_SPAN )
            return std::nullopt;
        batch.m_intervals.push_back({ start, end });
    }
    return batch;
}

/// @brief 存储开关只表示授权采集新时段。关掉时不删除已落盘的待补传数据。
/// @param root 用于配置和持久化数据的同一根。
/// @param enabled 只控制是否继续采集数据，已采集文件仍等待认证和补传。
/// @return 新开关以原子替换发布，或关闭标记成功移除时为真。
bool storeTracking(const Path& root, bool enabled)
{
    const auto      target = root / "tracking-enabled";
    std::error_code error;
    // 缺省关闭，删除标记不操作批次目录。另一启动实例可直接恢复关闭状态。
    if ( !enabled ) {
        std::filesystem::remove(target, error);
        return !error;
    }
    std::filesystem::create_directories(root, error);
    if ( error ) return false;
    // 刷新许可不触碰已经存在的批次，配置模块会负责跨平台的原子替换。
    Config::StagedOutputFile file(target);
    if ( !file.stream().is_open() ) return false;
    file.stream() << "1\n";
    return file.commit();
}

/// @brief
/// 在服务端确认之后删除一个已上传批次；已被并行客户端确认并清理也视为成功。
/// @param paths 收到同一服务端确认的准确批次来源。
/// @return 每个来源已不存在时为真。部分删除失败后仍可安全重试同组路径。
bool removeAcknowledged(const std::vector<Path>& paths)
{
    for ( const auto& path : paths ) {
        std::error_code error;
        // 只清理经过读取的批次目录。其他账号时段和正在写出的暂存目录不受影响。
        std::filesystem::remove_all(path, error);
        if ( error ) return false;
    }
    return true;
}
}  // namespace

/// @brief UI 享有缓冲的独占所有权，单一文件任务只处理已冻结的数据或路径。
/// @details 文件发布、认领、读取和清理均在线程任务中执行。
/// 已被服务端确认但未删除的文件可能重放，服务器按时段并集去重。
class EditorActivityOutbox::Impl
{
public:
    /// @brief 任务用途决定完成后应推进哪一个队列。
    enum class Action { Save, Claim, Remove, Preference, Read };
    /// @brief 后台任务只有这些副作用，结果需要回到 UI 线程后才能消费内存。
    struct Result {
        /// @brief 区分磁盘写入、移交、确认与加载。
        Action m_action;
        /// @brief 失败时不丢弃本机待传数据。
        bool m_success;
        /// @brief 读取任务冻结的账号，防止换号后串扰。
        std::string m_owner;
        std::optional<StoredBatch>
            /// @brief 已落盘、通过时间范围校验的批次。
            /// @details 此读视图不会取得删除权限，磁盘源必须等网络确认。
            m_loaded;
    };

    /// @brief 启动时读一次应用授权标志；待传文件仅登录后在后台扫描。
    /// @param root 与谱面项目无关的应用配置路径。
    /// @param platform 负责记录当前进程新采集时段的物理平台。
    /// @warning 启动阶段仅检查一次许可标记，旧记录等需要同步时再加载。
    Impl(Path root, std::string_view platform)
        : m_root(std::move(root)), m_platform(platform)
    {
        std::error_code error;
        m_tracking =
            std::filesystem::exists(m_root / "tracking-enabled", error);
        m_savedTracking = m_tracking;
        m_failed        = static_cast<bool>(error);
    }

    /// @brief 应用退出时将最后的内存段发布，网络超时也不会丢掉尚未确认的文件。
    /// @details 先消费正在执行的磁盘副作用，再写出尚未运行的本地操作。
    /// 应用退出不等待上传成功，尚未确认的文件由之后的会话接手。
    ~Impl()
    {
        // 正常退出是最后一次落盘机会，不沿用 UI 帧调度的故障退避计时。
        if ( m_job.valid() ) finish(m_job.get(), 0.0);
        seal();
        // 一个批次的写入失败不妨碍尝试后续独立批次或记录许可。
        for ( const auto& pending : m_writes ) {
            if ( !save(m_root, m_platform, pending) )
                XERROR("无法保存退出前的本机创作时段");
        }
        // 保存先于认领，保证退出前留在内存的匿名草稿也可迁移到确认后的目录。
        for ( const auto& owner : m_claims ) {
            if ( !claim(m_root, owner) ) XERROR("无法保存本机创作时段的归属");
        }
        for ( const auto& group : m_confirmed ) (void)removeAcknowledged(group);
        if ( m_tracking != m_savedTracking &&
             !storeTracking(m_root, m_tracking) )
            XERROR("无法保存本机创作统计开关");
    }

    /// @brief 冻结当前草稿，后续写任务可以安全捕获自己的区间副本。
    /// @warning 操作帧最多移交一个固定区间数的缓冲，不扫描未确认文件。
    void seal()
    {
        if ( m_draft.empty() ) return;
        // 归属与一批时间共同冻结，后台不会读取已切换到另一账号的当前状态。
        m_writes.push_back({ m_owner, std::exchange(m_draft, {}) });
    }

    /// @brief 依据后台结果推进队列，只确认这次任务冻结的内容。
    /// @param result 唯一在途后台任务的回执。
    /// @param now UI 单调时钟，用于安排读写退避。
    /// @warning 只维护 UI 线程队列。网络回调不会直接进入此方法。
    void finish(Result result, double now)
    {
        // 失败不推进队首，下一次仍使用同一组冻结值或路径。
        m_failed = !result.m_success;
        if ( !result.m_success ) {
            // 内存和磁盘均保留原状态；稍后重试，避免磁盘故障逐帧派发任务。
            m_retryAt = now + SAVE_DELAY;
            return;
        }
        // 对应队首只在磁盘确认后移除。读取成功的文件必须继续保留直到网络确认。
        // 因为一次仅允许一个后台任务，UI 追加的新草稿不会改变这个队首。
        switch ( result.m_action ) {
        case Action::Save:
            m_writes.pop_front();
            m_readAt = now;
            break;
        case Action::Claim:
            m_claims.pop_front();
            m_readAt = now;
            break;
        case Action::Remove:
            m_confirmed.pop_front();
            m_readAt = now;
            break;
        case Action::Preference: m_savedTracking = result.m_owner == "1"; break;
        case Action::Read:
            // 异步读取可能在另一账号登录后才完成。文件继续保留给其真正归属。
            if ( result.m_owner == m_owner ) {
                m_loaded = std::move(result.m_loaded);
                m_readAt = now + 5.0;
            }
            break;
        }
    }

    /// @brief 扫描当前账号目录，加载一个已通过时钟上限检查的批次。
    /// @details 不按整目录排序。乱序和重复合并都由服务端的时段并集保证。
    /// @param directory 当前账号专用目录。
    /// @param owner 读取时冻结的账号，回执返回时需要重新核对它。
    /// @param latestEnd 已从远端取得的 UTC 时间上限。
    /// @return 没有可同步的文件时是正常空结果，与失败读取有所区别。
    static Result read(const Path& directory, std::string owner,
                       std::int64_t latestEnd)
    {
        Result          out{ Action::Read, true, std::move(owner), {} };
        std::error_code error;
        // 新账号还没有分区时可以直接返回空结果；读取本身不建立目录。
        if ( !std::filesystem::exists(directory, error) ) {
            out.m_success = !error;
            return out;
        }
        for ( std::filesystem::directory_iterator it(directory, error), end;
              !error && it != end;
              it.increment(error) ) {
            if ( !std::filesystem::is_directory(it->symlink_status(error)) )
                continue;
            auto batch = load(it->path());
            // 另一客户端可能已经删除这批，或时间还未到；按其他路径继续补传。
            if ( !batch ||
                 std::ranges::any_of(batch->m_intervals,
                                     [latestEnd](const Interval& span) {
                                         return span.m_end > latestEnd;
                                     }) )
                continue;
            if ( !out.m_loaded ) {
                out.m_loaded.emplace(
                    StoredBatch{ { it->path() }, std::move(*batch) });
            } else {
                auto& current = out.m_loaded->m_batch;
                // 合批只合并已落盘文件，不提前删任何源；确认后统一清理本次来源。
                if ( current.m_platform != batch->m_platform ) continue;
                if ( current.m_intervals.size() + batch->m_intervals.size() >
                     BATCH_SIZE )
                    break;
                // 不拆开来源文件。一次应答覆盖所有已装入该批的时段和路径。
                // 与当前平台不同或超出容量的文件由后续批次再读取。
                current.m_intervals.insert(current.m_intervals.end(),
                                           batch->m_intervals.begin(),
                                           batch->m_intervals.end());
                out.m_loaded->m_paths.push_back(it->path());
            }
            if ( out.m_loaded->m_batch.m_intervals.size() == BATCH_SIZE ) break;
        }
        out.m_success = !error;
        return out;
    }

    /// @brief 在帧末推进异步工作，上传前必须先完成匿名认领。
    /// @warning UI 每帧调用；future
    /// 只做零时限探测，文件操作全部由后台任务执行。
    /// @param now 单调时刻，只用于本机任务节流。持久化数据使用 UTC。
    /// @param latestEnd 在负值时没有可信远端基线，只做保存和清理。
    void tick(double now, std::int64_t latestEnd)
    {
        // 周期封存确保小批次也能持久化。后续操作始终写入独立的新草稿。
        if ( now >= m_saveAt && !m_draft.empty() ) {
            seal();
            m_saveAt = now + SAVE_DELAY;
        }
        // 读取、确认和写入共用一个任务槽，避免并发删除同一实例刚读的文件。
        // 测试 future 可读后才接回结果；渲染线程不等待任何磁盘 I/O。
        if ( m_job.valid() ) {
            if ( m_job.wait_for(std::chrono::seconds{ 0 }) !=
                 std::future_status::ready )
                return;
            finish(m_job.get(), now);
        }
        // 网络失败不会改变本机上次成功写盘时刻；磁盘失败独立退避。
        if ( now < m_retryAt ) return;
        // 服务器重连后可能给出更早的时钟。清除该借用视图即可，
        // 原文件仍留给未来时刻，扫描可先返回同一账号的其他有效批次。
        // 文件读取与网络异步推进。新的基线可能早于先前时钟估计，
        // 因此连已经读取的视图也要重新确认是否达到可发送时间。
        if ( m_loaded && latestEnd >= 0 &&
             std::ranges::any_of(m_loaded->m_batch.m_intervals,
                                 [latestEnd](const Interval& span) {
                                     return span.m_end > latestEnd;
                                 }) )
            m_loaded.reset();
        // 任务按保存、认领、确认、读取推进。在未处理完旧操作前不发布新批次。
        // 每项捕获冻结数据或单个目录，外层账号换号或退出不会改写已启动的工作。
        if ( m_tracking != m_savedTracking ) {
            m_job = std::async(std::launch::async,
                               [root = m_root, enabled = m_tracking] {
                                   return Result{ Action::Preference,
                                                  storeTracking(root, enabled),
                                                  enabled ? "1" : "0",
                                                  {} };
                               });
        } else if ( !m_writes.empty() ) {
            m_job = std::async(std::launch::async,
                               [root     = m_root,
                                platform = m_platform,
                                draft    = m_writes.front()] {
                                   return Result{ Action::Save,
                                                  save(root, platform, draft),
                                                  {},
                                                  {} };
                               });
        } else if ( !m_claims.empty() ) {
            m_job = std::async(
                std::launch::async, [root = m_root, owner = m_claims.front()] {
                    return Result{ Action::Claim, claim(root, owner), {}, {} };
                });
            // 同一进程需要先清理刚获确认的文件，再从仍存在的批次中选择下一份。
        } else if ( !m_confirmed.empty() ) {
            m_job =
                std::async(std::launch::async, [paths = m_confirmed.front()] {
                    return Result{
                        Action::Remove, removeAcknowledged(paths), {}, {}
                    };
                });
            // 仅在网络层已有基线时扫描账号目录，未登录时不会加载匿名载荷。
        } else if ( !m_owner.empty() && !m_loaded && latestEnd >= 0 &&
                    now >= m_readAt ) {
            m_job = std::async(std::launch::async,
                               [root = m_root, owner = m_owner, latestEnd] {
                                   return read(root / owner, owner, latestEnd);
                               });
        }
    }

    /// @brief 只保存创作时段及采集开关的本地目录。

    Path m_root;
    /// @brief 本进程采集新时段时使用的平台。
    std::string m_platform;
    std::string
        m_owner;  ///< @brief
                  ///< 当前采集归属；无会话时允许继续为此前登录的账号记录。
    /// @brief 当前身份尚未封存的区间。
    std::vector<Interval> m_draft;
    std::deque<DraftBatch>
        /// @brief 后台确认原子发布前保留的内存批次。
        /// @details 只有后台确认发布才推进队首，写入错误时保留内存副本。
        m_writes;
    std::deque<std::string>
        /// @brief 每次成功登录认领旧匿名文件，顺序不可越过。
        m_claims;
    std::deque<std::vector<Path>>
        /// @brief 服务端已确认、待本机清理的路径。
        /// @details 目录删除不是网络事务的一部分，允许异步重试且可重复执行。
        m_confirmed;
    std::optional<StoredBatch>
        /// @brief 当前可上传批次，换号时保留磁盘原件。
        m_loaded;
    /// @brief 同一出站箱所有文件工作按队列执行。
    /// @details 任务不捕获任何 UI 或会话引用，退出时只需收集唯一结果。
    std::future<Result> m_job;
    /// @brief 用户当前是否允许本机采集新时段。
    bool m_tracking = false;
    /// @brief 最近写盘成功的授权状态。
    bool m_savedTracking = false;
    /// @brief 后台失败时向界面反馈，队列等待重试。
    bool m_failed = false;
    /// @brief 草稿下一次应封存的 UI 时间。
    double m_saveAt = 0.0;
    /// @brief 无待传数据时限制目录扫描频率。
    double m_readAt = 0.0;
    /// @brief 失败后的磁盘任务退避截止点。
    /// @details 网络错误不影响这个时间；磁盘未就绪时仍可继续记录到内存。
    double m_retryAt = 0.0;
};

/// @brief 构建本机出站箱并恢复已授权的采集状态。
EditorActivityOutbox::EditorActivityOutbox(Path root, std::string_view platform)
    : m_impl(std::make_unique<Impl>(std::move(root), platform))
{
}
/// @brief 退出时完成尚未落盘的批次与确认操作。
EditorActivityOutbox::~EditorActivityOutbox() = default;

/// @brief 不依赖网络会话的本机采集许可。
/// @warning 帧循环只读内存值，不扫描文件权限或时间戳。
bool EditorActivityOutbox::tracking() const
{
    return m_impl->m_tracking;
}
/// @brief 保存新的许可，其余已采集区间仍由原账号等待同步。
/// @details 连续点击只保留最终标记，后台应答之后会继续纠正过期的写盘状态。
void EditorActivityOutbox::setTracking(bool enabled)
{
    m_impl->m_tracking = enabled;
}

/// @brief 用协议目标和服务端确认的用户名生成稳定目录键。
/// @details 主机、端口、TLS 模式和规范账号名共同确定身份。
/// @return 固定长度的路径段。若计算失败，空键只能存到匿名区。
std::string EditorActivityOutbox::ownerKey(std::string_view host,
                                           std::uint16_t port, bool tls,
                                           std::string_view username)
{
    // JSON 保留字段边界，避免端口、用户名和主机拼接产生歧义。
    const auto identity =
        nlohmann::json::array({ host, port, tls, username }).dump();
    std::array<unsigned char, 32> digest{};
    if ( mbedtls_sha256(reinterpret_cast<const unsigned char*>(identity.data()),
                        identity.size(),
                        digest.data(),
                        0) != 0 )
        return {};
    // 固定为小写十六进制，跨平台路径无非法分隔符。
    constexpr std::string_view HEX = "0123456789abcdef";
    std::string                result;
    result.reserve(digest.size() * 2);
    for ( const auto byte : digest ) {
        result.push_back(HEX[byte >> 4]);
        result.push_back(HEX[byte & 15]);
    }
    return result;
}

/// @brief 划分不同账号的采集缓冲；新登录认领退出期间的匿名时段。
/// @param owner 已由当前服务器验证的账号摘要；显式退出传空字符串。
/// @details 已归属的数据留在原分区，只有匿名目录接受认证后的认领。
/// @note 不把已归属的旧文件改名。重复登录只处理仍处于匿名分区的批次。
void EditorActivityOutbox::bind(std::string owner)
{
    // 封存旧草稿后切换归属；正在看的旧批次只是借用，释放不会删除文件。
    if ( owner != m_impl->m_owner ) {
        m_impl->seal();
        m_impl->m_loaded.reset();
        m_impl->m_owner = std::move(owner);
    }
    // 正在保存的匿名批次也会先写完，再由同一文件任务队列统一迁移。
    if ( !m_impl->m_owner.empty() ) m_impl->m_claims.push_back(m_impl->m_owner);
    m_impl->m_readAt = 0.0;
}

/// @brief 合并连续操作之间的 UTC 区间，暂未允许刷新网络也会留在本机。
/// @pre 调用方已确认本机采集许可，span 是计时器给出的非空区间。
/// @warning 操作帧只比较上一段，不扫描待传历史、也不等待文件任务。
void EditorActivityOutbox::record(Interval span)
{
    auto& draft = m_impl->m_draft;
    if ( !draft.empty() ) {
        auto& tail = draft.back();
        // 空闲缺口保留；时钟回拨形成的旧区间也可原样作为下一条待传区间。
        if ( span.m_start >= tail.m_start && span.m_start <= tail.m_end &&
             span.m_end - tail.m_start <= MAX_SPAN ) {
            tail.m_end = std::max(tail.m_end, span.m_end);
            return;
        }
    }
    // 新批次可在任何网络状态创建，不用丢弃较久以前的有效段腾空间。
    if ( draft.size() == BATCH_SIZE ) m_impl->seal();
    draft.push_back(span);
}

/// @brief 推进低频写盘与已认证账号的补传队列。
/// @warning 帧末只交接已完成任务，不能在这里等待写盘。
void EditorActivityOutbox::tick(double now, std::int64_t latestEnd)
{
    m_impl->tick(now, latestEnd);
}

/// @brief 返回待发送的已持久化批次，生命周期由下一次确认或账号切换结束。
/// @warning 网络工作者使用调用者冻结的载荷副本，不直接借用返回指针。
const EditorActivityOutbox::Batch* EditorActivityOutbox::pending() const
{
    return m_impl->m_loaded ? &m_impl->m_loaded->m_batch : nullptr;
}

/// @brief 将收到确认的准确文件排入清理队列，避免同步过程中修改新草稿。
/// @details 只在整批远端写入确认时使用；应答丢失时不改变磁盘状态。
void EditorActivityOutbox::acknowledge()
{
    if ( !m_impl->m_loaded ) return;
    m_impl->m_confirmed.push_back(std::move(m_impl->m_loaded->m_paths));
    m_impl->m_loaded.reset();
}

/// @brief 只读取最后一次文件任务错误标志，UI 不轮询文件状态。
bool EditorActivityOutbox::persistenceFailed() const
{
    return m_impl->m_failed;
}
}  // namespace MMM::UI
