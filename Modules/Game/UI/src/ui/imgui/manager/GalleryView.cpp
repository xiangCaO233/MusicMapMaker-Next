#include "ui/imgui/manager/GalleryView.h"

#include "FullWidthAddButton.h"
#include "GalleryChartMetadata.h"
#include "GalleryImages.h"
#include "GalleryPublishResources.h"
#include "GalleryTransferProgress.h"

#include "config/AppConfig.h"
#include "config/AppPaths.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "event/core/EventBus.h"
#include "event/project/GalleryAnnotationSnapshotEvent.h"
#include "graphic/glfw/window/NativeWindow.h"
#include "graphic/imguivk/EmojiText.h"
#include "graphic/imguivk/VKTexture.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectController.h"
#include "logic/ProjectUiState.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/project/Project.h"
#include "network/GalleryClient.h"
#include "runtime/AppThreadPool.h"
#include "ui/Icons.h"
#include "ui/UIManager.h"
#include "ui/imgui/ClipboardImage.h"
#include "ui/imgui/DockNodeIds.h"
#include "ui/imgui/MessageInputFrame.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"
#include "ui/project/ProjectOpenProgressState.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"
#ifdef MMM_MOBILE
#    include "ui/workspace/MobileDockLayout.h"
#endif

#ifdef MMM_MOBILE
#    include <SDL3/SDL_video.h>
#else
#    include <GLFW/glfw3.h>
#endif
#include <fmt/format.h>
#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MMM::UI
{
namespace
{
// JSON 值仅在网络任务和完成帧之间传递。传给常用绘制函数的类型已经移出协议。
using Json = nlohmann::json;
using Network::GallerySession;
namespace Fs = std::filesystem;

/// @brief 列表封面的缓存槽数，限制打开窗口期间占用的 GPU 纹理。
/// @details 正在使用的纹理保留到窗口注销时的安全释放阶段。
constexpr std::size_t COVER_CACHE_LIMIT = 64;
/// @brief 公开账号版本索引的独立容量。每项只含摘要和时间，不持有像素。
/// @details 一屏可能同时显示多列好友，已加载的申请也会继续使用相同索引。
/// 预留多批纹理的身份信息，让无头像用户的重试限制不受纹理回收影响。
constexpr std::size_t AVATAR_VERSION_LIMIT = 512;
/// @brief 未指定版本的公开身份每五分钟重新确认一次头像。
/// @note 好友服务只投影关系和在线状态，不会主动推送换图通知。
/// 该间隔只决定下一次读取，不限制用户打开资料或发送好友请求。
constexpr double AVATAR_VERSION_SECONDS = 300.0;
/// @brief 空头像和传输错误共用较短的冷却时间。
/// @details 首次设置头像和断网恢复后均可以再次查询；相比每次关系心跳重试，
/// 降低无头像好友较多时对公开资料端点的持续负荷。
constexpr double AVATAR_RETRY_SECONDS = 60.0;
/// @brief 封面和正文图集共用显存预算，动态附件不会仅以槽数无限放大占用。
constexpr std::size_t GALLERY_TEXTURE_BYTES = 96U * 1024U * 1024U;
/// @brief 展览批注正文内部引用，解析时还必须匹配当前帖已经发表的附件清单。
constexpr std::string_view ANNOTATION_IMAGE_PREFIX = "mmm-gallery-image:";
/// @brief 最长可表示的预览时长和批注时间，单位为毫秒。
/// @details 上限与 GalleryStore 保持一致，避免合法的已保存批注在回显时移位。
/// 非有限浮点不可写入发布请求，输入编辑后先归一到此有效时间域。
constexpr double MAX_TIME_MS = 7.0 * 24.0 * 60 * 60 * 1000;
/// @brief 发布表单可包含的资源数，给谱面和可选封面留出两个位置。
/// @details GalleryStore 的清单共容纳 64 个文件，包括一份谱面和一份封面。
/// 限制来自协议而不是视图尺寸；长清单通过正文的滚动区展示。
/// 原始谱面和匿名稿各占一个槽。剩余一槽留给可选的列表封面，
/// 因此打开普通展览和匿名展览时都不必临时改变发布表单允许的数量。
constexpr std::size_t MAX_COMPANION_FILES = 61;
/// @brief 列表持续获得焦点时两次自动查询之间的秒数。
/// @details 使用 ImGui 帧时钟安排查询，已有请求未结束时不补发逾期次数。
constexpr double FEED_REFRESH_SECONDS = 30.0;
/// @brief 讨论与批注的后台查询间隔，独立于交互命令和目录刷新。
constexpr double ENTRY_REFRESH_SECONDS = 2.0;

/// @brief 生成目录分页查询，供显式翻页和自动更新共用。
/// @param cursor 服务器分页键，零表示请求最新帖子所在的首页。
/// @return 已填入协议操作的列表查询。
Json makeFeedRequest(std::int64_t cursor)
{
    Json request = { { "type", "gallery_list" } };
    // 首页省略游标，保留与首次打开目录一致的协议行为。
    if ( cursor > 0 ) request["cursor"] = cursor;
    return request;
}

/// @brief 查询窗口使用简体中文还是基准英文界面。
/// @return 编辑器当前语言为 zh_cn 时返回 true。
/// @details 此判断仅用于本窗口本地控件。窗口及侧栏名称仍通过统一翻译字典。
/// @warning 每帧只比较应用已加载的语言值。
bool chinese()
{
    return Config::AppConfig::instance().getEditorSettings().language ==
           "zh_cn";
}

/// @brief 固定短文案供可见控件使用。
/// @param zh 调用者已读取的语言选择结果。
/// @param cn 简体中文界面中的固定文案。
/// @param en 其他语言缺少专用文案时使用的英文文本。
/// @return 指向静态字符串的借用指针，控件不需要复制字符串。
/// @warning 仅选择字符串字面量。远端正文不经过本地翻译或格式串解释。
const char* label(bool zh, const char* cn, const char* en)
{
    return zh ? cn : en;
}

/// @brief 在合法 JSON 对象中安全读取文本字段，错误类型返回空。
/// @param json 远端响应或资源数组中的单条记录。
/// @param key 仅由本地代码提供的协议字段名称。
/// @return 指向响应内部存储的视图，生命周期受原对象约束。
/// @note 需要跨本帧保存的文字由调用方复制到显示 DTO。
/// @details 视图只使用服务确认的字段类型，旧客户端或错误响应不能触发类型异常。
std::string_view str(const Json& json, std::string_view key)
{
    if ( !json.is_object() ) return {};
    // 排除 JSON 的 number/null 型值，避免把服务端调试字段误当路径或可见文本。
    const auto item = json.find(key);
    if ( item == json.end() || !item->is_string() ) return {};
    return item->get_ref<const std::string&>();
}

/// @brief 读取有符号 ID、时间或计数，缺失、负数及越界字段不能用于导航。
/// @param json 所属协议对象，可能来自旧服务或无效响应。
/// @param key 要读取的 ID、计数、时间戳或有序分页游标。
/// @return 可表示的非负整数，零也用于表示游标已到末尾。
/// @details nlohmann JSON 的无符号整数也通过 is_number_integer()。
/// 先验证上界再转换，避免畸大远端 ID 回绕至已有的本地帖子。
std::int64_t integer(const Json& json, std::string_view key)
{
    if ( !json.is_object() ) return 0;
    const auto item = json.find(key);
    if ( item == json.end() || !item->is_number_integer() ) return 0;
    // get<int64_t> 对无符号大数可能截断，先对其实际保存的数值做范围判断。
    if ( item->is_number_unsigned() &&
         item->get<std::uint64_t>() > static_cast<std::uint64_t>(INT64_MAX) )
        return 0;
    return std::max<std::int64_t>(0, item->get<std::int64_t>());
}

/// @brief 读取明确为真的服务器布尔值，默认不授予管理权限。
/// @param json 可能含有权限标识或操作结果的响应对象。
/// @param key 例如 own、anonymous 或 downloaded 的协议键。
/// @return 仅当字段存在且为布尔真时为 true。
/// @details 数字和文本都不被视为真值，保证权限控件不会依赖类型转换。
bool flag(const Json& json, std::string_view key)
{
    if ( !json.is_object() ) return false;
    // 权限不是对任何非零值的隐式判断。响应缺失时保持只读。
    const auto item = json.find(key);
    return item != json.end() && item->is_boolean() && item->get<bool>();
}

/// @brief 公共资源的显示值；文件存储路径不属于帖子响应。
/// @details 资源 ID 是网络寻址键。名字仅能用作下载对话框建议或相对资产清单。
/// chart 用于解析预览，cover 用于列表缩略图，不决定 UI 中的存储配置。
/// 音频等资源仍通过与谱面本身相同的展览资产下载入口。
struct Asset {
    /// @brief 服务端分配的不透明资源令牌。
    std::string m_id;
    /// @brief 展览作者公开的文件名称。
    std::string m_name;
    /// @brief 展览资产的内容类型。
    std::string m_kind;
    /// @brief 公开清单中的资产大小；旧响应缺少时在对应文件验证后取得。
    std::uint64_t m_size{};
    /// @brief 服务端明确证明它选择的是匿名稿，而不是原始谱面。
    /// 旧服务没有此证明，匿名态不会用原谱下载作为兼容回退。
    bool m_anonymousProjection = false;
};

/// @brief 一次列表或详情请求中可公开的帖子信息。
/// @details 同一投影支持流式分页与详情，目录不要求填写正文。
/// 已登录的所有者可操作匿名状态，但匿名的展示名称仍为空。
/// 分级统计、帐号邮箱与公开帖子的显示生命周期彼此独立。
struct Post {
    /// @brief 分页、定位和发起操作的稳定身份。
    std::int64_t m_id = 0;
    /// @brief 只计算一次的 ImGui 局部身份。
    std::string m_key;
    /// @brief 贴名原文，按普通文本绘制。
    std::string m_title;
    /// @brief 详情中的内容原文。
    std::string m_body;
    /// @brief 仅公开作者具有可见名称。
    std::string m_author;
    /// @brief 实名发布者的公开标识，独立于用户名和封面 ID。
    std::string m_creatorId;
    /// @brief 没有图像时保留可点击署名，使用默认头像占位。
    std::string m_avatarDigest;
    /// @brief 非空时允许下载封面与缓存纹理。
    std::string m_cover;
    /// @brief 由帖子投影确认的封面内容键。旧服务留空并继续按编号查询资产。
    std::string m_coverDigest;
    /// @brief 按本机时区格式化的最后活动时间。
    std::string m_activity;
    /// @brief 讨论回复数量。
    std::int64_t m_comments = 0;
    /// @brief 时间批注数量。
    std::int64_t m_annotations = 0;
    /// @brief 当前账号在这篇展览的静默选择。旧服务和访客不提供此字段。
    std::optional<int> m_muteMask;
    /// @brief 服务端根据当前登录状态返回的拥有者标记。
    bool m_own = false;
    /// @brief 匿名时客户端也不展示任何返回作者文本。
    bool m_anonymous = false;
    /// @brief 只在详情中加载的资源清单。
    std::vector<Asset> m_assets;
};

/// @brief 主评论的楼层文案。两种语言共用服务端的发布次序。
/// @details 保留双语快照，切换界面语言时无需重新拉取评论。
struct FloorLabel {
    /// @brief 中文使用前三楼的惯用称呼。
    std::string m_zh;
    /// @brief 英文序数词不带楼层符号。
    std::string m_en;
    /// @brief 快照比较须识别旧服务升级后补齐的楼层。
    bool operator==(const FloorLabel&) const = default;
};

/// @brief 生成展示用序数，不改变回复和跳转使用的全局条目编号。
/// @param number 本帖内从一开始的主评论次序，零代表没有可靠序号。
/// @return 未确定次序时两种文案均留空。
/// @warning 仅在接收讨论页时格式化，禁止每帧重复构造字符串。
FloorLabel floorLabel(std::int64_t number)
{
    if ( number <= 0 ) return {};
    // 以末两位判断例外，111、112、113 等同样只用 th。
    const auto  tail   = number % 100;
    const char* suffix = "th";
    if ( tail < 11 || tail > 13 ) {
        switch ( number % 10 ) {
        case 1: suffix = "st"; break;
        case 2: suffix = "nd"; break;
        case 3: suffix = "rd"; break;
        }
    }
    FloorLabel result;
    result.m_en = std::to_string(number) + suffix;
    // 中文的特殊称呼只适用于每个展览最早的三条主评论。
    constexpr const char* FIRST[] = { "", "沙发", "板凳", "地板" };
    if ( number <= 3 ) {
        result.m_zh = FIRST[number];
    } else if ( number < 100 ) {
        // 十至十九省略开头的“一”，整十不读末尾的零。
        constexpr const char* DIGITS[] = { "",   "一", "二", "三", "四",
                                           "五", "六", "七", "八", "九" };
        if ( number >= 20 ) result.m_zh += DIGITS[number / 10];
        if ( number >= 10 ) result.m_zh += "十";
        result.m_zh += DIGITS[number % 10];
        result.m_zh += "楼";
    } else {
        // 长讨论用阿拉伯数字节省署名行的宽度。
        result.m_zh = std::to_string(number) + "楼";
    }
    return result;
}

/// @brief 统一承载讨论回复与谱面批注的显示字段。
/// @details 批注依附当前帖子中的不可变谱面版本，时间与回复关系不交叉使用。
/// 评论的父楼层由服务端验证，遇到早于本分页的父楼层仍显示其编号。
/// 正文和作者仅作为纯文本渲染。匿名时不接受由响应提供的作者内容。
struct Entry {
    /// @brief 稳定身份用于回复和权限操作。
    std::int64_t m_id = 0;
    /// @brief 仅主楼具有序数，串内回复、折叠预览与批注保持空值。
    FloorLabel m_floor;
    /// @brief 在 ImGui 复用每个列表项自己的 ID 栈。
    std::string m_key;
    /// @brief 公开的创作者名称。
    std::string m_author;
    /// @brief 实名账号公开标识，匿名或无法确认归属的署名保持为空。
    std::string m_creatorId;
    /// @brief 仅在实名条目有公开头像时返回的内容摘要。
    /// 改名不参与纹理寻址。公开摘要相同的评论可以共用安全的 GPU 句柄。
    std::string m_avatarDigest;
    /// @brief 保留换行的回复或批注正文。
    std::string m_body;
    /// @brief 同一快照中服务端给出的聚合点赞数。
    std::int64_t m_likes = 0;
    /// @brief 点踩只公开数量，不提供人员列表。
    std::int64_t m_dislikes = 0;
    /// @brief 正数为赞，负数为踩，零为没有选择。
    std::int64_t m_reaction = 0;
    /// @brief 旧服务端升级前没有反应字段，不展示无法提交的动作。
    bool m_reactionsAvailable = false;
    /// @brief 完整条目提供按发表顺序排列的公开附件 ID，不保存来源文件名。
    /// 附件与正文相互独立，空正文的图片评论仍保留头像、归属和时间。
    /// 只从已发表的分页投影取得编号，没有本地源路径或任意 URL。
    std::vector<std::string> m_imageIds;
    /// @brief 折叠回复只有附件数量，用于显示提示，不请求图片数据。
    /// 空正文的图片回复也有可见的展开目标。
    std::size_t m_imageCount = 0;
    /// @brief 查询结果按本机时区格式化的发布时间。
    std::string m_created;
    /// 只能跳转到同一帖的评论，依赖创建回复时服务端已校验父楼层。
    /// @see drawEntries
    /// @brief 回复引用的楼层标识；独立评论为零。
    std::int64_t m_parent = 0;
    /// @brief 服务器归并得到的顶层评论编号，方便核对旧多级回复的楼层归属。
    /// 与直接回复对象分别保存，使平铺的楼层还能跳到被回复的那一条。
    std::int64_t m_threadRoot = 0;
    /// @brief 仅顶层列表携带的前两条回复；预览对象本身不再包含子项。
    /// 预览正文可能被截断；可写菜单只能使用回复层内的完整投影。
    std::vector<Entry> m_previews;
    /// @brief 引用按钮所需的短编号，在响应消费时一次生成。
    std::string m_parentLabel;
    /// @brief 批注锚点，讨论标签不使用该值。
    double m_timeMs = 0;
    /// @brief 未经服务器确认不显示可写控件。
    bool m_own = false;
    /// @brief 隐藏时与没有名称区分开。
    bool m_anonymous = false;
    /// @brief 比较两个展示快照，原样回包不替换正在浏览的楼层。
    /// 未使用修订号作相等条件，账号头像可在没有楼层编辑时单独更新。
    bool operator==(const Entry&) const = default;
};

/// @brief 将服务端时间戳转换为设备本地时间，采用该日期的时区及夏令时规则。
/// @param seconds Unix 纪元后的秒数，零表示没有可用更新时间。
/// @return 年、月、日、时、分格式的文本；不可表示的时间返回空串。
/// @details Windows 和 POSIX 使用可重入转换接口，结果只写入本次调用的缓冲。
/// 只在接收网络快照时做转换，之后重绘直接读取已缓存文本。
std::string displayTime(std::int64_t seconds)
{
    // 同时检查业务日期和平台类型的范围，避免旧系统的 time_t 被截断。
    if ( seconds <= 0 || seconds >= 32503680000LL ||
         !std::in_range<std::time_t>(seconds) )
        return {};
    const auto stamp = static_cast<std::time_t>(seconds);
    std::tm    local{};
#ifdef _WIN32
    if ( ::localtime_s(&local, &stamp) != 0 ) return {};
#else
    if ( !::localtime_r(&stamp, &local) ) return {};
#endif
    // 显示完整日期，使跨年楼层和活动时间无需依赖访问时刻猜测年份。
    char text[32]{};
    if ( std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &local) == 0 )
        return {};
    return text;
}

/// @brief 将服务端清单条目转换成已验证的显示值。
/// @param value 已发布帖子的单条资源，原始 JSON 在函数返回后可释放。
/// @return 拥有字符串值的轻量资源记录。调用方跳过空 ID 或空文件名。
/// @note 不解析显示名为本地路径；解析器与下载对话框各自执行必要约束。
Asset readAsset(const Json& value)
{
    return { std::string(str(value, "id")),
             std::string(str(value, "name")),
             std::string(str(value, "kind")),
             static_cast<std::uint64_t>(
                 std::max<std::int64_t>(0, integer(value, "size"))),
             flag(value, "anonymousProjection") };
}

/// @brief 只接受服务声明的三个通知位，缺省时继续兼容不支持静默的服务。
/// @return 空值与明确开启全部通知的零不同；不能让旧服务的访客操作空偏好。
std::optional<int> readMuteMask(const Json& value)
{
    // 先在原始数值类型上检查范围，禁止无符号大整数窄化后伪装成合法位。
    const auto mask = value.find("muteMask");
    if ( mask == value.end() || !mask->is_number_integer() || *mask < 0 ||
         *mask > 7 )
        return std::nullopt;
    return mask->get<int>();
}

/// @brief 将帖子结果转换成界面持有的有限快照。
/// @param value 展览目录的一行，或详情响应中的 post 对象。
/// @return 拥有纯文本、可见权限位、资源清单的值类型。
/// @details 缺少正文或资产列表是正常目录结果，缺少 ID 的值不能作为操作目标。
/// @warning 仅在一个已完成请求消费之后调用，不在每帧为行构造副本。
Post readPost(const Json& value)
{
    Post post;
    post.m_id        = integer(value, "id");
    post.m_key       = fmt::format("post-{}", post.m_id);
    post.m_title     = str(value, "title");
    post.m_body      = str(value, "body");
    post.m_anonymous = flag(value, "anonymous");
    post.m_own       = flag(value, "own");
    // 这是第二层显示约束：匿名时拒绝读取名称，在公开控件或图形标签都无泄漏。
    if ( !post.m_anonymous ) {
        post.m_author = str(value, "author");
        // 历史署名和可导航的账号身份独立保存，用户改名后也能找到同一资料。
        post.m_creatorId = str(value, "creatorId");
        auto digest      = str(value, "avatarDigest");
        if ( digest.size() == 64 ) post.m_avatarDigest = std::move(digest);
    }
    // 覆盖缺失的封面或统计为默认空值，便于同一 DTO 处理目录与详情。
    post.m_cover = str(value, "coverId");
    if ( !post.m_cover.empty() ) {
        const auto digest = str(value, "coverDigest");
        if ( digest.size() == 64 ) post.m_coverDigest = digest;
    }
    post.m_activity    = displayTime(integer(value, "updatedAt"));
    post.m_comments    = integer(value, "comments");
    post.m_annotations = integer(value, "annotations");
    post.m_muteMask    = readMuteMask(value);
    // 目录本身只需要摘要与封面 ID。详情的完整清单不能从目录猜测或补写。
    if ( const auto assets = value.find("assets");
         assets != value.end() && assets->is_array() ) {
        for ( const auto& object : *assets ) {
            auto asset = readAsset(object);
            if ( !asset.m_id.empty() && !asset.m_name.empty() )
                post.m_assets.push_back(std::move(asset));
        }
    }
    return post;
}

/// @brief 显示终端只读取公开楼层作者，归属标识始终局限于条目自身。
/// @param value 服务端已验证的公开评论或批注投影。
/// @return ID、文本、回复关系和可选时间锚点；缺少 ID 的条目由调用者跳过。
/// @details 非数值、非有限批注时间不进入画布运算。边界与服务端上限兼容。
/// @warning 只在分页响应到达时格式化日期和 UI ID。
Entry readEntry(const Json& value)
{
    Entry entry;
    entry.m_id        = integer(value, "id");
    entry.m_key       = fmt::format("entry-{}", entry.m_id);
    entry.m_anonymous = flag(value, "anonymous");
    entry.m_own       = flag(value, "own");
    if ( !entry.m_anonymous ) {
        // 名称与头像都来自同一份公开投影；匿名条目不保留任何头像查找键。
        entry.m_author = str(value, "author");
        // 归属缺失时不会拿发布时的用户名推断另一账户身份。
        entry.m_creatorId = str(value, "creatorId");
        const auto digest = str(value, "avatarDigest");
        if ( digest.size() == 64 ) entry.m_avatarDigest = digest;
    }
    entry.m_body        = str(value, "body");
    entry.m_created     = displayTime(integer(value, "createdAt"));
    const auto reaction = value.find("reaction");
    entry.m_reactionsAvailable =
        reaction != value.end() && reaction->is_number_integer();
    entry.m_likes    = integer(value, "likes");
    entry.m_dislikes = integer(value, "dislikes");
    if ( entry.m_reactionsAvailable )
        entry.m_reaction = *reaction == -1 ? -1 : *reaction == 1 ? 1 : 0;
    // 详情与消息共用相同的图片键校验。折叠摘要只有计数，不触发下载。
    entry.m_imageIds = readCommentImageIds(value);
    entry.m_imageCount =
        std::max(entry.m_imageIds.size(),
                 static_cast<std::size_t>(std::clamp<std::int64_t>(
                     integer(value, "imageCount"), 0, MAX_COMMENT_IMAGES)));
    // 父标识和匿名显示相互独立。即使父评论没有姓名，回复仍能引用它。
    entry.m_parent     = integer(value, "parentId");
    entry.m_threadRoot = integer(value, "threadRootId");
    if ( entry.m_parent > 0 )
        entry.m_parentLabel = fmt::format("#{}", entry.m_parent);
    // 讨论返回的 timeMs 为 null。只给图条接受能有限落于图幅的时间。
    const auto time = value.find("timeMs");
    if ( time != value.end() && time->is_number() ) {
        const auto position = time->get<double>();
        if ( std::isfinite(position) )
            entry.m_timeMs = std::clamp(position, 0.0, MAX_TIME_MS);
    }
    return entry;
}

/// @brief 仅取最后扩展名，用于识别谱面类型和附件类别。
/// @param path 本地授权路径，或尚未用于访问磁盘的远端资产名。
/// @return 转为 ASCII 小写的扩展名，包括起始点号。
/// @details 不根据当前语言转换路径，跨平台使用同一后缀白名单。
/// @warning 只变换路径文本。UI 显式选择附件时可调用，不查询文件系统。
std::string extension(const Fs::path& path)
{
    auto type = Config::pathToUtf8(path.extension());
    std::ranges::transform(type, type.begin(), [](unsigned char byte) {
        return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte + 'a' - 'A')
                                          : static_cast<char>(byte);
    });
    return type;
}

/// @brief 仅使用已由 BeatMap 分派支持的谱面扩展名。
/// @param type 已转换为小写的末级扩展名。
/// @return 白名单命中时返回 true。
/// @details 不自动探测 ZIP、脚本或可执行文件，以免将非谱面误选为帖子主文档。
bool chartExtension(std::string_view type)
{
    constexpr std::array<std::string_view, 8> SUPPORTED{ ".mmm", ".mc",  ".imd",
                                                         ".osu", ".bms", ".bme",
                                                         ".bml", ".pms" };
    return std::ranges::find(SUPPORTED, type) != SUPPORTED.end();
}

/// @brief 后台临时目录。远端名称不能参与目录构造或清理。
/// @details 作用域结束同时覆盖下载失败、无效谱面和正常预览。
/// 每个任务获得自己的目录，封面下载和谱面预览无需共享临时文件。
/// 目录的生命周期不与视图生命周期绑定，关闭窗口不会删除正在读取的文件。
class TemporaryGalleryDirectory
{
public:
    /// @brief 在应用配置根创建独占目录，同进程并发任务也必须创建成功才能使用。
    /// @details 基于应用已知目录创建，并使用文件系统的独占创建语义。
    /// 系统或权限错误保持空路径，禁止回退到任意当前工作目录。
    /// @warning 后台文件任务专用，创建或删除目录会访问磁盘。
    TemporaryGalleryDirectory()
    {
        const auto parent =
            Config::AppPaths::configRootPath() / "gallery-preview";
        std::error_code error;
        Fs::create_directories(parent, error);
        if ( error ) return;
        // 使用单调时间作为候选，create_directory
        // 保证最终选中的目录没有其他所有者。
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        for ( int attempt = 0; attempt < 16; ++attempt ) {
            auto candidate = parent / fmt::format("{}-{}", stamp, attempt);
            // 如果时间候选已存在，只试下一个名称；不接管既有目录的清理权。
            if ( Fs::create_directory(candidate, error) ) {
                m_path = std::move(candidate);
                return;
            }
            if ( error ) return;
        }
    }

    /// @brief 清除任务所属私有目录。请求结束后不会保留整个下载文件。
    /// @warning 析构只发生在后台文件任务生命周期末尾。
    /// @note 封面像素和只读谱面几何早已与原始字节分离。
    ~TemporaryGalleryDirectory()
    {
        if ( m_path.empty() ) return;
        std::error_code error;
        Fs::remove_all(m_path, error);
    }

    TemporaryGalleryDirectory(const TemporaryGalleryDirectory&) = delete;
    TemporaryGalleryDirectory& operator=(const TemporaryGalleryDirectory&) =
        delete;

    /// @brief 在调用者确认非空后允许使用硬编码名称写入。
    /// @return 成功时借用已拥有清理责任的目录；空路径表示不可访问。
    /// @note 不返回远端资产或配置提供的原始路径。
    const Fs::path& path() const { return m_path; }

    /// @brief 将已准备的目录清理责任转交给项目生命周期。
    void release() { m_path.clear(); }

private:
    /// @brief 仅在成功创建并获得清理责任后保留。
    Fs::path m_path;
};

/// @brief 将封面或头像的 RGBA 缓冲转成一帧的纹理布局。
/// @param pixels 后台解码结果，移交后由图集独占像素。
/// @return 与动图共用上传和纹理生命周期的单帧布局。
MarkdownImagePixels staticMedia(CoverPixels pixels)
{
    // 单帧结果使用整张纹理，不进行 GIF 图集裁剪。
    const auto width  = static_cast<unsigned>(pixels.m_width);
    const auto height = static_cast<unsigned>(pixels.m_height);
    return { std::move(pixels.m_pixels), width, height, width, height, 1, 1 };
}

/// @brief 从同一个持久资产缓存还原封面或正文缩略图。
/// @param session 已取得的公开读取入口，背景请求不依赖账号权限。
/// @param id 服务端已发表的对象 ID，其分类前缀区分正文附件。
/// @param digest 仅由帖子公开投影提供，旧服务和正文引用留空并按对象清单验证。
/// @note 缓存未命中时使用同一摘要约束后续下载，保证一次任务只对应一个版本。
/// @param outputSide 调用方选择的缩略图尺寸，动画还受独立的帧预算约束。
/// @return 可直接上传的 RGBA 图集，未找到或解码失败时为空。
/// @details GalleryClient 校验对象的长度与摘要，并按用户配置限制持久缓存。
/// 临时文件只存在于本次调用，渲染阶段不会访问原缓存路径。
/// @warning 只在文件线程读取缓存及准备像素，图像已下载后仍须校验尺寸。
MarkdownImagePixels readCover(const GallerySession& session,
                              std::string_view id, int outputSide,
                              std::string_view digest)
{
    // 本页投影已经确认可见性和版本。直接从已验证的公开对象解码，
    // 避免热启动为每张封面握手、查询清单、创建临时目录和复制原图。
    if ( !digest.empty() ) {
        const auto cached = Network::readCachedGalleryCover(digest);
        if ( !cached.empty() )
            return staticMedia(decodeGalleryImage(cached, 8192, outputSide));
    }
    TemporaryGalleryDirectory directory;
    if ( directory.path().empty() ) return {};
    const auto path = directory.path() / "cover.bin";
    if ( !flag(Network::downloadGalleryAsset(session, id, path, {}, {}, digest),
               "downloaded") )
        return {};
    // 同一缩图解码路径也服务于公开头像，两者各自采用入口的尺寸限制。
    // 这里交付的是工作线程所有的像素，Vulkan 资源尚未创建。
    const auto source = readGalleryImageFile(path, COVER_FILE_LIMIT);
    // 只有 GIF 需要帧展开。静态附件沿用封面的总像素约束，
    // 支持宽度超过 4096、总像素数仍在预算内的用户截图。
    // 使用与封面一样的静态解码入口，也能尊重以前未缩放上传的附件。
    const auto signature =
        source.size() >= 6
            ? std::string_view(reinterpret_cast<const char*>(source.data()), 6)
            : std::string_view{};
    if ( id.starts_with("i") &&
         (signature == "GIF87a" || signature == "GIF89a") )
        return decodeInlineMedia(source, static_cast<unsigned>(outputSide));
    return staticMedia(decodeGalleryImage(source, 8192, outputSide));
}

/// @brief 视图失效时可直接放弃的网络、解析或下载结果。
/// @details 普通业务以 JSON 响应传回，项目准备成功时另外携带目录所有权。
/// 结果不依赖任务执行器、窗口对象或会话上下文继续存活。
/// @note
/// 请求结果不含可借用视图指针。失效任务既不能切换当前项目，也不能改变账号。
/// 大文件下载完成后保留唯一目录所有权，逻辑控制器明确接受后才释放此持有者。
struct JobResult {
    /// @brief 通用协议响应或稳定错误码。
    Json m_response;
    /// @brief 未提交的临时展览目录。失败时由文件任务回收。
    std::unique_ptr<TemporaryGalleryDirectory> m_projectDirectory;
    /// @brief 交给项目控制器的实际谱面文件。
    Fs::path m_projectChart;
    /// @brief 文件线程完成的发布预检。缺失文件也会返回清单供用户补选。
    /// @note 与网络回复分开，避免本机文件路径进入普通 JSON 协议日志。
    std::optional<GalleryPublishResources> m_publishResources;
};

/// @brief 下载公开谱面和项目资源到独占的临时目录。
/// @param session 本次阅读使用的同一个展览端点。
/// @param assets 服务端公开投影的资产清单。
/// @param progress 在文件线程发布下载和谱面解析阶段，不持有 UI 对象。
/// @return 成功时保留目录的清理权，等待控制器接管。
/// @warning 文件线程执行。先完成下载再提示关闭用户原有项目。
JobResult downloadExhibition(const GallerySession&     session,
                             const std::vector<Asset>& assets,
                             GalleryTransferProgress&  progress)
{
    // 独占目录涵盖整次打开事务。下载阶段不会写入到用户仍在编辑的项目。
    // 只有读谱校验和所有资源交付都成功时，才由返回值延长其生命周期。
    auto directory = std::make_unique<TemporaryGalleryDirectory>();
    if ( directory->path().empty() ) return { { { "error", "io_error" } } };
    Fs::path chart;
    // 每份临时项目只接收已经发表的清单。下载失败时局部目录也不暴露给管理器。
    // 目录权限由应用数据路径决定，资源名不得指定缓存之外的写入目标。
    std::error_code error;
    // 数量和总量都来自本次实际还原的文件。忽略的附件不应留在进度分母里。
    // 候选清单始终由后台任务持有，此处只借用元数据指针，路径则存为独立值。
    // 先构建计划再请求网络，可在不完整或错误的清单消耗任何分片带宽之前拒绝。
    std::vector<std::pair<const Asset*, Fs::path>> files;
    files.reserve(assets.size());
    std::uint64_t bytes     = 0;
    bool          knownSize = true;
    for ( const auto& asset : assets ) {
        // 只按已验证的清单布局写入。远端不能指定本机项目目录、盘符或资源虚拟路径。
        const auto name = Config::utf8ToPath(asset.m_name);
        // 对每个路径分量重新做约束，禁止绝对路径、平台路径前缀和目录穿越。
        if ( name.empty() || name.has_root_path() ||
             asset.m_name.find_first_of("\\:") != std::string::npos ||
             std::ranges::any_of(name, [](const Fs::path& part) {
                 return part.empty() || part == "." || part == "..";
             }) )
            return { { { "error", "invalid_assets" } } };
        // 解析后仍不把名字当作项目入口，仅借其后缀选择对应格式加载器。
        // 配套的二级目录需要保留，原谱中的音频采样通常引用相对路径。
        const auto ext = extension(name);
        // 保留项目资源的相对路径；清单中只有明确标记的谱面能成为项目入口。
        if ( asset.m_kind != "chart" &&
             (chartExtension(ext) || ext == ".lua" ||
              name.filename() == "mmm_project.json") )
            continue;
        // IMD 依赖谱面原文件名前缀定位曲目。其它导入格式同样可能依赖谱面目录。
        const auto target = directory->path() / name;
        // 未知格式不以备用扩展名打开，避免浏览端成功进入一个无法解释的临时目录。
        if ( asset.m_kind == "chart" && !chartExtension(ext) )
            return { { { "error", "invalid_assets" } } };
        // 旧清单缺少文件大小时降级为按文件数计数；总和溢出时也不能使用该分母。
        knownSize =
            knownSize && asset.m_size != 0 &&
            asset.m_size <= std::numeric_limits<std::uint64_t>::max() - bytes;
        if ( knownSize ) bytes += asset.m_size;
        // 清单不保证谱面在音频之前。把唯一入口放到首位，其他附件保留原顺序。
        // 多入口可能将匿名投影与原谱混合，必须在请求任何资产之前拒绝。
        if ( asset.m_kind == "chart" ) {
            if ( !chart.empty() ) return { { { "error", "invalid_assets" } } };
            chart = target;
            files.emplace(files.begin(), &asset, target);
        } else {
            files.emplace_back(&asset, target);
        }
    }
    // 缺少公开谱面的旧帖不能打开，避免先下载整份附件才报告失败。
    if ( chart.empty() ) return { { { "error", "preview_unavailable" } } };
    // 旧版服务器可能不含字节总量。此时进度条拥有文件分母，
    // 单文件拿到对象摘要后仍然可以显示已处理字节及缓存校验阶段。
    progress.start(
        GalleryTransferStage::Downloading, files.size(), knownSize ? bytes : 0);
    const Network::GalleryAssetProgress observe =
        [&progress](auto completed, auto total, auto stage) {
            progress.report(completed, total, stage);
        };
    for ( const auto& [asset, target] : files ) {
        // 创建目录及写入发生在同一个独占临时根下；冲突文件名视为不完整清单。
        // 不能覆盖另一个附件的占位，否则哈希验证过的两个清单会对应到同一路径。
        Fs::create_directories(target.parent_path(), error);
        if ( error || Fs::exists(target, error) || error )
            return { { { "error", "invalid_assets" } } };
        // 下载客户端先查当前授权再命中缓存，即便本机已有同摘要也不能旁路可见性。
        // 同步传输按资产顺序进行，失败时立即交由目录持有者撤销整份准备结果。
        progress.beginFile(asset->m_name, asset->m_size);
        auto reply = Network::downloadGalleryAsset(
            session, asset->m_id, target, observe, progress.stopToken());
        if ( !flag(reply, "downloaded") ) return { std::move(reply) };
        if ( asset->m_kind != "chart" ) {
            progress.finishFile();
            continue;
        }
        // 网络下载与本机缓存命中均已通过摘要校验。只使用当前授权得到的文件，
        // 不从帖子名、登录用户或同名本地工程推测信息。
        if ( !progress.advanceTo(GalleryTransferStage::VerifyingChart) )
            return { { { "error", "cancelled" } } };
        auto metadata =
            GalleryChartMetadata::load(target, asset->m_anonymousProjection);
        if ( !metadata ) return { { { "error", "preview_unavailable" } } };
        // 原来的入口校验提前到此处。界面可在下载音频期间读取结果，
        // 全部附件就绪后仍由项目控制器正常打开临时项目，不额外读谱。
        progress.finishFile(std::move(metadata));
    }
    // 只是准备成功。逻辑请求明确接手前，取消或异常应继续由此所有者回收目录。
    return { {}, std::move(directory), std::move(chart) };
}

/// @brief 以普通文本显示帖子、资源名与评论，避免解释格式符或 ImGui 标题标记。
/// @param text UTF-8 显示文本。内容可以包含空格、换行或 ImGui 的双井号。
/// @details 使用明确的首尾边界，不要求切片具备独立零终止字节。
/// 自动换行边界与当前 ImGui 表格或区域一致，允许窄画布看完整正文。
/// @warning 可见行渲染，每帧只处理当前有限分页。
void wrapped(std::string_view text)
{
    if ( text.empty() ) return;
    // 将换行作用域限定在本段，后续侧边表格或操作按钮仍沿用原布局。
    ImGui::PushTextWrapPos();
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
}

/// @brief 返回常规按钮和轻量文字按钮共用的横向布局宽度。
/// @param text 可见文案及可选的 ImGui ID 后缀。
/// @warning 每帧仅测量短标签，隐藏 ID 不占布局空间。
float discussionButtonWidth(const char* text)
{
    return ImGui::CalcTextSize(text, nullptr, true).x +
           ImGui::GetStyle().FramePadding.x * 2.0F;
}

/// @brief 仅在右侧能完整放下下一个控件时延续当前行。
/// @param width 由当前字号和样式计算的控件宽度，含自身内边距。
/// @param spacing 两项的间距。负值使用当前样式的默认间距。
/// @details 当前位置已经回到下一行起点，上一项的右边缘仍由 ImGui 保存。
/// 用内容区的右边界作比较，可同时适配停靠栏和滚动子窗口。
/// @warning 紧跟在上一个控件之后调用；只读当前布局坐标。
void discussionSameLineIfFits(float width, float spacing = -1.0F)
{
    const float right =
        ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    const float gap =
        spacing < 0.0F ? ImGui::GetStyle().ItemSpacing.x : spacing;
    if ( ImGui::GetItemRectMax().x + gap + width <= right )
        ImGui::SameLine(0.0F, spacing);
}

/// @brief 根据语言显示业务错误；同时保留服务端稳定短码供运维定位。
/// @param error 本地或远端返回的结构化错误码。
/// @param zh 当前窗口是否使用简体中文。
/// @return 可直接显示的静态人类可读文案。
/// @details URL、令牌、请求正文不从错误结果中拼接到状态栏。
/// 未知错误由调用方同时展示短码，便于定位新服务的业务失败。
/// @warning 每帧仅对当前状态分支，无网络、电邮或登录自动操作。
const char* errorMessage(std::string_view error, bool zh)
{
    // 主音轨缺失由预检和服务器共用一个错误码，保留当前草稿以便补正。
    if ( error == "missing_main_audio" )
        return label(zh,
                     "请补齐谱面引用的主音轨后再发布。",
                     "Add the chart's required main audio before publishing.");
    if ( error == "asset_conflict" )
        return label(zh,
                     "配套文件的路径重复，请移除同名附件。",
                     "Companion files have conflicting paths.");
    if ( error == "too_many_assets" )
        return label(zh,
                     "配套文件过多，展览最多支持 61 个配套文件。",
                     "An exhibition supports up to 61 companion files.");
    if ( error == "invalid_cover" )
        return label(
            zh,
            "封面需要是可读取且不超过 8 MiB 的 PNG 或 JPEG。",
            "Choose a readable PNG or JPEG up to 8 MiB for the cover.");
    if ( error == "invalid_image" )
        return label(zh,
                     "请粘贴可读取且不超过 8 MiB 的 PNG、JPEG 或 GIF。",
                     "Paste a readable PNG, JPEG or GIF up to 8 MiB.");
    if ( error == "image_limit" )
        return label(zh,
                     "每条最多粘贴 4 张图片。",
                     "You can paste up to 4 images per post.");
    if ( error == "invalid_images" || error == "asset_not_ready" )
        return label(zh,
                     "附件尚未准备好，草稿已保留，可以重试。",
                     "The attachments aren't ready. The draft can be retried.");
    if ( error == "unauthorized" )
        return label(zh, "会话已失效，请重新登录", "Sign in again to continue");
    if ( error == "preview_unavailable" )
        return label(
            zh, "无法加载展览谱面。", "Could not load the exhibition chart.");
    if ( error == "anonymous_projection_required" )
        return label(zh,
                     "这份匿名展览缺少可公开的谱面副本。",
                     "This exhibition needs a public anonymous chart.");
    if ( error == "not_found" )
        return label(zh,
                     "内容已移除或没有操作权限。",
                     "Content removed or permission denied.");
    if ( error == "revision_conflict" )
        return label(zh,
                     "条目已有更新。已保留输入，请核对后重试。",
                     "The entry has changed. Your draft is still available.");
    if ( error == "gallery_disabled" )
        return label(
            zh, "服务器未开放展览馆", "Gallery is disabled on this server");
    // 只在保存按钮进入原生对话框失败时显示。正常取消不生成错误响应。
    if ( error == "file_dialog" )
        return label(
            zh, "无法打开系统文件选择器", "Could not open the file picker");
    // 协作服务器可独立配置展览路由。连接或时限不成功时引导回到刷新入口。
    if ( error == "connection_failed" || error == "network_error" ||
         error == "invalid_endpoint" || error == "timeout" )
        return label(zh, "无法连接展览馆服务", "Could not reach the gallery");
    return label(zh, "展览操作失败", "Gallery operation failed");
}
}  // namespace

/// @brief 保留后台操作的意图，使一次完成结果只能被应用到自己的页面状态。
/// @details 整个视图只存在一个业务任务槽，避免刷新和写入结果交叉。
/// 封面解码使用独立槽，其结果只进入公开纹理缓存。
enum class GalleryAction {
    /// @brief 展览目录分页。
    Feed,
    /// @brief 当前谱面资料与公开资源。
    Detail,
    /// @brief 当前分页内的讨论或批注。
    Entries,
    /// @brief 探测已选谱面的引用，在用户确认上传前展示配套文件。
    PreparePublish,
    /// @brief 上传谱面附属文件并提交帖子。
    Publish,
    /// @brief 添加独立评论或引用回复。
    Discuss,
    /// @brief 由画布或批注表打开的弹窗新增、编辑谱面批注。
    Annotate,
    /// @brief 单独确认已有批注的署名切换，不影响正在编辑的正文。
    AnnotationVisibility,
    /// @brief 切换该账号所拥有条目的匿名状态。
    Visibility,
    /// @brief 改变目录中所选主帖的公开投影，成功后刷新当前目录页。
    PostVisibility,
    /// @brief 准备独占的临时展览项目。
    OpenExhibition,
    /// @brief 修改本人已有评论或批注。
    EditEntry,
    /// @brief 由同一个确认窗持有目标，回执只对该目标生效。
    DeleteContent,
    /// @brief 仅按需读取目录选中条目的个人通知偏好，不进入展览。
    ReadMute,
    /// @brief 修改本人在本次展览中的通知类别，不改动展览内容或讨论游标。
    Mute,
    /// @brief 获取本人评论或批注的一页点赞来源。
    Likers
};

/// @brief 删除操作保存稳定身份，不借用可能被后台刷新替换的帖子或楼层。
/// @details 条目修订固定在用户点击时，不以刷新后的版本暗中确认更多回复。
struct Deletion {
    /// @brief 展览目录与条目共享的目标帖编号。
    std::int64_t m_post;
    /// @brief 为零表示撤下整帖；非零必须和帖子、类别一起核验。
    std::int64_t m_entry;
    /// @brief 批注刷新独立于讨论分页，影响确认文案和成功后的失效范围。
    bool m_annotation;
    /// @brief 主楼确认必须告知用户会连带删除其他人的回复。
    bool m_thread;
    /// @brief 目录没有条目修订，条目使用选中时可见的快照。
    std::optional<std::int64_t> m_revision;
    /// @brief 只在撤下整帖时显示用户所选的标题。
    std::string m_title;
};

/// @brief 点赞列表缓存只持有当前一页的公开署名和头像版本。
struct GalleryLiker {
    std::string m_creatorId;     ///< @brief 服从账号当前公开状态的导航键。
    std::string m_author;        ///< @brief 当前规范用户名。
    std::string m_avatarDigest;  ///< @brief 由服务端声明的可见头像内容版本。
};

/// @brief 同一窗口只呈现目录、发布表单或单谱面资料之一。
/// @details 发帖属于目录的子页面；不会打开第二个 ImGui 停靠窗口。
/// 详情切换时每个谱面有独立预览和回复目标。
enum class GalleryPage {
    /// @brief 公共目录及最近活动。
    Feed,
    /// @brief 登录后编辑的本地尚未发布草稿。
    Publish,
    /// @brief 固定谱面的介绍、资产、批注与讨论。
    Detail
};

/// @brief 文件对话框填充的用途，影响列表呈现和预览解析。
/// @details 选谱面、选封面和添加配套资产共享授权过程。
/// 每种选择都有自己的返回目标，回调结束前不可再次发起选择。
enum class Attachment {
    /// @brief 唯一的谱面文档，决定时间预览的解析格式。
    Chart,
    /// @brief 补选现有谱面引用所需的主音轨文件。
    MainAudio,
    /// @brief 可选图像，允许在列表和详情展示。
    Cover,
    /// @brief 公开附属文件，不会被浏览端自动加载。
    Resource
};

/// @brief 一次粘贴占据一个附件槽，直到失败或用户主动移除。
/// @details 每项 future 只属于创建它的草稿；工作线程从不借用草稿地址。
struct GalleryImageSlot {
    /// @brief 仅用于移除按钮的 ImGui ID，删除其他槽时不随下标改变。
    int m_id = 0;
    /// @brief 由文件线程完成的剪贴板预检，退出草稿时可直接丢弃。
    std::future<CommentImageDraftPtr> m_future;
    /// @brief 预检完成的只读数据，渲染只借用，发送时才复制所有权。
    CommentImageDraftPtr m_image;
};

/// @brief 一个新评论、回复或批注独占的附件状态。
/// @details 切换楼层时可整体搬移主评论状态，异步结果随同原草稿保存。
/// 连接中的上传持有独立的只读数据引用。草稿移除时不会访问后台任务的内部缓冲。
struct GalleryImageDrafts {
    /// @brief 按粘贴顺序排列，包括尚未完成预检的槽。
    std::vector<GalleryImageSlot> m_slots;
    /// @brief 粘贴错误保持在当前草稿，新的粘贴或取消会清除。
    const char* m_error = nullptr;
    /// @brief 生成当前草稿的控件 ID；仅在接纳附件时递增。
    int m_nextSlot = 0;

    /// @brief 有预检尚未读取时暂缓发送，避免漏掉刚粘贴的附件。
    /// @warning 每帧只检查最多四个 future 的有效位，不等待预检。
    bool pending() const
    {
        return std::ranges::any_of(m_slots, [](const GalleryImageSlot& slot) {
            return slot.m_future.valid();
        });
    }

    /// @brief 在点击发送时保存独立的附件所有权，传输失败仍能使用原草稿。
    /// @pre 已读取所有预检结果。
    /// @warning 仅提交时分配有界列表，预览不复制所有权或编码字节。
    std::vector<CommentImageDraftPtr> snapshot() const
    {
        // UI 在发送前逐项消费 future。这里按界面次序冻结只读引用。
        std::vector<CommentImageDraftPtr> images;
        images.reserve(m_slots.size());
        for ( const auto& slot : m_slots ) images.push_back(slot.m_image);
        return images;
    }
};

/// @brief 画布和独立批注表共用的展览批注编辑草稿。
/// @details 单独拥有正文和修订基线。讨论侧栏已有的回复或编辑草稿不会因此变化。
struct GalleryAnnotationDraft {
    /// @brief 服务端批注编号。零表示从当前谱面位置新增一条。
    std::int64_t m_id = 0;
    /// @brief 正文附着的谱面位置，单位为毫秒。
    double m_timeMs = 0.0;
    /// @brief 编辑开始时的服务端位置，用来检测并行编辑是否冲突。
    double m_originalTime = 0.0;
    /// @brief 与原位置同一版的原正文，成功发送前不被定时刷新覆盖。
    std::string m_originalBody;
    /// @brief 开始编辑时实际读取的快照版本。
    /// @note 已有批注缺少基线时，弹窗保留只读状态与关闭入口。
    std::optional<std::int64_t> m_revision;
    /// @brief 单条待提交正文的 UTF-8 缓冲和末尾零字节。
    std::array<char, 8193> m_body{};
    /// @brief 新批注的附件草稿，关闭弹窗后自动放弃未消费的预检结果。
    GalleryImageDrafts m_images;
    /// @brief 已发表批注的附件仍在服务端关联，允许将正文编辑为空。
    bool m_hasPublishedImages = false;
    /// @brief 新批注使用的展示选项，既有批注由服务端确认后更新它。
    bool m_anonymous = false;
};

/// @brief 帖子编辑保留的本地状态，只在显式点击发布时交给后台。
/// @details 受服务器标题、正文和总资产数上限约束。
/// 本地文件路径不承担 UI ID 或网络定位职责，仅用于读用户选中的文件。
/// 取消文件选择不能覆盖已有帖子草稿，网络失败也允许用户保留草稿重试。
struct GalleryDraft {
    /// @brief UTF-8 帖名与尾部零字节。
    std::array<char, 193> m_title{};
    /// @brief 自定义介绍与尾部零字节。
    std::array<char, 8193> m_body{};
    /// @brief 必选谱面源文件。
    Fs::path m_chart;
    /// @brief 项目入口选中的谱面使用选中时的只读资源索引。
    std::shared_ptr<const Project> m_project;
    /// 只允许当前选中的这份谱面使用保留的项目索引。
    /// @brief 用户从外部补选的单个主音轨。
    Fs::path m_mainAudio;
    /// 仅在发送成功后展示给其他用户，选择本地图像不会自动上传。
    /// @brief 可选的列表封面图像。
    Fs::path m_cover;
    /// @brief 发布者单独选择的附件。自动引用每次根据保存的谱面重新计算。
    std::vector<Fs::path> m_resources;
    /// @brief 发布后的身份展示模式。
    bool m_anonymous = false;
};

/// @brief 在选谱或补充附件后预检，准备 UI 将展示的清单。
/// @warning 只在文件线程调用，等待期间发布按钮保持关闭。
JobResult inspectPublishDraft(const GalleryDraft& draft)
{
    // 发布使用磁盘上的已保存谱面，即使同一张谱面仍在画布上编辑也不改用实时数据。
    // 预检与真正提交始终约定同一来源，不混入尚未保存的物件或私有临时文件。
    const auto map = BeatMap::loadFromFile(draft.m_chart);
    if ( map.m_baseMapMetadata.map_path.empty() )
        return { { { "error", "preview_unavailable" } } };
    JobResult result;
    result.m_publishResources =
        resolveGalleryPublishResources(map,
                                       draft.m_chart,
                                       draft.m_project.get(),
                                       draft.m_resources,
                                       draft.m_mainAudio);
    return result;
}

/// 文件线程生成两种完整谱面。主音轨和其他附件只需上传一次，发布事务会同时引用它们。
/// 列表封面与谱面原作者不关联，用户仍应检查附件内容中的手写署名。
/// @brief 按协议顺序将本地稿件转换成已接收的资源清单。
/// @param session 用户确认发布时冻结的账号和目标端点。
/// @param draft 任务独占的表单快照，视图销毁后仍可安全访问。
/// @param progress 在后台标记文件总量、上传确认和发表阶段。
/// @return 即时发布响应，或第一个失败资产的错误，绝不发布部分资源。
/// @details 只提取服务确认的资产 ID。配套内容采用可能的谱面相对路径。
/// 未提交的上传由服务端按其保留策略回收，客户端不猜测文件系统位置。
/// @warning 专用后台文件线程执行，不调用 ImGui 或消费视图状态。
JobResult publishDraft(const GallerySession& session, const GalleryDraft& draft,
                       GalleryTransferProgress& progress)
{
    // 原谱保持原字节；从独立解析值生成匿名版本，供匿名发布和后续可见性切换。
    // 固定文件名，不让原路径或来源格式的额外作者字段随匿名谱面进入客户端。
    TemporaryGalleryDirectory projection;
    if ( projection.path().empty() ) return { { { "error", "io_error" } }, {} };
    // 发表时从用户确认的文件读取。当前编辑器尚未保存的内存版本不向服务端上传。
    // 原始数据通过另一路上传完全保留，这份临时对象只用于公开匿名投影。
    auto map = MMM::BeatMap::loadFromFile(draft.m_chart);
    if ( map.m_baseMapMetadata.map_path.empty() )
        return { { { "error", "preview_unavailable" } }, {} };
    // 预检之后文件仍可能消失或谱面被另存覆盖。重新核对保存版本，缺失时不上传草稿。
    // 清单计算完成前不会发出上传请求。缺少主音轨时仍保留表单，
    // 用户可以重新选择配套文件或修改并保存谱面绑定。
    const auto resources = resolveGalleryPublishResources(map,
                                                          draft.m_chart,
                                                          draft.m_project.get(),
                                                          draft.m_resources,
                                                          draft.m_mainAudio);
    if ( resources.m_conflictingPaths )
        return { { { "error", "asset_conflict" } } };
    if ( !resources.m_hasMain || !resources.m_missingMain.empty() )
        return { { { "error", "missing_main_audio" } } };
    if ( resources.m_assets.size() > MAX_COMPANION_FILES )
        return { { { "error", "too_many_assets" } } };
    // 手工指定优先。自动封面已在清单中，仍按原有相对路径还原到谱面目录。
    const auto& coverSource =
        draft.m_cover.empty() ? resources.m_cover : draft.m_cover;
    // 主动选择的封面需在产生任何远端草稿之前检查格式和大小。
    if ( !draft.m_cover.empty() && !canUploadGalleryCover(coverSource) )
        return { { { "error", "invalid_cover" } } };
    // 同一图片还可能被谱面引用为背景。原相对路径必须继续随项目还原；
    // 这里只决定哪个上传对象具有封面类别，浏览端仍能同时把它作为背景载入。
    const auto coverEntry = std::ranges::find(
        resources.m_assets, coverSource, &GalleryCompanion::m_source);
    // 授权署名与发布账户不是同一个字段。这里清理文件内部作者，不触及本地作者。
    // 扩展来源属性可能镜像 Creator 或原格式评论，不能随匿名公开副本保留。
    map.m_baseMapMetadata.author = "匿名";
    map.m_metadata.map_properties.clear();
    // 展览批注在服务端单独保存。原谱自己的批注与署名不发布到匿名副本。
    map.m_annotations.clear();
    bindGalleryProjectionResources(map, resources);
    // 原始上传与派生上传的标识不同。服务器后续可换展示版本而不用修改原始字节。
    // 谱面元数据与实际音符使用常规序列化，浏览端沿用编辑器对这种格式的解析路径。
    const auto publicChart = projection.path() / "exhibition.mmm";
    if ( !map.saveToFile(publicChart) )
        return { { { "error", "io_error" } }, {} };
    // 传输和进度共用同一序列。先完成两个谱面及附件的预检，
    // 避免某个文件缺失时先占用服务端待发布资产额度。
    struct UploadFile {
        /// @brief 本机来源，路径不会从清单上传。
        Fs::path m_source;
        /// @brief 展览接收端还原时使用的相对文件名。
        Fs::path m_name;
        /// @brief 协议资产类型。
        std::string_view m_kind;
        /// @brief 预检时测得的文件大小，传输前会再次核对。
        std::uint64_t m_size{};
        /// @brief 仅覆盖音效可在缺失时省略，不影响同名的实际必需资产。
        bool m_optional{};
    };
    // 匿名稿和原谱是两个独立对象。即使当前帖子实名，后续仍可切换可见性。
    // 规划传输顺序时保留这两个阶段，不让单个谱面传完直接跳到发表状态。
    std::vector<UploadFile> files;
    files.reserve(resources.m_assets.size() + 3);
    files.push_back({ draft.m_chart, resources.m_chartName, "chart" });
    files.push_back({ publicChart,
                      resources.m_chartName.parent_path() / "exhibition.mmm",
                      "anonymous_chart" });
    // 额外选中的封面有独立名称。已引用的封面仅提升资产类型并上传一次。
    if ( !coverSource.empty() && coverEntry == resources.m_assets.end() ) {
        // 封面目标名独立于本地文件，不公开用户从系统对话框使用的源文件名。
        files.push_back({ coverSource,
                          Fs::path("gallery-cover" + extension(coverSource)),
                          "cover" });
    }
    for ( auto asset = resources.m_assets.begin();
          asset != resources.m_assets.end();
          ++asset ) {
        // 只提升一个资产。存在同文件不同相对名时，其它引用继续按配套资源上传。
        const auto kind = asset == coverEntry ? "cover"
                          : asset->m_audio    ? "audio"
                                              : "resource";
        files.push_back(
            { asset->m_source, asset->m_name, kind, 0, asset->m_optional });
    }
    std::uint64_t bytes = 0;
    for ( auto& file : files ) {
        // 总大小从准备就绪的真实文件读取，匿名副本不预估为原谱大小。
        std::error_code error;
        const auto      size = Fs::file_size(file.m_source, error);
        // 文件可能在生成匿名谱面时被删除。只有确认已消失才跳过，
        // 无权限、大小不合法等错误不应伪装成一次成功上传。
        if ( file.m_optional && error == std::errc::no_such_file_or_directory )
            continue;
        if ( error || size == 0 ||
             size > std::numeric_limits<std::uint64_t>::max() - bytes )
            return { { { "error", "invalid_file_size" } } };
        file.m_size = size;
        bytes += size;
    }
    // 合法文件的长度必须为正，因此此时只有上面跳过的软引用仍为零。
    std::erase_if(files, [](const auto& file) { return file.m_size == 0; });
    // 清单形成后确定总分母。之后进度仅随服务端确认的帧推进，
    // 读文件、压缩或编码等待期间保持真实的已上传数量。
    progress.start(GalleryTransferStage::Uploading, files.size(), bytes);
    const Network::GalleryAssetProgress observe =
        [&progress](auto completed, auto total, auto stage) {
            progress.report(completed, total, stage);
        };
    Json assets = Json::array();
    for ( const auto& file : files ) {
        // 沿用已安排的展示名称，仅记录文件线程会打开的本地来源。
        auto name = Config::pathToUtf8Generic(file.m_name);
        progress.beginFile(name, file.m_size);
        auto response = Network::uploadGalleryAsset(
            session, file.m_source, file.m_kind, observe, progress.stopToken());
        // 主音轨传输可能持续很久。只忽略上传握手前本地已消失的软引用，
        // 不能将用户取消、服务端拒绝或网络失败静默变成成功。
        // 使用非转换查询，错误字段缺失或不是字符串时沿用原响应检查。
        const auto failure = response.find("error");
        if ( file.m_optional && failure != response.end() &&
             *failure == "invalid_file" ) {
            std::error_code ec;
            if ( !Fs::exists(file.m_source, ec) && !ec ) {
                progress.skipMissingFile();
                continue;
            }
        }
        const auto asset = response.find("asset");
        if ( asset == response.end() || !asset->is_object() )
            return { response.contains("error")
                         ? std::move(response)
                         : Json{ { "error", "invalid_response" } } };
        // 必须有服务端确认的对象编号、长度和摘要才能加入发表清单。
        (*asset)["name"] = std::move(name);
        assets.push_back(std::move(*asset));
        progress.finishFile();
    }
    // HTTP 或活动会话切换不影响本次上传；所有文件与最终请求使用同一会话快照。
    // 服务端只有接受整份清单后才让帖子进入目录；全部资源已确认仍不是发布成功。
    if ( !progress.advanceTo(GalleryTransferStage::Publishing) )
        return { { { "error", "cancelled" } } };
    return { Network::requestGallery(session,
                                     { { "type", "gallery_publish" },
                                       { "title", draft.m_title.data() },
                                       { "body", draft.m_body.data() },
                                       { "anonymous", draft.m_anonymous },
                                       { "assets", std::move(assets) } }),
             {} };
}

/// @brief 展览视图的独占应用状态。所有 ImGui 输入只在主线程修改。
/// @invariant 帖子 ID 和评论请求项由服务端分配。
/// 在途网络函数仅借用同一任务持有的会话快照和输入副本。
/// 登录状态变化清空快照，防止前一会话的 owner 或我的批注残留。
/// 使用服务器短码描述错误，方便用户继续阅读已加载的公共内容。
/// @details 从请求提交到结果消费之间，底层网络任务不持有视图或 ImGui 地址。
class GalleryView::Impl
{
public:
    /// @brief 取得低频操作使用的会话快照，同时报告配置缺失。
    /// @param writable 当前操作是否要求已签发的创作者账号令牌。
    /// @return 有效端点和可选令牌；读取公开内容时允许空令牌。
    /// @details 令牌只随受控主机分发，视图不会修改服务设置或自行注册。
    /// @warning 只在提交任务时复制令牌，普通绘制路径不会逐帧复制会话。
    /// @details 展览始终把端点和 token 当作成组快照；切换设置不能改变已提交的
    /// URL。 读公开附件不需要令牌，拥有者字段则以该次会话返回的结果为准。
    std::optional<GallerySession> session(bool writable)
    {
        auto result = m_manager->creatorGallerySession();
        if ( !result ) {
            m_error = "invalid_endpoint";
            return {};
        }
        if ( writable && result->m_token.empty() ) {
            m_error = "unauthorized";
            return {};
        }
        // 主机、端口与令牌作为一组返回，任何任务不另外查询运行中的配置。
        return result;
    }

    /// @brief 以非阻塞方式排队；视图释放 future 不阻塞后台下载收尾。
    /// @tparam Operation 返回 JobResult 的后台可调用对象。
    /// @param action 用于在完成帧确定要更新的业务字段。
    /// @param operation 不应捕获视图、会话模型、ImGui
    /// 或实时编辑器中的借用地址。
    /// @details 独立文件池不与 UI 短任务共享调度路径。普通 future 不阻塞析构。
    /// @pre 同一视图没有另一项未消费的业务任务。
    /// @warning 仅创建本次独占的任务状态，禁止 lambda 捕获视图指针。
    template<typename Operation>
    void enqueue(GalleryAction action, Operation operation)
    {
        if ( m_job.valid() ) return;
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool ) {
            m_error = "worker_unavailable";
            return;
        }
        // 已完成下载的提示只属于上一个操作。开始新事务时清理状态，
        // 保留现有的目录或详情快照，允许处于只读加载状态。
        m_error.clear();
        m_action = action;
        // AppThreadPool::enqueue 返回普通结果 future，析构不等待执行线程。
        m_job = pool->enqueue(std::move(operation));
    }

    /// @brief 把批次进度绑定到一项现有业务任务，不把调用者或视图交给后台。
    /// @param action 发布或打开项目请求，用于选择完成结果的处理分支。
    /// @param phase 用户提交后立即看到的准备阶段。
    /// @param operation 在文件线程消费进度引用的任务对象。
    /// @warning 仅在显式动作后创建一份进度共享状态，不在普通绘制帧分配。
    template<typename Operation>
    void enqueueTransfer(GalleryAction action, GalleryTransferStage phase,
                         Operation operation)
    {
        if ( m_job.valid() ) return;
        auto progress = std::make_shared<GalleryTransferProgress>(phase);
        enqueue(action, [progress, operation = std::move(operation)]() mutable {
            // 任务在文件池排队期间窗口可能已经关闭，此时无需再生成匿名副本
            // 或创建下载临时目录。已经开始的任务由各文件共享的令牌中止。
            if ( progress->stopToken().stop_requested() )
                return JobResult{ { { "error", "cancelled" } } };
            return operation(*progress);
        });
        // 池未启动时保留 enqueue 的错误反馈，不显示永远不会推进的任务。
        if ( m_job.valid() ) {
            m_transferProgress = std::move(progress);
            m_transferView     = {};
        }
    }

    /// @brief 序列化网络写入，同时冻结该任务所需的端点与令牌。
    /// @param action 本轮响应应写回的窗口状态分支。
    /// @param request Gallery 协议的业务参数，不接受调用者指定的 Token。
    /// @param writable true 时要求当前创作者授权，包括匿名发布。
    /// @details 请求 JSON 移入任务，完整发送前不存在借用 UI 缓冲的问题。
    /// @warning 热路径可因明确点击提交任务，不进行连接或文件访问。
    void send(GalleryAction action, Json request, bool writable = false)
    {
        if ( auto snapshot = session(writable) ) {
            enqueue(action,
                    [snapshot = std::move(*snapshot),
                     request  = std::move(request)]() mutable {
                        return JobResult{ Network::requestGallery(
                                              snapshot, std::move(request)),
                                          {} };
                    });
        }
    }

    /// @brief 请求新一页；游标为零时回到首页。
    /// @param cursor 服务器先前返回的下一页键，零表示从最新帖子开始。
    /// @details 游标只有已经展示一页后才可沿正常入口继续。
    /// 游标索引不暴露账户、文件或本地工作区的身份。
    /// @warning 仅显式翻页或返回目录时调用；焦点刷新使用单独的后台任务。
    void requestFeed(std::int64_t cursor)
    {
        // 显式翻页优先。普通线程池 future 可直接释放，旧页结果不会覆盖新页。
        m_feedRefresh     = {};
        m_nextFeedRefresh = ImGui::GetTime() + FEED_REFRESH_SECONDS;
        m_feedCursor      = cursor;
        send(GalleryAction::Feed, makeFeedRequest(cursor));
        // 发起失败也属于列表错误，下次自动刷新成功后应清除该提示。
        if ( !m_job.valid() ) m_feedError = std::exchange(m_error, {});
    }

    /// @brief 读取已完成的列表刷新，在获取焦点或刷新期限到达时提交下一次查询。
    /// @param focused 目录所在窗口和其子窗口是否实际取得输入焦点。
    /// @details
    /// 刷新与用户请求使用独立结果，未完成的列表查询不禁用发布或打开帖子。
    /// @warning 每帧调用只比较焦点、期限和任务状态，网络访问由文件线程池执行。
    void updateFeedRefresh(bool focused)
    {
        const bool isFeed = m_page == GalleryPage::Feed;
        // 失焦时取消计时，恢复焦点无需等上次查询的间隔。
        if ( !isFeed || !focused ) m_nextFeedRefresh = 0.0;

        if ( m_feedRefresh.valid() &&
             m_feedRefresh.wait_for(std::chrono::seconds{ 0 }) ==
                 std::future_status::ready ) {
            auto response = m_feedRefresh.get();
            // 阅读详情或填写发布表单时丢弃晚到的列表结果，避免覆盖页面状态。
            if ( isFeed ) {
                if ( const auto error = str(response, "error"); !error.empty() )
                    m_feedError = error;
                else if ( !acceptFeed(response) )
                    m_feedError = "invalid_response";
            }
        }

        // 翻页和返回优先完成；未结束的自动查询本身也只允许一个。
        if ( !isFeed || !focused || m_job.valid() || m_feedRefresh.valid() )
            return;
        const double now = ImGui::GetTime();
        if ( now < m_nextFeedRefresh ) return;
        // 尝试前设定期限，端点或线程池暂时不可用时也不会逐帧重试。
        m_nextFeedRefresh = now + FEED_REFRESH_SECONDS;
        auto snapshot     = m_manager->creatorGallerySession();
        if ( !snapshot ) {
            m_feedError = "invalid_endpoint";
            return;
        }
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool ) {
            m_feedError = "worker_unavailable";
            return;
        }
        // 原样刷新用户当前所在页；显式翻页会注销这份回包。
        m_feedRefresh = pool->enqueue([snapshot = std::move(*snapshot),
                                       cursor   = m_feedCursor] {
            return Network::requestGallery(snapshot, makeFeedRequest(cursor));
        });
    }

    /// @brief 当前帖子详情由稳定 ID 请求，与定时批注的可见过滤独立。
    /// @pre m_postId 为用户明确选择的公开帖子 ID。
    /// @details 成功的详情应答再请求当前标签页的条目。
    /// 服务响应中的帖子身份必须与选中的 ID 对应，避免错误缓存串帖。
    void requestDetail()
    {
        send(GalleryAction::Detail,
             { { "type", "gallery_get" }, { "id", m_postId } });
    }

    /// @brief 构造当前讨论分页查询，显式导航与后台刷新采用同一筛选。
    /// @param cursor 服务器提供的起始位置，零表示最早的楼层。
    /// @details 普通讨论只取公开投影；本人批注由账号令牌鉴别，和公开署名无关。
    Json makeEntryRequest(std::int64_t cursor) const
    {
        Json request = { { "type", "gallery_entries" },
                         { "id", m_postId },
                         { "kind", "comment" } };
        // 主列表只读顶层，打开后仅按稳定根读回复；沿用各自的 ID 游标和快照。
        if ( m_discussionRoot )
            request["threadId"] = m_discussionRoot->m_id;
        else
            request["rootsOnly"] = true;
        if ( cursor > 0 ) request["cursor"] = cursor;
        return request;
    }

    /// @brief 显式读取楼层页；新查询使上一页仍在传输的后台快照失效。
    /// @param cursor 零为首批，正数为分页或引用跳转目标的前一个 ID。
    /// @warning 只在交互或写入确认后调用，网络操作交给后台。
    void requestEntries(std::int64_t cursor = 0)
    {
        // 显式命令优先。普通 future 释放时不会等待原来的网络任务。
        m_entryRefresh    = {};
        m_nextEntriesPoll = ImGui::GetTime() + ENTRY_REFRESH_SECONDS;
        m_entryCursor     = cursor;
        send(GalleryAction::Entries, makeEntryRequest(cursor));
    }

    /// @brief 异步刷新当前楼层页，使同步过程不改变控件、滚动位置或输入焦点。
    /// @warning 每帧只轮询 future；每个周期最多排一个请求且不阻塞其他操作。
    /// @details 与显式翻页分开，后台超时仍保留上一页。页面或账号变化会解绑旧
    /// future， 写入完成则以显式请求接收至少与本次确认一样新的投影。
    void updateEntryRefresh()
    {
        if ( m_entryRefresh.valid() ) {
            // 用户仍可在本次查询过程中评论、打开菜单或更换分页，这里只消费已就绪结果。
            // 一旦有显式操作，入口会丢弃绑定旧游标或旧可见性状态的后台结果。
            if ( m_entryRefresh.wait_for(std::chrono::seconds{ 0 }) !=
                 std::future_status::ready )
                return;
            // 轮询既不设置 m_error 也不占用 m_job，避免滚动区透明度周期性变化。
            auto response = m_entryRefresh.get();
            // 其他设备撤下主楼时，串查询明确返回不存在。不能继续展示旧串，
            // 也不能把网络超时误判为删除。保留返回入口，由用户决定何时离开。
            if ( m_discussionRoot && str(response, "error") == "not_found" ) {
                m_missingThread = true;
                return;
            }
            static_cast<void>(acceptEntries(response));
        }

        const double now = ImGui::GetTime();
        if ( now < m_nextEntriesPoll ) return;
        m_nextEntriesPoll = now + ENTRY_REFRESH_SECONDS;
        auto  snapshot    = m_manager->creatorGallerySession();
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !snapshot || !pool ) return;
        // 后台只捕获提交时的筛选、游标和身份，完成后不直接访问本窗口。
        m_entryRefresh =
            pool->enqueue([snapshot = std::move(*snapshot),
                           query = makeEntryRequest(m_entryCursor)]() mutable {
                return Network::requestGallery(snapshot, std::move(query));
            });
    }

    /// @brief 放弃所有只属于上一个帖子的页内状态。
    /// @param id 已确认有效的新帖子 ID。
    /// @details 回复目标、预览、分页与帖子绑定，但公开封面缓存仍可重用。
    /// 展开详情时将正文滚动置顶，用户在目录滚动的高度不会带进新帖。
    /// @warning 只在切换选中帖子时释放旧的网络结果和轻量预览。
    void enterPost(std::int64_t id)
    {
        // 导航发生在浏览按钮点击时，不使用线程外返回的当前 editor/project ID。
        // 缺失状态与稳定帖子身份绑定，不能从上一个被撤下的展览继承。
        m_missingPost   = false;
        m_missingThread = false;
        m_page          = GalleryPage::Detail;
        m_postId        = id;
        m_wantsOpen     = true;
        // 后一帖的详情请求可能耗时，不能把已经完成的旧谱面信息带入等待页。
        m_chartMetadata = {};
        m_post          = {};
        m_entries.clear();
        m_discussionRoot.reset();
        m_topLevelMessage.fill(0);
        m_topLevelCommentImages = {};
        m_commentImages         = {};
        m_jumpThread            = 0;
        m_entryCursor           = 0;
        m_entryNext             = 0;
        m_entryRevision.reset();
        m_editEntry   = 0;
        m_jumpEntry   = 0;
        m_replyTarget = 0;
        m_message.fill(0);
        ++m_messageInputId;
        m_anonymous = false;
        m_top       = true;
        requestDetail();
    }

    /// @brief 从当前公开清单准备项目，文件齐全前保留用户原项目。
    /// @warning 从 UI 发起，无同步文件读写。
    /// @details 点击后先读取服务端公开清单与内容，再将候选交给项目切换。网络
    /// 错误不提前关一张用户谱面，也不会把忙碌提示误当作关闭原工程的授权。
    void prepareExhibition()
    {
        m_chartMetadata = {};
        // 旧服务可能仍返回匿名帖的原谱。拒绝接收未明确标注过的副本。
        if ( m_post.m_anonymous &&
             std::ranges::none_of(m_post.m_assets, [](const Asset& asset) {
                 return asset.m_kind == "chart" && asset.m_anonymousProjection;
             }) ) {
            m_error = "anonymous_projection_required";
            return;
        }
        if ( auto snapshot = session(false) )
            enqueueTransfer(
                GalleryAction::OpenExhibition,
                GalleryTransferStage::PreparingDownload,
                [snapshot = std::move(*snapshot),
                 assets = m_post.m_assets](GalleryTransferProgress& progress) {
                    return downloadExhibition(snapshot, assets, progress);
                });
    }

    /// @brief 向服务端提交一条只影响展览讨论的数据操作。
    /// @param action 调用方确认的新增、编辑或署名操作类型。
    /// @param request 尚未写入修订号的请求；新增条目可携带新附件。
    /// @details
    /// 收到并发冲突时重新获取最新版列表，再对该版本应用用户的单条操作。
    /// 不替换远端整页评论，也不会用本机时间更改发布顺序。
    /// @warning 所有网络读写交给工作线程，最多尝试三次版本比较。
    void sendEntryMutation(GalleryAction action, Json request)
    {
        if ( m_job.valid() ) return;
        // 动作而不是当前可见窗体决定提交类别，两个表单可以同时保有草稿。
        // 已完成的批注不能刷新、清空或跳转评论列表，反向操作也遵循同一约束。
        const bool annotation = action == GalleryAction::Annotate ||
                                action == GalleryAction::AnnotationVisibility;
        auto       snapshot   = session(true);
        if ( !snapshot ) {
            if ( annotation ) m_annotationError = std::exchange(m_error, {});
            return;
        }
        // 把帖子和条目类别与当前令牌同时冻结，后台冲突回查不再读取 UI。
        const auto id   = m_postId;
        const auto kind = annotation ? "annotation" : "comment";
        // 两种编辑窗口分别持有修订基线。画布刷到新批注时，不改变旧草稿来源。
        const bool editing =
            action == GalleryAction::EditEntry ||
            (action == GalleryAction::Annotate && m_annotationDraft->m_id > 0);
        const auto revision =
            annotation
                ? (editing ? m_annotationDraft->m_revision : m_markerRevision)
                : (editing ? m_editRevision : m_entryRevision);
        const auto edited =
            editing ? (annotation ? m_annotationDraft->m_id : m_editEntry) : 0;
        // 仅交付当前草稿的只读附件。编辑与匿名切换沿用已发表图片。
        std::vector<CommentImageDraftPtr> images;
        if ( action == GalleryAction::Discuss )
            images = m_commentImages.snapshot();
        if ( action == GalleryAction::Annotate && !editing )
            images = m_annotationDraft->m_images.snapshot();
        enqueue(
            action,
            [snapshot = std::move(*snapshot),
             request  = std::move(request),
             id,
             kind,
             revision,
             edited,
             images = std::move(images),
             // 原文在后台重试中充当冲突基线，不能借用任何打开窗口的缓冲。
             originalBody = !editing     ? std::string{}
                            : annotation ? m_annotationDraft->m_originalBody
                                         : m_editOriginalBody,
             originalTime = annotation && editing
                                ? m_annotationDraft->m_originalTime
                                : 0.0]() mutable {
                // 附件写入和正文使用一次账号快照。修订冲突只重试关联请求，
                // 已完成的文件切片无需再次上传。
                // 临时目录只在需要上传时创建，普通文字发送不依赖该目录。
                // 上传确认后保持同一批附件引用，不因后台刷新改变帖号或父级。
                if ( !images.empty() ) {
                    // 工作线程持有暂存目录，任意返回路径都会回收私有中间文件。
                    TemporaryGalleryDirectory directory;
                    auto                      uploaded =
                        uploadCommentImages(snapshot, images, directory.path());
                    if ( !uploaded.is_array() )
                        return JobResult{ std::move(uploaded) };
                    request["images"] = std::move(uploaded);
                }
                auto base = revision;
                for ( int attempt = 0; attempt < 3; ++attempt ) {
                    if ( !base ) {
                        // 冲突涉及编辑时从条目之前拉起，因此不会因 UI
                        // 翻到其他页而漏查它。
                        // 新增或匿名切换无正文基线，读取固定首页就能拿到最新修订。
                        Json query = { { "type", "gallery_entries" },
                                       { "id", id },
                                       { "kind", kind } };
                        if ( edited > 0 ) query["cursor"] = edited - 1;
                        auto latest =
                            Network::requestGallery(snapshot, std::move(query));
                        if ( latest.contains("error") )
                            return JobResult{ std::move(latest) };
                        // 旧服务或代理异常响应不能视作零版本，避免未经比较的写入。
                        if ( !latest.contains("revision") )
                            return JobResult{ { { "error",
                                                  "invalid_response" } } };
                        if ( edited > 0 ) {
                            // 先比对最早看到的正文和位置。只重放不影响本次草稿的并行改动。
                            const auto entries = latest.find("entries");
                            if ( entries == latest.end() ||
                                 !entries->is_array() || entries->empty() )
                                return JobResult{ { { "error",
                                                      "revision_conflict" } } };
                            const auto entry = readEntry(entries->front());
                            if ( entry.m_id != edited ||
                                 entry.m_body != originalBody ||
                                 (std::string_view(kind) == "annotation" &&
                                  entry.m_timeMs != originalTime) )
                                return JobResult{ { { "error",
                                                      "revision_conflict" } } };
                        }
                        base = integer(latest, "revision");
                    }
                    // 就算此刻有人再次提交，服务端会把本次比较与更新一起处理。
                    // 多次冲突全部发生在实际写入之前，超时则不重复发相同新增操作。
                    request["baseRevision"] = *base;
                    auto reply = Network::requestGallery(snapshot, request);
                    // 只重试已被服务端明确拒绝的版本冲突。超时不能重发新增楼层。
                    if ( str(reply, "error") != "revision_conflict" )
                        return JobResult{ std::move(reply) };
                    // 保留手头命令及原始编辑基线，下一轮只替换服务器侧的期望修订。
                    base.reset();
                }
                return JobResult{ { { "error", "revision_conflict" } } };
            });
        // 线程池不可用时将错误放回相应输入区。批注仍保持可见，便于用户重试。
        if ( m_job.valid() )
            m_mutationPost = id;
        else if ( annotation )
            m_annotationError = std::exchange(m_error, {});
    }

    /// @brief 只从服务确认归属的目录或详情行登记整帖删除。
    /// @param post 使用行内身份而非当前打开的帖子，空闲刷新可改变目录排序。
    /// @param zh 与同一行的查看和匿名控件使用相同语言。
    /// @param stacked 单列布局下占满独立一行，保留触控宽度。
    /// @warning 可见行每帧调用，仅点击时复制标题，宽度不足时另起一行。
    void drawDeletePost(const Post& post, bool zh, bool stacked = false)
    {
        if ( !m_signedIn || !post.m_own ) return;
        const auto* text = label(zh, "删除展览", "Delete exhibition");
        if ( !stacked ) discussionSameLineIfFits(discussionButtonWidth(text));
        if ( FeedbackButton(text,
                            stacked ? ImVec2{ -1.0F, ImGui::GetFrameHeight() }
                                    : ImVec2{}) ) {
            // 目录可以在弹窗期间换页，绝不从行下标反查目标。
            m_deletion =
                Deletion{ post.m_id, 0, false, false, {}, post.m_title };
            m_openDeletion = true;
        }
    }

    /// @brief 记住选中条目的类别和版本，原始正文与图片仍归页面持有。
    /// @param entry 完整条目投影，预览只用于导航，不得把截断内容当作操作目标。
    /// @param annotation 批注没有父级，但不能因此套用主楼级联的提示。
    /// @warning 只在菜单或详情按钮点击时登记，随后由根窗口统一打开。
    void confirmEntryDeletion(const Entry& entry, bool annotation)
    {
        if ( !m_signedIn || !entry.m_own || m_job.valid() ) return;
        // 上一次删除后，画布可能还在等待新基线。此时不能退回无版本删除。
        // 已有列表刷到新版后即可重试，无需重新登录或打开项目。
        if ( !(annotation ? m_markerRevision : m_entryRevision) ) {
            m_error = "revision_conflict";
            return;
        }
        // 匿名名称不能作为归属凭据，主楼判定只用于文案，服务端独立核对。
        m_deletion = Deletion{ m_postId,
                               entry.m_id,
                               annotation,
                               !annotation && !entry.m_parent,
                               annotation ? m_markerRevision : m_entryRevision,
                               {} };
        m_openDeletion = true;
    }

    /// @brief 在固定的根作用域内绘制确认框，避免子菜单关闭时连带关闭确认。
    /// @details 取消不改动现有草稿。发送期间锁定目标，失败后保留错误供查看。
    /// @warning 每帧仅处理已登记的目标，写入在明确确认后交给网络线程。
    void drawDeleteConfirmation(bool zh)
    {
        // 窗口 ID 与语言、帖子标题无关，切换翻译或遇到同名帖子都不重开弹窗。
        const auto* title = label(
            zh, "确认删除###GalleryDelete", "Confirm deletion###GalleryDelete");
        if ( std::exchange(m_openDeletion, false) && m_deletion ) {
            // 清除上一次命令的错误，不能把它误报成本次删除的结果。
            m_error.clear();
            ImGui::OpenPopup(title);
        }
        if ( !ImGui::BeginPopupModal(
                 title, nullptr, ImGuiWindowFlags_AlwaysAutoResize) )
            return;
        if ( !m_deletion ) {
            // 身份切换、项目变更和成功回执都使当前确认失效。
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
        const auto& target = *m_deletion;
        // 按可用宽度为说明和长标题换行，窄屏不把确认控件挤出视口。
        ImGui::PushTextWrapPos(
            ImGui::GetCursorPosX() +
            std::min(ImGui::GetFontSize() * 24.0F,
                     ImGui::GetMainViewport()->WorkSize.x * 0.8F));
        if ( !target.m_entry ) {
            // 标题是用户输入的普通文本，既不参与 ImGui 标识，也不当作格式串。
            ImGui::TextUnformatted(target.m_title.c_str());
            ImGui::TextUnformatted(label(
                zh,
                "删除这篇展览及全部讨论、批注和云端附件？本地文件不会删除。",
                "Delete this exhibition, all discussions, annotations and "
                "uploaded files? Local files will stay on your device."));
        } else if ( target.m_annotation ) {
            ImGui::TextUnformatted(
                label(zh,
                      "删除这条批注及其附图？",
                      "Delete this annotation and its images?"));
        } else if ( target.m_thread ) {
            // 即使快照中暂无预览也要说明整串的影响，不能依赖已加载的回复页。
            ImGui::TextUnformatted(label(
                zh,
                "删除这条主评论及楼中楼的全部回复？其他人的回复也会一起删除。",
                "Delete this comment and all replies, including replies from "
                "others?"));
        } else {
            ImGui::TextUnformatted(label(
                zh,
                "删除这条回复？后续回复会保留在主楼下。",
                "Delete this reply? Later replies will stay in the thread."));
        }
        if ( !m_error.empty() )
            ImGui::TextUnformatted(errorMessage(m_error, zh));
        ImGui::PopTextWrapPos();
        // 按钮所在行只借用当前目标；取消分支销毁目标后不能再读取其引用。
        // 失败时不立即退出，避免独立批注表遮挡讨论侧栏中的错误提示。
        // 请求已交付后不能再提供虚假的取消承诺。冲突时必须退出并查看新内容。
        ImGui::BeginDisabled(m_job.valid());
        // 把取消置于首位，键盘确认默认焦点时不会直接删除。
        if ( FeedbackButton(label(zh, "取消", "Cancel")) ) {
            m_deletion.reset();
            ImGui::CloseCurrentPopup();
        } else if ( m_error.empty() ) {
            ImGui::SameLine();
            if ( FeedbackButton(label(zh, "确认删除", "Delete")) ) {
                Json request = { { "type",
                                   target.m_entry ? "gallery_delete_entry"
                                                  : "gallery_delete_post" },
                                 { "id", target.m_post } };
                // 只传稳定编号和类别，作者、匿名状态和级联范围均不由界面指定。
                if ( target.m_entry ) {
                    request["kind"] =
                        target.m_annotation ? "annotation" : "comment";
                    request["entryId"] = target.m_entry;
                    if ( target.m_revision )
                        request["baseRevision"] = *target.m_revision;
                }
                // 不走自动重试的编辑路径，不能越过用户确认时的讨论快照。
                send(GalleryAction::DeleteContent, std::move(request), true);
                // 只有条目写入依赖活动画布。目录操作不要求事先加载目标谱面。
                if ( m_job.valid() && target.m_entry )
                    m_mutationPost = target.m_post;
            }
        }
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }

    /// @brief 根据删除回执失效相应的目录、讨论或批注快照。
    /// @param reply 本次写入的应答；单凭网络成功不能判断服务是否接受删除。
    /// @details 此时业务任务的 future 已消费，允许派发下一次分页请求。
    /// 不从 UI 直接更新公开楼层编号，匿名筛选和折叠预览都由服务端投影决定。
    /// @warning 仅在消费完整应答时执行，不能在逐行绘制时改动容器。
    void acceptDeletion(const Json& reply)
    {
        // 身份或画布改变时目标已被清空。后台可能仍完成写入，
        // 但回执无权切换新用户的目录或修改其回复目标。
        if ( !m_deletion ) return;
        if ( !flag(reply, "deleted") ||
             integer(reply, "id") != m_deletion->m_post ||
             integer(reply, "entryId") != m_deletion->m_entry ) {
            // 未确认所属对象的响应不能驱动本地清理。
            m_error = "invalid_response";
            return;
        }
        const auto target = std::move(*m_deletion);
        m_deletion.reset();
        if ( !target.m_entry ) {
            // 即使刷新网络失败，也不再展示已经确认撤下的帖子。
            std::erase_if(m_feed, [&](const Post& row) {
                return row.m_id == target.m_post;
            });
            m_post   = {};
            m_postId = 0;
            m_page   = GalleryPage::Feed;
            // 最后一项被移除后回到首页，避免停留在一个没有上一页入口的空游标。
            requestFeed(m_feed.empty() ? 0 : m_feedCursor);
            return;
        }
        // 迟到的赞踩回执只更新待确认表内的条目，移除后不能回填已删除内容。
        m_reactions.erase({ target.m_post, target.m_entry });
        if ( target.m_annotation ) {
            // 状态清理由批注编号限定，其他批注的同步失败仍需对用户可见。
            if ( m_failedAnnotation == target.m_entry ) m_failedAnnotation = 0;
            // 不能直接把删除回执中的 revision 标作已读取。否则下次轮询会命中
            // 快速路径并跳过包含删除结果的快照，旧图标将一直停留在画布上。
            // 强制读取新的完整快照，包括最后一条删除后的空列表。
            // 画布与两个平台的批注表通过同一个事件更新，不修改本地谱面。
            m_annotationRefresh = {};
            m_markerRevision.reset();
            m_nextMarkerPoll = 0.0;
            return;
        }
        if ( m_discussionRoot && m_discussionRoot->m_id == target.m_entry ) {
            // 整串已消失，恢复进入前保留的主楼输入及其附件。
            leaveDiscussionThread();
            return;
        }
        // 草稿缓冲与已发表的编辑副本分开持有，退出编辑不应清空待发送内容。
        // 解除直接回复目标后输入框恢复到主楼，不能继续提交已撤下的父编号。
        if ( m_editEntry == target.m_entry ) m_editEntry = 0;
        if ( m_replyTarget == target.m_entry ) m_replyTarget = 0;
        // 只去掉目标行，其他草稿保留；服务端负责重算楼层、引用和回复数。
        std::erase_if(m_entries, [&](const Entry& row) {
            return row.m_id == target.m_entry;
        });
        requestEntries(m_entries.empty() ? 0 : m_entryCursor);
    }

    /// @brief 从目录切换本人帖子当前使用的公开谱面和发布者署名。
    /// @param post 用户点击的目录行，编号独立于侧栏当前讨论的帖子。
    /// @warning 仅在按钮触发时派发异步任务，不打开谱面或切换当前项目。
    void togglePostVisibility(const Post& post)
    {
        // 写入前断开旧目录回包，防止仍在路上的旧署名覆盖本次操作的后续快照。
        m_feedRefresh = {};
        send(GalleryAction::PostVisibility,
             { { "type", "gallery_set_anonymous" },
               { "id", post.m_id },
               { "target", "post" },
               { "anonymous", !post.m_anonymous } },
             true);
    }

    /// @brief 将评论或批注的署名选择写入服务端。
    /// @param entry 当前讨论中要修改的条目编号。
    /// @param anonymous 用户刚选择的公开显示方式。
    /// @param annotation 是否通过批注弹窗操作批注署名。
    void setAnonymous(std::int64_t entry, bool anonymous,
                      bool annotation = false)
    {
        Json request = { { "type", "gallery_set_anonymous" },
                         { "id", m_postId },
                         { "target", annotation ? "annotation" : "comment" },
                         { "anonymous", anonymous } };
        request["entryId"] = entry;
        if ( annotation ) m_annotationError.clear();
        sendEntryMutation(annotation ? GalleryAction::AnnotationVisibility
                                     : GalleryAction::Visibility,
                          std::move(request));
    }

    /// @brief 新增一条讨论楼层或保存本人正在编辑的评论。
    /// 用户编辑现有条目时保留附件，只更新正文。
    /// 空正文和图片仍是同一个原子发表请求，回复归属不能跟着资源传输改变。
    /// @warning 输入区状态保持到服务器确认，失败或冲突保留当前文字。
    void submitMessage()
    {
        if ( m_editEntry != 0 ) {
            sendEntryMutation(GalleryAction::EditEntry,
                              { { "type", "gallery_edit_entry" },
                                { "id", m_postId },
                                { "entryId", m_editEntry },
                                { "kind", "comment" },
                                { "body", m_editMessage.data() } });
            return;
        }
        Json request = { { "type", "gallery_add_comment" },
                         { "id", m_postId },
                         { "body", m_message.data() },
                         { "anonymous", m_anonymous } };
        // 保留直接回复的对象。服务端独立解析所属楼层，让同一串里的回复平铺显示。
        if ( m_discussionRoot )
            request["parentId"] =
                m_replyTarget > 0 ? m_replyTarget : m_discussionRoot->m_id;
        sendEntryMutation(GalleryAction::Discuss, std::move(request));
    }

    /// @brief 将独立批注草稿作为时间锚点请求提交，与讨论分页无关。
    /// @pre 已打开有效批注弹窗并确定了写入权利。
    void submitAnnotation()
    {
        const auto& draft = *m_annotationDraft;
        m_annotationError.clear();
        Json request = { { "type",
                           draft.m_id == 0 ? "gallery_add_annotation"
                                           : "gallery_edit_entry" },
                         { "id", m_postId },
                         { "body", draft.m_body.data() },
                         { "timeMs", draft.m_timeMs } };
        // 编辑保留原有匿名状态。切换署名是另一个独立的服务端动作。
        if ( draft.m_id == 0 ) {
            request["anonymous"] = draft.m_anonymous;
        } else {
            request["entryId"] = draft.m_id;
            request["kind"]    = "annotation";
        }
        sendEntryMutation(GalleryAction::Annotate, std::move(request));
    }

    /// @brief 收割现成结果；旧账号返回的私人所有权位不会覆盖当前可见状态。
    /// @details 操作选择由 m_action 固定到该次任务，消费前先验证登录边沿。
    /// 切换帐号不会撤销已经提交的发帖，而只丢弃旧响应并重新加载公开投影。
    /// 不假定错误响应一定含详情对象。未知类型可显示为固定的协议失败。
    /// @warning 窗口可见时每帧以零等待检查，不轮询服务器或等待后台。
    void poll(std::int64_t exhibition)
    {
        if ( !m_job.valid() || m_job.wait_for(std::chrono::seconds{ 0 }) !=
                                   std::future_status::ready )
            return;
        // 只有零等待检查已经得到 ready 才调用 get，关闭页不反向等待工作线程。
        auto result = m_job.get();
        // 结束本轮文件进度。下载成功的后续画布状态由现有项目生命周期接管。
        // 取消也可能发生在文件就绪之后、界面取得结果之前。丢弃这一轮结果，
        // 避免误开项目、清空草稿或把用户的操作显示为连接失败。
        const bool cancelled = m_transferProgress &&
                               m_transferProgress->stopToken().stop_requested();
        // 全部资产命中缓存时任务可能在两帧之间完成。释放进度槽前补收一次，
        // 让后续项目切换阶段也能显示同一份摘要。失效或取消的任务不得回填。
        if ( m_transferProgress && m_action == GalleryAction::OpenExhibition &&
             !cancelled && !m_refreshIdentity )
            m_transferProgress->read(m_transferView, m_chartMetadata);
        m_transferProgress.reset();
        const auto mutationPost = std::exchange(m_mutationPost, 0);
        if ( m_refreshIdentity || cancelled ||
             (mutationPost != 0 && mutationPost != exhibition) ) {
            // 登录身份或者实际画布变更后，旧响应不能清空当前编辑框。
            // 项目切换来自逻辑侧，发生在 UI 导航按钮之外。
            m_refreshIdentity = false;
            return;
        }
        if ( const auto error = str(result.m_response, "error");
             !error.empty() ) {
            // 自动刷新可恢复目录失败，交互任务的错误仍由其对应操作保留。
            // 不能从写请求失败推断帖子已删除，因为服务对权限不足也返回
            // not_found。
            // 只有公开读页才足以判断楼层不存在，通用网络错误继续沿用原快照。
            // 直达回复通知可能发生在主楼删除之后。保留用户返回目录的路径。
            if ( m_action == GalleryAction::Entries && m_discussionRoot &&
                 error == "not_found" )
                m_missingThread = true;
            if ( m_action == GalleryAction::Annotate ||
                 m_action == GalleryAction::AnnotationVisibility ) {
                m_annotationError = error;
            } else {
                (m_action == GalleryAction::Feed ? m_feedError : m_error) =
                    error;
            }
            return;
        }

        // 所有确认响应只在这一处更改页面，子渲染器不会在遍历数组时替换它。
        switch ( m_action ) {
        case GalleryAction::Feed:
            if ( acceptFeed(result.m_response) ) {
                m_top = true;
                // 显式翻页成功后重新计时，避免下一帧重复获取同一页。
                m_nextFeedRefresh = ImGui::GetTime() + FEED_REFRESH_SECONDS;
            } else {
                m_feedError = "invalid_response";
            }
            break;
        case GalleryAction::Detail:
            // 详情是子页面发起评论查询的基线。只接收 ID 与当前选择一致的记录。
            if ( const auto value = result.m_response.find("post");
                 value != result.m_response.end() && value->is_object() ) {
                auto post = readPost(*value);
                if ( post.m_id != m_postId ) {
                    m_error = "invalid_response";
                    break;
                }
                m_post = std::move(post);
                if ( std::exchange(m_wantsOpen, false) )
                    prepareExhibition();
                else if ( m_activeExhibition == m_postId )
                    requestEntries(m_entryCursor);
            } else {
                m_error = "invalid_response";
            }
            break;
        case GalleryAction::Entries:
            if ( !acceptEntries(result.m_response) )
                m_error = "invalid_response";
            break;
        case GalleryAction::ReadMute: {
            // 目录的公共投影不含账号偏好。这里只消费选中行的编号和掩码；
            // 不能走 Detail 的自动下载分支，也不能把浏览中的帖子替换掉。
            // 响应与普通详情共用嵌套结构，不能从顶层读掩码，也无需解析资产。
            // 比对远端编号后再解包，防止意外响应替换当前弹窗中的三项设置。
            const auto post = result.m_response.find("post");
            if ( post != result.m_response.end() && post->is_object() &&
                 integer(*post, "id") == m_mutePost )
                m_notificationMask = readMuteMask(*post);
            // 不接受未携带偏好的旧版详情，避免把缺省位写回为零。
            if ( !m_notificationMask ) m_error = "invalid_response";
            break;
        }
        case GalleryAction::Mute:
            // 静默不改变帖子内容和讨论修订号，无需刷新目录或跳回首楼。
            // 写入回执没有帖子编号。前台串行任务锁定目标，目录排序不参与匹配。
            // 仅更新同一帖的详情副本，不把其他展览的设置带入当前项目。
            if ( const auto mask = readMuteMask(result.m_response) ) {
                m_notificationMask = mask;
                if ( m_post.m_id == m_mutePost ) m_post.m_muteMask = mask;
            } else
                m_error = "invalid_response";
            break;
        case GalleryAction::Likers:
            // 弹层只持有当前一页，翻页不需要保留之前浏览过的头像。
            m_likers.clear();
            m_likersNext = str(result.m_response, "nextCreatorId");
            if ( const auto list = result.m_response.find("likers");
                 list != result.m_response.end() && list->is_array() ) {
                for ( const auto& object : *list ) {
                    const auto id = str(object, "creatorId");
                    if ( id.empty() ) continue;
                    // 回执在本次消费结束时释放，弹层要跨帧持有这些字段。
                    m_likers.push_back(
                        { std::string(id),
                          std::string(str(object, "author")),
                          std::string(str(object, "avatarDigest")) });
                }
            }
            break;
        // 同一任务槽串行处理选谱与发布，完成结果始终属于当前稿件的某次预检。
        // 预检不改变窗口页签，标题和匿名选择仍可继续编辑。
        case GalleryAction::PreparePublish:
            m_publishResources = std::move(result.m_publishResources);
            break;
        case GalleryAction::Publish:
            // 只有服务端确认整份帖子后才清空表单，部分上传不会使输入丢失。
            m_draft = {};
            m_publishResources.reset();
            m_page = GalleryPage::Feed;
            m_top  = true;
            requestFeed(0);
            break;
        // 展览项目的回调不直接修改当前会话注册表，所有切换由逻辑线程执行。
        case GalleryAction::OpenExhibition:
            // 项目控制器通过已有保存确认流程决定何时关闭原有项目。
            // 根目录随入口一并移交，配套资源可以分布在入口谱面之外的目录。
            if ( result.m_projectDirectory &&
                 Logic::ProjectController::instance().requestOpenGalleryProject(
                     result.m_projectChart,
                     result.m_projectDirectory->path(),
                     m_postId) ) {
                // 控制器得到所有权后，即使用户在未保存确认选择取消，也由控制器回收。
                result.m_projectDirectory->release();
                m_waitingExhibition = true;
            } else {
                m_error = "io_error";
            }
            break;
        case GalleryAction::Annotate:
            // 服务器确认是清理输入的唯一提交点。冲突走错误分支而保留正文。
            m_annotationDraft.reset();
            // 批注提交后尽快更新画布及独立批注表，保持讨论的分页与草稿不变。
            m_annotationRefresh = {};
            m_nextMarkerPoll    = 0.0;
            break;
        case GalleryAction::AnnotationVisibility:
            // 只响应当前弹窗发起的一条改名命令。发送中弹窗不能被下一草稿覆盖。
            if ( m_annotationDraft )
                m_annotationDraft->m_anonymous =
                    !m_annotationDraft->m_anonymous;
            // 保留编辑的旧正文基线，避免署名切换后把别的设备更新过的正文直接覆盖。
            m_annotationRefresh = {};
            m_nextMarkerPoll    = 0.0;
            break;
        case GalleryAction::Discuss:
            // 服务确认成功才丢弃草稿。编辑已有楼层不消费待发表正文或附件。
            m_message.fill(0);
            m_commentImages = {};
            m_replyTarget   = 0;
            ++m_messageInputId;
            [[fallthrough]];
        case GalleryAction::EditEntry:
            m_editEntry = 0;
            // 直接定位到本次刚刚发表的条目。旧讨论超过一页时也能确认写入。
            m_jumpEntry = integer(result.m_response, "id");
            // 已显示的页能容纳新楼层时保留上下文。只有还有后页且新楼层在页外，
            // 才从新位置读取，避免每次回复都把原来较短的楼层串切成只剩一行。
            if ( m_jumpEntry > 0 && m_entryNext > 0 && !m_entries.empty() &&
                 m_jumpEntry > m_entries.back().m_id )
                m_entryCursor = m_jumpEntry - 1;
            requestEntries(m_entryCursor);
            break;
        case GalleryAction::DeleteContent:
            acceptDeletion(result.m_response);
            break;
        case GalleryAction::Visibility: requestDetail(); break;
        case GalleryAction::PostVisibility:
            // 发布者名字由更新后的目录投影统一返回。切换回公开也不从缓存推断原署名。
            // 仍使用当前游标，不需要选择该谱面或为确认操作打开项目。
            if ( flag(result.m_response, "updated") )
                requestFeed(m_feedCursor);
            else
                m_error = "invalid_response";
            break;
        }
    }

    /// @brief 以协议分页替换目录，避免在打开较久的窗口中累计无界帖子。
    /// @param response 已完成的 gallery_list 响应。
    /// @return 已更新目录快照时为真；格式无效时保留现有列表。
    /// @details 服务端只传输一页，成功后更新可访问的下一页游标。
    /// 跳过类型错误或缺少身份的单行，避免在不完整行保留虚假按钮。
    /// @warning 只消费一次请求的有界结果，不在普通绘制帧解析网络 JSON。
    bool acceptFeed(const Json& response)
    {
        const auto posts = response.find("posts");
        if ( posts == response.end() || !posts->is_array() ) return false;
        // 所有行的字符串在这里拥有稳定副本。列表重绘不重新格式化用户名或时间。
        m_feed.clear();
        for ( const auto& object : *posts ) {
            if ( !object.is_object() ) continue;
            auto post = readPost(object);
            if ( post.m_id != 0 ) m_feed.push_back(std::move(post));
        }
        m_feedNext   = integer(response, "nextCursor");
        m_feedLoaded = true;
        m_feedError.clear();
        return true;
    }

    /// @brief 当前讨论面板只保存服务端返回的一页和下一条游标。
    /// @param response 当前讨论列表或某楼层串的 gallery_entries 响应。
    /// @details 本次快照尚未写入前不修改原有楼层布局。
    /// 根楼层独立于分页游标，读到较晚的回复时仍能展示讨论上下文。
    /// 服务端投影负责作者匿名状态与归属，客户端仅将字段用于交互。
    /// @return 完整页可用时返回真，网络或格式错误不覆盖已显示内容。
    bool acceptEntries(const Json& response)
    {
        const auto entries = response.find("entries");
        if ( entries == response.end() || !entries->is_array() ) return false;
        if ( m_discussionRoot ) {
            const auto root = response.find("root");
            if ( root == response.end() || !root->is_object() ) return false;
            auto head = readEntry(*root);
            // 服务端应答带根投影；只接纳当前打开的串，避免覆盖上一级讨论快照。
            if ( head.m_id != m_discussionRoot->m_id || head.m_parent != 0 )
                return false;
            // 不沿用旧头像键，避免换图、移除头像或切换匿名后继续显示旧图。
            // 旧服务未返回序号时，只有从已知主楼展开才可沿用上一级标签。
            // 从通知直达时没有这个上下文，不能把任意一楼误认成沙发。
            const auto number = integer(*root, "floor");
            head.m_floor =
                number > 0 ? floorLabel(number) : m_discussionRoot->m_floor;
            m_discussionRoot = std::move(head);
        }
        // 入站数组只有在成功读取后替换，传输失败保留此前可以阅读的条目。
        // 构造完整新页后再交换。后端传输失败、格式不一致或断线不抹掉旧评论。
        // 因为本地头像键也属于展示模型，同一楼层换图时允许单独刷新视觉内容。
        std::vector<Entry> next;
        next.reserve(entries->size());
        for ( const auto& object : *entries ) {
            if ( !object.is_object() ) continue;
            auto entry = readEntry(object);
            if ( entry.m_id == 0 ) continue;
            // 根查询和回复查询的内容均做边界校验，少量畸形行不能进入错误的楼层。
            if ( m_discussionRoot ) {
                if ( entry.m_threadRoot != m_discussionRoot->m_id ||
                     entry.m_id == m_discussionRoot->m_id )
                    continue;
            } else {
                if ( entry.m_parent != 0 ) continue;
                // 兼容没有 floor
                // 字段的服务。仅首屏的有序主楼列表能确定绝对位置。
                // 后续页的游标是全局编号，不能将其直接当作楼层偏移。
                auto number = integer(object, "floor");
                if ( number == 0 && m_entryCursor == 0 )
                    number = static_cast<std::int64_t>(next.size()) + 1;
                entry.m_floor = floorLabel(number);
                // 预览是只读投影。按根校验且限制两条，编辑时改读整条回复。
                // 缩略列表的有界数据同时限制了每帧可见头像请求和布局成本。
                if ( const auto previews = object.find("previews");
                     previews != object.end() && previews->is_array() ) {
                    for ( const auto& preview : *previews ) {
                        if ( !preview.is_object() ) continue;
                        auto reply = readEntry(preview);
                        if ( reply.m_id <= 0 || reply.m_parent <= 0 ||
                             reply.m_threadRoot != entry.m_id )
                            continue;
                        entry.m_previews.push_back(std::move(reply));
                        if ( entry.m_previews.size() == 2 ) break;
                    }
                }
            }
            next.push_back(std::move(entry));
        }
        // 修订可能来自另一标签的写入。已展示内容完全相同时保留当前行，
        // 头像换图等同修订更新则依然可以显示。
        if ( next != m_entries ) m_entries = std::move(next);
        m_entryNext = integer(response, "nextCursor");
        // 与当前分页的一行同读，避免把新修订配给尚未显示的新正文。
        if ( response.contains("revision") )
            m_entryRevision = integer(response, "revision");
        return true;
    }

    /// @brief 账号切换时刷新图标权限与拥有过滤，避免延续上一个账号的显示值。
    /// @param signedIn 组合根报告的当前设备账号会话状态。
    /// @details 从登入到退出任意边沿都要求重新取得所有者标识。
    /// 旧身份操作的完成结果可以安全放弃，无需请求服务器撤销已经完成的写入。
    /// 不同账号读取的公开正文共用规则，展览不会维护额外帐号体系。
    /// @warning 每帧只检查不同的登录边沿，不读取令牌或文件。
    void syncIdentity(bool signedIn)
    {
        if ( signedIn == m_signedIn ) return;
        // 不允许新会话接手上一账号尚未确认的操作。
        m_deletion.reset();
        m_missingThread = false;
        m_signedIn      = signedIn;
        m_reloadMute    = signedIn && m_activeExhibition != 0;
        // 避免换号后打开同一行沿用上一位作者的偏好。
        m_mutePost = 0;
        m_notificationMask.reset();
        // 未发出的选择不能借用下一个登录者的令牌，已发出的任务只持有旧会话。
        // 错误也属于登录会话，不能带到下一位创作者的批注表。
        m_failedAnnotation = 0;
        m_reactions.clear();
        m_reactionJob    = {};
        m_reactionFailed = false;
        // 旧身份的分片传输不再有可操作的界面，主动结束等待。
        if ( m_transferProgress ) m_transferProgress->cancel();
        // 通用登录边沿不能撤销后台事务；返回值仍与被派发时的同一账号绑定。
        // 清除当前列表避免过渡帧错误地展示旧帐号所属的按钮。
        m_refreshIdentity = m_job.valid();
        m_feedRefresh     = {};
        m_feed.clear();
        m_feedError.clear();
        m_feedCursor      = 0;
        m_feedNext        = 0;
        m_feedLoaded      = false;
        m_nextFeedRefresh = 0.0;
        m_post            = {};
        // 账号变化可能改变匿名投影的访问范围，旧身份读取的字段不可复用。
        m_chartMetadata = {};
        m_entryRefresh  = {};
        m_entries.clear();
        // 主评论和回复草稿都属于原会话。登录变更后清除缓存，等待重新获取公开投影。
        m_likers.clear();
        m_likersNext.clear();
        m_discussionRoot.reset();
        m_topLevelMessage.fill(0);
        m_topLevelCommentImages = {};
        m_commentImages         = {};
        // 放大的图片地址来自原讨论；重新登录会从服务端取新的可见条目。
        m_commentImagePreview.clear();
        m_jumpThread  = 0;
        m_entryCursor = 0;
        m_entryNext   = 0;
        m_message.fill(0);
        ++m_messageInputId;
        m_replyTarget = 0;
        m_entryRevision.reset();
        m_editEntry = 0;
        // 登录变化后沿用活动展览，只以新身份刷新所有权与楼层投影。
        // 一个已经打开的展览在账号变化后仍可只读浏览。地址和身份在下一轮查询重取。
        if ( m_activeExhibition != 0 ) {
            // UI 已解绑旧请求，后台工作保有独立的会话快照，可自行结束。
            m_annotationRefresh = {};
            // 表格和画布可以保留公开内容，旧账号的编辑权不能继续被弹窗借用。
            m_annotations.clear();
            m_annotationImageIds.clear();
            m_annotationDraft.reset();
            m_pendingAnnotationTime.reset();
            m_markerRevision.reset();
            m_nextMarkerPoll  = 0.0;
            m_nextEntriesPoll = 0.0;
            return;
        }
        m_page  = GalleryPage::Feed;
        m_draft = {};
        m_publishResources.reset();
        m_jumpEntry = 0;
        m_top       = true;
    }

    /// @brief 获取画布的共享批注数据，与侧栏目前打开的楼层页独立。
    /// @details 背景只在修订变化后读取批注正文。分页修订不相同则留到下一轮，
    /// 以免把同一张画布叠成两个时间点的混合快照。
    /// @warning 每帧检查完成态，最多每两秒派发一次后台查询。
    /// @param id 使用项目控制器发布的活动展览，生效前不会向其他画布发标记。
    /// @note 只传递公开的署名投影和文字，不把账户令牌或项目缓存地址交给渲染层。
    /// 同步批注不进入本地文档的撤销栈，移动可见时间轴只改变渲染坐标。
    void pollCanvasAnnotations(std::int64_t id)
    {
        if ( m_annotationRefresh.valid() ) {
            if ( m_annotationRefresh.wait_for(std::chrono::seconds{ 0 }) !=
                 std::future_status::ready )
                return;
            // 旧会话结果在状态切换时放弃；这里只消费仍属于这个项目的任务快照。
            const auto reply = m_annotationRefresh.get();
            // 只有帖子修订接口能区分撤展和临时网络故障。撤展不关闭用户已下载的谱面，
            // 但需要注销远端标记，否则本地仍会出现可交互的过期批注。
            if ( str(reply, "error") == "not_found" ) {
                // 后台读页可能在撤展之前已完成，先解除其结果槽再注销可见标记。
                // 只处理当前活动帖的快照，不能清空其他展览尚未确认的反应队列。
                m_missingPost  = true;
                m_entryRefresh = {};
                m_deletion.reset();
                // 收起大图预览，阻止缓存纹理脱离已经失效的正文继续显示。
                // 批注草稿仍可阅读和复制，但不能再尝试向已撤下的展览提交。
                m_commentImagePreview.clear();
                m_pendingAnnotationTime.reset();
                m_annotations.clear();
                m_annotationImageIds.clear();
                // 空快照在逻辑线程清除连线和锚点，不与正在渲染的表格共享容器。
                // 必须附带原帖编号，以免清空切换中的下一份画布。
                Event::GalleryAnnotationSnapshotEvent empty;
                empty.m_postId = id;
                Event::EventBus::instance().publish(empty);
                return;
            }
            if ( const auto entries = reply.find("entries");
                 entries != reply.end() && entries->is_array() ) {
                Event::GalleryAnnotationSnapshotEvent snapshot;
                snapshot.m_postId = id;
                // 只为完成的快照分配空间，正常绘制帧不会重复解析正文。
                snapshot.m_annotations.reserve(entries->size());
                m_annotations.clear();
                m_annotationImageIds.clear();
                m_annotations.reserve(entries->size());
                for ( const auto& object : *entries ) {
                    auto entry = readEntry(object);
                    if ( entry.m_id == 0 ) continue;
                    // Markdown
                    // 只接收当前已发表的附件编号，原正文留作无损编辑基线。
                    // 由批注的现有布局统一绘制附件，表格和连线详情可共享缓存。
                    auto content = entry.m_body;
                    for ( const auto& id : entry.m_imageIds ) {
                        m_annotationImageIds.insert(id);
                        fmt::format_to(std::back_inserter(content),
                                       "\n\n![]({}{})",
                                       ANNOTATION_IMAGE_PREFIX,
                                       id);
                    }
                    snapshot.m_annotations.push_back(
                        { entry.m_id,
                          static_cast<std::int64_t>(
                              std::lround(entry.m_timeMs)),
                          entry.m_author,
                          std::move(content),
                          entry.m_own });
                    // 保留真实的浮点位置与正文作编辑基线。画布标记采用毫秒整数，
                    // 但用它判断并发修改会误认尾数差异或覆盖另一设备的更新。
                    m_annotations.push_back(std::move(entry));
                }
                // 空列表同样发布，以清掉画布中上一版的标记。先确认已应用再更新修订。
                Event::EventBus::instance().publish(snapshot);
                m_markerRevision = integer(reply, "revision");
            }
        }

        const double now = ImGui::GetTime();
        if ( now < m_nextMarkerPoll ) return;
        m_nextMarkerPoll = now + 2.0;
        // 请求带登录身份只用于标记自己的条目；匿名作者字段仍由服务端统一投影。
        auto  session = m_manager->creatorGallerySession();
        auto* pool    = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !session || !pool ) return;
        m_annotationRefresh = pool->enqueue(
            [session = std::move(*session), id, previous = m_markerRevision]() {
                const auto state = Network::requestGallery(
                    session,
                    { { "type", "gallery_entry_revision" }, { "id", id } });
                // 单页内容缺失不代表整帖撤下，只有本次独立查询允许转交不存在状态。
                if ( !state.contains("revision") ) return state;
                // 快路径只请求版本。固定谱面长时间打开，不重复获取不变的批注正文。
                const auto revision = integer(state, "revision");
                if ( previous == revision ) return Json{};
                // 从同一修订逐页访问；评论有独立分页，不参与画布标记快照。
                Json         entries = Json::array();
                std::int64_t cursor  = 0;
                // 游标必须单调增加，既能完整加载长期活跃的谱面，也避免异常分页死循环。
                for ( ;; ) {
                    auto reply =
                        Network::requestGallery(session,
                                                { { "type", "gallery_entries" },
                                                  { "id", id },
                                                  { "kind", "annotation" },
                                                  { "cursor", cursor } });
                    auto batch = reply.find("entries");
                    // 任一分页失败保留画布已有标记。后续再从同一版本完整刷新。
                    if ( batch == reply.end() || !batch->is_array() ||
                         integer(reply, "revision") != revision )
                        return Json{};
                    for ( auto& entry : *batch )
                        entries.push_back(std::move(entry));
                    const auto next = integer(reply, "nextCursor");
                    if ( next <= cursor ) break;
                    cursor = next;
                }
                return Json{ { "entries", std::move(entries) },
                             { "revision", revision } };
            });
    }

    /// @brief 在项目控制器确认打开后启用讨论，关闭画布后返回目录。
    /// @note 消息分两步导航，先等目标项目就绪，再由讨论区或批注表消费。
    /// 同一谱面中的批注编号与主楼游标不可互换，零主楼不会发起翻页。
    /// @warning 只读取活动项目 ID 的发布值，不等文件或网络线程。
    /// @param id 正在编辑器画布内浏览的展览编号，零也可能表示切换中的短空档。
    /// @details 清理项目级查询与草稿的边界是项目确认事件，而不是列表中的点击。
    void syncExhibition(std::int64_t id)
    {
        if ( id != m_activeExhibition ) {
            // 新画布与旧确认窗的归属无关，撤销未交付的操作。
            m_deletion.reset();
            const bool projectHandoff = m_waitingExhibition;
            m_missingPost             = false;
            m_missingThread           = false;
            m_activeExhibition        = id;
            m_failedAnnotation        = 0;
            m_reactionFailed          = false;
            m_annotationRefresh       = {};
            m_entryRefresh            = {};
            // 表格和画布可以保留公开内容，旧账号的编辑权不能继续被弹窗借用。
            m_annotations.clear();
            m_annotationImageIds.clear();
            m_annotationDraft.reset();
            m_pendingAnnotationTime.reset();
            // 帖切换时关闭放大图，避免旧图覆盖新画布的交互区域。
            m_commentImagePreview.clear();
            m_markerRevision.reset();
            m_nextMarkerPoll = 0.0;
            // 更新已应用的画布标识时一起注销旧批注源，防止孤立返回黏到下一张谱面。
            if ( id == 0 ) {
                // 投影切换可以先报告原项目关闭。保留同一帖的讨论目标，
                // 等新的临时项目接管，再为真正的新画布取回批注。
                if ( !projectHandoff ) {
                    m_page   = GalleryPage::Feed;
                    m_postId = 0;
                    m_top    = true;
                    m_discussionRoot.reset();
                    m_commentImages         = {};
                    m_topLevelCommentImages = {};
                    m_message.fill(0);
                    m_topLevelMessage.fill(0);
                    m_editEntry   = 0;
                    m_replyTarget = 0;
                    ++m_messageInputId;
                    m_jumpThread = 0;
                }
            } else if ( id == m_postId ) {
                m_waitingExhibition = false;
                m_nextEntriesPoll   = 0.0;
            }
        }
        if ( id == 0 || id != m_postId ) return;
        // 已撤下的帖子不会重用编号。保持当前文件可读，不再持续查询已失效的目录。
        if ( m_missingPost ) return;
        pollCanvasAnnotations(id);
        // 本轮可能刚收到整帖消失的回执，后续导航和表单不能再打开失效目标。
        // 单独删除主楼则不应阻止同帖的批注操作或从收件箱进入其他讨论。
        if ( m_missingPost ) return;
        // 显式分页或写入优先消费，后台讨论快照不能抢占该次状态转换。
        if ( m_job.valid() ) return;
        // 访客在展览中登录后，之前的投影已失效。只为这次身份切换补取详情，
        // 不让没有新静默字段的旧服务进入连续重试，也不重新发起项目切换。
        if ( std::exchange(m_reloadMute, false) && m_signedIn &&
             m_post.m_id == 0 ) {
            m_wantsOpen = false;
            requestDetail();
            return;
        }
        if ( m_messageJump && m_messageJump->m_post == id ) {
            // 读到项目实际就绪之后才消费消息目标。请求指定主楼和评论前一 ID，
            // 故即使目标不在最早一页，也能从第一条结果定位精确楼层。
            const auto target = *m_messageJump;
            m_messageJump.reset();
            // 批注与评论共享条目编号，但批注没有讨论主楼。
            // 让表格等待匹配的逻辑快照，不向评论接口发送伪造的楼层游标。
            if ( target.m_thread == 0 ) {
                m_manager->revealGalleryAnnotation(id, target.m_entry);
                return;
            }
            // 消息目标取代旧串；新目标独立查询，旧串的失效不能遮住新内容。
            m_missingThread                 = false;
            m_discussionRoot.emplace().m_id = target.m_thread;
            m_entries.clear();
            m_entryRevision.reset();
            m_entryNext             = 0;
            m_jumpEntry             = target.m_entry;
            m_resetDiscussionScroll = true;
            m_manager->revealGalleryDiscussion();
            requestEntries(
                target.m_entry == target.m_thread ? 0 : target.m_entry - 1);
            return;
        }
        // 显式请求在批注快照消费后处理。新建与编辑都不等待一次讨论刷新。
        // 评论异步刷新使用独立槽，批注输入不会让它复用错误的筛选或游标。
        // 活动帖子已确认且快照请求没有阻塞。存在交互命令时则在下一帧继续等待，
        // 这样用户正在提交的评论不会丢失其确认状态。
        if ( m_pendingAnnotationTime ) openAnnotationDraft();
        // 失效串保留输入到用户主动返回为止，不轮询一个不可能重新出现的根编号。
        if ( !m_missingThread ) updateEntryRefresh();
    }

    /// @brief 从最近确认的批注快照创建独立草稿，不修改讨论的选中行。
    /// @warning 单次用户输入处理。只查找现有的缓存，不同步请求服务器。
    void openAnnotationDraft()
    {
        // 每个选择只消费一次，重复帧不会重设用户已经修改的草稿。
        const auto time = *m_pendingAnnotationTime;
        m_pendingAnnotationTime.reset();
        const auto id = std::exchange(m_pendingAnnotationId, 0);
        // 已经打开的批注有独立正文。连续点击不覆盖它，也不隐式提交当前编辑。
        if ( m_annotationDraft ) return;

        auto& draft = m_annotationDraft.emplace();
        draft.m_id  = id;
        draft.m_timeMs =
            std::clamp(static_cast<double>(time), 0.0, MAX_TIME_MS);
        m_annotationError.clear();
        m_openAnnotationPopup = true;
        // 访客可以定位条目，但不能发起写入。用弹窗反馈动作而不是切去讨论。
        if ( !m_signedIn ) {
            m_annotationError = "unauthorized";
            return;
        }
        if ( id == 0 ) return;

        // 画布事件或表格行允许按编号发起编辑。权限以最近的共享快照为准，
        // 真正写入时服务端仍会核对会话、批注归属与修订。
        // 使用同一页签收到的完整批注快照，跨设备删帖后可能已没有这个编号。
        // 找不到选中项不降级为新增，避免用户保存时意外创建另一条批注。
        const auto found = std::ranges::find(m_annotations, id, &Entry::m_id);
        if ( found == m_annotations.end() || !found->m_own ) {
            m_annotationError = "not_found";
            return;
        }
        // 编号与偏移相互独立。同一毫秒可以有多条批注，按用户选择的 ID 编辑。
        draft.m_timeMs             = found->m_timeMs;
        draft.m_originalTime       = found->m_timeMs;
        draft.m_originalBody       = found->m_body;
        draft.m_revision           = m_markerRevision;
        draft.m_anonymous          = found->m_anonymous;
        draft.m_hasPublishedImages = !found->m_imageIds.empty();
        // 输入容量由请求限制确定。默认初始化保留结尾零字节，旧记录截断不越界。
        std::copy_n(found->m_body.data(),
                    std::min(found->m_body.size(), draft.m_body.size() - 1),
                    draft.m_body.data());
    }

    /// @brief 在画布或批注表旁打开单独的批注表单。
    /// @details
    /// 纯讨论侧栏可同时保留尚未提交的评论。异步确认成功后只关闭此弹窗。
    /// @warning 每帧只绘制本地字段，写入继续通过展览文件任务执行。
    void drawAnnotationEditor(bool zh)
    {
        const char* popup =
            label(zh,
                  "展览批注###GalleryAnnotationEditor",
                  "Exhibition annotation###GalleryAnnotationEditor");
        const bool opening = std::exchange(m_openAnnotationPopup, false) &&
                             m_annotationDraft.has_value();
        // 只在创建草稿时公开弹窗；网络更新和切换表格筛选均不会重新抢焦点。
        if ( opening ) ImGui::OpenPopup(popup);
        if ( !ImGui::BeginPopupModal(
                 popup, nullptr, ImGuiWindowFlags_AlwaysAutoResize) )
            return;
        if ( !m_annotationDraft ) {
            // 离开展览、切换身份或提交成功都使旧草稿失效。
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }

        // 读到有效基线才允许编辑旧条目。如果在点击后失去权限，只留关闭入口。
        auto&       draft   = *m_annotationDraft;
        const float width   = ImGui::GetFontSize() * 28.0F;
        const bool writable = !m_missingPost && m_signedIn &&
                              (draft.m_id == 0 || draft.m_revision.has_value());
        ImGui::BeginDisabled(!writable || m_job.valid());
        ImGui::SetNextItemWidth(width);
        if ( ImGui::InputDouble(label(zh, "位置（毫秒）", "Time (ms)"),
                                &draft.m_timeMs,
                                0,
                                0,
                                "%.3f") ) {
            // 与服务端的时间域一致，用户从键盘输入的特殊浮点不进入请求。
            draft.m_timeMs = std::isfinite(draft.m_timeMs)
                                 ? std::clamp(draft.m_timeMs, 0.0, MAX_TIME_MS)
                                 : 0.0;
        }
        pollImagePastes(draft.m_images);
        const float imageSide =
            imageDraftSide(width, draft.m_images.m_slots.size());
        const float textHeight = ImGui::GetTextLineHeightWithSpacing() * 5.0F;
        {
            // 背景跨越左上预览和下方的文本控件，粘贴不会创建新的焦点目标。
            const MessageInputFrame frame(
                width, textHeight + imageDraftHeight(imageSide));
            drawImageDrafts(draft.m_images, imageSide, zh);
            // 只在首次打开时聚焦正文，焦点请求须排在缩略图和移除按钮之后。
            if ( opening && writable ) ImGui::SetKeyboardFocusHere();
            // 现有批注只允许修改正文和时间，源附件仍由服务端保留。
            // 新批注允许直接粘贴，位置输入与其他弹窗继续读取普通剪贴板。
            ImagePasteScope paste(writable && draft.m_id == 0 &&
                                  !m_job.valid());
            Graphic::emojiInputTextMultiline("##GalleryAnnotationBody",
                                             draft.m_body.data(),
                                             draft.m_body.size(),
                                             { width, textHeight });
            if ( auto image = paste.take() )
                enqueueImagePaste(draft.m_images, std::move(*image));
        }
        // 新附图跟随这条批注提交，讨论草稿和已发表图片的引用不会被收回。
        if ( draft.m_id == 0 ) {
            FeedbackCheckbox(label(zh, "匿名", "Anonymous"),
                             &draft.m_anonymous);
        } else if ( FeedbackButton(draft.m_anonymous
                                       ? label(zh, "改为公开", "Show name")
                                       : label(zh, "改为匿名", "Hide name")) ) {
            setAnonymous(draft.m_id, !draft.m_anonymous, true);
        }
        ImGui::EndDisabled();
        // 讨论提交和批注提交共用网络队列，错误始终回到发起操作的输入区。
        if ( !m_annotationError.empty() )
            wrapped(errorMessage(m_annotationError, zh));
        if ( draft.m_images.m_error )
            wrapped(errorMessage(draft.m_images.m_error, zh));
        // 等待确认期间不允许取消后再发同一操作。上传失败后重新启用按钮并保留正文。
        ImGui::BeginDisabled(m_job.valid() || m_dialogPending);
        const float actionsStart = ImGui::GetCursorPosX();
        const bool  cancel       = FeedbackButton(label(zh, "取消", "Cancel"));
        const char* save         = label(zh, "保存批注", "Save annotation");
        ImGui::SameLine();
        // 自动调整大小的弹窗与正文右侧对齐，同时给左侧的取消按钮留足空间。
        ImGui::SetCursorPosX(
            std::max(ImGui::GetCursorPosX(),
                     actionsStart + width - discussionButtonWidth(save)));
        ImGui::BeginDisabled(!writable || draft.m_images.pending() ||
                             (draft.m_body.front() == 0 &&
                              draft.m_images.m_slots.empty() &&
                              !draft.m_hasPublishedImages));
        if ( FeedbackButton(save) ) submitAnnotation();
        ImGui::EndDisabled();
        if ( cancel ) {
            // 手工取消只丢弃这一条本地草稿，画布与独立表格当前数据保留。
            m_annotationDraft.reset();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::EndPopup();
    }

    /// @brief 重算当前稿件的配套资源并替换过期的预检结果。
    /// @warning 只在选择或移除文件时调用；谱面读取和路径探测由文件线程执行。
    /// @details
    /// 界面不保留上次成功结果作为发布资格。如果新检查失败或没有线程池，
    /// 表单仍保留文件选择及标题，仅会显示错误。第二张谱面不能借用第一张的检查结果。
    void refreshPublishResources()
    {
        m_publishResources.reset();
        if ( m_draft.m_chart.empty() ) return;
        enqueue(GalleryAction::PreparePublish,
                [draft = m_draft] { return inspectPublishDraft(draft); });
    }

    /// @brief 两种入口共用选谱流程，旧谱面的补选音轨不会带进新谱面。
    /// @param project 只有选中项目里的谱面时才使用对应资源索引。
    /// @param path 已经由两种入口确定的本机谱面路径。
    /// @note
    /// 文件线程只读快照，不绑定活动会话。项目后来关闭时，待选资源仍可正常预检。
    void setPublishChart(Fs::path path, std::shared_ptr<const Project> project)
    {
        // 换谱后重新检查引用，不沿用可能属于上一张谱面的手工附件。
        if ( path != m_draft.m_chart ) m_draft.m_resources.clear();
        m_draft.m_chart   = std::move(path);
        m_draft.m_project = std::move(project);
        m_draft.m_mainAudio.clear();
        refreshPublishResources();
    }

    /// @brief 启动平台文件选择器，只有用户确认才更改表单。
    /// @param kind 本次请求填充谱面、封面或配套文件。
    /// @details 过滤扩展名仅限引导选择，需要时对实际返回路径再次检查。
    /// 授权结果在 UI 帧执行。弱生命周期记号仅保护销毁后的回调。
    /// 同时只允许一个对话框，移动系统不会收到竞争的保存与读取操作。
    /// @warning 用户触发的低频操作；桌面原生对话框可暂时阻塞输入。
    void chooseAttachment(Attachment kind)
    {
        static constexpr nfdu8filteritem_t CHARTS{
            "Beatmaps", "mmm,mc,imd,osu,bms,bme,bml,pms"
        };
        static constexpr nfdu8filteritem_t COVERS{ "Images", "png,jpg,jpeg" };
        // 主音轨过滤与项目资源登记一致。过滤仅简化选择，实际文件仍需通过预检。
        static constexpr nfdu8filteritem_t AUDIO{
            "Audio", "mp3,ogg,wav,flac,opus,aac,m4a"
        };
        const auto* filter = kind == Attachment::Chart       ? &CHARTS
                             : kind == Attachment::Cover     ? &COVERS
                             : kind == Attachment::MainAudio ? &AUDIO
                                                             : nullptr;
        // 相邻附件的默认目录沿用已选择谱面的父目录，不会扫描兄弟文件。
        const auto from = Config::pathToUtf8(m_draft.m_chart.parent_path());
        m_dialogPending = true;
        PlayPopupOpenFeedback();
        NativeFileDialog::openFileAsync(
            filter,
            filter ? 1 : 0,
            from.empty() ? nullptr : from.c_str(),
            [this, kind, alive = std::weak_ptr<const int>(m_dialogLifetime)](
                nfdresult_t result, const std::string& selected) {
                // 移动平台的确认可能晚于窗口关闭；结果只在同一 UI
                // 线程有序消费。
                if ( alive.expired() ) return;
                m_dialogPending = false;
                if ( result == NFD_ERROR ) m_error = "file_dialog";
                if ( result != NFD_OKAY || selected.empty() ) return;
                auto path = Config::utf8ToPath(selected);
                m_error.clear();
                // 主谱面与封面替换自有的单项槽。配套资产重复选择没有副作用。
                if ( kind == Attachment::Chart ) {
                    if ( !chartExtension(extension(path)) ) {
                        m_error = "unsupported_chart";
                        return;
                    }
                    // 文件入口用谱面目录作基准，避免借用当前项目中同名但无关的附件。
                    setPublishChart(std::move(path), {});
                } else if ( kind == Attachment::MainAudio ) {
                    // 补选保存本机来源，不直接把文件名写入谱面。预检决定是否能补齐引用。
                    m_draft.m_mainAudio = std::move(path);
                    refreshPublishResources();
                } else if ( kind == Attachment::Cover ) {
                    std::erase(m_draft.m_resources, path);
                    m_draft.m_cover = std::move(path);
                } else if ( path != m_draft.m_chart &&
                            path != m_draft.m_cover &&
                            m_draft.m_resources.size() < MAX_COMPANION_FILES &&
                            std::ranges::find(m_draft.m_resources, path) ==
                                m_draft.m_resources.end() ) {
                    m_draft.m_resources.push_back(std::move(path));
                    refreshPublishResources();
                }
            });
    }

    /// @brief 为接收粘贴的草稿登记一个有界后台预检任务。
    /// @details 先占一个槽，连续粘贴的完成顺序不会改变最终附件顺序。
    /// @warning 只在原生输入控件接到图片后调用；不读取文件或解码。
    static void enqueueImagePaste(GalleryImageDrafts& drafts,
                                  ClipboardImage      image)
    {
        // 未完成的槽也计入四张上限，否则并发粘贴可能绕过单条限制。
        if ( drafts.m_slots.size() >= MAX_COMMENT_IMAGES ) {
            drafts.m_error = "image_limit";
            return;
        }
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool ) {
            drafts.m_error = "worker_unavailable";
            return;
        }
        // 工作线程只持有这次原生快照。关闭草稿、换帖或删除该槽无需等待。
        auto future = pool->enqueue([input = std::move(image)]() mutable {
            auto source = std::move(input).read(COMMENT_IMAGE_FILE_LIMIT);
            return prepareCommentImage(source);
        });
        if ( !future.valid() ) {
            // 线程池在关停时可拒绝请求，不添加永远无法完成的占位。
            drafts.m_error = "worker_unavailable";
            return;
        }
        drafts.m_slots.push_back(
            { drafts.m_nextSlot++, std::move(future), {} });
        drafts.m_error = nullptr;
    }

    /// @brief 消费已经完成的剪贴板预检并回收失败的槽。
    /// @warning 每帧遍历最多四个槽，只有 ready 时才读取结果。
    static void pollImagePastes(GalleryImageDrafts& drafts)
    {
        std::erase_if(drafts.m_slots, [&drafts](GalleryImageSlot& slot) {
            // 已经拥有数据的槽没有 future。尚未就绪的槽保留位置，下帧再查。
            if ( !slot.m_future.valid() ||
                 slot.m_future.wait_for(std::chrono::seconds{ 0 }) !=
                     std::future_status::ready )
                return false;
            slot.m_image = slot.m_future.get();
            if ( slot.m_image ) return false;
            // 失败不会影响其他预览或正文。释放该槽供后续有效的粘贴使用。
            drafts.m_error = "invalid_image";
            return true;
        });
    }

    /// @brief 按附件数和有效栏宽测量同一预览行中的每张方形画布。
    /// @warning 每帧只用字体度量和本地草稿计数，不访问图像内容。
    static float imageDraftSide(float width, std::size_t count)
    {
        if ( count == 0 ) return 0.0F;
        const auto gap = ImGui::GetStyle().ItemSpacing.x;
        // 单行伸缩给下方发送按钮留出空间，宽屏也限制缩略图的最大边长。
        const auto tiles = static_cast<float>(count);
        return std::clamp((width - gap * (tiles - 1.0F)) / tiles,
                          1.0F,
                          ImGui::GetFontSize() * 5.0F);
    }

    /// @brief 输入区增加一行预览时，预留缩略图和到正文的间距。
    /// @details 讨论列表测量和共同背景使用此高度，避免贴图后盖住底部按钮。
    /// @warning 仅计算正边长和当前样式，草稿没有附件时不增加高度。
    static float imageDraftHeight(float side)
    {
        return side > 0.0F ? side + ImGui::GetStyle().ItemSpacing.y : 0.0F;
    }

    /// @brief 预览排列在输入框左上方，各自的移除按钮覆盖对应的右上角。
    /// @warning 每帧只借用已预检字节，使用共享缓存显示动画，不等待纹理。
    void drawImageDrafts(GalleryImageDrafts& drafts, float side, bool zh)
    {
        // 附件占位和缩略图都复用相同的画布，由调用方按其容器宽度传入边长。
        for ( auto it = drafts.m_slots.begin(); it != drafts.m_slots.end();
              ++it ) {
            if ( it != drafts.m_slots.begin() ) ImGui::SameLine();
            ImGui::PushID(it->m_id);
            if ( const auto* image = it->m_image.get() )
                drawClipboardPreview(
                    m_manager, image->m_key, image->m_bytes, side, side);
            else
                // 空预览保留缩略图空间，让解码耗时不改变按钮位置。
                drawClipboardPreview(m_manager, {}, {}, side, side);

            // 覆盖控件直接使用上一项矩形，缩略图始终决定该行的高度。
            const bool remove =
                removePreviewButton(label(zh, "移除图片", "Remove image"));
            ImGui::PopID();
            if ( remove ) {
                // 不触碰已发表附件。即使预检仍在后台，这个槽也不会再被写入。
                drafts.m_slots.erase(it);
                drafts.m_error = nullptr;
                break;
            }
        }
    }

    /// @brief 单个图像任务的交付物，随 future 一起移交给界面线程。
    /// @details 好友列表只给公开账号标识，下载完成后才知道具体头像摘要。
    /// 把摘要和像素一起返回，避免依赖列表当前位置或引用后台执行期间可变的行。
    struct DecodedImage {
        /// @brief 已解码的图集或静态图像，空像素表示没有可上传的纹理。
        MarkdownImagePixels m_pixels;
        /// @brief 仅在按账号解析公开头像时使用，其他任务沿用排队时的键。
        std::string m_resolvedDigest;
    };

    /// @brief 联系人标识到当前头像内容的短期索引，不拥有 GPU 资源。
    /// @details 好友列表按在线状态定期刷新，资料下载不应与心跳等频。
    /// 离开可见区域后不安排后台刷新，重新出现时才检查上次解析结果。
    struct AvatarVersion {
        /// @brief 内容摘要指向现有头像缓存；空串表示本次没有取得可用的图片。
        std::string m_digest;
        /// @brief 使用界面单调时钟，系统校时不应导致整批头像同时失效。
        double m_refreshAt = 0.0;
    };

    /// @brief 只为当前页中已提交到 ImGui 的封面或评论图片启动工作。
    /// @param id 已公开的资产 ID。旧服务和正文附件继续以它作为纹理键。
    /// @param digest 新版目录随帖子提供的摘要，可跨帖共用同一张封面。
    /// @param outputSide 此用途的预览最长边。
    /// 资产 ID 标识不可变的文件，不用单独下载一份大图。
    /// 颜色像素不附带会话令牌，短暂断线后仍按已有占位回退规则处理。
    /// @details 请求不携带账号令牌。封面位图缓存没有管理权限或作者数据。
    /// 后台下载只保留划定的一个任务，降低展开大列表时的连接与解码开销。
    /// @warning 每帧普通路径只查缓存。最多一个在途解码，远端失败不会高频重试。
    void queueCover(const std::string& id, int outputSide,
                    const std::string& digest = {})
    {
        // 同一个封面同一时间只有一条解码路径，避免快速切换页面时重复占用网络。
        // 已完成而尚未上传的像素同样占用该资源槽，以保留原来的关联键。
        if ( id.empty() || m_coverJob.valid() || m_pendingCover ) return;
        const auto& key      = digest.empty() ? id : digest;
        const auto  previous = m_textures.find(key);
        if ( previous != m_textures.end() ) {
            if ( previous->second.m_texture ||
                 ImGui::GetTime() < previous->second.m_retryAt )
                return;
            // 短暂错误不能让旧帖永久丢失封面。只有空占位能在绘制阶段回收。
            m_textures.erase(previous);
        }
        auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !pool ) return;
        auto snapshot = m_manager->creatorGallerySession();
        if ( !snapshot ) return;
        // 始终使用公共封面下载。目录刷新或登出不会让旧封面泄露持有者资料。
        snapshot->m_token.clear();
        m_imageIsAvatar = false;
        m_coverId       = key;
        m_coverJob      = pool->enqueue(
            [id, digest, outputSide, snapshot = std::move(*snapshot)] {
                // 封面的资产键在列表里已知，无需通过账号索引重新解析。
                return DecodedImage{
                    readCover(snapshot, id, outputSide, digest), {}
                };
            });
    }

    /// @brief 绘制阶段只借用缓存项，不转移图形资源所有权。
    struct Texture;

    /// @brief 根据可见身份查找头像，缺少数据时向共享工作槽提交一次请求。
    /// @param post 发帖来源。零只代表独立公开资料，不代表任意帖子。
    /// @param entry 讨论楼层，用于让服务端重新检查署名可见性。
    /// @param creatorId 关系接口或公开署名提供的账号标识，不接受显示名。
    /// @param digest 投影明确指定的版本，非空时始终优先，不能被账号索引覆盖。
    /// @return 当前绘制可借用的纹理，空指针要求调用者绘制同尺寸的占位。
    /// @warning 每个可见署名每帧调用。只做内存查找与非阻塞排队，
    /// 不允许在这里解码图像，也不能持有跨帧的纹理地址。
    const Texture* visibleAvatar(std::int64_t post, std::int64_t entry,
                                 const std::string& creatorId,
                                 const std::string& digest)
    {
        // 标识来自服务端生成的十六进制随机数。缺少有效标识时不尝试猜测，
        // 尤其不能用匿名讨论中显示的文本反查账户资料。
        const auto* key     = &digest;
        bool        refresh = false;
        if ( digest.empty() ) {
            // 展览条目撤销头像后仍可能保留跳转链接，这时不得走公开查询。
            if ( post != 0 || entry != 0 || creatorId.size() != 32 ||
                 creatorId.find_first_not_of("0123456789abcdef") !=
                     std::string::npos )
                return nullptr;
            // 联系人列表会因在线情况重排。版本索引以身份为键而非依赖行号，
            // 好友申请转为正式好友的那一帧也可以直接沿用已经解析的内容。
            const auto known = m_avatarVersions.find(creatorId);
            if ( known != m_avatarVersions.end() ) {
                key     = &known->second.m_digest;
                refresh = ImGui::GetTime() >= known->second.m_refreshAt;
                // 无图与临时失败只占索引项，避免挤占 GPU 缓存容量。
                if ( key->empty() && !refresh ) return nullptr;
            }
        }

        // 内容摘要与账号版本索引独立淘汰。即使索引仍然有效，
        // 也要允许刚被显存预算清退的头像从可见行重新加载。
        if ( !key->empty() ) {
            const auto image = m_avatarTextures.find(*key);
            if ( image != m_avatarTextures.end() ) {
                if ( image->second.m_texture ) {
                    // 版本过期只触发后台刷新，下一张图上传前仍可借用当前纹理。
                    // 空摘要查询不会从纹理表删除任何对象，下方地址继续有效。
                    if ( refresh )
                        queueCreatorAvatar(post, entry, digest, creatorId);
                    image->second.m_used = ++m_imageUse;
                    return &image->second;
                }
                // 上传或分配失败的空槽按自己的时钟退避，避免连续重试。
                if ( ImGui::GetTime() < image->second.m_retryAt )
                    return nullptr;
            }
        }
        // 下载槽忙时保持占位，后续可见帧重试。不可见的项目不保留排队任务。
        // 好友头像的纹理淘汰不代表版本过期。有效期内继续传入已知摘要，
        // 在磁盘层复用同一版本；只有过期后才重新请求账号投影。
        queueCreatorAvatar(post, entry, refresh ? digest : *key, creatorId);
        return nullptr;
    }

    /// @brief 为可见的实名署名排队下载头像，复用封面的后台解码槽。
    /// @pre 已由 visibleAvatar 确认内容键没有在用纹理，或仅刷新账号索引。
    /// @param post 所属展览，列表可能不同于当前已加载讨论的展览。
    /// @param id 楼层标识。零时请求展览发布者。
    /// @param digest 来自当前公开投影的图像摘要。只有独立身份允许缺省。
    /// @param creatorId 未关联展览楼层的好友或点赞者使用公开账户入口。
    /// @details 两种路径最终都按不可变摘要复用纹理。缺摘要时先用账号标识
    /// 关联本次在途请求，等校验完成后再替换成实际图像的摘要。
    /// 账号标识永远不直接作为纹理键，避免用户换头像后复用过期的图像。
    /// @note 楼层必须经过展览可见性验证，不能降级为按账号直接下载。
    /// @warning 普通帧只查有限内存缓存；下载、校验和解码在后台完成。
    void queueCreatorAvatar(std::int64_t post, std::int64_t id,
                            const std::string& digest,
                            const std::string& creatorId)
    {
        if ( m_coverJob.valid() || m_pendingCover ) return;
        // 仅在抢到空闲下载槽之后回收失败占位。绘制阶段不可释放在用纹理。
        // 公开账号首次查图没有摘要，占位与重试都归账号索引管理。
        if ( !digest.empty() ) {
            const auto old = m_avatarTextures.find(digest);
            if ( old != m_avatarTextures.end() ) {
                if ( old->second.m_texture ) return;
                m_avatarTextures.erase(old);
            }
        }
        auto  snapshot = m_manager->creatorGallerySession();
        auto* pool     = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !snapshot || !pool ) return;
        snapshot->m_token.clear();
        // 同一个槽位还在给列表封面服务，标记结果类型后才能提交纹理。
        // 保留旧图的地方只以公开摘要取用，旧图即使到达也不能给匿名楼层匹配。
        // 头像接口仅访问公开信息，缓存任务不持有登录令牌。
        // 账号切换也不改变已在途的公开读取语义。
        m_imageIsAvatar   = true;
        m_coverId         = digest.empty() ? creatorId : digest;
        m_resolvingAvatar = digest.empty();
        // 异步只持有公开 ID、摘要和端点。匿名切换后的请求由服务端拒绝。
        m_coverJob = pool->enqueue(
            [snapshot = std::move(*snapshot), post, id, digest, creatorId] {
                // 只发起一次公开资料请求，在同一份响应上验证身份、摘要和字节。
                // 若只取摘要再下载图像，不仅耗费两倍传输，还可能遇到中途换图。
                DecodedImage result;
                const auto   png =
                    post > 0 ? Network::readGalleryEntryAvatar(
                                   snapshot, post, id, digest)
                             : Network::readPublicCreatorAvatar(
                                   snapshot,
                                   creatorId,
                                   digest,
                                   digest.empty() ? &result.m_resolvedDigest
                                                  : nullptr);
                // 后台任务不借用视图的版本表。此处即使列表已关闭，结果仍是
                // 独立的公开图像；不会持有被好友列表刷新所释放的内容。
                // 账号已经把上传图片重采样为小图，异常尺寸不能占用讨论纹理槽。
                result.m_pixels = staticMedia(decodeGalleryImage(png, 256));
                return result;
            });
    }

    /// @brief 将 Markdown 图片地址限定在当前展览已发布的批注附件中。
    /// @param destination 批注 Markdown
    /// 中的图片目标，不解释本机路径或任意网址。
    /// @return 已加载的当前帧、加载占位或不可用状态。
    /// @warning UI
    /// 热路径，已加载纹理只做集合查找和帧取模；未加载才安排异步读取。
    /// @note 上一份展览的纹理即使仍驻留显存，也不能被新展览借用。
    MarkdownImage annotationImage(std::string_view destination)
    {
        if ( !destination.starts_with(ANNOTATION_IMAGE_PREFIX) )
            return { .failed = true };
        // 作者可在正文中写任意字符串，只有最近接受的公开清单能授权附件队列。
        const auto reference = m_annotationImageIds.find(
            destination.substr(ANNOTATION_IMAGE_PREFIX.size()));
        if ( reference == m_annotationImageIds.end() )
            return { .failed = true };
        const auto image = m_textures.find(*reference);
        if ( image != m_textures.end() ) {
            if ( image->second.m_texture ) {
                image->second.m_used = ++m_imageUse;
                return image->second.frame();
            }
            // 失败与首次排队分别显示。退避到期仍可按原规则重新下载。
            if ( ImGui::GetTime() < image->second.m_retryAt )
                return { .failed = true };
        }
        queueCover(*reference, COMMENT_IMAGE_PREVIEW_SIDE);
        return {};
    }

    /// @brief 把图像解码结果转交给下一轮纹理准备，失败时保存占位结果。
    /// @details 队列空闲、后台解码和等待上传三个状态互斥。
    /// m_coverId 只在任务被受理及解析出最终内容键时写入，
    /// 不能在用户切换标签或新的好友列表到达时重新推导。
    /// @note 若另一个页面此前已上传相同的摘要，这一轮在 CPU 端直接结束。
    /// 重新提交相同内容既浪费显存，也可能引起不必要的整批缓存淘汰。
    /// @details 已解码像素和 ID 同时留在视图，交给下一次资源准备。
    /// 上传前不能启动另一张封面，确保像素与原资产命名一致。
    /// @warning 每帧只以零等待轮询一个后台图像结果。
    void pollCover()
    {
        if ( !m_coverJob.valid() || m_coverJob.wait_for(std::chrono::seconds{
                                        0 }) != std::future_status::ready )
            return;
        auto result = m_coverJob.get();
        if ( std::exchange(m_resolvingAvatar, false) ) {
            // 账号索引与 GPU 纹理有不同的生命周期。许多空头像也可能填满索引，
            // 不能让它们挤走已上传的封面，亦不能随历史搜索次数无限增长。
            // 只在完成一项异步请求时更新映射，不在每帧清扫整个好友列表。
            if ( m_avatarVersions.size() >= AVATAR_VERSION_LIMIT &&
                 !m_avatarVersions.contains(m_coverId) )
                m_avatarVersions.clear();
            auto& version = m_avatarVersions[m_coverId];
            // 解析失败和账户未设置头像都继续使用主题占位。
            // 在重试时刻之前不再排队，避免列表首个无头像用户占住下载槽。
            if ( result.m_pixels.pixels.empty() ||
                 result.m_resolvedDigest.empty() ) {
                version = { {}, ImGui::GetTime() + AVATAR_RETRY_SECONDS };
                return;
            }
            // 只有完整解码的像素才能建立正向索引。压缩包摘要有效仍不保证
            // 图片尺寸合法，或解码器能识别其中的 PNG 数据。
            // 刷新时仍可使用旧纹理，解码成功后再切换摘要。
            // 旧图可能还在另一篇讨论中显示，不能在消费 future 时直接释放。
            version             = { std::move(result.m_resolvedDigest),
                                    ImGui::GetTime() + AVATAR_VERSION_SECONDS };
            m_coverId           = version.m_digest;
            const auto existing = m_avatarTextures.find(m_coverId);
            if ( existing != m_avatarTextures.end() ) {
                // 两名联系人可以使用相同图片，命中已有描述符就丢弃重复的像素。
                // 之前上传失败的空槽没有 GPU 所有权，可安全让位给新结果。
                if ( existing->second.m_texture ) return;
                m_avatarTextures.erase(existing);
            }
        }
        // 对于键已知的其他请求，失败结果仍由纹理准备阶段登记占位。
        m_pendingCover = std::move(result.m_pixels);
    }

    /// @brief 将单张待显示封面交给 Vulkan 上传，空纹理保留列表占位。
    /// @param physicalDevice 决定纹理分配兼容性的 Vulkan 物理设备。
    /// @param logicalDevice 已创建的 Vulkan 逻辑设备，与窗口同一渲染上下文。
    /// @param commands 纹理上传复用的渲染命令池。
    /// @param queue 用于完成本次纹理写入的队列。
    /// @details 解码与图像尺寸验证已经在后台完成，此处只创建 GPU 资源。
    /// 成功时缓存预先解析好的 ImTextureID，绘制普通帧只读取可见纹理。
    /// 图集大小随帧数变化，因此还要独立统计显存总字节数。
    /// 图集虽可容纳多帧，缩略图只显示该时刻对应的帧范围。
    /// @details 访问顺序在显示时更新。只有上传发生容量竞争时才查找淘汰目标，
    /// 避免滚动和绘制普通帧维护有序容器。头像和图集各自限制槽数，
    /// 其中头像受解码尺寸硬限制，正文图集还受实际总字节数约束。
    /// @warning 只在窗口纹理准备阶段执行。每满一批封面后，清理 Vulkan
    /// 纹理前等待 GPU 空闲，普通无待传封面帧不会进入此路径。
    void upload(vk::PhysicalDevice& physicalDevice, vk::Device& logicalDevice,
                vk::CommandPool& commands, vk::Queue& queue)
    {
        if ( !m_pendingCover ) return;
        auto pixels = std::move(*m_pendingCover);
        m_pendingCover.reset();
        // 封面与头像分别设容量，快速浏览讨论页不会重复淘汰目录封面。
        auto& textures = m_imageIsAvatar ? m_avatarTextures : m_textures;
        // 只有容量耗尽且已有新的封面结果时才清理旧资源。不能在普通绘制仍
        // 引用 ImTextureID 时回收 Vulkan 描述符。
        // 图集解码器的全局预算可能高于展览预算。超大图也要经过失败退避，
        // 不能每帧反复调度同一份无法上传的动图。
        if ( !m_imageIsAvatar && pixels.pixels.size() > GALLERY_TEXTURE_BYTES )
            pixels.pixels.clear();
        const auto bytes = pixels.pixels.size();
        // 仅在上传阶段按需回收最久未显示的项。满额后整批清空会导致
        // 仍在屏幕上的头像和封面也重新排队，并且滚动越过边界时反复闪烁。
        // 槽位耗尽时一次留出少量空位，避免长列表连续上传每张都同步设备。
        // 字节超额单独计算，较大的动态图集可能需要腾出更多槽位。
        const auto limit  = textures.size() >= COVER_CACHE_LIMIT
                                ? COVER_CACHE_LIMIT - 4U
                                : COVER_CACHE_LIMIT;
        bool       waited = false;
        while ( textures.size() >= limit ||
                (!m_imageIsAvatar &&
                 m_textureBytes + bytes > GALLERY_TEXTURE_BYTES) ) {
            const auto oldest =
                std::min_element(textures.begin(),
                                 textures.end(),
                                 [](const auto& a, const auto& b) {
                                     return a.second.m_used < b.second.m_used;
                                 });
            if ( oldest == textures.end() ) break;
            // 一次上传只在确实销毁有效描述符时等待一次，失败占位不触发设备等待。
            if ( oldest->second.m_texture && !waited ) {
                (void)logicalDevice.waitIdle();
                waited = true;
            }
            if ( !m_imageIsAvatar ) m_textureBytes -= oldest->second.m_bytes;
            textures.erase(oldest);
        }
        if ( pixels.pixels.empty() ) {
            // 请求失败时保留同尺寸占位，短暂断线恢复后再低频补取。
            Texture placeholder;
            placeholder.m_retryAt = ImGui::GetTime() + 15.0;
            textures.emplace(std::move(m_coverId), std::move(placeholder));
            return;
        }
        auto texture =
            std::make_unique<Graphic::VKTexture>(pixels.pixels.data(),
                                                 pixels.width,
                                                 pixels.height,
                                                 physicalDevice,
                                                 logicalDevice,
                                                 commands,
                                                 queue);
        if ( !texture->isValid() ) {
            // 分配失败时像网络失败一样退避，避免可见行每帧重复创建 GPU 资源。
            Texture placeholder;
            placeholder.m_retryAt = ImGui::GetTime() + 15.0;
            textures.emplace(std::move(m_coverId), std::move(placeholder));
            return;
        }
        // 渲染列表只需要已登记的 ImTextureID，窗口普通帧不触发描述符创建。
        Texture uploaded;
        uploaded.m_used    = ++m_imageUse;
        uploaded.m_bytes   = bytes;
        uploaded.m_id      = texture->getImTextureID();
        uploaded.m_texture = std::move(texture);
        // 图集物理宽高与单帧比例无关，只按实际帧大小布置网格。
        uploaded.m_aspect         = static_cast<float>(pixels.frameWidth) /
                                    static_cast<float>(pixels.frameHeight);
        uploaded.m_animationStart = ImGui::GetTime();
        // 纹理上传结束后只保留图集布局和播放基准，不在主存留另一份像素。
        std::vector<unsigned char>{}.swap(pixels.pixels);
        uploaded.m_layout = std::move(pixels);
        textures.emplace(std::move(m_coverId), std::move(uploaded));
        if ( !m_imageIsAvatar ) m_textureBytes += bytes;
    }

    /// @brief 绘制方形封面位置。保持原宽高比，缺省或失败都采用安静占位。
    /// @param post 当前可见帖子的封面版本和下载编号，空引用保留普通占位。
    /// @param size 当前表格或正文中的保留方形像素大小。
    /// @details 正常图像采用内接矩形，保持作者选择的图片比例。
    /// 确认区域可见后才排队，翻过的滚动区不会因图片读取发起额外调用。
    /// @warning 每帧只提交 ImGui 图像，缺失可见资源低频启动后台请求。
    void cover(const Post& post, float size)
    {
        // 离屏行只占位，不刷新它在缓存中的使用次序。
        if ( post.m_cover.empty() || !ImGui::IsRectVisible({ size, size }) ) {
            ImGui::Dummy({ size, size });
            return;
        }
        const auto image = m_textures.find(
            post.m_coverDigest.empty() ? post.m_cover : post.m_coverDigest);
        if ( image != m_textures.end() && image->second.m_texture ) {
            // 封面始终完整展示。宽高比例仅影响独立方格内的边距。
            // 先画到窗口的裁剪列表，再以 Dummy 分配与其他主题行相同的占位。
            image->second.m_used = ++m_imageUse;
            const auto&  item    = image->second;
            const float  w       = size * std::min(1.0F, item.m_aspect);
            const float  h       = size * std::min(1.0F, 1.0F / item.m_aspect);
            const auto   pos     = ImGui::GetCursorScreenPos();
            const ImVec2 upper{ pos.x + (size - w) * 0.5F,
                                pos.y + (size - h) * 0.5F };
            ImGui::GetWindowDrawList()->AddImage(
                item.m_id, upper, { upper.x + w, upper.y + h });
        } else {
            queueCover(post.m_cover, 320, post.m_coverDigest);
        }
        // 无封面时保留合适的行宽，列表下方的数据列不会移动到标题左边。
        ImGui::Dummy({ size, size });
    }

    /// @brief 目录内容独立滚动，页脚加号留在窗口底部。
    /// @param zh 是否使用简体中文文案。
    /// @details 单一业务任务存在期间保留可阅读内容，并禁用触发重入的操作。
    /// 目录、发帖与详情切换时只修改页面枚举，整窗保持同一停靠身份。
    /// 结果状态始终位于正文滚动之外，便于用户了解较慢的资产网络传输。
    /// 目录正文在滚动区内部保留四周留白，发布页和详情沿用各自布局。
    /// 发布动作固定在滚动区外，长列表的滚动条不会改变按钮的点击区域。
    /// @warning 窗口可见时每帧调用，不同步等待后台工作。
    void draw(bool zh)
    {
        // 文件选择和网络任务共用禁用状态，避免同一份草稿并行进入两个任务。
        // 仍然保留关闭按钮及正文滚动，不把慢传输变成无法退出的应用状态。
        // 禁用区不包含进度详情。传输时间较长时，数值始终保持正常对比度。
        const bool busy =
            m_job.valid() || m_dialogPending || m_waitingExhibition;
        const bool feed = m_page == GalleryPage::Feed;
        if ( !feed ) {
            // 详情和发帖页在同一个停靠标签内返回目录。
            ImGui::BeginDisabled(busy);
            if ( galleryBackButton(
                     "GalleryBack",
                     label(zh, "返回展览馆", "Back to gallery")) ) {
                m_page = GalleryPage::Feed;
                m_top  = true;
                requestFeed(0);
            }
            ImGui::EndDisabled();
            // 传输进度占独立行，不与返回控件争夺可用宽度。
            if ( busy && !m_transferProgress && !m_waitingExhibition )
                ImGui::SameLine();
        }
        // 加载状态置于滚动区之外，上传和保存开始后始终提供明显反馈。
        if ( m_transferProgress ) {
            // read 只尝试取得进度槽，当前帧无需等待分片报告者。
            m_transferProgress->read(m_transferView, m_chartMetadata);
            // 取消入口固定在正文滚动区外，保持可用直到发表请求不可撤回。
            // 即使确认恰好到达，实际阶段仍由进度槽在取消时复核。
            if ( m_transferView.m_stage != GalleryTransferStage::Publishing ) {
                if ( !feed ) ImGui::SameLine();
                if ( m_transferView.m_cancelling ) {
                    ImGui::TextDisabled("%s",
                                        label(zh, "正在取消…", "Cancelling…"));
                } else if ( FeedbackButton(
                                m_action == GalleryAction::Publish
                                    ? label(zh, "取消上传", "Cancel upload")
                                    : label(
                                          zh, "取消加载", "Cancel loading")) ) {
                    m_transferProgress->cancel();
                }
            }
            drawGalleryTransferProgress(m_transferView, zh);
        } else if ( m_waitingExhibition ) {
            drawGalleryOpenProgress(m_manager->getProjectOpenProgress(), zh);
        } else if ( m_job.valid() && m_action == GalleryAction::Detail &&
                    m_wantsOpen ) {
            ImGui::TextDisabled(
                "%s",
                label(zh, "正在读取展览详情…", "Loading exhibition details…"));
        } else if ( busy ) {
            ImGui::TextDisabled("%s", label(zh, "正在处理…", "Working…"));
        } else if ( feed && !m_feedLoaded && m_feedRefresh.valid() &&
                    m_feedError.empty() ) {
            // 只有首次载入需要提示。定时查询时保持已绘制的列表或空状态。
            ImGui::TextDisabled("%s", label(zh, "正在加载…", "Loading…"));
        }
        const std::string& error =
            (feed && m_error.empty()) ? m_feedError : m_error;
        if ( !error.empty() ) {
            if ( error == "sign_in_to_publish" ) {
                ImGui::TextUnformatted(
                    label(zh,
                          "登录创作者账号后可发布谱面",
                          "Sign in as a creator to publish"));
            } else {
                ImGui::Text("%s (%s)", errorMessage(error, zh), error.c_str());
            }
        }
        if ( !feed ) ImGui::Separator();

        // 页脚沿用谱面管理器的按钮高度，ImGui 子窗口只占剩下的可滚动空间。
        const float buttonHeight =
            32.0F * Config::AppConfig::instance().getWindowContentScale();
        const float footerHeight =
            feed ? buttonHeight + ImGui::GetStyle().ItemSpacing.y : 0.0F;
        // 目录和发布按钮共用随字号缩放的外边距，列表顶部也与停靠标签留出距离。
        // 窄分栏限制外边距占比，确保内容不会被窗口和表格两层留白过度压缩。
        const float feedInset =
            std::min(ImGui::GetFontSize() * 0.8F,
                     ImGui::GetContentRegionAvail().x * 0.04F);
        // 无边框子窗默认不采纳 WindowPadding，需要为目录显式开启。
        if ( feed )
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                                ImVec2{ feedInset, feedInset });
        const bool bodyVisible =
            ImGui::BeginChild("GalleryBody",
                              { 0.0F, -footerHeight },
                              feed ? ImGuiChildFlags_AlwaysUseWindowPadding
                                   : ImGuiChildFlags_None);
        // BeginChild 已记录内边距，此处恢复样式，避免目录样式延伸到页脚。
        if ( feed ) ImGui::PopStyleVar();
        if ( bodyVisible ) {
            // 目录分页、帖子打开等显式边沿请求置顶，正常滚动不能被刷新覆盖。
            if ( m_top ) {
                ImGui::SetScrollY(0);
                m_top = false;
            }
            // 加载期间保留谱面和介绍的可读性，仅冻结可能触发新任务的控件。
            if ( m_page == GalleryPage::Detail ) {
                drawDetails(zh, busy);
            } else {
                ImGui::BeginDisabled(busy);
                if ( m_page == GalleryPage::Feed )
                    drawFeed(zh);
                else
                    drawPublish(zh);
                ImGui::EndDisabled();
            }
        }
        ImGui::EndChild();
        if ( feed && m_page == GalleryPage::Feed ) {
            // 访客也可点击加号，以查看登录提示。后台刷新不占用发布操作。
            // Indent 只让出左侧空间，按钮宽度还需扣除右侧相同的留白。
            ImGui::Indent(feedInset);
            ImGui::BeginDisabled(busy);
            if ( fullWidthAddButton(
                     { std::max(1.0F,
                                ImGui::GetContentRegionAvail().x - feedInset),
                       buttonHeight }) ) {
                if ( m_signedIn ) {
                    m_page = GalleryPage::Publish;
                    m_error.clear();
                    m_top = true;
                } else {
                    m_error = "sign_in_to_publish";
                }
            }
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("%s", label(zh, "发布", "Publish"));
            ImGui::Unindent(feedInset);
        }
    }

    /// @brief 目录采用可读的主题行，封面独立位于每一行的左侧。
    /// @param zh 是否使用简体中文列标题和交互文案。
    /// @details 宽停靠窗口同时显示统计和最近活动，窄窗口把两项并入主题行。
    /// 最窄时合并封面与主题列，缺图记录不再为缩略图预留横向空白。
    /// 列间距、行内留白和封面位置使用渲染字号，与全局界面缩放一致。
    /// 行高由缩略图和实际换行后的文字决定，两侧单元格共用这一尺寸。
    /// 目录外边距由滚动子窗统一控制，表格样式只负责各列自身的边距。
    /// 分页由服务返回的键驱动，不在客户端扫描所有帖子计算排序。
    /// 列表应始终可浏览，封面失败时不隐藏相应帖子或图表操作。
    /// @warning 每帧只遍历有限服务分页，目录行不解码图像。
    void drawFeed(bool zh)
    {
        if ( m_feed.empty() ) {
            // 载入和错误由上层呈现。空目录仍沿用相同的外边距。
            if ( m_feedLoaded && !m_job.valid() && m_error.empty() )
                ImGui::TextDisabled(
                    "%s", label(zh, "还没有展览谱面", "No charts yet"));
            return;
        }
        const float font  = ImGui::GetFontSize();
        const float width = std::max(0.0F, ImGui::GetContentRegionAvail().x);
        // 抽屉较窄时约束缩略图占比，优先为主题和需要折行的操作按钮留出空间。
        const float  thumb        = std::min(font * 3.75F, width * 0.22F);
        const auto*  countsHeader = label(zh, "批注 / 回复", "Notes / replies");
        const auto*  activityHeader = label(zh, "最近活动", "Activity");
        const ImVec2 cellPadding{ font * 0.56F, font * 0.58F };
        const ImVec2 itemSpacing{ ImGui::GetStyle().ItemSpacing.x,
                                  font * 0.28F };
        // 日期格式固定，计数也提前预留常用位数。翻页时右侧列不用重新定位。
        const float countsWidth =
            std::max(ImGui::CalcTextSize(countsHeader).x,
                     ImGui::CalcTextSize("0000 / 0000").x);
        const float activityWidth =
            std::max(ImGui::CalcTextSize(activityHeader).x,
                     ImGui::CalcTextSize("0000-00-00 00:00").x);
        // 先给主题留出两枚短按钮的一行空间，再决定是否有足够宽度放独立统计列。
        // 宽表两侧也计入 CellPadding，防止刚跨过阈值时仍然挤掉按钮的留白。
        const bool wide = width >= thumb + countsWidth + activityWidth +
                                       font * 13.0F + cellPadding.x * 8.0F;
        // 封面独占一列会同时消耗两侧单元格留白。按抽屉实际宽度而非屏幕分辨率
        // 选择布局，保证至少能放下作者、短日期和当前语言的查看按钮。
        const auto* open = label(zh, "查看谱面", "Open topic");
        const bool  stacked =
            !wide &&
            width < thumb + cellPadding.x * 4.0F +
                        std::max(font * 9.0F, discussionButtonWidth(open));
        // 样式只包围表格，分页入口与固定页脚沿用其他管理面板的按钮间距。
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, cellPadding);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, itemSpacing);
        if ( ImGui::BeginTable("GalleryFeed",
                               wide ? 4 : (stacked ? 1 : 2),
                               ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_BordersInnerH |
                                   ImGuiTableFlags_PadOuterX |
                                   ImGuiTableFlags_SizingFixedFit) ) {
            if ( !stacked )
                ImGui::TableSetupColumn(label(zh, "封面", "Cover"),
                                        ImGuiTableColumnFlags_WidthFixed,
                                        thumb);
            ImGui::TableSetupColumn(label(zh, "谱面主题", "Chart topic"),
                                    ImGuiTableColumnFlags_WidthStretch);
            if ( wide ) {
                ImGui::TableSetupColumn(countsHeader,
                                        ImGuiTableColumnFlags_WidthFixed,
                                        countsWidth);
                ImGui::TableSetupColumn(activityHeader,
                                        ImGuiTableColumnFlags_WidthFixed,
                                        activityWidth);
            }
            // 单列直接展示主题，不再为一行表头压缩首屏可滚动范围。
            if ( !stacked ) ImGui::TableHeadersRow();
            for ( const auto& post : m_feed ) {
                ImGui::PushID(post.m_key.c_str());
                // TableNextRow 的最小高度包含上下内边距，图像本身不能占用留白。
                ImGui::TableNextRow(ImGuiTableRowFlags_None,
                                    thumb + cellPadding.y * 2.0F);
                // 缺封面保留同样的行高，图片异步加载完成后不会改变当前阅读位置。
                float contentHeight = thumb;
                // 先绘制主题列，以换行后的实际内容高度对齐封面与右侧统计。
                if ( ImGui::TableSetColumnIndex(stacked ? 0 : 1) ) {
                    ImGui::BeginGroup();
                    // 单列有图时仍保留原封面预览，缺图不在标题上方留空。
                    if ( stacked && !post.m_cover.empty() ) cover(post, thumb);
                    wrapped(post.m_title);
                    const char* author =
                        post.m_anonymous || post.m_author.empty()
                            ? label(zh, "匿名", "Anonymous")
                            : post.m_author.c_str();
                    ImGui::PushStyleColor(
                        ImGuiCol_Text,
                        ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                    // 署名自带头像，窄列中整体限宽，触屏通过折行展示完整用户名。
                    // 作者导航和查看谱面彼此独立，点击前者保留当前展览和分页状态。
                    // 头像与用户名在同一个限宽控件里，不挤占右侧时间列。
                    drawCreatorBadge(post.m_id,
                                     0,
                                     post.m_creatorId,
                                     post.m_avatarDigest,
                                     author,
                                     ImGui::GetFontSize() * 1.35F);
                    // 窄模式用次要文本保存讨论量与批注量，全部列仍具有等价信息。
                    if ( !wide ) {
                        const float metaWidth =
                            ImGui::GetContentRegionAvail().x;
                        ImGui::Text("%lld / %lld",
                                    static_cast<long long>(post.m_annotations),
                                    static_cast<long long>(post.m_comments));
                        // 日期作为独立项目布局。放不下时另起一行，避免行尾悬挂分隔符。
                        // 按实际计数宽度测量，只在窄版为这一行计算日期文本的宽度。
                        if ( !post.m_activity.empty() &&
                             ImGui::GetItemRectSize().x + itemSpacing.x +
                                     ImGui::CalcTextSize(
                                         post.m_activity.c_str())
                                         .x <=
                                 metaWidth )
                            ImGui::SameLine();
                        // 旧帖若缺时间戳，wrapped 会保留计数行并跳过空项。
                        wrapped(post.m_activity);
                    }
                    ImGui::PopStyleColor();
                    // 入口使用固定 ImGui ID，来自用户的贴名不进入控件身份。
                    // 行号只用于当前表格的遍历；打开以服务器的帖子身份发起请求。
                    // 单列入口整行可点。极窄时缩短文案，保留原操作的语义和触摸范围。
                    const float room      = ImGui::GetContentRegionAvail().x;
                    const auto* openLabel = room >= discussionButtonWidth(open)
                                                ? open
                                                : label(zh, "打开", "Open");
                    // 单列不再有表头和独立封面列，保留与关注列表相近的触摸高度。
                    // 主题本身提供更高的控件时沿用主题高度。
                    const ImVec2 buttonSize =
                        stacked ? ImVec2{ std::max(1.0F, room),
                                          std::max(ImGui::GetFrameHeight(),
                                                   font * 1.9F) }
                                : ImVec2{};
                    if ( FeedbackButton(openLabel, buttonSize) )
                        enterPost(post.m_id);
                    if ( m_signedIn && post.m_own ) {
                        // 目录按认证结果提供作者权限。匿名行即使无署名也能由发布者管理。
                        const auto* toggle =
                            post.m_anonymous
                                ? label(zh,
                                        "公开发布者###PostVisibility",
                                        "Show publisher name###PostVisibility")
                                : label(zh,
                                        "匿名发布者###PostVisibility",
                                        "Hide publisher name###PostVisibility");
                        // 将署名与静默视为一组。当前行不足时优先让两者一起移到下一行，
                        // 不能只把通知挤到删除旁边。隐藏后缀不参与实际宽度计算。
                        const auto* notifications = notificationTitle(zh);
                        // 间距取自当前表格样式，不能用外层窗口的默认间距替代。
                        const auto pairWidth = [&] {
                            return discussionButtonWidth(toggle) +
                                   itemSpacing.x +
                                   discussionButtonWidth(notifications);
                        };
                        if ( pairWidth() > room ) {
                            // 压缩两侧文案，保留明确的动作含义。触摸屏不依赖悬停提示。
                            toggle = post.m_anonymous
                                         ? label(zh,
                                                 "公开署名###PostVisibility",
                                                 "Show name###PostVisibility")
                                         : label(zh,
                                                 "隐藏署名###PostVisibility",
                                                 "Hide name###PostVisibility");
                            notifications = label(zh, "通知", "Alerts");
                        }
                        const bool paired = pairWidth() <= room;
                        // 竖排的查看按钮已经用完整行宽。两项能容纳时等分下一行，
                        // 长译文不能等分时保留自然宽度，避免挤掉按钮文字。
                        auto actionSize = buttonSize;
                        if ( stacked && paired ) {
                            const float half =
                                std::floor((room - itemSpacing.x) * 0.5F);
                            actionSize.x =
                                half >= std::max(discussionButtonWidth(toggle),
                                                 discussionButtonWidth(
                                                     notifications))
                                    ? half
                                    : 0.0F;
                        }
                        // 极窄时容纳不了两个短标签，两个操作自然分行，避免文字互相覆盖。
                        if ( !stacked && paired )
                            discussionSameLineIfFits(pairWidth());
                        if ( FeedbackButton(toggle, actionSize) )
                            togglePostVisibility(post);
                        if ( paired ) ImGui::SameLine();
                        // 目录刷新可以重新排列条目，弹窗始终继承帖子 ID。
                        drawNotificationSettings(
                            post, zh, notifications, actionSize);
                        drawDeletePost(post, zh, stacked);
                    }
                    ImGui::EndGroup();
                    // 复用分组的实际边界，不重复测量标题或计算按钮换行。
                    contentHeight = std::max(thumb, ImGui::GetItemRectSize().y);
                }
                // 垂直居中以单元格起点为基准，行高自然随长标题或换行按钮撑开。
                // 每次先切换单元格，再用该格的光标起点计算偏移，防止跨列累加。
                const auto centerCell = [contentHeight](float itemHeight) {
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() +
                                         (contentHeight - itemHeight) * 0.5F);
                };
                if ( !stacked && ImGui::TableSetColumnIndex(0) ) {
                    // 以方形占位而非原图高度对齐，横向封面不会改变相邻栏的基线。
                    centerCell(thumb);
                    cover(post, thumb);
                }
                if ( wide && ImGui::TableSetColumnIndex(2) ) {
                    centerCell(ImGui::GetTextLineHeight());
                    ImGui::Text("%lld / %lld",
                                static_cast<long long>(post.m_annotations),
                                static_cast<long long>(post.m_comments));
                }
                if ( wide && ImGui::TableSetColumnIndex(3) ) {
                    // 时间与计数共用文字行高，右侧两列的位置随主题行高同步变化。
                    centerCell(ImGui::GetTextLineHeight());
                    ImGui::TextDisabled("%s", post.m_activity.c_str());
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::PopStyleVar(2);
        // 浏览顺序由服务器的游标决定；当当前页有下一页时保留两个入口。
        if ( m_feedCursor > 0 ) {
            if ( FeedbackButton(label(zh, "返回首页", "First page")) )
                requestFeed(0);
            // 表格内的单列布局不影响分页，两枚入口也要按页脚的剩余空间排版。
            if ( m_feedNext > 0 )
                discussionSameLineIfFits(
                    discussionButtonWidth(label(zh, "下一页", "Next page")));
        }
        if ( m_feedNext > 0 &&
             FeedbackButton(label(zh, "下一页", "Next page")) )
            requestFeed(m_feedNext);
    }

    /// @brief 显式选择谱面和可选文件，逐项显示上传对象。
    /// @param zh 是否使用简体中文表单。
    /// @details 每个附件都需要明确用户选择，不扫描同一工程内的隐藏文件。
    /// 发帖要求登录，即使用户选择隐藏创作者账号名称，拥有者仍能管理帖子。
    /// 匿名提示不承诺改写谱面字段、曲目信息、图片 EXIF 或文件名。
    /// @warning 每帧只处理界面缓冲，读文件和上传在确认发布后执行。
    void drawPublish(bool zh)
    {
        // 帖名与作者身份彼此独立。文案用于描述谱面，不要求等于本地文件名。
        ImGui::TextUnformatted(label(zh, "发布", "Publish"));
        ImGui::SetNextItemWidth(-1);
        // 表单标签与真实输入身份分离，不让草稿标题包含的 ## 改变 ImGui 控件。
        ImGui::InputTextWithHint("##GalleryTitle",
                                 label(zh, "帖子标题", "Topic title"),
                                 m_draft.m_title.data(),
                                 m_draft.m_title.size());
        ImGui::TextUnformatted(
            label(zh, "谱面介绍（可选）", "Chart description (optional)"));
        // 输入法提交的补充平面字符和剪贴板文本都要保留原始 UTF-8。
        // 与评论使用同一多行控件，避免将替代字符写进待发布的介绍。
        Graphic::emojiInputTextMultiline(
            "##GalleryBodyText",
            m_draft.m_body.data(),
            m_draft.m_body.size(),
            { -1, ImGui::GetTextLineHeightWithSpacing() * 5.0F });
        ImGui::Separator();
        // 两个入口并列。用户可以在保持原项目打开的情况下选择独立文件，
        // 也可以从项目目录里选择尚未打开的谱面。
        // 文件与项目入口保留同一草稿标题和介绍，只有资源计划随选中的谱面变化。
        // 展示文件名供用户核对选中项，避免把绝对路径绘制到共享演示画面。
        drawProjectChartPicker(zh);
        ImGui::SameLine();
        if ( FeedbackButton(label(zh, "从文件选择谱面", "Choose chart file")) )
            chooseAttachment(Attachment::Chart);
        if ( !m_draft.m_chart.empty() ) {
            ImGui::SameLine();
            wrapped(Config::pathToUtf8(m_draft.m_chart.filename()));
        }

        if ( FeedbackButton(label(zh, "选择封面", "Choose cover")) )
            chooseAttachment(Attachment::Cover);
        if ( !m_draft.m_cover.empty() ) {
            ImGui::SameLine();
            if ( FeedbackButton(label(zh, "移除封面", "Remove cover")) )
                m_draft.m_cover.clear();
            ImGui::SameLine();
            wrapped(Config::pathToUtf8(m_draft.m_cover.filename()));
        } else if ( m_publishResources &&
                    !m_publishResources->m_cover.empty() ) {
            // 用户能在确认前看见自动采用的图像，也可以用选择对话框覆盖它。
            ImGui::SameLine();
            wrapped(fmt::format(
                "{}  {}",
                label(zh, "自动使用", "Using"),
                Config::pathToUtf8(m_publishResources->m_cover.filename())));
        }

        // 单独补齐主音轨和普通附件均走原生文件选择，预检可在这里再次计算。
        // 已找到和缺失的资源一起展示，列表与发布资格使用同一轮结果。
        // 后台正在计算新稿件时结果会清空，不允许沿用旧音轨。
        if ( m_publishResources && !m_draft.m_chart.empty() ) {
            // 已正确解析的项目主音轨不开放随意替换入口。补选结果保留文件名，
            // 用户可以在第一次选择错误文件时直接重新选择。
            if ( !m_publishResources->m_hasMain ||
                 !m_publishResources->m_missingMain.empty() ||
                 !m_draft.m_mainAudio.empty() ) {
                if ( FeedbackButton(
                         label(zh, "选择主音轨", "Choose main audio")) )
                    chooseAttachment(Attachment::MainAudio);
                if ( !m_draft.m_mainAudio.empty() ) {
                    ImGui::SameLine();
                    wrapped(Config::pathToUtf8(m_draft.m_mainAudio.filename()));
                }
            }
            // 已登记但已丢失的音轨也显示具体引用，用户可按名称从别处补齐。
            // 单独选择的无关附件不能消除这项提示。
            for ( const auto& missing : m_publishResources->m_missingMain )
                wrapped(
                    fmt::format("{} {}",
                                label(zh, "缺少主音轨", "Missing main audio"),
                                missing));
            if ( !m_publishResources->m_hasMain &&
                 m_publishResources->m_missingMain.empty() )
                wrapped(label(zh,
                              "此谱面未找到可用的主音轨引用。",
                              "No usable main audio reference was found."));
            // 自动命中的附件展示清单路径，方便辨认带相同文件名的子目录。
            // 显示的是接收端会创建的相对位置。子目录提供同名资源之间的区别。
            for ( const auto& asset : m_publishResources->m_assets )
                wrapped(fmt::format(
                    "{}  {}",
                    asset.m_main ? label(zh, "主音轨", "Main audio")
                                 : label(zh, "配套资产", "Companion asset"),
                    Config::pathToUtf8Generic(asset.m_name)));
            if ( m_publishResources->m_conflictingPaths )
                wrapped(errorMessage("asset_conflict", zh));
            if ( m_publishResources->m_assets.size() > MAX_COMPANION_FILES )
                wrapped(errorMessage("too_many_assets", zh));
        }
        // 手工添加项可从表单移除；项目引用在下一次预检仍会自动纳入。
        ImGui::BeginDisabled(m_draft.m_chart.empty() ||
                             m_draft.m_resources.size() >= MAX_COMPANION_FILES);
        if ( FeedbackButton(label(zh, "添加配套资产", "Add companion asset")) )
            chooseAttachment(Attachment::Resource);
        ImGui::EndDisabled();
        // 本机不同目录可以具有同名文件。按钮使用草稿索引，发生同名冲突时
        // 仍能独立移除其中任何一项，交给预检重新计算。
        for ( std::size_t i = 0; i < m_draft.m_resources.size(); ++i ) {
            ImGui::PushID(static_cast<int>(i));
            const bool remove = FeedbackButton(label(zh, "移除", "Remove"));
            ImGui::SameLine();
            wrapped(Config::pathToUtf8(m_draft.m_resources[i].filename()));
            ImGui::PopID();
            if ( remove ) {
                // 不在本次迭代保留路径引用，删除后下一帧重新用索引布局。
                m_draft.m_resources.erase(m_draft.m_resources.begin() +
                                          static_cast<std::ptrdiff_t>(i));
                refreshPublishResources();
                break;
            }
        }
        FeedbackCheckbox(label(zh, "匿名发布", "Publish anonymously"),
                         &m_draft.m_anonymous);
        // 原谱私下保存，匿名公开副本隐藏 Creator；附件由发表者核对。
        if ( m_draft.m_anonymous )
            wrapped(
                label(zh,
                      "展览会隐藏发布账号和谱面 "
                      "Creator。请确认标题和附件本身不包含署名。",
                      "The publisher and chart Creator are hidden. Check "
                      "titles and attachments for identifying information."));
        // 服务端还会检查清单有音频。具体的主音轨关联由本地预检负责，
        // 有音效的谱面是否可发送，仍取决于所有识别出的必需主音轨。
        const bool ready =
            m_publishResources && m_publishResources->m_hasMain &&
            m_publishResources->m_missingMain.empty() &&
            m_publishResources->m_assets.size() <= MAX_COMPANION_FILES &&
            !m_publishResources->m_conflictingPaths;
        // 预检和提交分成两次文件任务，文件在两者之间被删除仍会阻止生产草稿。
        // 这个禁用状态只用于即时反馈，不能代替后台提交门槛。
        ImGui::BeginDisabled(!m_signedIn || !m_draft.m_title.front() || !ready);
        if ( FeedbackButton(label(zh, "发布到展览馆", "Publish to gallery")) ) {
            if ( auto snapshot = session(true) ) {
                enqueueTransfer(
                    GalleryAction::Publish,
                    GalleryTransferStage::PreparingUpload,
                    [snapshot = std::move(*snapshot),
                     draft    = m_draft](GalleryTransferProgress& progress) {
                        return publishDraft(snapshot, draft, progress);
                    });
            }
        }
        ImGui::EndDisabled();
    }

    /// @brief 列出当前项目所有已登记的谱面，包括未打开的谱面。
    /// @warning 仅在用户点击或弹出选择器时遍历快照，不在每帧扫描目录。
    /// @param zh 决定按钮及空状态的显示语言。
    /// @details 弹窗只借用工程目录中已登记的数据，不逐一加载谱面元数据。
    /// 资源检查只在确认一行后排队，展开或滚动不会打开谱面。
    void drawProjectChartPicker(bool zh)
    {
        if ( FeedbackButton(
                 label(zh, "从当前项目选择", "Choose from current project")) ) {
            const auto project =
                Logic::ProjectController::instance().uiSnapshot();
            // 只读展览缓存不参与当前项目发布入口，当前工程的原始文件可正常选择。
            m_pickerProject = project && !project->m_isTemporaryProject
                                  ? project->m_details
                                  : nullptr;
            ImGui::OpenPopup("GalleryProjectCharts");
        }
        // 项目可以尚无受支持谱面。保留空状态提示，用户仍能用旁边的独立选择。
        if ( !ImGui::BeginPopup("GalleryProjectCharts") ) return;
        if ( !m_pickerProject || m_pickerProject->m_beatmaps.empty() )
            ImGui::TextDisabled(
                "%s",
                label(zh,
                      "当前没有可选的项目谱面。",
                      "No charts are available in the current project."));
        else {
            // 使用相对路径区分不同目录下同名谱面，展开选择器不会改变画布焦点。
            // 路径取自相同一代工程。筛除查看端不支持的格式，
            // 不改变现有项目目录，也不新建或切换编辑会话。
            for ( const auto& entry : m_pickerProject->m_beatmaps ) {
                const auto path = Config::utf8ToPath(entry.m_filePath);
                if ( !chartExtension(extension(path)) ) continue;
                if ( FeedbackSelectableButton(entry.m_filePath.c_str(),
                                              false) ) {
                    setPublishChart(m_pickerProject->m_projectRoot / path,
                                    m_pickerProject);
                    ImGui::CloseCurrentPopup();
                    break;
                }
            }
        }
        ImGui::EndPopup();
    }

    /// @brief 展览正文以帖子介绍、配套资源、批注和讨论组织。
    /// @param zh 是否使用简体中文详情文案。
    /// @param busy 下载和等待项目切换时仍允许阅读，不允许重复进入。
    /// @details 用户可单独保存已发布的资产，谱面预览无需修改本地项目。
    /// 讨论和批注独立分页。用户对匿名状态的修改限于自己发表的条目。
    /// 帖正文、作者与路径名称显示已确认的服务端内容，不解释为插件输入。
    /// @warning 只绘制已获取的快照；下载、解析全部由操作按钮触发。
    void drawDetails(bool zh, bool busy)
    {
        if ( m_post.m_id == 0 ) return;
        // 详情可能在下载失败后仍留在窄栏内，进入按钮和完整作者名必须可读。
        // 宽度不足时把封面单独排一行，避免正文组只剩一个头像的空间。
        const float width = std::max(1.0F, ImGui::GetContentRegionAvail().x);
        if ( !m_post.m_cover.empty() ) {
            const float imageSize =
                std::min(width, ImGui::GetFrameHeight() * 4.25F);
            cover(m_post, imageSize);
            if ( width >= imageSize + ImGui::GetStyle().ItemSpacing.x +
                              ImGui::GetFontSize() * 9.0F )
                ImGui::SameLine();
        }
        ImGui::BeginGroup();
        wrapped(m_post.m_title);
        const char* author = m_post.m_anonymous || m_post.m_author.empty()
                                 ? label(zh, "匿名", "Anonymous")
                                 : m_post.m_author.c_str();
        ImGui::BeginDisabled(busy);
        drawCreatorBadge(m_post.m_id,
                         0,
                         m_post.m_creatorId,
                         m_post.m_avatarDigest,
                         author,
                         ImGui::GetFontSize() * 1.7F);
        ImGui::EndDisabled();
        // 时间可在日期和时分之间断开，不让右端的分钟数落到裁剪区外。
        ImGui::PushStyleColor(ImGuiCol_Text,
                              ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        wrapped(m_post.m_activity);
        ImGui::PopStyleColor();
        ImGui::EndGroup();
        // 这里只显示文件线程交付的四项信息。谱面未就绪时不留空白。
        drawGalleryChartMetadata(m_chartMetadata, zh);
        // 正文从服务读取并按纯文本输出，不渲染外部图片链接或执行项目插件。
        if ( !m_post.m_body.empty() ) {
            ImGui::Spacing();
            // 详情和编辑时共用表情字形，窄栏换行时保留完整的表情占位。
            Graphic::drawEmojiText(m_post.m_body);
        }

        // 传输期间保留按钮原位，由顶部进度信息承接准备、下载和项目切换。
        // 这里重新测量详情页宽度，资源加载期间分隔条可能已经移动。
        const auto* enter = label(zh, "进入展览", "Enter exhibition");
        if ( width < discussionButtonWidth(enter) )
            enter = label(zh, "进入", "Enter");
        ImGui::BeginDisabled(busy);
        if ( FeedbackButton(enter) ) {
            prepareExhibition();
        }
        // 保留详情页登录用户设置本人提醒的能力，不要求对方是发布者。
        if ( m_signedIn && m_post.m_muteMask ) {
            const auto* notifications = notificationTitle(zh);
            discussionSameLineIfFits(discussionButtonWidth(notifications));
            drawNotificationSettings(m_post, zh, notifications);
        }
        drawDeletePost(m_post, zh);
        ImGui::EndDisabled();
        // 配置中的单一资产库不需要向用户暴露地址、对象目录或后端类型。
        // 当前清单给出可直接保存的原始文件名，预览选项只关联谱面文件自身。
        ImGui::SeparatorText(label(zh, "展览资产", "Exhibition assets"));
        for ( const auto& asset : m_post.m_assets ) {
            ImGui::PushID(asset.m_id.c_str());
            wrapped(asset.m_name);
            ImGui::PopID();
        }
    }

    /// @brief 等行容器绘制完成后再打开楼层串，避免使当前行引用失效。
    /// @details 两个入口共用根 ID。直接点预览只定位回复，点回复动作则聚焦输入。
    /// 切换过程中先保留已显示的根，直到服务器返回当前账号的完整权限投影。
    /// @warning 只在点击导航时复制一个根楼层，后续请求交由后台。
    void openDiscussionThread()
    {
        const auto id = std::exchange(m_jumpThread, 0);
        if ( id == 0 ) return;
        const bool reply  = std::exchange(m_replyOnEnter, false);
        const auto target = std::exchange(m_threadPreviewTarget, 0);
        const auto root   = std::ranges::find(m_entries, id, &Entry::m_id);
        // 导航只能命中本页；失效点击不会被带入下一次楼层切换。
        if ( root == m_entries.end() ) return;
        m_discussionRoot = *root;
        m_discussionRoot->m_previews.clear();
        m_discussionCursor = m_entryCursor;
        // 退出后恢复未发送的顶层评论。已有评论的编辑草稿属于当前行，不带入回复框。
        m_topLevelMessage       = m_message;
        m_topLevelCommentImages = std::exchange(m_commentImages, {});
        m_message.fill(0);
        ++m_messageInputId;
        m_editEntry    = 0;
        m_replyTarget  = reply ? id : 0;
        m_focusMessage = reply;
        // 切换楼层时同时重置分页和版本，旧页数据不能用作新楼层的写入基线。
        m_entries.clear();
        m_entryNext = 0;
        m_entryRevision.reset();
        m_jumpEntry             = target;
        m_resetDiscussionScroll = true;
        requestEntries();
    }

    /// @brief 回到打开该楼层时的讨论列表分页和未发送的顶层草稿。
    /// @details
    /// 根据进入时的位置重新请求，才能显示其他访客在楼层里刚发布的回复。
    /// 返回本身不提交正在查看的回复，主评论输入不会混入楼层内容。
    /// @warning 只在点击返回时清除回复状态，重新读取根楼层由后台执行。
    void leaveDiscussionThread()
    {
        // 无论主动退出还是主楼删除，恢复主列表时都应重新允许定时读页。
        m_missingThread = false;
        m_discussionRoot.reset();
        m_message = m_topLevelMessage;
        m_topLevelMessage.fill(0);
        // 顶层正文和附件以同一次进入为准，回复中选过的图片不能迁回根草稿。
        m_commentImages = std::exchange(m_topLevelCommentImages, {});
        ++m_messageInputId;
        m_editEntry    = 0;
        m_replyTarget  = 0;
        m_focusMessage = false;
        // 不在列表中暂时显示来自上一层的条目，也不复用上一层的修订。
        m_entries.clear();
        m_entryNext = 0;
        m_entryRevision.reset();
        m_jumpEntry             = 0;
        m_resetDiscussionScroll = true;
        requestEntries(m_discussionCursor);
    }

    /// @brief 选择楼层串内的直接回复对象，并断开旧对象的草稿附件。
    /// @details 取消对子回复的引用后，输入区恢复为回复根评论。
    /// @pre 当前在楼层串内。
    /// @warning 只在用户主动改选或取消时丢弃旧稿，不等待未结束的预检。
    void changeReplyTarget(std::int64_t target)
    {
        const auto root        = m_discussionRoot->m_id;
        const auto priorParent = m_replyTarget > 0 ? m_replyTarget : root;
        const auto newParent   = target > 0 ? target : root;
        // 根楼层的显式回复与默认回复发到同一条目，可以沿用同一草稿。
        if ( priorParent != newParent ) {
            // 原槽的 future 没有当前草稿的回调，晚完成时结果仍留在旧共享状态。
            m_message.fill(0);
            m_commentImages = {};
            ++m_messageInputId;
        }
        m_replyTarget = target;
        m_editEntry   = 0;
    }

    /// @brief 本帧底部评论表单的行分配，绘制与列表高度预留共用。
    /// @details 表单保持停在下方，楼层列表吸收宽度变化所带来的额外行高。
    /// 仅保存临时布局，不写入草稿或窗口配置。
    struct DiscussionComposerLayout {
        /// @brief 当前回复或编辑状态的本地文案，包含回复目标编号。
        std::array<char, 96> m_status{};
        /// @brief 无回复或编辑状态时为空。
        const char* m_cancelLabel = nullptr;
        /// @brief 新评论和保存修改采用不同文案，按实际文案测量。
        const char* m_submitLabel = nullptr;
        /// @brief 发送可与匿名复选框同排，否则使用独立一行。
        bool m_inlineSubmit = false;
        /// @brief 取消按钮与当前状态可以共占一行。
        bool m_inlineCancel = false;
        /// @brief 预览区按当前栏宽和附件数计算的缩略图边长。
        float m_imageSide = 0.0F;
        /// @brief 状态、附件及换行操作占用的垂直空间。
        float m_extraHeight = 0.0F;
    };

    /// @brief 根据实际栏宽计算表单的换行方式。
    /// @param zh 当前讨论使用的界面语言。
    /// @details 所有操作行都计入楼层滚动容器下方的预留空间。
    /// 底部宽度取自列表外层，因此楼层自身的滚动条不会干扰表单布局。
    /// 尺寸由屏幕坐标下的字体和样式推导，缩放与中英文文案变化不需要固定阈值。
    /// 表单绘制沿用这里的标签及行分配，避免新增状态行时遮住发送按钮。
    /// @warning 每帧只测量本地短文案和有界草稿数量。
    DiscussionComposerLayout measureDiscussionComposer(bool zh) const
    {
        DiscussionComposerLayout layout;
        if ( !m_signedIn ) return layout;

        const auto& style    = ImGui::GetStyle();
        const float width    = std::max(1.0F, ImGui::GetContentRegionAvail().x);
        const float row      = ImGui::GetFrameHeightWithSpacing();
        const bool  editing  = m_editEntry > 0;
        layout.m_submitLabel = editing ? label(zh, "保存修改", "Save changes")
                                       : label(zh, "发送", "Post reply");
        if ( !editing ) {
            // 复选框行除了标签还占一个方框及内部间距，不能按普通按钮测量。
            const float anonymous =
                ImGui::GetFrameHeight() + style.ItemInnerSpacing.x +
                ImGui::CalcTextSize(label(zh, "匿名", "Anonymous")).x;
            layout.m_inlineSubmit =
                anonymous + style.ItemSpacing.x +
                    discussionButtonWidth(layout.m_submitLabel) <=
                width;
            // 原表单已预留一行操作。放不下时让发送按钮独占一行。
            if ( !layout.m_inlineSubmit ) layout.m_extraHeight += row;
            layout.m_imageSide =
                imageDraftSide(width, m_commentImages.m_slots.size());
            // 缩略图加入正文的共同背景，移除入口在图内，不会另占一行。
            layout.m_extraHeight += imageDraftHeight(layout.m_imageSide);
        }

        if ( editing ) {
            const std::string_view status = label(zh, "正在编辑", "Editing");
            std::copy(status.begin(), status.end(), layout.m_status.begin());
            layout.m_cancelLabel = label(zh, "取消编辑", "Cancel edit");
        } else if ( m_replyTarget > 0 ) {
            // 正整数楼层编号和两种短标签均远小于此栈缓冲，尾字节保留零终止。
            fmt::format_to_n(layout.m_status.data(),
                             layout.m_status.size() - 1,
                             "{} #{}",
                             label(zh, "正在回复", "Replying to"),
                             m_replyTarget);
            layout.m_cancelLabel = label(zh, "取消回复", "Cancel reply");
        }
        if ( layout.m_cancelLabel ) {
            // 超宽状态文本先折行，取消按钮由下一行完整承载。
            // 同行按按钮的高度计。分行时另加状态的实际换行高度及行间距。
            const float statusWidth =
                ImGui::CalcTextSize(layout.m_status.data()).x;
            layout.m_inlineCancel =
                statusWidth + style.ItemSpacing.x +
                    discussionButtonWidth(layout.m_cancelLabel) <=
                width;
            layout.m_extraHeight += row;
            if ( !layout.m_inlineCancel ) {
                layout.m_extraHeight +=
                    ImGui::CalcTextSize(
                        layout.m_status.data(), nullptr, false, width)
                        .y +
                    style.ItemSpacing.y;
            }
        }
        return layout;
    }

    /// @brief 兼容与客户端更新不同步的语言包，尤其是旧版资源缺失的静默字段。
    /// @param text 缓存持有的以空字符结尾的译文，不传入用户生成的标题。
    /// @return 优先采用现有翻译；未解析的键回退到当前语言。
    /// @warning 每行只检查固定前缀，不复制或拼接翻译字符串。
    static const char* notificationText(bool zh, std::string_view text,
                                        const char* cn, const char* en)
    {
        return text.empty() || text.starts_with("ui.gallery.")
                   ? label(zh, cn, en)
                   : text.data();
    }

    /// @brief 目录布局与详情页共用同一份按钮文案。
    /// @warning 布局测量与提交必须使用同一标签，避免旧语言包使按钮换行。
    static const char* notificationTitle(bool zh)
    {
        return notificationText(zh,
                                TR_CACHE("ui.gallery.notifications").view(),
                                "展览通知",
                                "Notifications");
    }

    /// @brief 目录与详情共用的分类静默菜单，只修改本人今后的提醒。
    /// @param post 当前行快照，跨帧只保留其编号和已确认的偏好。
    /// @param title 宽版与窄版标签可不同；弹层仍使用相同的固定标识。
    /// @param zh 仅供缺失翻译时回退，不改变远端分类的含义。
    /// @pre 仅对已登录用户调用。目录另由发布者权限控制按钮可见性。
    /// @param size 窄版目录沿用其它发布者操作的触摸尺寸。
    /// @warning 仅点击时读取单条详情；滚动、翻页、定时刷新均不追加网络请求。
    void drawNotificationSettings(const Post& post, bool zh, const char* title,
                                  ImVec2 size = {})
    {
        // 目录和详情共享同一前台任务槽，同一时刻至多有一个弹窗目标。
        // 后台刷新只更新目录数组，不会覆盖弹窗已确认的选择。
        if ( FeedbackButton(title, size) ) {
            // 目录中重新打开任意一行都要放弃上次读到的掩码，即使前后是同一篇展览。
            // 其他设备可能已经修改过这份偏好，本次提交必须基于最新读数。
            m_mutePost         = post.m_id;
            m_notificationMask = post.m_muteMask;
            // 公共列表不携带静默位。打开时才请求，不能把缺省值当成全部接收。
            // 详情已有当前账号的偏好，可直接展开；两处修改使用相同的写入目标。
            if ( !m_notificationMask )
                send(GalleryAction::ReadMute,
                     { { "type", "gallery_get" }, { "id", m_mutePost } },
                     true);
            FeedbackOpenPopup("GalleryMute");
        }
        // 异步结果落地之前也必须逐帧提交原弹窗。关闭时不持有列表行指针，
        // 后续回执只更新该帖编号对应的偏好，不会再次弹出窗口。
        if ( m_mutePost != post.m_id || !ImGui::BeginPopup("GalleryMute") )
            return;
        ImGui::TextDisabled("%s",
                            notificationText(zh,
                                             TR_CACHE("ui.gallery.mute").view(),
                                             "静默此展览的通知",
                                             "Mute for this exhibition"));
        if ( !m_notificationMask ) {
            // 读取失败时关闭后可重试，不允许用未初始化的状态覆盖原偏好。
            if ( !m_error.empty() )
                ImGui::TextUnformatted(errorMessage(m_error, zh));
            else
                ImGui::TextDisabled("%s", label(zh, "正在读取…", "Loading…"));
        } else {
            const auto mask = *m_notificationMask;
            // 这里的零是有效值，表示三个类别均接收，不等同于缺失字段。
            // 关闭静默不会回补此前的消息，因此只显示已持久化的状态。
            // 一次只切换一个分类，待服务确认完整掩码后再允许下次操作。
            // 位值是服务端协议的一部分，与界面上的排列顺序无关。
            // 评论与楼中楼共用一位，切换点赞通知时保留另外两类的设定。
            const auto option = [&](int bit, const char* text) {
                bool muted = (mask & bit) != 0;
                if ( FeedbackCheckbox(text, &muted) )
                    send(GalleryAction::Mute,
                         { { "type", "gallery_set_mute" },
                           { "id", m_mutePost },
                           { "muteMask", mask ^ bit } },
                         true);
            };
            ImGui::BeginDisabled(m_job.valid() || m_dialogPending);
            option(1,
                   notificationText(zh,
                                    TR_CACHE("ui.gallery.mute_comments").view(),
                                    "评论和回复",
                                    "Comments and replies"));
            option(
                2,
                notificationText(zh,
                                 TR_CACHE("ui.gallery.mute_annotations").view(),
                                 "批注",
                                 "Annotations"));
            option(4,
                   notificationText(zh,
                                    TR_CACHE("ui.gallery.mute_likes").view(),
                                    "赞",
                                    "Likes"));
            ImGui::EndDisabled();
            // 写入失败保留原勾选，错误贴近选项显示，用户可在原处再次操作。
            if ( m_action == GalleryAction::Mute && !m_error.empty() )
                ImGui::TextUnformatted(errorMessage(m_error, zh));
        }
        ImGui::EndPopup();
    }

    /// @brief 将展览楼层限制在上方滚动区，将当前输入固定到侧栏底部。
    /// @warning 每帧只绘制已取得的楼层，提交和刷新都在后台执行。
    /// @param zh 仅切换控件文案，远端正文不会进入格式串或修改 ImGui 控件的 ID。
    /// @details
    /// 列表与正文编辑不共享滚动位置。分页、引用定位和重载只影响上方面板。
    /// 访客保留浏览和按时间定位能力，写入仍要求服务端确认账户。
    void drawActiveDiscussion(bool zh)
    {
        if ( m_activeExhibition == 0 || m_activeExhibition != m_postId ) return;
        // 此处只关闭讨论操作，不请求关闭项目；用户仍可处理本地未保存工作。
        // 若需要返回目录，沿用侧栏展览入口原有的关闭和保存确认流程。
        if ( m_missingPost ) {
            wrapped(label(
                zh, "这篇展览已删除。", "This exhibition has been deleted."));
            return;
        }
        // 侧栏只浏览讨论。画布与批注表触发的单独编辑窗口不会改变评论分页。
        const bool busy = m_job.valid() || m_dialogPending;
        if ( m_discussionRoot ) {
            ImGui::BeginDisabled(busy);
            // 标题行与发布表单共用箭头绘制，保持背景和悬浮边线一致。
            if ( galleryBackButton(
                     "BackToDiscussion",
                     label(zh, "返回讨论", "Back to discussion")) )
                leaveDiscussionThread();
            ImGui::EndDisabled();
        }
        // 先画返回键再拦截失效串，不能把读者困在没有操作入口的空页。
        if ( m_missingThread ) {
            wrapped(label(
                zh, "这条主评论已删除。", "This comment has been deleted."));
            return;
        }
        // 消息发布失败不会重置编辑器焦点。错误在回复或重试前仍留在侧栏可见处。
        if ( !m_error.empty() ) wrapped(errorMessage(m_error, zh));
        if ( m_reactionFailed )
            wrapped(label(zh,
                          "赞踩同步失败，请重试。",
                          "Could not sync votes. Please try again."));
        if ( m_job.valid() && m_action == GalleryAction::Discuss &&
             !m_commentImages.m_slots.empty() )
            ImGui::TextDisabled("%s",
                                label(zh, "正在发送图片…", "Sending images…"));
        pollImagePastes(m_commentImages);
        if ( m_editEntry == 0 && m_commentImages.m_error )
            wrapped(errorMessage(m_commentImages.m_error, zh));

        // 预留表单在当前宽度下需要的所有操作行。
        // 页脚高度取自当前字体度量，在高 DPI、窄侧栏与移动抽屉中保持同一基线。
        // 回复状态属于页脚；上方楼层仍全部由子窗口裁剪。
        const float line       = ImGui::GetTextLineHeightWithSpacing();
        const float row        = ImGui::GetFrameHeightWithSpacing();
        const auto  composer   = measureDiscussionComposer(zh);
        const auto  priorEdit  = m_editEntry;
        const auto  priorReply = m_replyTarget;
        const float footer = m_signedIn
                                 ? 6.0F * line + row + composer.m_extraHeight
                                 : 3.0F * line;
        // 仅由用户主动发起的业务操作可能占用此槽。周期读取不改变整页透明度，
        // 也不重置子窗口的滚动、文本光标或正打开的管理菜单。
        ImGui::BeginDisabled(busy);
        // 按楼层 ID 导航发生在这个滚动容器，之后恢复父作用域绘制发送控件。
        if ( std::exchange(m_resetDiscussionScroll, false) )
            ImGui::SetNextWindowScroll({ -1.0F, 0.0F });
        if ( ImGui::BeginChild("GalleryDiscussionEntries", { 0, -footer }) )
            drawEntries(zh);
        ImGui::EndChild();
        ImGui::EndDisabled();
        // 延迟到所有行绘制结束，避免导航修改当前正在迭代的分页。
        openDiscussionThread();
        // 点击楼层里的回复或编辑后，先换控件文案再接受输入。
        // 已提交的列表高度在下一帧按新的草稿状态同步。
        drawCommentForm(zh,
                        m_editEntry != priorEdit || m_replyTarget != priorReply
                            ? measureDiscussionComposer(zh)
                            : composer);
    }

    /// @brief 从目前看到的楼层初始化草稿和修订基线。
    /// @param entry 完整且确认归属于当前用户的评论，不能传入截断的预览。
    /// @details 后台刷新仍可更新页面，但不能推进这份草稿的编辑基线。
    /// @warning 仅在用户显式选择编辑时复制一条正文。
    void beginEdit(const Entry& entry)
    {
        // 发送后晚到的背景回包可能换掉整页内容；草稿必须保存本次选中条目的副本。
        m_editEntry        = entry.m_id;
        m_editHasImages    = !entry.m_imageIds.empty();
        m_editRevision     = m_entryRevision;
        m_editOriginalBody = entry.m_body;
        m_editMessage.fill(0);
        std::copy_n(entry.m_body.data(),
                    std::min(entry.m_body.size(), m_editMessage.size() - 1),
                    m_editMessage.data());
        ++m_messageInputId;
        m_focusMessage = true;
    }

    /// @brief 发布页、详情页和回复层共享的返回箭头。
    /// @param id 稳定控件作用域，用于区分不同的返回目标。
    /// @param tooltip 当前返回目的地的文案。
    /// @return 本帧由鼠标或键盘触发时为真。
    /// @warning 每帧只调整按钮局部样式并绘制边界。
    static bool galleryBackButton(const char* id, const char* tooltip)
    {
        // 与面板融合，只在鼠标指向时补画边框；键盘继续使用 ImGui 的导航反馈。
        constexpr ImVec4 transparent{};
        ImGui::PushStyleColor(ImGuiCol_Button, transparent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, transparent);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0F);
        ImGui::PushID(id);
        const bool back = FeedbackSmallButton(ICON_MMM_ARROW_LEFT);
        ImGui::PopID();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        // 边线与按钮使用同一裁剪区，不额外创建会参与布局或抢走焦点的控件。
        if ( ImGui::IsItemHovered() ) {
            ImGui::GetWindowDrawList()->AddRect(
                ImGui::GetItemRectMin(),
                ImGui::GetItemRectMax(),
                ImGui::GetColorU32(ImGuiCol_Border),
                ImGui::GetStyle().FrameRounding);
            ImGui::SetItemTooltip("%s", tooltip);
        }
        return back;
    }

    /// @brief 绘制讨论行的小型文字操作，悬浮时仍遵循统一按钮反馈。
    /// @param text 可见操作文案或带稳定后缀的控件标签。
    /// @return 该控件收到一次激活时返回真。
    /// @warning 每帧只修改当前按钮的样式栈，不持有焦点或纹理资源。
    static bool discussionButton(const char* text)
    {
        // 固定的文字留位使无悬浮时也可通过键盘访问该操作。
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{});
        ImGui::PushStyleColor(ImGuiCol_Text,
                              ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        const bool clicked = FeedbackSmallButton(text);
        ImGui::PopStyleColor(2);
        return clicked;
    }

    /// @brief 以一个按键绘制头像与名称，点击任一位置都打开同一详情。
    /// @param post 署名所在的展览。
    /// @param entry 楼层编号，发布者使用零。
    /// @param creatorId 可打开的公开资料标识，匿名或缺失资料则展示普通署名。
    /// @param digest 由公开投影提供，独立账号缺省时异步查询当前版本。
    /// @param author 已完成匿名替换的可见显示名称。
    /// @param side 以当前字体尺度计算的头像边长。
    /// @param floor 非空时在署名行右端绘制楼层，点击范围仍然只覆盖创作者。
    /// @details 形状由观看者的设置决定。主评论、回复和跳转预览共用此入口。
    /// 匿名、无图和加载中的占位与实际头像占用相同空间。
    /// @warning 每帧只读内存中的形状设置；缺失资源按可见区域异步获取。
    /// @details 显示时没有图像仍保留按钮的键盘焦点与触摸大小。
    /// 头像异步完成后只改变纹理数据，不改变用户正在命中的位置。
    void drawCreatorBadge(std::int64_t post, std::int64_t entry,
                          const std::string& creatorId,
                          const std::string& digest, const char* author,
                          float side, const char* floor = nullptr)
    {
        const auto& style   = ImGui::GetStyle();
        const float gap     = style.ItemInnerSpacing.x;
        auto        text    = ImGui::CalcTextSize(author);
        const float natural = side + gap + text.x + style.FramePadding.x;
        const float width   = ImGui::GetContentRegionAvail().x;
        // 楼层和姓名按同一字号测量。只有主楼在右侧留空，其他调用不消耗额外间距。
        const auto tag =
            floor && *floor ? ImGui::CalcTextSize(floor) : ImVec2{};
        // 左侧头像由外层缩进，右侧同样预留一份内边距，避免楼层紧贴滚动条。
        const float space = tag.x + gap + style.FramePadding.x;
        const float reserved =
            tag.x > 0.0F && width >= side + space ? space : 0.0F;
        // available 只包含身份控件，楼层号另由右侧独立绘制。
        // 零宽按钮会采用默认尺寸，保留一个像素以免控件重新扩展到操作列。
        const float available = std::max(1.0F, width - reserved);
        float       wrap      = 0.0F;
        float       offsetX   = side + gap;
        float       offsetY   = 0.0F;
#ifdef MMM_MOBILE
        // 触屏无法依赖悬停查看全名。使用当前单元格给出的剩余空间，
        // 状态列和主楼序号均不参加换行，不会被长用户名覆盖。
        if ( text.x > available - offsetX ) {
            // 狭窄到头像旁连两个全角字都放不下时，让姓名独占头像下一行。
            // 右列的状态和按钮仍以头像对齐，不用缩小触摸范围。
            if ( available - offsetX < ImGui::GetFontSize() * 2.0F ) {
                offsetX = 0.0F;
                offsetY = side + style.ItemInnerSpacing.y;
            }
            // ImGui 以零表示禁止换行；上面的独占行分支保证剩余宽度为正。
            wrap = available - offsetX;
            text = ImGui::CalcTextSize(author, nullptr, false, wrap);
        }
#endif
        // 点击范围和裁剪区都要包含最后一行，表格以此高度推进下一条记录。
        const ImVec2 size{ std::min(natural, available),
                           std::max(side, offsetY + text.y) };
        // 控件 ID 来自外层楼层或帖子。不把远端名称解释为 ImGui 标签后缀。
        const auto   min = ImGui::GetCursorScreenPos();
        const ImVec2 max{ min.x + side, min.y + side };
        const bool   visible = ImGui::IsRectVisible(size);
        // 公开标识缺失通常来自匿名投影、旧服务器或已注销的账号。
        // 这些记录仍占正常显示尺寸，但不会使用用户名推断公开链接。
        if ( creatorId.empty() ) {
            ImGui::Dummy(size);
        } else {
            // 整体使用标准按钮反馈，无悬浮时避免在署名背后显示额外按钮底色。
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{});
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0F);
            // 名字作为绘制文本，带有标签分隔符也不会改变控件身份。
            const bool clicked = FeedbackButton("##CreatorBadge", size);
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            if ( clicked ) m_manager->openPublicCreator(creatorId, author);
            if ( ImGui::IsItemHovered() ) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                // 外接鼠标只在文字被裁剪时需要提示，完整折行时不重复遮挡姓名。
                if ( size.x < natural && wrap == 0.0F &&
                     ImGui::GetIO().MouseSource !=
                         ImGuiMouseSource_TouchScreen )
                    ImGui::SetItemTooltip("%s", author);
            }
        }
        if ( visible ) {
            // 每次绘制读取当前偏好，切换形状时直接重新裁剪已缓存的纹理。
            const bool circular =
                Config::AppConfig::instance().creatorAvatarCircular();
            const float radius = side * 0.5F;
            // 矩形沿用主题圆角上限，与工作区头像在小尺寸下保持同样的区分度。
            const auto rounding =
                circular
                    ? radius
                    : std::min(ImGui::GetStyle().FrameRounding, side * 0.2F);
            auto* draw = ImGui::GetWindowDrawList();
            // 楼层在头像裁剪区外，与姓名垂直居中。降低正文的不透明度以区分层级。
            // 极端窄窗无法放下完整序号时优先保留可点击头像，避免越过相邻面板。
            if ( reserved > 0.0F )
                draw->AddText({ min.x + width - style.FramePadding.x - tag.x,
                                min.y + (side - tag.y) * 0.5F },
                              ImGui::GetColorU32(ImGuiCol_Text, 0.7F),
                              floor);
            // 在默认头像、实际图像和长名字之间都使用同一个裁剪区。
            // 图像尺寸从已验证的纹理缓存读取，不参与控件宽度测量。
            draw->PushClipRect(min, { min.x + size.x, min.y + size.y }, true);
            // 与上面的高度计算使用同一字体和折行宽度。多行从头像顶端开始，
            // 单行在头像旁垂直居中，不能让长名称首行向上越过裁剪区。
            const float top = offsetY > 0.0F
                                  ? offsetY
                                  : std::max(0.0F, (side - text.y) * 0.5F);
            draw->AddText(nullptr,
                          0.0F,
                          { min.x + offsetX, min.y + top },
                          ImGui::GetColorU32(ImGuiCol_Text),
                          author,
                          nullptr,
                          wrap);
            // 命中检测和实际绘制共用可见性判定。裁剪区之外不触发后台资料读取。
            if ( const auto* image =
                     visibleAvatar(post, entry, creatorId, digest) ) {
                // 旧头像按中心取正方形，两种形状都不拉伸原图。
                const float aspect = image->m_aspect;
                const float u = (1.0F - std::min(1.0F, 1.0F / aspect)) * 0.5F;
                const float v = (1.0F - std::min(1.0F, aspect)) * 0.5F;
                draw->AddImageRounded(image->m_id,
                                      min,
                                      max,
                                      { u, v },
                                      { 1.0F - u, 1.0F - v },
                                      IM_COL32_WHITE,
                                      rounding);
                draw->PopClipRect();
                return;
            }
            // 通用占位只继承观看者的形状偏好，匿名作者不暴露个人外观。
            const ImVec2 mid{ min.x + radius, min.y + radius };
            const auto   color = ImGui::GetColorU32(ImGuiCol_FrameBg);
            if ( circular )
                draw->AddCircleFilled(mid, radius, color);
            else
                draw->AddRectFilled(min, max, color, rounding);
            constexpr char PERSON[] = "\uF007";
            const auto     size     = ImGui::CalcTextSize(PERSON);
            draw->AddText({ mid.x - size.x * 0.5F, mid.y - size.y * 0.5F },
                          ImGui::GetColorU32(ImGuiCol_TextDisabled),
                          PERSON);
            draw->PopClipRect();
        }
    }

    /// @brief 引用父楼层只保留一处轻量入口，远页引用按原稳定 ID 查找。
    /// @param entry 完整回复，其直接父级可能早于当前分页。
    /// @param zh 是否显示简体中文。
    /// @details 背景轮询不会改变滚动目标；找到引用后只定位一次。
    /// @warning 热路径只处理点击与本页查找；远页读取是显式异步查询。
    void drawEntryReference(const Entry& entry, bool zh)
    {
        ImGui::TextDisabled("%s", label(zh, "回复", "In reply to"));
        discussionSameLineIfFits(
            discussionButtonWidth(entry.m_parentLabel.c_str()), 2.0F);
        if ( !discussionButton(entry.m_parentLabel.c_str()) ) return;
        m_jumpEntry = entry.m_parent;
        // 如果目标已绘制过，下一个显示帧消费一次滚动请求即可，不重新抓取本页。
        if ( std::ranges::find(m_entries, m_jumpEntry, &Entry::m_id) ==
             m_entries.end() )
            requestEntries(m_jumpEntry - 1);
    }

    /// @brief 在正文下方显示本地时间和轻量操作，把管理权限收进右侧菜单。
    /// @param entry 当前分页提供的权威归属及匿名展示状态。
    /// @param zh 当前讨论 UI 使用的文案语言。
    /// @details 时间可在正文列中折行，回复和管理菜单优先保持在同一条操作行。
    /// @warning 每帧只做布局和输入；定位及写入分别转交逻辑或后台任务。
    void drawEntryFooter(const Entry& entry, bool zh)
    {
        const float  width    = ImGui::GetContentRegionAvail().x;
        const float  right    = ImGui::GetCursorScreenPos().x + width;
        const float  font     = ImGui::GetFontSize();
        const auto*  reply    = label(zh, "回复", "Reply");
        const float  gap      = ImGui::GetStyle().ItemSpacing.x;
        const bool   showMenu = m_signedIn && entry.m_own;
        const ImVec2 size{ font * 1.85F, ImGui::GetFrameHeight() };
        // 同行时一次预留整组控件；单独测回复会把菜单孤立在下一行。
        const float actions =
            discussionButtonWidth(reply) + (showMenu ? gap + size.x : 0.0F);
        const bool inlineActions =
            m_signedIn &&
            ImGui::CalcTextSize(entry.m_created.c_str()).x + gap + actions <=
                width;
        if ( inlineActions ) ImGui::AlignTextToFramePadding();
        // 优先在日期与时分之间自然折行，保留全部时间信息。
        ImGui::PushTextWrapPos();
        ImGui::TextDisabled("%s", entry.m_created.c_str());
        ImGui::PopTextWrapPos();
        if ( m_signedIn ) {
            if ( inlineActions ) ImGui::SameLine();
            if ( discussionButton(reply) ) {
                if ( !m_discussionRoot ) {
                    // 顶层的回复操作直接打开该楼层串，并在串内聚焦输入框。
                    m_jumpThread          = entry.m_id;
                    m_threadPreviewTarget = 0;
                    m_replyOnEnter        = true;
                } else {
                    // 在串内切换回复对象不会开启新层，仍用同一输入框。
                    changeReplyTarget(entry.m_id);
                    m_focusMessage = true;
                }
            }
        }

        if ( entry.m_reactionsAvailable ) drawEntryReactions(entry, zh);

        // 菜单仅显示当前用户可管理的条目。极窄侧栏时换行，防止与日期重叠。
        if ( !showMenu ) return;
        // 只移动同一页脚行的最后一个控件。过窄换到下一行而不是让日期失去可见区域。
        // 保留操作的阅读顺序，菜单只在当前位置能容纳自身时向右对齐。
        // popup 的 ID
        // 属于楼层，网络返回新内容时同编号的菜单不会误绑定另一条评论。
        const float x = right - size.x;
        discussionSameLineIfFits(size.x);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                             std::max(0.0F, x - ImGui::GetCursorScreenPos().x));
        // 可点击面积遵循普通按钮，图标由三个圆形居中绘制，不依赖字体的标点基线。
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{});
        const bool more = FeedbackButton("##EntryActionsButton", size);
        ImGui::PopStyleColor();
        const auto   min = ImGui::GetItemRectMin();
        const auto   max = ImGui::GetItemRectMax();
        const ImVec2 center{ (min.x + max.x) * 0.5F, (min.y + max.y) * 0.5F };
        const auto   color = ImGui::GetColorU32(ImGuiCol_Text);
        for ( int dot = -1; dot <= 1; ++dot )
            ImGui::GetWindowDrawList()->AddCircleFilled(
                { center.x + dot * font * 0.26F, center.y },
                font * 0.07F,
                color);
        if ( more ) ImGui::OpenPopup("EntryActions");
        ImGui::SetItemTooltip("%s", label(zh, "更多操作", "More actions"));
        if ( ImGui::BeginPopup("EntryActions") ) {
            if ( FeedbackMenuItem(label(zh, "编辑", "Edit")) ) beginEdit(entry);
            if ( FeedbackMenuItem(entry.m_anonymous
                                      ? label(zh, "改为公开", "Show name")
                                      : label(zh, "改为匿名", "Hide name")) )
                setAnonymous(entry.m_id, !entry.m_anonymous);
            // 完整楼层的菜单与预览分离，避免误删截断文字对应的其他回复。
            if ( FeedbackMenuItem(label(zh, "删除", "Delete")) )
                confirmEntryDeletion(entry, false);
            ImGui::EndPopup();
        }
    }

    /// @brief 将一条回执合入当前可见的评论快照，保留发送后新增的选择。
    /// @param result 含发送时的绝对选择。计数为负说明服务端结果尚不确定。
    /// @details 只推进已确认的基线，不用整页重载打断用户的输入。
    /// 这里不能推算帖子的修订号，其他用户也可能在同一期间更新讨论。
    /// @warning 仅在批次完成时定位受影响的楼层，常态绘制不遍历评论页。
    void acceptReaction(const Network::GalleryReaction& result)
    {
        const auto it = m_reactions.find({ result.m_post, result.m_entry });
        if ( it == m_reactions.end() ) return;
        // 同一楼层至多一个请求在途。来回切换后仍与发送值相同也无需再发。
        // 如果在途期间点了撤销，即使与旧页面相同也要等本次确认后再送出。
        const bool newer = it->second.m_target != result.m_value;
        if ( newer )
            it->second.m_sending = false;
        else
            m_reactions.erase(it);
        // 用户可能已经切换到另一张谱面。旧帖仍能写完，但不能清除新帖的查询。
        if ( result.m_post != m_postId ) return;
        // 画布与详情共用批注快照，但投票不改变批注文本、署名和锚点。
        // 本地确认只替换交互字段，不必向逻辑线程重复发送整份表格。
        // 批注和评论的条目编号全局唯一。批注按编号分页，因此只需二分查找。
        // 同步时把旧请求从接收槽取下，避免晚到的旧票数覆盖用户刚刚确认的操作。
        auto annotation = std::ranges::lower_bound(
            m_annotations, result.m_entry, {}, &Entry::m_id);
        if ( annotation != m_annotations.end() &&
             annotation->m_id == result.m_entry ) {
            m_annotationRefresh = {};
            // 保留上一次修订，下一轮仍能检测到投票期间其他人的批注变动。
            m_nextMarkerPoll = 0.0;
            if ( result.m_likes < 0 ) {
                // 可能只有回执丢失，复用下次版本检查决定是否重新读取批注。
                if ( !newer ) m_failedAnnotation = result.m_entry;
            } else {
                // 后续同步成功后，其他楼层的错误仍需保留。
                if ( m_failedAnnotation == result.m_entry )
                    m_failedAnnotation = 0;
                // 一次回执同时覆盖两侧计数。切换投票时，另一侧可能恰好归零。
                // 保留新点击的本地覆盖，防止慢回执把用户的选择跳回前一票。
                annotation->m_dislikes = result.m_dislikes;
                annotation->m_likes    = result.m_likes;
                annotation->m_reaction = result.m_value;
            }
            return;
        }
        // 静默读取可能早于本轮写入，不能让晚到的旧页覆盖已确认的票数。
        // 不改变滚动锚点、楼层游标或草稿，下一次定时刷新仍按正常周期执行。
        m_entryRefresh = {};
        if ( result.m_likes < 0 ) {
            // 撤掉本地覆盖就会显示上次确认值。丢回执也可能实际写入，静默复核。
            if ( !newer ) m_reactionFailed = true;
            m_nextEntriesPoll = 0.0;
            return;
        }
        // 展开回复时主楼独立于分页列表。已翻走的楼层由下次加载取得最新值。
        // 回执包含其他人的票数，直接替换基线，不能再加本地预测的差量。
        const auto apply = [&](Entry& entry) {
            entry.m_reaction = result.m_value;
            entry.m_likes    = result.m_likes;
            entry.m_dislikes = result.m_dislikes;
        };
        if ( m_discussionRoot && m_discussionRoot->m_id == result.m_entry )
            apply(*m_discussionRoot);
        else if ( auto row = std::ranges::find(
                      m_entries, result.m_entry, &Entry::m_id);
                  row != m_entries.end() )
            apply(*row);
    }

    /// @brief 赞踩共用一个停手时间，跨楼层合并，同一时刻只允许一批写入。
    /// @details 只有派发和收回时才遍历待同步的楼层。其间即使新增其他评论的
    /// 操作，也由下一批一起提交，保证旧回执不能覆盖后发请求。
    /// @warning 每帧只检查队列、时钟及任务就绪状态，禁止等待网络或休眠消抖。
    void pollReactions()
    {
        if ( m_reactionJob.valid() ) {
            // 显式翻页也可能读到了旧数据。先让主任务消费该页，再应用写回结果。
            // 等待期间仍以最新本地选择绘制，不需要给讨论区加忙碌遮罩。
            if ( (m_job.valid() && m_action == GalleryAction::Entries) ||
                 m_reactionJob.wait_for(std::chrono::seconds{ 0 }) !=
                     std::future_status::ready )
                return;
            for ( const auto& result : m_reactionJob.get() )
                acceptReaction(result);
        }
        // 网络耗时可能已超过停手时间。收回任务后沿用上次点击的截止点，
        // 不以回包时间重新计时，否则慢连接下的连续切换会多等一个周期。
        if ( m_reactions.empty() ||
             std::chrono::steady_clock::now() < m_sendReactionsAt )
            return;
        // 只有确定要发送才复制凭据和构造快照。工作线程不持有界面或评论地址。
        auto  snapshot = session(true);
        auto* pool     = Runtime::AppThreadPool::instance().getFileThreadPool();
        if ( !snapshot || !pool ) {
            if ( !pool ) m_error = "worker_unavailable";
            m_reactions.clear();
            return;
        }
        // 入队前冻结发送值。之后界面仍可改写目标，不与工作线程共享容器。
        std::vector<Network::GalleryReaction> batch;
        batch.reserve(m_reactions.size());
        for ( auto& [key, pending] : m_reactions ) {
            pending.m_sending = true;
            batch.push_back({ key.first, key.second, pending.m_target });
        }
        m_reactionJob = pool->enqueue([snapshot = std::move(*snapshot),
                                       batch    = std::move(batch)]() mutable {
            return Network::setGalleryReactions(snapshot, std::move(batch));
        });
    }

    /// @brief 通过现有展览任务槽派发点赞列表查询。
    /// @details 名单是服务端确认过的公开身份，不从本地预测的票数拼装。
    /// @warning 由显式点击调用，常态绘制不触发消息写入。
    void requestLikers(Json request)
    {
        if ( auto snapshot = session(true) ) {
            request["id"] = m_postId;
            enqueue(GalleryAction::Likers,
                    [snapshot = std::move(*snapshot),
                     request  = std::move(request)]() mutable {
                        JobResult result;
                        result.m_response = Network::requestGallery(
                            snapshot, std::move(request));
                        return result;
                    });
        }
    }

    /// @brief 绘制单条评论的反应按钮以及本人评论的点赞名单入口。
    /// @param bubbleButtonWidth
    /// 连线卡片分给每个控件的宽度，零表示详情页自由换行。
    /// @param entry 最近一次读页或写回确认的楼层，不保存本地未确认状态。
    /// @param zh 决定点赞名单及其分页操作的语言。
    /// @param annotation 批注与评论共用反应按钮，失败状态分别显示在各自详情中。
    /// @details 在服务端快照上只叠加本人的一票，刷新与回执都不会重复加减。
    /// @warning 每帧只格式化固定长按钮标签，列表查询由点击触发。
    void drawEntryReactions(const Entry& entry, bool zh,
                            bool  annotation        = false,
                            float bubbleButtonWidth = 0.0F)
    {
        // 只查找，不为可见但未操作的评论分配记录。翻页返回时沿用同一份选择。
        const auto key = std::pair{ m_postId, entry.m_id };
        const auto it  = m_reactions.find(key);
        const auto target =
            it == m_reactions.end() ? entry.m_reaction : it->second.m_target;
        // 两个按钮共用同一帧的选择。只调整发生变化的一侧，容忍异常计数边界。
        const auto projected = [&](std::int64_t count, int value) {
            // 静默刷新有可能先于写回任务读到用户的新票，此时已经计入总数。
            if ( target == entry.m_reaction ) return count;
            if ( target == value && count < INT64_MAX ) return count + 1;
            if ( entry.m_reaction == value && count > 0 ) return count - 1;
            return count;
        };
        const auto likes = projected(entry.m_likes, 1);
        const auto vote  = [&](const char*  icon,
                               const char*  control,
                               std::int64_t count,
                               int          value,
                               ImVec4       tint) {
            std::array<char, 64> text{};
            fmt::format_to_n(text.data(),
                             text.size() - 1,
                             "{} {}###{}",
                             icon,
                             count,
                             control);
            const bool selected = target == value;
            bool       changed  = false;
            ImGui::BeginDisabled(!m_signedIn || m_job.valid());
            if ( bubbleButtonWidth > 0.0F ) {
                // 连线气泡的正文已经完成布局，只允许在固定的页脚内横排。
                // 使用独立的图标身份，计数变化时仍能收到按下对应的释放。
                if ( value == -1 ) ImGui::SameLine();
                const bool compact =
                    discussionButtonWidth(text.data()) > bubbleButtonWidth;
                // 图标模式也保留同一个隐藏 ID，切换显示精度不会打断按键。
                if ( compact ) {
                    text.fill(0);
                    fmt::format_to_n(
                        text.data(), text.size() - 1, "{}###{}", icon, control);
                }
                changed = FeedbackSelectableButton(
                    text.data(),
                    selected,
                    { bubbleButtonWidth, ImGui::GetFrameHeight() });
                // 窄栏容不下完整计数时，在悬停时提供准确数字。
                if ( compact && ImGui::IsItemHovered() )
                    ImGui::SetTooltip(
                        "%s %lld", icon, static_cast<long long>(count));
            } else {
                discussionSameLineIfFits(discussionButtonWidth(text.data()));
                // 选中只覆盖文字色，按钮的交互与皮肤反馈仍通过公共入口。
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4{});
                if ( selected ) ImGui::PushStyleColor(ImGuiCol_Text, tint);
                changed = FeedbackSmallButton(text.data());
                if ( selected ) ImGui::PopStyleColor();
                ImGui::PopStyleColor();
            }
            ImGui::EndDisabled();
            if ( changed ) {
                auto& pending    = m_reactions[key];
                pending.m_target = selected ? 0 : value;
                // 停手前回到原值可直接抵消，已发出的请求则必须保留反向操作。
                if ( !pending.m_sending &&
                     pending.m_target == entry.m_reaction )
                    m_reactions.erase(key);
                // 评论与批注可分别在独立窗口中提交，不互相清空失败状态。
                if ( !annotation )
                    m_reactionFailed = false;
                else if ( entry.m_id == m_failedAnnotation )
                    m_failedAnnotation = 0;
                // 每次点击立即生效，只推迟网络发送。跨楼层的连点也复用一次握手。
                m_sendReactionsAt = std::chrono::steady_clock::now() +
                                    std::chrono::milliseconds{ 400 };
            }
        };
        vote(ICON_MMM_THUMBS_UP,
             "GalleryLike",
             likes,
             1,
             { 0.24F, 0.57F, 1.0F, 1.0F });
        // 点踩与点赞互斥，再次选择同一反应会撤销。
        vote(ICON_MMM_THUMBS_DOWN,
             "GalleryDislike",
             projected(entry.m_dislikes, -1),
             -1,
             { 1.0F, 0.30F, 0.34F, 1.0F });
        // 气泡不展开点赞名单，名单仍在批注表详情中查看。
        if ( bubbleButtonWidth > 0.0F || !m_signedIn || !entry.m_own ) return;

        const auto* more = label(zh, "查看点赞", "View likes");
        if ( likes > 0 ) {
            discussionSameLineIfFits(discussionButtonWidth(more));
            ImGui::BeginDisabled(m_job.valid());
            const bool open = discussionButton(more);
            ImGui::EndDisabled();
            if ( open ) {
                m_likers.clear();
                m_likersNext.clear();
                FeedbackOpenPopup("GalleryLikers");
                requestLikers({ { "type", "gallery_likers" },
                                { "entryId", entry.m_id } });
            }
        }
        // 弹层 ID 继承评论 ID。切到其它评论不会误把旧结果绑定到新用户列表。
        // 最小宽度给头像和用户名留出空间，避免只有标题的加载帧把后续名单裁成一个字。
        const auto work = ImGui::GetMainViewport()->WorkSize;
        ImGui::SetNextWindowSizeConstraints(
            { std::min(work.x, ImGui::GetFontSize() * 16.0F), 0.0F },
            { work.x, work.y });
        if ( !ImGui::BeginPopup("GalleryLikers") ) return;
        ImGui::TextUnformatted(label(zh, "点赞的创作者", "Liked by"));
        for ( const auto& person : m_likers ) {
            ImGui::PushID(person.m_creatorId.c_str());
            drawCreatorBadge(0,
                             0,
                             person.m_creatorId,
                             person.m_avatarDigest,
                             person.m_author.c_str(),
                             ImGui::GetFrameHeight());
            ImGui::PopID();
        }
        if ( m_likers.empty() && !m_job.valid() )
            ImGui::TextDisabled(
                "%s", label(zh, "暂无可显示的账号", "No creators to show"));
        if ( !m_likersNext.empty() && !m_job.valid() &&
             FeedbackButton(label(zh, "下一页", "Next page")) )
            requestLikers({ { "type", "gallery_likers" },
                            { "entryId", entry.m_id },
                            { "afterCreatorId", m_likersNext } });
        ImGui::EndPopup();
    }

    /// @brief 在完整评论下排版已公开的图片附件。
    /// @details 至多四张，图片按正文区域宽度排列，窄栏至少保留一列。
    /// 网格和回复文字使用同一滚动与裁剪区，图像加载不会改变滚动锚点。
    /// @param ids 当前评论或引用的图片键，空清单不占用布局。
    /// @param zh 是否使用简体中文。折叠回复只显示附件数量。
    /// @details
    /// 列表可见部分才入队，纹理继续复用展览资产缓存、文件校验和渲染准备。
    /// 单张占位不依赖网络返回尺寸，下载完成后不会把下方评论挤离阅读位置。
    /// 只有已读到有效纹理的格子可以打开预览，下载失败不会产生空的弹窗。
    /// @warning 每帧只绘制已加载的像素或小占位，文件读取和解码由后台执行。
    void drawCommentImages(const std::vector<std::string>& ids, bool zh)
    {
        // 折叠回复不传完整 ID，保持仅在打开后的正文列表为图片申请纹理。
        if ( ids.empty() ) return;
        const float width   = std::max(1.0F, ImGui::GetContentRegionAvail().x);
        const float tile    = std::min(ImGui::GetFontSize() * 7.0F, width);
        const float spacing = ImGui::GetStyle().ItemSpacing.x;
        const int   columns =
            std::max(1, static_cast<int>((width + spacing) / (tile + spacing)));
        const ImVec2 size{ tile, tile };
        for ( std::size_t i = 0; i < ids.size(); ++i ) {
            // 窄窗中列数至少为一。按计算好的列数换行，不依赖异步下载的图像比例。
            if ( i % static_cast<std::size_t>(columns) != 0 ) ImGui::SameLine();
            const auto& id      = ids[i];
            const auto  texture = m_textures.find(id);
            const auto  start   = ImGui::GetCursorScreenPos();
            const bool  visible = ImGui::IsRectVisible(size);
            if ( !visible || texture == m_textures.end() ||
                 !texture->second.m_texture ) {
                // 不进行同步探测。失败只按缓存计时重试，滚出屏幕的图片保持占位。
                // 占位没有可点击操作，键盘焦点仍留给可用的文本和按钮。
                ImGui::Dummy(size);
                if ( visible ) {
                    ImGui::GetWindowDrawList()->AddRectFilled(
                        start,
                        { start.x + tile, start.y + tile },
                        ImGui::GetColorU32(ImGuiCol_FrameBg),
                        ImGui::GetStyle().FrameRounding);
                    queueCover(id, COMMENT_IMAGE_PREVIEW_SIDE);
                }
                continue;
            }
            ImGui::PushID(static_cast<int>(i));
            // 主题按钮提供一致的鼠标、键盘与音效反馈。图片以内接布局保留整张内容。
            // 按完整格子记录按钮命中区域，透明图像也能独立打开。
            // 纹理和布局在同一裁剪区提交，滚动到边界时不会覆盖相邻窗口。
            if ( FeedbackButton("##CommentImage", size) ) {
                m_commentImagePreview     = id;
                m_openCommentImagePreview = true;
            }
            ImGui::SetItemTooltip("%s", label(zh, "查看图片", "View image"));
            texture->second.m_used = ++m_imageUse;
            const auto&  image     = texture->second;
            const auto   frame     = image.frame();
            const float  w         = tile * std::min(1.0F, image.m_aspect);
            const float  h = tile * std::min(1.0F, 1.0F / image.m_aspect);
            const ImVec2 pos{ start.x + (tile - w) * 0.5F,
                              start.y + (tile - h) * 0.5F };
            ImGui::GetWindowDrawList()->AddImageRounded(
                frame.texture,
                pos,
                { pos.x + w, pos.y + h },
                frame.uv0,
                frame.uv1,
                IM_COL32_WHITE,
                ImGui::GetStyle().FrameRounding);
            ImGui::PopID();
        }
    }

    /// @brief 展开一张已发表的图片，按视口和原始宽高比限制弹窗。
    /// @param zh 弹窗语言，内部 ID 不随语言切换。
    /// 弹窗只借用当前帧存在的纹理，不延长该条评论或已打开画布的生命周期。
    /// @details 仅缓存公开资产 ID。切换展览后失效，缓存淘汰时继续复用后台读取。
    /// 弹窗与列表共用动画的播放时钟，切换绘制位置不重置帧序列。
    /// @warning 由主窗口每帧推进，缩略图点击与实际绘制可以位于不同窗口。
    void drawCommentImagePreview(bool zh)
    {
        const auto* title = label(zh,
                                  "评论图片###GalleryCommentImage",
                                  "Comment image###GalleryCommentImage");
        if ( std::exchange(m_openCommentImagePreview, false) &&
             !m_commentImagePreview.empty() )
            ImGui::OpenPopup(title);
        bool open = true;
        if ( ImGui::BeginPopupModal(
                 title, &open, ImGuiWindowFlags_AlwaysAutoResize) ) {
            // 换帖或切换账号已清掉图像身份，本帧只消费 ImGui 仍打开的旧模态。
            if ( m_commentImagePreview.empty() ) {
                ImGui::CloseCurrentPopup();
            } else {
                const auto texture = m_textures.find(m_commentImagePreview);
                if ( texture != m_textures.end() &&
                     texture->second.m_texture ) {
                    texture->second.m_used = ++m_imageUse;
                    // 预览不强制放大到当前窗口宽度，窄屏上优先将全部图像放进可见区域。
                    // 用原宽高比计算统一缩放，横屏与纵屏都能看到完整图片。
                    // 位图沿用同一有界预览，不在主渲染线程再次下载或申请 GPU
                    // 资源。
                    const auto  viewport = ImGui::GetMainViewport()->WorkSize;
                    const float aspect   = texture->second.m_aspect;
                    const float w        = std::min(
                        { static_cast<float>(COMMENT_IMAGE_PREVIEW_SIDE),
                          viewport.x * 0.83F,
                          viewport.y * 0.75F * aspect });
                    const auto frame = texture->second.frame();
                    ImGui::Image(
                        frame.texture, { w, w / aspect }, frame.uv0, frame.uv1);
                } else {
                    ImGui::TextDisabled(
                        "%s", label(zh, "正在加载图片…", "Loading image…"));
                    queueCover(m_commentImagePreview,
                               COMMENT_IMAGE_PREVIEW_SIDE);
                }
            }
            ImGui::EndPopup();
        }
        if ( !open ) m_commentImagePreview.clear();
    }

    /// @brief 按头像与正文两列呈现评论和可见的楼层导航。
    /// @param entry 当前根楼层或串内一条回复。
    /// @details 所有串内回复使用同样的缩进深度，直接父级通过引用表达。
    /// 正文、头像、时间与管理菜单在不同宽度下仍共享同一行作用域。
    /// @param zh 选择简体中文楼层控件文案。
    /// @warning 绘制单行，不等待网络或解码头像。
    void drawDiscussionEntry(const Entry& entry, bool zh)
    {
        ImGui::PushID(entry.m_key.c_str());
        ImGui::Separator();
        // 跳到引用或刚发布楼层时只消费一次滚动；轮询不会设置该标志。
        if ( entry.m_id == m_jumpEntry ) {
            ImGui::SetScrollHereY(0.14F);
            m_jumpEntry = 0;
        }
        // 回复沿父层方向缩进并使用较小的头像。跨页引用只改变位置，不复制父正文。
        // 正文在整条署名下方，允许窄窗使用完整可读宽度。
        const float text  = ImGui::GetFontSize();
        const bool  child = entry.m_parent > 0;
        const float inset =
            ImGui::GetStyle().FramePadding.x + (child ? text * 1.15F : 0.0F);
        ImGui::Spacing();
        ImGui::Indent(inset);
        const char* author = entry.m_anonymous || entry.m_author.empty()
                                 ? label(zh, "匿名", "Anonymous")
                                 : entry.m_author.c_str();
        drawCreatorBadge(
            m_postId,
            entry.m_id,
            entry.m_creatorId,
            entry.m_avatarDigest,
            author,
            text * (child ? 1.65F : 2.25F),
            child ? nullptr
                  : (zh ? entry.m_floor.m_zh : entry.m_floor.m_en).c_str());
        // 根已经固定在楼层串开头，只给直接回复其他回复的条目显示引用。
        if ( child && m_discussionRoot &&
             entry.m_parent != m_discussionRoot->m_id )
            drawEntryReference(entry, zh);
        // 正文另起一行。文字即使含有 ImGui 标签或 URL
        // 也按原文显示。
        // 附件放在正文之后、操作之前，空正文时也保留正常的按钮和作者行。
        Graphic::drawEmojiText(entry.m_body);
        drawCommentImages(entry.m_imageIds, zh);
        drawEntryFooter(entry, zh);
        ImGui::Unindent(inset);
        ImGui::Spacing();
        ImGui::PopID();
    }

    /// @brief 每条主评论下展示两条回复摘要，并在末尾提供无边框的更多入口。
    /// @param root 服务端给出的根评论及有界预览。
    /// @param zh 预览文案所用语言。
    /// @details 整条预览通向同一楼层，并留出可由键盘导航的文字入口。
    /// 预览和展开页持有不同的正文快照，缩略内容不会进入回复编辑表单。
    /// 折叠回复只注明图片张数，实际资源读取推迟到进入楼层后。
    /// 不为未展开的图片占用队列，以免影响用户正在查看的评论。
    /// @warning 每帧只绘制已缓存的摘要；点击后再请求楼层串。
    void drawReplyPreviews(const Entry& root, bool zh)
    {
        if ( root.m_previews.empty() ) return;
        const float font = ImGui::GetFontSize();
        // 缩进列按当前字体缩放，预览在窄侧栏下随父级一起折行。
        const float inset = font * 1.65F + ImGui::GetStyle().FramePadding.x;
        ImGui::PushID(root.m_key.c_str());
        ImGui::Indent(inset);
        for ( const auto& preview : root.m_previews ) {
            ImGui::PushID(preview.m_key.c_str());
            drawCreatorBadge(m_postId,
                             preview.m_id,
                             preview.m_creatorId,
                             preview.m_avatarDigest,
                             preview.m_anonymous || preview.m_author.empty()
                                 ? label(zh, "匿名", "Anonymous")
                                 : preview.m_author.c_str(),
                             font * 1.5F);
            // 头像姓名打开创作者，正文和图片摘要保留展开回复串的点击区域。
            ImGui::BeginGroup();
            Graphic::drawEmojiText(preview.m_body);
            if ( preview.m_imageCount > 0 )
                ImGui::TextDisabled(zh ? "%zu 张图片" : "Images: %zu",
                                    preview.m_imageCount);
            ImGui::EndGroup();
            // 预览中没有编辑按钮，进入详情后再从完整投影提供操作。
            if ( ImGui::IsItemHovered() )
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if ( ImGui::IsItemClicked() ) {
                // 预览只浏览，不把选中条目误当成正在编写的回复目标。
                m_jumpThread          = root.m_id;
                m_threadPreviewTarget = preview.m_id;
                m_replyOnEnter        = false;
            }
            ImGui::PopID();
        }
        // 文字按钮保留键盘导航和反馈，不受皮肤默认按钮底色或边框影响。
        constexpr ImVec4 transparent{};
        ImGui::PushStyleColor(ImGuiCol_Button, transparent);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, transparent);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, transparent);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0F);
        const bool more =
            FeedbackSmallButton(label(zh, "更多##Thread", "More##Thread"));
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(3);
        if ( ImGui::IsItemHovered() )
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if ( more ) {
            m_jumpThread          = root.m_id;
            m_threadPreviewTarget = 0;
            m_replyOnEnter        = false;
        }
        ImGui::Unindent(inset);
        ImGui::PopID();
    }

    /// @brief 顶层展示各独立楼层，串内展示一个根与同级缩进的全部分页回复。
    /// @param zh 是否绘制简体中文操作文案。
    /// @details 分页按钮仅更新当前模式的游标，不改变根楼层或编辑中的正文。
    /// 当回复跨页时，根楼层仍使用独立的 ID 作用域和权限。
    /// @warning 热路径仅遍历当前有界页，回复关系由服务端索引解析。
    void drawEntries(bool zh)
    {
        if ( m_discussionRoot ) drawDiscussionEntry(*m_discussionRoot, zh);
        // 只有请求结束才显示空态，避免打开楼层时短暂提示没有回复。
        if ( m_entries.empty() && !m_job.valid() )
            ImGui::TextDisabled(
                "%s",
                m_discussionRoot ? label(zh, "还没有回复", "No replies yet")
                                 : label(zh, "还没有评论", "No comments yet"));
        for ( const auto& entry : m_entries ) {
            drawDiscussionEntry(entry, zh);
            if ( !m_discussionRoot ) drawReplyPreviews(entry, zh);
        }
        // 返回首批可随时恢复，下一页不把以前的结果叠加到图层。
        if ( m_entryCursor > 0 ) {
            if ( FeedbackButton(label(zh, "返回首批", "First entries")) )
                requestEntries();
            if ( m_entryNext > 0 )
                discussionSameLineIfFits(discussionButtonWidth(
                    label(zh, "查看下一批", "More entries")));
        }
        if ( m_entryNext > 0 &&
             FeedbackButton(label(zh, "查看下一批", "More entries")) )
            requestEntries(m_entryNext);
    }

    /// @brief 写入区根据讨论列表和楼层串两种状态决定提交目标。
    /// @details 串内没有显式选中对象时，回复默认附到可见的根评论。
    /// 编辑使用独立正文缓冲，关闭后恢复当前未发表的讨论草稿。
    /// @param zh 是否使用简体中文评论和批注表单。
    /// @param layout 测量阶段给出的操作行分配，与列表留出的高度对应。
    /// @details 访客可读全部公开内容，亮起的发帖入口须有创作者账号。
    /// 采用稳定控件 ID 和定长输入缓冲，支持多行短文并限制发布上限。
    /// UTF-8 剪贴板保留原始表情字符，正文仍按字节上限提交。
    /// 录入、图片粘贴和上传处于同一个草稿状态，上传期间固定输入。
    /// 回复目标不依赖作者公开状态，可以匿名回复同一条已发布楼层。
    /// @warning 每帧只处理内存缓冲，发布请求完整交由后台任务。
    void drawCommentForm(bool zh, const DiscussionComposerLayout& layout)
    {
        ImGui::Spacing();
        if ( !m_signedIn ) {
            wrapped(
                label(zh,
                      "登录创作者账号后可发布批注或评论，包括以匿名身份展示。",
                      "Sign in as a creator to post notes or comments, "
                      "including anonymous posts."));
            return;
        }
        const bool busy = m_job.valid() || m_dialogPending;
        ImGui::BeginDisabled(busy);
        const bool editing = m_editEntry > 0;
        if ( layout.m_cancelLabel ) {
            // 同行时调整文字基线以对齐按钮。独占行直接按文本高度排版。
            if ( layout.m_inlineCancel ) ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos();
            ImGui::TextDisabled("%s", layout.m_status.data());
            ImGui::PopTextWrapPos();
            if ( layout.m_inlineCancel ) ImGui::SameLine();
            if ( FeedbackButton(layout.m_cancelLabel) ) {
                // 已发表评论的临时副本与未发布草稿各自拥有正文，不做内容迁移。
                if ( editing )
                    m_editEntry = 0;
                else
                    changeReplyTarget(0);
                // 本帧的标题和页脚仍按旧状态测量，由下一帧绘制恢复的草稿。
                ImGui::EndDisabled();
                return;
            }
        }
        ImGui::SeparatorText(m_discussionRoot
                                 ? label(zh, "回复评论", "Reply to comment")
                                 : label(zh, "发表评论", "Post a comment"));
        auto&       message = editing ? m_editMessage : m_message;
        const float width   = std::max(1.0F, ImGui::GetContentRegionAvail().x);
        const float textHeight = ImGui::GetTextLineHeightWithSpacing() * 4.0F;
        {
            // 缩略图和文本框共用输入区背景。使用页脚测量得到的边长，
            // 本次粘贴只登记槽，下一帧再扩大背景以保持画布和滚动区一致。
            // 文字保持独立的多行滚动空间，继续输入时无需越过缩略图。
            const MessageInputFrame frame(
                width, textHeight + imageDraftHeight(layout.m_imageSide));
            if ( !editing )
                drawImageDrafts(m_commentImages, layout.m_imageSide, zh);
            // ID 跟随稿件，增删预览不会改动文本框的 ID 或重新设置键盘焦点。
            ImGui::PushID(m_messageInputId);
            if ( std::exchange(m_focusMessage, false) )
                ImGui::SetKeyboardFocusHere();
            ImagePasteScope paste(!busy && !editing);
            Graphic::emojiInputTextMultiline(
                editing ? "##GalleryEditMessage" : "##GalleryMessage",
                message.data(),
                message.size(),
                { width, textHeight });
            // 取走快照后立即恢复原生剪贴板，让后续控件不会共用此次粘贴。
            if ( auto image = paste.take() )
                enqueueImagePaste(m_commentImages, std::move(*image));
            ImGui::PopID();
        }
        // 勾选值只作用于这一条待提交内容，既有条目使用各自独立的切换入口。
        // 编辑默认保留旧可见性，避免只想改正文时无意公开匿名身份。
        if ( !editing ) {
            FeedbackCheckbox(label(zh, "匿名", "Anonymous"), &m_anonymous);
            if ( layout.m_inlineSubmit ) ImGui::SameLine();
        }
        // 已发表的图片会随正文编辑保留，因此图片评论不要求正文非空。
        // 正文是内容是否非空的一个条件，附件则只从受限列表或已确认条目取得。
        // 编辑只读已发表的附件标记，不能把另一份尚未发送的草稿附在旧条目上。
        const bool hasImages =
            editing ? m_editHasImages : !m_commentImages.m_slots.empty();
        ImGui::BeginDisabled((!message.front() && !hasImages) ||
                             (!editing && m_commentImages.pending()));
        // 右对齐同一操作，窄栏换行时也仍落在输入区右下角。
        const float submitWidth = discussionButtonWidth(layout.m_submitLabel);
        // 以当前光标处的剩余宽度为准，同行的匿名选项不会被发送按钮覆盖。
        ImGui::SetCursorPosX(
            ImGui::GetCursorPosX() +
            std::max(0.0F, ImGui::GetContentRegionAvail().x - submitWidth));
        if ( FeedbackButton(layout.m_submitLabel) ) submitMessage();
        ImGui::EndDisabled();
        ImGui::EndDisabled();
    }

    /// @brief 封面纹理及已登记的显示标识。失败条目以非拥有空槽记录。
    /// @details 只从渲染资源准备阶段填入。
    /// 任意绘制中使用的纹理由窗口保持有效，注销由 UIManager 处理 GPU 安全销毁。
    struct Texture {
        /// @brief 最近一次实际展示的序号，零为从未显示的失败占位。
        std::uint64_t m_used = 0;
        /// @brief 回收时归还的实际图集字节数，不能用单帧尺寸代替。
        std::size_t m_bytes = 0;
        std::unique_ptr<Graphic::VKTexture>
            /// @brief GPU 生命周期由视图拥有。
            m_texture;
        /// @brief 可直接用于 ImGui 的描述符。
        ImTextureID m_id{};
        /// @brief 缓存上传前已检查的宽高比例。
        float m_aspect = 1.0F;
        /// @brief 图像空占位在本地时钟达到此时刻后可重试。
        double m_retryAt = 0.0;
        /// @brief 释放像素后的图集元数据，静态纹理包含一帧。
        MarkdownImagePixels m_layout;
        /// @brief 动画从此刻开始按本地单调时钟循环。
        double m_animationStart = 0.0;
        /// @brief 当前帧的显示标识和 UV，供缩略图、弹窗和批注共享。
        /// @warning 绘制热路径：不取得像素所有权，也不复制图集。
        MarkdownImage frame() const
        {
            return inlineMediaFrame(
                m_layout, m_id, ImGui::GetTime() - m_animationStart);
        }
    };

    /// @brief 只在视图更新期间借用 UI 组合根。
    UIManager* m_manager = nullptr;
    /// @brief 当前活动页面。
    // 页面切换不把账号状态混入绘制层，由活动结果分支完成读写同步。
    GalleryPage m_page = GalleryPage::Feed;
    /// @brief 其他客户端撤展后保留本地项目，停止网络讨论和批注轮询。
    bool m_missingPost = false;
    /// @brief 失效的楼层串只允许返回，防止继续向旧楼层发送回复。
    bool m_missingThread = false;
    /// @brief 持有跨帧确认目标，成功或取消前不会用新列表重算。
    std::optional<Deletion> m_deletion;
    /// @brief 行级点击只在下一次根窗口更新时消费一次。
    bool m_openDeletion = false;
    /// @brief 与在途业务任务一一配对。
    GalleryAction m_action = GalleryAction::Feed;
    /// @brief 线程池结果，不持有视图地址。
    // 任务值不携带接收者地址。窗口失效后释放 future 即可放弃其响应。
    std::future<JobResult> m_job;
    /// @brief 仅由正在运行的发布或下载任务共享，不随讨论刷新任务创建。
    std::shared_ptr<GalleryTransferProgress> m_transferProgress;
    /// @brief 只在界面消费时更新；后台写入占用时可继续绘制本帧现有内容。
    GalleryTransferView m_transferView;
    /// @brief 仅本次打开期间有效，不写入目录、发布请求或持久缓存。
    GalleryChartMetadata m_chartMetadata;
    /// @brief 独立的列表自动查询结果，避免后台查询占用交互任务。
    std::future<Json> m_feedRefresh;
    /// @brief 侧栏静默刷新使用独立槽，不占用发布、翻页或编辑命令的忙碌状态。
    std::future<Json> m_entryRefresh;
    /// @brief 楼层本地覆盖独立于分页数据，后台刷新不能重置用户正在改变的选择。
    struct PendingReaction {
        /// @brief 本人最新选择，同时控制选中色和两个按钮的计数差量。
        std::int64_t m_target = 0;
        /// @brief 此楼层是否在尚未收回的批次中，发送值保存在任务快照内。
        bool m_sending = false;
    };
    /// @brief 使用帖子和楼层编号定位，不依赖会因翻页失效的行地址。
    std::map<std::pair<std::int64_t, std::int64_t>, PendingReaction>
        m_reactions;
    /// @brief 最后一次点击决定整批最早发送时刻，隐藏讨论面板也继续推进。
    std::chrono::steady_clock::time_point m_sendReactionsAt{};
    /// @brief 独立于整页交互任务，后台串行提交避免同楼层写入乱序。
    std::future<std::vector<Network::GalleryReaction>> m_reactionJob;
    /// @brief 当前讨论区存在未能确认的操作，下次点击或离开时清除。
    bool m_reactionFailed = false;
    /// @brief 批注表独立于讨论区，失败提示只跟随最近写入失败的那条批注。
    std::int64_t m_failedAnnotation = 0;
    std::future<DecodedImage>
        /// @brief 单个并行封面解码，和业务请求独立。
        m_coverJob;
    std::optional<MarkdownImagePixels>
        /// @brief Vulkan 阶段上传前暂存的像素。
        m_pendingCover;
    /// @brief 上述两段任务共享的资源标识，公开身份解析期间暂存账号键。
    /// @note m_resolvingAvatar 为真时仅作账号查询，上传之前必须换成摘要。
    /// 其他资源从排队到上传保持相同的已知内容标识。
    std::string m_coverId;
    /// @brief 标记当前任务是头像还是普通资产，准备纹理时选择对应缓存。
    /// @note 身份解析在 CPU 阶段就已结束，上传不能用 m_resolvingAvatar
    /// 代替这个标志。已知摘要的楼层头像从排队开始也会设置本标志。
    bool m_imageIsAvatar = false;
    /// @brief 仅在公开账号查询在途时为真，消费结果时恢复为普通资产键语义。
    bool m_resolvingAvatar = false;
    /// @brief 由界面线程维护，空头像也按账号独立退避，后台任务不访问此表。
    std::unordered_map<std::string, AvatarVersion> m_avatarVersions;
    std::unordered_map<std::string, Texture>
        /// @brief 封面使用已验证的摘要，正文图片和旧目录使用不可变对象编号。
        /// @details 摘要与带类型前缀的对象编号长度不同，不会在同一表中撞键。
        m_textures;
    /// @brief 实名楼层头像按公开内容摘要复用，匿名楼层不访问此缓存。
    std::unordered_map<std::string, Texture> m_avatarTextures;
    /// @brief 普通封面和动态正文图片的已上传字节数；头像另受固定尺寸限制。
    std::size_t m_textureBytes = 0;
    /// @brief 纹理准备与界面绘制顺序访问，用递增序号避免每帧维护排序容器。
    std::uint64_t m_imageUse = 0;
    /// @brief 当前批注快照中服务端实际发布的键，禁止正文任意指定下载地址。
    /// 关闭展览会使清单先失效，延迟加载的纹理不能跑到其他展览。
    /// 使用可透明比较的集合，渲染只查 UTF-8 视图，无需复制附件 ID。
    /// 集合由同一批注响应重建，位置更新与附件许可在同一时刻生效。
    std::set<std::string, std::less<>> m_annotationImageIds;
    /// @brief 当前页唯一拥有的目录行。
    std::vector<Post> m_feed;
    /// @brief 当前页的顶层评论或同一楼层串的回复。
    /// 画布上的批注从独立快照读取，与评论分页没有依赖。
    std::vector<Entry> m_entries;
    /// @brief 本人评论的点赞名单只保留已确认的一页，关闭弹层后不再更新。
    std::vector<GalleryLiker> m_likers;
    /// @brief 确认本页还有更多成员时存储最后一个公开排序键。
    std::string m_likersNext;
    /// @brief 串内固定显示的根评论，未打开楼层时为空。
    std::optional<Entry> m_discussionRoot;
    /// @brief 消息导航地址。整个切换事务只引用回执中的稳定 ID。
    struct MessageTarget {
        std::int64_t m_post;    ///< @brief 应当打开的展览。
        std::int64_t m_thread;  ///< @brief 包含目标的主楼。
        std::int64_t m_entry;   ///< @brief 需要滚动到的具体行。
    };
    /// @brief 新点击暂存到已有任务退出之后，避免覆盖正在读取的帖子。
    std::optional<MessageTarget> m_requestedMessageJump;
    /// @brief 已发出打开请求，等待目标展览成为活动会话。
    std::optional<MessageTarget> m_messageJump;
    /// @brief 打开楼层前的根列表起始游标，用于返回浏览位置。
    /// 展开后的回复游标沿用当前分页字段，返回时被此值恢复。
    std::int64_t m_discussionCursor = 0;
    /// @brief 进入楼层时暂存的未发送顶层评论。
    /// 切换帖子或登录身份会清理该缓冲，避免把内容带到其他展览。
    std::array<char, 8193> m_topLevelMessage{};
    /// @brief 进入楼层后暂存的主评论附件，返回列表时随其正文恢复。
    /// 正在进行的预检也随主评论草稿暂存，不会进入楼层回复。
    GalleryImageDrafts m_topLevelCommentImages;
    /// @brief 从行按钮发起的待处理楼层导航，零表示无切换请求。
    /// 在滚动子窗口结束后消费，行内迭代器不会被点击操作提前撤销。
    std::int64_t m_jumpThread = 0;
    /// @brief 从预览进入时要定位的回复，零表示从楼层开头阅读。
    /// 与正在编辑的回复对象独立，点击摘要本身没有写入效果。
    std::int64_t m_threadPreviewTarget = 0;
    /// @brief 导航源为回复按钮时立即在楼层串内聚焦输入。
    bool m_replyOnEnter = false;
    /// @brief 进入或离开楼层串后将滚动区复位一次。
    /// 后续后台更新不设此标志，避免阅读时定时跳回顶部。
    bool m_resetDiscussionScroll = false;
    /// @brief 被选中帖子的一份详情快照。
    Post m_post;
    /// @brief 编辑中的未发布谱面。
    GalleryDraft m_draft;
    /// @brief 当前表单的只读预检结果，发送前会重新核对。
    std::optional<GalleryPublishResources> m_publishResources;
    /// @brief 展开项目选谱时持有的目录快照，关闭项目也不会悬空。
    /// @details 选中谱面后由草稿保留其项目引用，选择器关闭不会使预检来源失效。
    std::shared_ptr<const Project> m_pickerProject;
    /// @brief 主列表或当前楼层输入缓冲。
    /// 批注弹窗持有单独草稿，两个发送入口不会重用同一份内容。
    std::array<char, 8193> m_message{};
    /// @brief 正在修改的已发表评论正文，取消时不覆盖待发表的草稿。
    std::array<char, 8193> m_editMessage{};
    /// @brief 为新稿件或编辑目标分配控件 ID，避免沿用上一条的光标状态。
    int m_messageInputId = 0;
    /// @brief 当前待发表讨论的附件状态。发送失败时保留，可以重试。
    /// 编辑已经发表的条目时不展示也不消费这份待发表的附件草稿。
    GalleryImageDrafts m_commentImages;
    /// @brief 编辑现有评论时是否已附有图片，保留图片意味着允许删除全部正文。
    bool m_editHasImages = false;
    /// @brief 正在展开的公开评论图片，用资产 ID 关联有界纹理缓存。
    /// 只有已加载的缩略图按钮能请求展开，空占位不产生弹窗。
    /// 离开该展览后立即清理，旧侧栏不会再打开它的浮窗。
    std::string m_commentImagePreview;
    /// @brief 从侧栏发起一次弹窗打开，在统一弹窗作用域消费。
    /// 焦点在展览画布和侧栏之间切换时，弹窗的窗口 ID 保持稳定。
    bool m_openCommentImagePreview = false;
    /// @brief 本次操作的稳定失败代码。
    // 只保留结构化状态，不缓存原始 HTTP 诊断或请求中可能含有的令牌内容。
    std::string m_error;
    /// @brief 自动列表请求的错误，与发布、保存等交互结果分别展示。
    std::string m_feedError;
    /// @brief 下次刷新允许提交的 ImGui 时间；零表示下次获得焦点就可提交。
    double m_nextFeedRefresh = 0.0;
    /// @brief 用户显式选中的直接回复对象。
    /// 零表示该串的根楼层；列表模式下由导航操作先进入楼层。
    std::int64_t m_replyTarget = 0;
    /// @brief 需定位的父楼层或刚发表的条目，画出对应行后清除。
    /// 可能在网络返回前设置，条目未加载时不消耗标记。
    std::int64_t m_jumpEntry = 0;
    /// @brief 即使详情加载中仍可用的选中帖子。
    // 独立于详情对象，详情加载失败后仍可用这个 ID 重试。
    std::int64_t m_postId = 0;
    /// @brief 在途讨论或批注变更所属的帖子，工作区切换后不能回写旧展览状态。
    std::int64_t m_mutationPost = 0;
    /// @brief 控制器已打开的展览标识，零表示目录状态。
    std::int64_t m_activeExhibition = 0;
    /// @brief 首次进入时等待取得资源清单后自动下载。
    bool m_wantsOpen = false;
    /// @brief 文件已准备，等待控制器完成旧项目确认和载入。
    /// 原编辑器的保存提示可能横跨多个帧；该标记只控制目录提示和切换期间的归属。
    bool m_waitingExhibition = false;
    /// @brief 与画布标记对应的批注原文，保留精确位置供独立弹窗使用。
    std::vector<Entry> m_annotations;
    /// @brief 只由画布或批注表显式发起的编辑任务。
    /// 生命周期独立于侧栏当前可见视图，同时仍绑定打开它的展览与登录身份。
    std::optional<GalleryAnnotationDraft> m_annotationDraft;
    /// @brief 批注的等待、鉴权或写入错误，不能出现在讨论侧栏。
    std::string m_annotationError;
    /// @brief 只在下一次绘制为当前草稿创建模态窗口。
    bool m_openAnnotationPopup = false;
    /// @brief 画布或批注表传入的位置，等待已在途业务操作结束。
    std::optional<std::int64_t> m_pendingAnnotationTime;
    /// @brief 画布选中的既有批注 ID，零表示添加。
    /// 不能直接把批注数据作为谱面写入，选点只将稳定编号和位置移入输入表单。
    std::int64_t m_pendingAnnotationId = 0;
    /// @brief 画布批注的独立请求。侧栏切到评论时画布仍能收到更新。
    std::future<Json> m_annotationRefresh;
    /// @brief 当前画布已消费的批注来源修订。
    /// 账号变化后也要重新拉相同的版本，因为可编辑标记来源于认证后的展示结果。
    std::optional<std::int64_t> m_markerRevision;
    /// @brief 下轮允许获取画布批注修订的界面时间。
    double m_nextMarkerPoll = 0.0;
    /// @brief 当前表单正在编辑的服务端楼层，零表示新增。
    std::int64_t m_editEntry = 0;
    /// @brief 开始编辑时实际看到的条目版本，独立于背景查询结果。
    /// 限定在当前表单；失效的旧基线只用于拒绝静默覆盖，不写回远端。
    std::optional<std::int64_t> m_editRevision;
    /// @brief 并发修改同一条目时用于判定正文是否冲突。
    std::string m_editOriginalBody;
    /// @brief 已阅读的服务端楼层修订，用来与其他客户端比较基线。
    std::optional<std::int64_t> m_entryRevision;
    /// @brief 下次允许异步拉取当前楼层页的 UI 时钟。
    double m_nextEntriesPoll = 0.0;
    /// @brief 最近请求目录时使用的游标。
    std::int64_t m_feedCursor = 0;
    /// @brief 零表示没有后续目录页。
    // 回到首页用零表示，而不存在下一页由服务端返回 null。
    std::int64_t m_feedNext = 0;
    /// @brief 当前讨论分页的请求游标。
    /// 引用跳转可以从原帖子任意楼层读起，批注表的选中项不会改变这个游标。
    std::int64_t m_entryCursor = 0;
    /// @brief 零表示该标签没有后续条目。
    // 评论与批注切换时重置向前游标，避免把旧分页用于不同条目类别。
    std::int64_t m_entryNext = 0;
    /// @brief 当前正文提交时使用的展示身份。
    bool m_anonymous = false;
    /// @brief 防止移动系统选择器被重复请求。
    // 桌面可在同帧返回，移动系统可在若干帧后回调。两端用同一个完成路径。
    bool m_dialogPending = false;
    /// @brief 下一帧将正文滚动位置移至顶部。
    bool m_top = false;
    /// @brief 回复按钮在下一次表单渲染时定位输入。
    // 回复目标在鼠标点击时选中，输入焦点等到实际表单绘制再应用。
    bool m_focusMessage = false;
    /// @brief 已取得有效列表，区分首次载入和已确认的空目录。
    bool m_feedLoaded = false;
    /// 所有者权限来自服务端确认，客户端不通过公开姓名计算权限。
    /// @brief 上次观察到的账号登录边沿。
    bool m_signedIn = false;
    /// @brief 账号变化时放弃正在完成的旧业务结果。
    // 已有登录会话改变后，完成帧必须丢弃带旧 owner 位的结果。
    bool m_refreshIdentity = false;
    /// @brief 访客登录时只补取一次当前帖子中属于本人账号的偏好。
    bool m_reloadMute = false;
    /// @brief 弹窗目标独立于 m_postId，目录中可直接操作另一篇本人发布的条目。
    std::int64_t m_mutePost = 0;
    /// @brief 当前目标已确认的个人偏好，零代表全部接收，空值代表尚未获取。
    std::optional<int> m_notificationMask;
    /// @brief 等待中心停靠节点可用。
    // 在首帧有稳定节点前不会强制浮动客户端窗口重定位。
    bool m_dock = true;
    /// 窗口首次注册与停靠布局可能发生在相邻帧，焦点补发只是展示动作。
    /// @brief 覆盖停靠节点刚切换时的短焦点窗口。
    int m_focusFrames = 3;
    /// @details 标题后缀必须固定，正文中的谱面自定义帖名从不用于窗口 ID。
    /// @brief 已将翻译标题与稳定 ID 组成的 ImGui 名称。
    std::string m_caption;
    /// @brief 用于比较资源热更新的上一轮窗口标题；拥有副本不借语言包地址。
    std::string m_captionTitle;
    /// @brief 只用于取消系统选择器回调，所有检查和销毁都发生在 UI 线程。
    /// @note 普通绘制和等待阶段不转移共享所有权。
    std::shared_ptr<const int> m_dialogLifetime =
        std::make_shared<const int>(0);
};

/// @brief 使用与停靠注册一致的内部键，语言变化不会影响活动窗口。
/// @details 初建后 m_impl 为空目录，不在构造函数进行远端连接。
/// 上层注册后首次取得焦点时根据当前会话读取列表。
GalleryView::GalleryView()
    : IUIView("Gallery")
    , ITextureLoader("Gallery")
    , m_impl(std::make_unique<Impl>())
{
    // 消息列表也会惰性创建头像宿主，不因此弹开展览窗口。
    // 宿主保留到 UIManager 清理纹理加载器；窗口关闭时仍须单独取消业务传输，
    // 避免保留图片的同时继续执行用户已放弃的上传或工程切换。
    m_isOpen = false;
}

/// @brief 再没有视图引用时释放本地快照，后台任务通过线程池继续收尾。
/// @note UIManager 会在注销纹理加载器时等待在途 GPU 使用结束。
GalleryView::~GalleryView()
{
    // 应用退出也必须唤醒没有传输时限的任务，避免文件线程池无法回收。
    if ( m_impl->m_transferProgress ) m_impl->m_transferProgress->cancel();
}

/// @brief 点击入口时再次激活当前展览标签，保留未提交的表单。
/// @details 请求与设置页一样的中心停靠位置，而不是覆盖当前编辑项目。
/// 窗口存在时只改变焦点、停靠请求，不触发重复的完整后台查询。
void GalleryView::open()
{
    // 普通入口明确取消先前的消息导航意图。
    m_impl->m_requestedMessageJump.reset();
    m_impl->m_messageJump.reset();
    // 展览正在占用画布时，侧栏展览入口返回目录并关闭临时项目。
    if ( Logic::EditorEngine::instance().currentGalleryPostId() != 0 )
        Logic::ProjectController::instance().requestCloseProject();
    m_isOpen              = true;
    m_impl->m_dock        = true;
    m_impl->m_focusFrames = 3;
}

/// @brief 使用真实展览入口切换目标，必要时由统一的项目控制器提示保存。
/// @warning 单次消息点击只布置导航状态，文件准备和楼层查询保持异步。
void GalleryView::openComment(std::int64_t post, std::int64_t thread,
                              std::int64_t entry)
{
    if ( post <= 0 || thread < 0 || entry <= 0 ) return;
    m_isOpen                       = true;
    m_impl->m_dock                 = true;
    m_impl->m_focusFrames          = 3;
    m_impl->m_requestedMessageJump = Impl::MessageTarget{ post, thread, entry };
}

/// @brief 缺少楼层来源的公开署名按独立公开创作者标识取得头像。
/// @param manager 提供本帧资料跳转和账号服务端点，不随任务进入后台线程。
/// @param creatorId 经业务接口公开的账号标识。为空时保留不可点击的占位。
/// @param digest 已知版本或空串。好友列表和精确搜索没有预先计算的摘要。
/// @param author 本帧显示名，与图像加载状态无关。
/// @param side 调用方依照当前行高分配的头像尺寸。
/// @details 即使从未打开过展览窗口，也要保持共享图像任务的消费入口。
/// 这是好友、消息和协作署名跨界面共用同一批纹理的生命周期约束。
/// @warning 可见帧只复用现有图像槽，不等待下载。
void GalleryView::drawPublicCreatorIdentity(UIManager&         manager,
                                            const std::string& creatorId,
                                            const std::string& digest,
                                            const char* author, float side)
{
    m_impl->m_manager = &manager;
    m_impl->drawCreatorBadge(0, 0, creatorId, digest, author, side);
}

/// @brief 仅借用消息携带的附件引用，不改变当前展览、回复目标或阅读位置。
/// @param manager 提供匿名下载所需的当前服务地址。
/// @param ids 已由公开投影筛选的附件键，不包含上传文件名。
/// @warning 普通可见帧不复制附件数组。仅当图片进入视口且资源槽空闲时安排读取。
void GalleryView::drawPublicCommentImages(UIManager& manager,
                                          const std::vector<std::string>& ids)
{
    // 展览标签未打开时也要推进纹理上传和图片弹窗，复用公开头像宿主。
    m_impl->m_manager = &manager;
    m_impl->drawCommentImages(ids, chinese());
}

/// @brief 推进展览请求并在当前中心停靠位置绘制。
/// @param sourceManager 提供会话快照和所在工作区的组合根。
/// @details 先查看登录边沿与线程池完成结果，再提交 ImGui。
/// 使用稳定停靠标识，用户语言变化不会丢失当前展览窗口的位置。
/// 关闭按钮通过既有 IUIView 助手播放相同的界面反馈。
/// @warning 每帧调用，仅消费后台已完成的任务和展示输入状态。
void GalleryView::update(UIManager* sourceManager)
{
    // 借用引用只用于本帧网络派发和系统文件选择入口，不向后台转交该地址。
    m_impl->m_manager = sourceManager;
    // 路由根提供会话状态，视图不读取设备私钥、邮件或磁盘持久化数据。
    const bool signedIn = sourceManager->isCreatorSignedIn();
    const auto exhibition =
        Logic::EditorEngine::instance().currentGalleryPostId();
    m_impl->syncIdentity(signedIn);
    m_impl->poll(exhibition);
    // 即使切走讨论页也要处理最后一次点击，不能依赖按钮再次进入绘制范围。
    m_impl->pollReactions();
    m_impl->pollCover();
    if ( !m_impl->m_job.valid() && m_impl->m_requestedMessageJump &&
         !sourceManager->isProjectTransitionInProgress() ) {
        // 旧帖请求已经消费且没有项目转场。只先登记目标，再走该帖的普通打开流程。
        m_impl->m_messageJump =
            std::exchange(m_impl->m_requestedMessageJump, {});
        const auto target = m_impl->m_messageJump->m_post;
        if ( target != exhibition ) m_impl->enterPost(target);
    }
    // 逻辑侧先确认当前画布，再刷新侧栏消息；下载完成并不等于用户同意进入展览。
    m_impl->syncExhibition(exhibition);
    // 这个弹窗独立于展览目录和讨论子窗，隐藏任一标签时仍能响应批注表。
    // 会话消失后的那一帧也执行绘制阶段，以关闭已失效的弹窗。
    m_impl->drawDeleteConfirmation(chinese());
    m_impl->drawAnnotationEditor(chinese());
    m_impl->drawCommentImagePreview(chinese());
    // 临时项目使用真正的编辑器画布。目录对象仍拥有讨论草稿和后台任务。
    // 隐藏目录不会注销视图，也不会终止讨论更新；项目关闭后沿用相同停靠位置。
    // 任何缓存文件或帖子身份都不写入普通编辑器工作区持久化。
    if ( exhibition != 0 ) {
        m_impl->updateFeedRefresh(false);
        return;
    }
    if ( !m_isOpen ) return;
    // 挂起时不再次触发同一项目保存确认。控制器撤回挂起后仍允许用户重试。
    // 从文件任务取回成功结果到项目进度事件送达有异步间隔。过渡信号尚在时
    // 保留等待状态，用户取消并回到原工作区后才解除进度显示和打开锁。
    if ( m_impl->m_waitingExhibition &&
         !sourceManager->getProjectOpenProgress().active &&
         !sourceManager->isProjectTransitionInProgress() &&
         !Logic::ProjectController::instance().hasPendingProjectSwitch() &&
         !Logic::ProjectController::instance().hasPendingProjectAction() )
        // 取消或打开失败后释放等待提示，允许从原来的详情仍然重试。
        m_impl->m_waitingExhibition = false;
    // 再次点击侧边栏重提停靠和焦点，刷新由实际焦点及期限决定。
    // DockBuilder 可能尚未创建中心节点；只在可用时消耗重新停靠标记。
    if ( m_impl->m_dock ) {
        if ( const auto dock = DockNodeIds::getCenterDockId(); dock != 0 ) {
            ImGui::SetNextWindowDockID(dock, ImGuiCond_Always);
            m_impl->m_dock = false;
        }
    }
    if ( m_impl->m_focusFrames > 0 ) {
        ImGui::SetNextWindowFocus();
        --m_impl->m_focusFrames;
    }
    // 可见名称受翻译切换影响，标题后的固定 ID 仍定位原停靠标签。
    const bool zh = chinese();
    // 不逐帧构造窗口名字，切换语言或热更文案时更新显示部分。
    const std::string_view title = TR_CACHE("ui.gallery.title").view();
    if ( title != m_impl->m_captionTitle || m_impl->m_caption.empty() ) {
        m_impl->m_captionTitle = title;
        m_impl->m_caption      = fmt::format("{}###GalleryWindow", title);
    }
    // 保持与设置标签相同的关闭反馈。关闭标记由拥有它的 IUIView 保存。
    const bool wasOpen = m_isOpen;
#ifdef MMM_MOBILE
    // 直接创建的停靠窗口也要使用宿主的触摸标签高度，否则首行会覆盖标签。
    // 只在 Begin 期间改变内边距，不能把标签的最小高度传给列表控件。
    ImGui::PushStyleVar(
        ImGuiStyleVar_FramePadding,
        MobileDockLayout::tabPadding(
            Config::AppConfig::instance().getWindowContentScale()));
#endif
    // 停靠标签没有项目写入依赖，打开它不会改变已编辑的谱面、播放位置或草稿。
    const bool visible = ImGui::Begin(m_impl->m_caption.c_str(), &m_isOpen);
#ifdef MMM_MOBILE
    ImGui::PopStyleVar();
#endif
    FeedbackCurrentWindowCloseButton(wasOpen, &m_isOpen);
    // 切到其他标签允许继续传输，明确关闭窗口才放弃本批。
    if ( !m_isOpen && m_impl->m_transferProgress )
        m_impl->m_transferProgress->cancel();
    // 点击列表子窗口仍属于展览馆。停靠到后台、关闭窗口或应用失焦后暂停轮询。
    bool focused = visible && m_isOpen &&
                   ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows);
    if ( focused ) {
        // 原生视口回调覆盖独立窗口。Wayland 等禁用多视口的后端读取主窗口状态。
        const auto getWindowFocus =
            ImGui::GetPlatformIO().Platform_GetWindowFocus;
        auto* const viewport = ImGui::GetWindowViewport();
        if ( getWindowFocus && viewport->PlatformUserData ) {
            focused = getWindowFocus(viewport);
        } else if ( auto* native = sourceManager->getNativeWindow();
                    native && native->getWindowHandle() ) {
            // 按平台读取当前窗口焦点，避免只靠单帧焦点变化恢复后台轮询。
            // 这一分支仅用于没有视口焦点回调的主窗口；有回调时，
            // 仍以当前展览视口所属的窗口为准。
#ifdef MMM_MOBILE
            // 移动端的原生句柄由 SDL 持有，不能交给桌面 GLFW 后端。
            // 判断输入焦点而非可见性，系统文件面板盖住应用时暂停轮询。
            focused = (SDL_GetWindowFlags(native->getWindowHandle()) &
                       SDL_WINDOW_INPUT_FOCUS) != 0;
#else
            focused = glfwGetWindowAttrib(native->getWindowHandle(),
                                          GLFW_FOCUSED) == GLFW_TRUE;
#endif
        }
    }
    m_impl->updateFeedRefresh(focused);
    // 项目模式只在实际窗口可见且仍未关闭时绘制，保持 ImGui Begin/End 对称。
    if ( visible && m_isOpen ) {
        m_impl->draw(zh);
    }
    // 即使窗口不可见也必须匹配 Begin，防止影响后续可停靠视图。
    ImGui::End();
}

/// @brief 绘制停靠侧栏中的当前展览讨论。
/// @details 侧栏代用目录的控制器。用户切换到资源或音频时可保留请求与草稿。
/// @warning 可见侧栏每帧调用，网络工作必须从用户输入或限频周期集中安排。
void GalleryView::drawDiscussion()
{
    m_impl->drawActiveDiscussion(chinese());
}

/// @brief 按帖与条目联合身份读取最近一次成功同步的公开批注署名。
/// @param detail 只有可变高度的详情区域允许展开点赞和名单。
/// @details 同一份条目同时用于署名与反应，避免异步刷新时把点赞发给相邻行。
/// 未公开的署名仍可被点赞，反应请求只传递展览与条目标识。
/// 旧服务没有反应字段时，读者仍可正常浏览作者和正文。
/// @warning 可见单元格路径；缓存查询不扫描整个批注集。
bool GalleryView::drawAnnotationCreator(std::int64_t post, std::int64_t entryId,
                                        float side, bool detail)
{
    // 批注表可能仍显示上一谱面，先核对展览编号再查找条目。
    if ( post <= 0 || post != m_impl->m_activeExhibition || entryId <= 0 )
        return false;
    // 服务器按条目 ID 升序分页，聚合页面仍保留该顺序。
    const auto& annotations = m_impl->m_annotations;
    const auto  entry =
        std::ranges::lower_bound(annotations, entryId, {}, &Entry::m_id);
    // 两份快照未同时更新时，调用方退回到表格已经公开的作者文字。
    if ( entry == annotations.end() || entry->m_id != entryId ) return false;
    const char* author = entry->m_author.empty()
                             ? TR_CACHE("ui.annotation.table.anonymous").data()
                             : entry->m_author.c_str();
    // 桌面表格的作者列不负责行按钮的 ImGui 身份，详情可以同帧提交。
    // 同帧可在详情和列表看见同一作者，各自使用独立窗口和条目 ID。
    ImGui::PushID(entry->m_key.c_str());
    m_impl->drawCreatorBadge(
        post, entryId, entry->m_creatorId, entry->m_avatarDigest, author, side);
    // 列表和详情可同时绘制同一作者。只在详情提交交互组件，
    // 避免长列表行高变化，也避免两个控件同时操作一份未确认的反应。
    if ( detail && entry->m_reactionsAvailable ) {
        m_impl->drawEntryReactions(*entry, chinese(), true);
        if ( m_impl->m_failedAnnotation == entryId )
            ImGui::TextWrapped(
                "%s",
                label(chinese(),
                      "赞踩同步失败，请重试。",
                      "Could not sync your reaction. Please try again."));
    }
    // 归属独立于赞踩计数。桌面和移动端均从详情进入，不改变列表行高。
    // 仅依据与当前画布匹配的批注快照授予入口。匿名作者显示的占位名不唯一。
    // 列表可与详情在同一帧绘制，提交按钮的 ID 已限定在条目作用域内。
    if ( detail && entry->m_own && m_impl->m_signedIn ) {
        const auto* text = label(chinese(), "删除批注", "Delete annotation");
        discussionSameLineIfFits(discussionButtonWidth(text));
        ImGui::BeginDisabled(m_impl->m_job.valid());
        if ( FeedbackSmallButton(text) )
            m_impl->confirmEntryDeletion(*entry, true);
        ImGui::EndDisabled();
    }
    ImGui::PopID();
    return true;
}

/// @brief 在连线卡片的独立操作行中使用批注表的乐观投票及删除确认。
/// @param post 画布当前展览，与目录浏览中的帖子分开核验。
/// @param entryId 服务端条目编号，同一时间点的多条批注各有自己的操作。
/// @param width 已扣除气泡内边距的整行宽度。
/// @warning 每张可见卡片只二分查找一次，不复制正文或轮询服务器。
void GalleryView::drawAnnotationActions(std::int64_t post, std::int64_t entryId,
                                        float width)
{
    // 切换谱面期间快照可能滞后，不能将旧条目的操作发送到新帖子。
    if ( post <= 0 || post != m_impl->m_activeExhibition ||
         post != m_impl->m_postId || m_impl->m_missingPost || entryId <= 0 )
        return;
    // 列表按远端编号聚合，快照尚未追上时宁可暂时不提交控件。
    // 这里不能使用气泡在当前屏幕的排列序号，滚动和聚合都会改变它。
    const auto& list = m_impl->m_annotations;
    const auto  entry =
        std::ranges::lower_bound(list, entryId, {}, &Entry::m_id);
    if ( entry == list.end() || entry->m_id != entryId ) return;
    // 匿名批注仍按服务端返回的当前账号归属判断，不比较姓名。
    const bool own     = entry->m_own && m_impl->m_signedIn;
    const int  columns = (entry->m_reactionsAvailable ? 2 : 0) + (own ? 1 : 0);
    if ( !columns ) return;
    // 使用紧凑的横向内边距，保留主题的纵向点击高度和按钮反馈。
    const float gap  = std::min(ImGui::GetStyle().ItemSpacing.x, width / 16.0F);
    const float cell = std::floor((width - gap * (columns - 1)) / columns);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, { gap, 0.0F });
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        { 2.0F, ImGui::GetStyle().FramePadding.y });
    // 批注表与画布可能同帧展开同一条目，控件身份隔离但共用待发送的票。
    // 背景颜色和悬停反馈由公共按钮提供，选中状态不依赖固定皮肤色值。
    ImGui::PushID("AnnotationBubble");
    ImGui::PushID(entry->m_key.c_str());
    if ( entry->m_reactionsAvailable )
        m_impl->drawEntryReactions(*entry, chinese(), true, cell);
    if ( own ) {
        if ( entry->m_reactionsAvailable ) ImGui::SameLine();
        const auto* remove = label(chinese(), "删除", "Delete");
        // 极窄卡片仅显示关闭图标，仍需单独确认，点击不会直接删除。
        const bool compact = discussionButtonWidth(remove) > cell;
        ImGui::BeginDisabled(m_impl->m_job.valid());
        if ( FeedbackButton(compact ? ICON_MMM_CLOSE : remove,
                            { cell, ImGui::GetFrameHeight() }) )
            m_impl->confirmEntryDeletion(*entry, true);
        if ( compact && ImGui::IsItemHovered() )
            ImGui::SetTooltip("%s", remove);
        ImGui::EndDisabled();
    }
    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopStyleVar(2);
}

/// @brief 批注布局访问当前展览的图片；其他 Markdown 目标不会被加载。
/// @warning 仅在 UI 线程安排缺失的可见纹理，文件工作异步进行。
MarkdownImage GalleryView::findImage(std::string_view destination) const
{
    return m_impl->annotationImage(destination);
}

/// @brief 将真实编辑器画布的选点移交给异步批注表单。
/// @param postId 触发操作的展览身份。
/// @param timeMs 画布变速投影还原出的谱面时间。
/// @param entryId 零表示新增；已有编号在共享批注快照确认归属后打开弹窗。
void GalleryView::beginAnnotation(std::int64_t postId, std::int64_t timeMs,
                                  std::int64_t entryId)
{
    // 忽略上一画布的迟到输入；真正操作在下一个可用的界面更新帧发生。
    // 撤展后临时谱面仍可阅读，画布保留的旧命令不能再创建远端草稿。
    if ( postId != m_impl->m_activeExhibition || m_impl->m_missingPost ) return;
    m_impl->m_pendingAnnotationTime = timeMs;
    m_impl->m_pendingAnnotationId   = entryId;
}

/// @brief 渲染准备检查是否需要接手一张后台封面。
/// @return 有待处理结果时为真，失败结果还需登记缓存占位。
/// @warning 每帧只查看 optional 标记，不查询网络或 GPU。
/// @details 仍在展览画布期间目录窗口隐藏，已有封面只在回到目录后再次借用。
bool GalleryView::needReload()
{
    return m_impl->m_pendingCover.has_value();
}

/// @brief 使用已安排的 GPU 资源阶段上传封面，避免普通 UI 创建纹理。
/// @param physicalDevice 已选择的硬件设备。
/// @param logicalDevice 当前设备，只有缓存耗尽时等待其空闲后回收。
/// @param commands Vulkan 纹理写入的命令池。
/// @param queue 完成图像数据上传且登记 descriptor 后才用于显示。
/// @warning 低频纹理准备入口，由待处理状态控制。
void GalleryView::reloadTextures(vk::PhysicalDevice& physicalDevice,
                                 vk::Device&         logicalDevice,
                                 vk::CommandPool& commands, vk::Queue& queue)
{
    m_impl->upload(physicalDevice, logicalDevice, commands, queue);
}
}  // namespace MMM::UI
