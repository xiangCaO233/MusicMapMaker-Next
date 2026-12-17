#include "AccountEndpoint.h"
#include "ActivityStore.h"
#include "RegistrationMailer.h"

#include <curl/curl.h>
#include <mbedtls/base64.h>
#include <mbedtls/entropy.h>
#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace MMM::Network::CollaborationServer
{
namespace
{
/// @brief 协议首版，客户端和服务端以同一版本验证请求。
/// @details 这里的版本独立于协作信令协议，只在账户专用路由上校验。
constexpr int VERSION = 1;
/// @brief 待处理和已完成队列共享上限，避免 SMTP 失败时持续积压输入。
/// @details
/// 工作线程可以额外持有正在处理的一帧；信令线程收走回复后才释放对应队列槽。
constexpr std::size_t MAX_FRAMES = 64;
/// @brief 方便 SQLite 文本绑定与协议携带的十六进制字符表。
/// @details 固定小写字母表使相同二进制摘要总是以同一个数据库键表示。
constexpr std::string_view HEX = "0123456789abcdef";
/// @brief 普通账户消息仍按旧限制处理，大帧仅用于头像上传。
constexpr std::size_t MAX_ACCOUNT_CONTROL_BYTES = 4096;
/// @brief 留出 TLS 单记录内协议字段、会话令牌和应答元数据所需的空间。
constexpr std::size_t MAX_CLOUD_SETTINGS_BYTES = 11 * 1024;
/// @brief 聊天只公布短时的作者证明，不上传聊天正文，也不永久建立房间索引。
constexpr std::int64_t CHAT_AUTHOR_TTL_SECONDS = 3600;
/// @brief 限制单次证明的消息数和全服短时证明缓存，防止累积影响账户服务。
constexpr std::size_t MAX_CHAT_AUTHOR_BATCH = 12;
constexpr std::size_t MAX_CHAT_AUTHORS      = 32768;
/// @brief 单张 PNG 解码后的最大字节数，约束基础设施和 SQLite 占用。
constexpr std::size_t MAX_AVATAR_PNG_BYTES = 120U * 1024U;
/// @brief 头像宽高的共同上限，以像素计。
constexpr std::uint32_t MAX_AVATAR_DIMENSION = 256;
/// @brief Base64 数据对应的最大文本长度，独立于外层 JSON 字节数。
constexpr auto MAX_AVATAR_BASE64_BYTES = (MAX_AVATAR_PNG_BYTES + 2) / 3 * 4;
/// @brief 每个账号 WebSocket 消息只携带一个 Base64 分片，适配 TLS 单记录边界。
/// @details 元数据仍留在同一 JSON 帧中，不能占用全部底层记录长度。
constexpr std::size_t AVATAR_CHUNK_BYTES = 8U * 1024U;
/// @brief 同时缓存的未完成上传数量，限制连接中断后的临时内存占用。
constexpr std::size_t MAX_AVATAR_UPLOADS = 32;
/// @brief 上传分片之间允许的空闲秒数；超时会释放缓存且不会修改 SQLite。
constexpr std::int64_t AVATAR_UPLOAD_IDLE_SECONDS = 60;
/// @brief 在多次客户端轮询缺失后才判定在线状态结束，容许短时断网。
constexpr std::int64_t CREATOR_PRESENCE_SECONDS = 35;

/// @brief 从已解析对象借用定长字段，错误类型返回空字符串。
/// @param object 已由外层校验为对象的 JSON。
/// @param key 由协议定义的键名。
/// @return
/// 借用字符串在对象销毁或修改该字段后失效；缺失或类型不匹配时返回空视图。
std::string_view field(const nlohmann::json& object, const char* key)
{
    // 类型检查先于 get_ref，输入来自网络时也能沿普通错误分支退出。
    auto it = object.find(key);
    return it != object.end() && it->is_string()
               ? std::string_view(it->get_ref<const std::string&>())
               : "";
}

/// @brief 读取非负整数，拒绝自动将浮点或溢出数值转成时间戳。
/// @return 合法非负输入原值，负数和非法类型均以负值供调用方拒绝。
/// @details 请求版本和时间字段共用这个边界，避免截断后碰巧成为合法值。
std::int64_t nonnegative(const nlohmann::json& value)
{
    // JSON 将能表示的正整数保留为无符号类型，转为有符号前须单独检查上界。
    if ( !value.is_number_integer() ||
         (value.is_number_unsigned() &&
          value.get<std::uint64_t>() > INT64_MAX) )
        return -1;
    return value.get<std::int64_t>();
}

/// @brief 将邮箱域名的 ASCII 字母转换为小写。
/// @param text 邮箱域名；邮箱本地部分须保持原来的拼写。
/// @return 独立字符串，调用端可在协议对象销毁后交给持久化层。
std::string asciiLower(std::string_view text)
{
    std::string result(text);
    for ( auto& c : result ) {
        // 显式限定 ASCII，使域名不受进程区域设置或高位 UTF-8 字节影响。
        if ( c >= 'A' && c <= 'Z' ) c = static_cast<char>(c + ('a' - 'A'));
    }
    return result;
}

/// @brief 计数 JSON 已验证过的 UTF-8 标量值。对每段编码只计首字节。
/// @param text 由严格 JSON 解析器验证过的字符串，不可直接传入外部字节流。
/// @return Unicode 码点数，组合字符按各自码点计数。
std::size_t characters(std::string_view text)
{
    return std::ranges::count_if(
        text, [](unsigned char byte) { return (byte & 0xc0) != 0x80; });
}

/// @brief 验证可供客户端直接作为谱师署名展示的用户名。
/// @details 合法的 UTF-8 名称按输入原样存储，ASCII 字母保留大小写。
/// @param username 客户端提交的原始名字。
/// @return 单行非空且不会被 Creator 首尾裁剪再次改变时为真。
bool validUsername(std::string_view username)
{
    // 二阶检查限制多字节文本的存储和字符数，边界空格避免与默认署名规范化冲突。
    return !username.empty() && username.size() <= 128 &&
           username.front() != ' ' && username.back() != ' ' &&
           characters(username) <= 32 &&
           std::ranges::none_of(username, [](unsigned char byte) {
               return byte < 0x20 || byte == 0x7f;
           });
}

/// @brief 密码按字符计至少四位，不要求数字与字母混合。
/// @param password 客户端原样提供的 UTF-8 字符串，主调不做修剪或转换。
/// @return 字符数满足下限且字节数不超过密码派生入口的上限。
bool validPassword(std::string_view password)
{
    // 先限制字节数，再计 UTF-8 字符，避免按字节误接收单个多字节字符。
    return password.size() <= 256 && characters(password) >= 4;
}

/// @brief 从已确认至少有四个字节的位置读取 PNG 网络字节序整数。
/// @pre 指针后有至少四个可读字节，范围在 Base64 解码所得长度内。
/// @note 逐字节组合避免地址对齐要求和宿主大小端差异。
std::uint32_t pngNumber(const unsigned char* bytes)
{
    return (std::uint32_t(bytes[0]) << 24) | (std::uint32_t(bytes[1]) << 16) |
           (std::uint32_t(bytes[2]) << 8) | std::uint32_t(bytes[3]);
}

/// @brief 检查小尺寸 PNG 头像的编码、尺寸、数据块边界和终止标记。
/// @details 账户服务只保存 Base64。图片解码留给客户端的常规头像加载流程。
/// 客户端遇到无法渲染的图像可使用默认图案；服务端不分配像素缓冲。
/// @param image 已认证账户提交的 Base64，不允许 data URI 前缀。
/// @return 格式可存储时返回真，空字符串表示显式清除旧头像。
bool validAvatar(std::string_view image)
{
    if ( image.empty() ) return true;
    // 协议传输紧凑的 Base64 字符串，不接受 URI、换行或外部地址。
    if ( image.size() > MAX_AVATAR_BASE64_BYTES || image.size() % 4 != 0 ||
         !std::ranges::all_of(image, [](char ch) {
             return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '+' || ch == '/' ||
                    ch == '=';
         }) )
        return false;
    // 编码长度已有上界，可以在堆中一次分配解码缓冲，不在栈上分配变长空间。
    // Base64 填充可能使实际少一到两字节，扫描时必须使用解码返回的长度。
    std::vector<unsigned char> data(image.size() / 4 * 3);
    std::size_t                size = 0;
    if ( mbedtls_base64_decode(
             data.data(),
             data.size(),
             &size,
             reinterpret_cast<const unsigned char*>(image.data()),
             image.size()) != 0 ||
         size < 45 || size > MAX_AVATAR_PNG_BYTES )
        return false;
    constexpr std::array<unsigned char, 8> signature{ 137, 80, 78, 71,
                                                      13,  10, 26, 10 };
    // 先验证固定签名和 IHDR 长度，后续读取尺寸字段不依赖用户提供的块偏移。
    if ( !std::equal(signature.begin(), signature.end(), data.begin()) ||
         pngNumber(data.data() + 8) != 13 ||
         std::string_view(reinterpret_cast<const char*>(data.data() + 12), 4) !=
             "IHDR" )
        return false;
    // 尺寸直接取自已定位的 IHDR，未验证的 IDAT 数据不能参与像素分配。
    const auto width  = pngNumber(data.data() + 16);
    const auto height = pngNumber(data.data() + 20);
    if ( width == 0 || height == 0 || width > MAX_AVATAR_DIMENSION ||
         height > MAX_AVATAR_DIMENSION )
        return false;
    bool hasImageData = false;
    // 33 字节覆盖签名、IHDR 内容以及该块的长度、类型和 CRC 字段。
    // 后续每块至少 12 字节，即使输入只包含多个空块也总会推进。
    for ( std::size_t cursor = 33; size - cursor >= 12; ) {
        // 先以剩余量检查块头、内容和 CRC 字段，再推进到下一个块，避免整数溢出。
        const auto length = pngNumber(data.data() + cursor);
        if ( length > size - cursor - 12 ) return false;
        const std::string_view type(
            reinterpret_cast<const char*>(data.data() + cursor + 4), 4);
        cursor += length + 12;
        if ( type == "IDAT" && length != 0 ) hasImageData = true;
        // PNG 必须以空 IEND 结束，禁止在图片尾部附加其他文件内容。
        if ( type == "IEND" )
            return hasImageData && length == 0 && cursor == size;
    }
    return false;
}

/// @brief 将原始随机数或摘要转为小写十六进制。
/// @tparam Size 原始材料的字节数，输出长度固定为其两倍。
/// @return 不含终止字节的文本，可直接用于 JSON 字符串和 SQLite 文本参数。
template<std::size_t Size>
std::string hex(const std::array<unsigned char, Size>& bytes)
{
    std::string encoded;
    encoded.reserve(Size * 2);
    for ( auto value : bytes ) {
        // 每字节总是写两位，保留前导零，挑战和令牌才能按固定长度验证。
        encoded.push_back(HEX[value >> 4]);
        encoded.push_back(HEX[value & 15]);
    }
    return encoded;
}

/// @brief 从系统熵源取得短期挑战、验证码或会话随机材料。
/// @tparam Size 本次材料所需的字节数，由各协议字段固定。
/// @return 熵源失败时无值，由上层返回服务不可用并终止签发。
template<std::size_t Size>
std::optional<std::array<unsigned char, Size>> randomBytes()
{
    std::array<unsigned char, Size> result{};
    mbedtls_entropy_context         entropy;
    mbedtls_entropy_init(&entropy);
    const auto status = mbedtls_entropy_func(&entropy, result.data(), Size);
    // 无论生成结果如何都释放熵源上下文；失败时不返回被初始化为零的数组。
    mbedtls_entropy_free(&entropy);
    return status == 0 ? std::optional(result) : std::nullopt;
}

/// @brief 会话和挑战只存摘要；验证码摘要额外绑定未落盘的挑战明文。
/// @param value 此次需要存储或查询的凭据明文，借用范围仅限于当前调用。
/// @return 固定长度的 SHA-256 十六进制摘要，哈希失败返回空字符串。
std::string digest(std::string_view value)
{
    std::array<unsigned char, 32> output{};
    if ( mbedtls_sha256(reinterpret_cast<const unsigned char*>(value.data()),
                        value.size(),
                        output.data(),
                        0) != 0 )
        return {};
    return hex(output);
}

/// @brief 生成六位含前导零的十进制验证码，拒绝超出均匀区间的随机值。
/// @return 六位验证码，熵源错误或耗尽拒绝采样次数时返回空字符串。
/// @details 设定有限重试，单个请求无法长时间占据串行服务工作线程。
std::string randomCode()
{
    for ( int attempt = 0; attempt < 4; ++attempt ) {
        const auto random = randomBytes<4>();
        if ( !random ) return {};
        // 按网络字节顺序组合随机字节，避免依赖宿主的整数布局。
        std::uint32_t bits = 0;
        for ( auto value : *random ) bits = bits * 256 + value;
        // 丢弃不能平分给一百万种结果的尾部，否则取模会偏向较小的验证码。
        if ( bits >= 4'294'000'000u ) continue;
        // 加一百万后去掉首位可补足前导零，无需引入依赖区域的格式转换。
        return std::to_string(1'000'000 + bits % 1'000'000).substr(1);
    }
    return {};
}

/// @brief 统一返回可供客户端翻译的错误码。
/// @details 数据库和邮件传输细节不写入应答，协议仅传递稳定错误字符串。
/// @param code 业务错误标识，调用方使用固定值或存储层返回的已知值。
nlohmann::json error(std::string_view code)
{
    return { { "error", code } };
}

/// @brief 返回头像的一段 Base64 及完整快照标识。
/// @param offset 已校验的 Base64 字节偏移。调用者保证不超过总长度。
/// @param hash 完整头像的 SHA-256 摘要，跨帧续传时用来检测头像变化。
/// @param avatar 完整且已持久化的 Base64 图片，不带 data URI 前缀。
/// @return 借用视图立即复制到 JSON，发送队列不引用 SQLite 存储。
/// @param avatar 来自同一份账号读数的完整 Base64 字符串。
/// @param offset 在编码文本中的偏移，不能用 PNG 解码后的长度推进。
/// @param hash 整段编码文本的摘要，供下一页检测头像替换。
/// @return 分片、完整长度和摘要。即使首段没有图片，也保持可识别的结构。
/// @note 公开资料和私人资料仅共享这些图像字段，其他字段由各自入口补充。
nlohmann::json avatarPage(std::string_view avatar, std::size_t offset,
                          std::string_view hash)
{
    // 每帧大小独立有界。客户端只按重新确认过的总长度拼接，不能递增到不同头像。
    return { { "avatarBase64", avatar.substr(offset, AVATAR_CHUNK_BYTES) },
             { "avatarLength", avatar.size() },
             { "avatarDigest", hash } };
}

/// @brief 支持缓存的资料读取先返回版本，缺图时才需要传输首片。
/// @details 保留旧客户端与上传回执的首片契约。显式标志区分延迟加载和删除头像。
nlohmann::json avatarHeader(std::string_view avatar, std::string_view hash,
                            bool defer)
{
    if ( !defer || avatar.empty() ) return avatarPage(avatar, 0, hash);
    return { { "avatarBase64", "" },
             { "avatarLength", avatar.size() },
             { "avatarDigest", hash },
             { "avatarDeferred", true } };
}

/// @brief 组装可公开给会话所有者的个人资料字段，不返回密码或权限内部信息。
/// @param profile 从认证账户主键读取的个人资料。
/// @return 独立 JSON 值，存储层对象销毁后仍可交给网络队列。
/// @details 该结果面向资料所有者，包含绑定邮箱与头像布局。
/// 公开入口必须独立组装字段，不能先创建这份结果再逐个删除敏感项。
/// 否则以后增加的账号属性会自动进入公开响应。
nlohmann::json profileResponse(const AccountProfile& profile, bool defer)
{
    const auto hash = digest(profile.m_avatarBase64);
    if ( hash.empty() ) return error("service_unavailable");
    // 第一页附带身份字段，后续头像分片只返回组成头像所需的数据。
    auto result        = avatarHeader(profile.m_avatarBase64, hash, defer);
    result["username"] = profile.m_username;
    result["email"]    = profile.m_email;
    // 固定名仅出现在账户认证响应，公开展览页仍读取发布时的署名快照。
    result["activityName"] = profile.m_activityName;
    // 两个小字段随资料和头像提交回执返回，后续图像续页沿用原协议。
    // 缺省外观储存在账户行，不由客户端推断服务端是否曾设置过。
    result["avatarPlacement"] = profile.m_avatarDisplay.m_placement;
    result["avatarCircular"]  = profile.m_avatarDisplay.m_circular;
    return result;
}

/// @brief 校验公开创作者标识，统一关注及公开资料路由使用的键格式。
/// @param id 作品署名、关系列表或已验证聊天身份提供的公开地址。
/// @return 符合生成器的固定长度与字符集合才可继续查库。
/// @note 格式通过不代表账号存在，更不赋予查看其私人属性的权限。
bool validCreatorId(std::string_view id)
{
    return id.size() == 32 &&
           id.find_first_not_of(HEX) == std::string_view::npos;
}

/// @brief 编码关系角色；在线状态只随本人主动关注的关系返回。
/// @param contact 当前登录者视角下的目标身份，由存储层计算关系方向。
/// @return 供关注列表和精确查询复用的字段，不携带可用于登录的凭证。
/// @details 点击头像时仅传递公开标识和可见名称。关系状态应保留在
/// 登录者的视图中，不能写入所有访问者共享的公开资料。
nlohmann::json contactResponse(const CreatorContact& contact)
{
    // 对方单独关注本人时依然返回 none，发起关注不要求先知道对方的选择。
    std::string_view state = "none";
    switch ( contact.m_state ) {
    case CreatorContactState::None: break;
    case CreatorContactState::Following: state = "following"; break;
    case CreatorContactState::Mutual: state = "mutual"; break;
    }
    return { { "creatorId", contact.m_creatorId },
             { "username", contact.m_username },
             { "state", state },
             { "online", contact.m_online } };
}

/// @brief 新设备会话响应。用户名与资料使用同一个持久化规范值。
/// @param token 本次设备凭据，只在认证成功的响应输出。
/// @param username 存储层确认的姓名，不能借用未经验证的输入。
/// @param activityName 本机离线统计所属的固定名称，不作为登录名使用。
/// @note 登录回复保持小型；头像由独立请求按需读取。
nlohmann::json sessionResponse(std::string_view token,
                               std::string_view username,
                               std::string_view activityName)
{
    if ( activityName.empty() ) return error("storage_error");
    return { { "token", token },
             { "expiresInSeconds", SESSION_IDLE_SECONDS },
             { "username", username },
             { "activityName", activityName } };
}

/// @brief 构建验证后的周汇总。若并列，展示周内第一个达到最大值的有效日。
/// @param week 由数据库按时间边界聚合出的七日活跃数据与里程碑。
/// @return 传输对象不带版本，由工作线程组织最终应答时统一补上。
/// @param week 账号私有的七日统计，平台分项允许同一秒出现在多个平台。
/// @return 周内分布、历史总量和里程碑。该对象不用于访客的主页。
/// @note 周报总秒数只累加七个日期格，历史列直接由持久化里程碑提供。
nlohmann::json weekResponse(const ActivityWeek& week)
{
    // 相同最大值保留首次出现的位置。没有活动时用负索引表示未选中，
    // 避免把从未编辑的第一天显示为最活跃日。
    const auto max = std::ranges::max_element(week.m_days);
    const auto sum = std::accumulate(week.m_days.begin(), week.m_days.end(), 0);
    // 平台名来自协议顺序，不受当前服务器系统和地区设置影响。
    // 无法用这些分项相加得到跨平台累计值。
    nlohmann::json platforms = nlohmann::json::object();
    // 平台统计保留并发活动；周总量采用已经跨平台去重的逐日秒数。
    // 即使某平台没有活动也输出零，客户端可按固定平台顺序完整展示。
    for ( std::size_t index = 0; index < ACTIVITY_PLATFORMS.size(); ++index ) {
        platforms[ACTIVITY_PLATFORMS[index]] = week.m_platforms[index];
    }
    // 日均分母包含没有活动的日子；无活跃日用索引 -1 与周首日区分。
    // 尚无首次活动时返回 null，使其有别于实际的整数时间戳。
    return { { "days", week.m_days },
             { "totalSeconds", sum },
             { "lifetimeSeconds", week.m_lifetimeSeconds },
             { "dailyAverageSeconds",
               static_cast<double>(sum) / week.m_days.size() },
             { "mostActiveDay",
               *max > 0 ? static_cast<int>(max - week.m_days.begin()) : -1 },
             { "platformSeconds", std::move(platforms) },
             { "milestones",
               { { "firstActiveAt",
                   week.m_firstActive ? nlohmann::json(*week.m_firstActive)
                                      : nlohmann::json{} },
                 { "platformCount", week.m_usedPlatforms } } } };
}

/// @brief 账户协议处理器，在单一服务工作线程上串行访问 SQLite。
/// @details
/// 信令线程只打包请求和提取应答。等数据库或邮件的操作不会占用信令周期。
/// @note 网络连接句柄和代次由 AccountFrame 透传，工作线程不直接访问连接。
class AccountService final : public AccountEndpoint
{
public:
    /// @brief 校验冷加载设置，数据库就绪后才启动请求线程。
    /// @param config 账户子配置，含持久化数据库路径及邮件模板和传输设置。
    /// @return 必要依赖全部就绪且消费线程已启动时返回真。
    /// @pre 只用于刚构造的实例，成功后不得重复启动。
    bool start(const nlohmann::json& config)
    {
        if ( !config.is_object() ) return false;
        const auto path = field(config, "database");
        const auto mail = config.find("mail");
        // 目录由部署端创建并授权。禁止使用临时内存数据库代替在线持久化。
        if ( !path.starts_with('/') || path.contains('\0') ||
             mail == config.end() || !m_mailer.configure(*mail) ||
             !m_store.open(std::string(path).c_str()) ||
             curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK )
            return false;

        // 线程只在冷加载和全局库初始化成功后可见，运行中不再读取配置对象。
        // 此时数据库句柄和发信对象已构造完成，生命周期先于并长于消费线程。
        m_worker = std::jthread([this](std::stop_token stop) { run(stop); });
        return true;
    }

    /// @brief 关闭时停止消费新请求，并等待当前 SQLite 或 SMTP 操作收尾。
    /// @details 关闭过程允许尚未处理的请求留在队列，随服务停止统一释放。
    /// @warning 只在进程停止阶段 join，最坏等待一次 SMTP 传输时限。
    ~AccountService() override
    {
        if ( m_worker.joinable() ) {
            // 停止请求也能唤醒在队列上等待的线程。先等待当前操作收尾再清理
            // curl。
            m_worker.request_stop();
            m_worker.join();
            curl_global_cleanup();
        }
    }

    /// @brief 只在短临界区内为后台任务转移帧所有权。
    /// @param frame 信令线程按连接及代次封装的独立账户请求。
    /// @return 已入队返回真；上限命中时由信令层通知客户端稍后重试。
    /// @warning 信令循环入口，只能操作内存队列，不进行数据库或邮件工作。
    bool submit(AccountFrame frame) override
    {
        std::scoped_lock lock(m_mutex);
        // 已完成但未送达的回复仍占队列容量，避免暂停分发时内存持续增长。
        if ( m_incoming.size() + m_ready.size() >= MAX_FRAMES ) return false;
        m_incoming.push_back(std::move(frame));
        m_work.notify_one();
        return true;
    }

    /// @brief 只在短临界区内交换已完成帧，完成状态由信令线程下发。
    /// @param ready 调用方消费本轮结果的容器，正常使用时为空。
    /// @warning 信令循环入口，不逐条复制序列化结果，也不等待尚未完成的任务。
    void drain(std::deque<AccountFrame>& ready) override
    {
        std::scoped_lock lock(m_mutex);
        // 整体转移已完成队列，发送 WebSocket 回复时不会持有工作线程的队列锁。
        ready.swap(m_ready);
    }

private:
    /// @brief 已持久化且需异步投递的密码重置邮件。
    /// @details 发送通过现有账户工作线程，客户端应答先交给独立的信令线程。
    struct RecoveryDelivery {
        std::string m_challengeDigest;  ///< @brief 失败时撤销已签发的挑战。
        std::string m_email;            ///< @brief 账号已验证的收件地址。
        std::string
            m_code;  ///< @brief 仅供 SMTP 渲染，不能附到协议应答或日志。
    };

    /// @brief 等待请求，不持有队列锁执行磁盘操作或投递邮件。
    /// @param stop 由析构请求的停止标记，可中断空闲队列等待。
    /// @details 同一工作线程串行处理所有账户请求，使 SQLite
    /// 事务不会交叉使用连接。
    /// @details 账号消息和公开资料共用工作线程，网络层只负责交接完整帧。
    /// 主页首段可能需要扫描年度数据，数据库查询必须在队列锁之外执行。
    /// @param stop 由端点释放流程发出，阻塞等待新帧时也可结束。
    void run(std::stop_token stop)
    {
        while ( !stop.stop_requested() ) {
            AccountFrame frame;
            {
                std::unique_lock lock(m_mutex);
                // 优先处理停止通知，即使待处理队列仍有注册请求，也不再发送新邮件。
                if ( !m_work.wait(
                         lock, stop, [this] { return !m_incoming.empty(); }) ||
                     stop.stop_requested() )
                    return;
                frame = std::move(m_incoming.front());
                m_incoming.pop_front();
            }
            // 数据库、邮件与 JSON 序列化都可慢于信令周期。退出临界区后才处理。
            // 用原帧承载应答，保留路由回原连接所需的编号和代次。
            // 投递计划只在一次请求中有效，不与后续入队帧共享短码。
            std::optional<RecoveryDelivery> recovery;
            // 出队后再组装应答。公开资料可能比普通心跳大，
            // 序列化期间不能阻止其他连接提交轻量控制消息。
            auto result = request(frame, recovery);
            // 版本在统一出口添加，包含无效公开标识等错误分支。
            // 复用输入帧的连接信息，避免重新按账号名查找目标连接。
            result["version"] = VERSION;
            frame.m_body      = result.dump();
            {
                std::scoped_lock lock(m_mutex);
                // 回复完成序列化后再交给信令线程，不持锁投递邮件。
                m_ready.push_back(std::move(frame));
            }
            // 重置请求的公开应答不等待 SMTP，已绑定和未知邮箱返回同形对象。
            // SMTP 失败时令短码失效，不向未验证的客户端暴露投递状态。
            // 工作线程仍独占数据库，SMTP 失败撤销挑战前不会并行兑换。
            // 信令线程已经可以下发应答，邮箱存在与否不经 SMTP 结果决定。
            if ( recovery &&
                 !m_mailer.send(recovery->m_email, recovery->m_code) )
                m_store.discardChallenge(recovery->m_challengeDigest);
        }
    }

    /// @brief 准备账户邮件挑战，数据库先预留投递额度，再根据用途选择投递时机。
    /// @param input 注册及旧登录传用户名和邮箱；重置只接受邮箱。
    /// @param purpose 由协议入口指定，客户端字段不能覆盖挑战用途。
    /// @param now 一次请求共用的服务端 UTC 秒数，用于限流和有效期。
    /// @param recovery 存放待投递计划，重置应答发送前不会开始 SMTP。
    /// @return 注册和旧登录沿用已投递语义；合法的重置请求隐藏邮箱是否已注册。
    nlohmann::json challenge(const nlohmann::json&   input,
                             AccountChallengePurpose purpose, std::int64_t now,
                             std::optional<RecoveryDelivery>& recovery)
    {
        const bool resetPassword =
            purpose == AccountChallengePurpose::ResetPassword;
        // 规范身份由已验证邮箱决定。找回时忽略请求中的可选用户名输入。
        const auto username =
            resetPassword ? std::string_view{} : field(input, "username");
        const auto address = field(input, "email");
        // 不合约束的标识无需查询账户，也不能消耗 SMTP 投递额度。
        if ( (!resetPassword && !validUsername(username)) ||
             !validAccountEmail(address) ) {
            return error("invalid_account");
        }
        // 新注册始终要求密码。既有旧账户的客户端可以标记此次邮件用于升级密码。
        // 升级约束与验证码一起持久化，完成验证时不能通过省略标记降级。
        const auto passwordRequired = input.find("passwordRequired");
        if ( passwordRequired != input.end() &&
             !passwordRequired->is_boolean() )
            return error("invalid_account");
        // false 只适用于旧版邮件登录，不能关闭新用户的注册密码要求。
        const bool requiresPassword =
            purpose != AccountChallengePurpose::LegacyLogin ||
            (passwordRequired != input.end() && passwordRequired->get<bool>());
        // SMTP 允许区分本地部分的大小写。登录必须匹配已验证的本地部分，
        // 避免另一种大小写的真实邮箱接收验证码。域名始终不区分大小写。
        const auto at    = address.find('@');
        const auto email = std::string(address.substr(0, at + 1)) +
                           asciiLower(address.substr(at + 1));
        // 随机挑战与邮件中的短码分开生成；只有两项同时具备才能提交验证。
        const auto bytes = randomBytes<16>();
        const auto code  = randomCode();
        if ( !bytes || code.empty() ) return error("service_unavailable");
        const auto id = hex(*bytes);
        // 摘要既隔离数据库键与挑战明文，也让短码摘要绑定到本次随机挑战。
        const auto idDigest   = digest(id);
        const auto codeDigest = digest(id + code);
        if ( idDigest.empty() || codeDigest.empty() )
            return error("service_unavailable");
        // 账户资格、频率限制与待验证记录由持久化层统一裁决，发送前必须成功。
        const auto result = m_store.beginChallenge(username,
                                                   email,
                                                   purpose,
                                                   requiresPassword,
                                                   idDigest,
                                                   codeDigest,
                                                   now);
        // 未绑定邮箱也返回同形随机编号，但没有可兑换记录。
        // 使用共同的应答出口保证不额外暴露邮件是否实际投递。
        if ( !result.empty() &&
             !(resetPassword && result == "no_recovery_email") )
            return error(result);
        if ( resetPassword ) {
            // 投递计划拥有副本，工作循环不借用已经释放的请求 JSON。
            if ( result.empty() )
                recovery.emplace(RecoveryDelivery{ idDigest, email, code });
        } else if ( !m_mailer.send(email, code) ) {
            // 注册与旧登录沿用同步确认语义，只有投递成功才发出可用挑战。
            // SMTP 失败时撤销本次挑战，客户端下一次只能用新挑战继续。
            m_store.discardChallenge(idDigest);
            return error("delivery_failed");
        }
        return { { "challenge", id }, { "expiresInSeconds", 600 } };
    }

    /// @brief 验证短码并完成签发时指定的账户动作。
    /// @param input 客户端持有的挑战和用户从邮箱读出的六位验证码。
    /// @param now 服务端时间，供存储层判断挑战和会话有效期。
    /// @param resetPassword 重置操作只提交新密码，在正常登录入口验证新凭据。
    /// @return 按用途返回新会话或密码重置确认，旧会话在重置时原子注销。
    nlohmann::json verify(const nlohmann::json& input, std::int64_t now,
                          bool resetPassword)
    {
        const auto id   = field(input, "challenge");
        const auto code = field(input, "code");
        // 先验证线上的固定字段长度；验证码只允许数字，前导零参与哈希。
        if ( id.size() != 32 || code.size() != 6 ||
             !std::ranges::all_of(
                 code, [](char c) { return c >= '0' && c <= '9'; }) ) {
            return error("invalid_code");
        }
        const auto password = field(input, "password");
        // 新注册或升级必填约束由存储层应用，明确传入的密码必须遵守字符数约定。
        if ( (resetPassword || input.contains("password")) &&
             !validPassword(password) )
            return error("invalid_password");
        // 两种兑换都执行密码策略，但只有登录或注册允许生成会话凭据。
        std::string token;
        std::string tokenDigest;
        if ( !resetPassword ) {
            // 登录会话使用独立随机材料；密码重置没有建立会话的权限。
            const auto bytes = randomBytes<32>();
            if ( !bytes ) return error("service_unavailable");
            token       = hex(*bytes);
            tokenDigest = digest(token);
            if ( tokenDigest.empty() ) return error("service_unavailable");
        }
        const auto codeDigest = digest(std::string(id) + std::string(code));
        const auto idDigest   = digest(id);
        if ( idDigest.empty() || codeDigest.empty() )
            return error("service_unavailable");
        // 用途和验证码在同一事务内校验；重置只回填已绑定的规范用户名。
        std::string username;
        const auto  result = m_store.verifyChallenge(idDigest,
                                                     codeDigest,
                                                     tokenDigest,
                                                     password,
                                                     resetPassword,
                                                     now,
                                                     username);
        if ( !result.empty() ) return error(result);
        // 明文短码、邮箱和密码记录都不出现在成功回复中。
        // 客户端只能预填用户名，仍需走正常密码登录。
        if ( resetPassword )
            return { { "passwordReset", true }, { "username", username } };
        return sessionResponse(token, username, m_store.activityName(username));
    }

    /// @brief 限制登录尝试；全局额度限制后台派生负荷，名字额度限制连续猜测。
    /// @param username 区分大小写的用户名，每种拼写独立计入名字额度。
    /// @param now 与当前认证请求共享的 UTC 秒。
    /// @return 可以执行一次检查时，同时在有限窗口内保留该尝试。
    /// @warning 队列由唯一的账户工作线程管理，信令回调不触碰该状态。
    bool allowPasswordAttempt(std::string_view username, std::int64_t now)
    {
        // 单线程有界队列以最长窗口保留尝试。未知用户名也消耗额度，避免绕过全局限制。
        std::erase_if(m_passwordAttempts,
                      [now](const PasswordAttempt& attempt) {
                          return attempt.m_time <= now - 15 * 60;
                      });
        // 重用同一份有界列表计算两类窗口，避免按任意名字维护无界哈希表。
        const auto accountCount = std::ranges::count_if(
            m_passwordAttempts, [username](const PasswordAttempt& attempt) {
                return attempt.m_username == username;
            });
        const auto recentCount = std::ranges::count_if(
            m_passwordAttempts, [now](const PasswordAttempt& attempt) {
                return attempt.m_time > now - 60;
            });
        if ( accountCount >= 5 || recentCount >= 20 ) return false;
        m_passwordAttempts.push_back({ std::string(username), now });
        return true;
    }

    /// @brief 校验用户名和密码并签发设备凭据，避免依赖邮件通道完成普通登录。
    /// @param input 登录所需的名字和密码，凭据不进入日志。
    /// @param now 当前请求的服务端时间，供额度与会话有效期计算。
    /// @return 成功时签发新设备凭据，拒绝时返回稳定错误码。
    nlohmann::json login(const nlohmann::json& input, std::int64_t now)
    {
        const auto username = field(input, "username");
        const auto password = field(input, "password");
        if ( !validUsername(username) || !validPassword(password) )
            return error("invalid_credentials");
        if ( !allowPasswordAttempt(username, now) )
            return error("login_rate_limited");
        // 同一账户重复登录也为每个设备签发不同的随机凭据。
        const auto random = randomBytes<32>();
        if ( !random ) return error("service_unavailable");
        const auto token       = hex(*random);
        const auto tokenDigest = digest(token);
        if ( tokenDigest.empty() ) return error("service_unavailable");
        std::string canonical;
        const auto  result = m_store.loginWithPassword(
            username, password, tokenDigest, now, canonical);
        // 规范用户名在会话持久化完成后才对客户端可见。
        return result.empty()
                   ? sessionResponse(
                         token, canonical, m_store.activityName(canonical))
                   : error(result);
    }

    /// @brief 只修改已认证账号的登录名，按注册时的约束校验原始拼写。
    /// @param input 仅接受新用户名；客户端提交的身份字段不参与账号选择。
    /// @param user 由当前设备会话认证得到的账号编号。
    /// @return 成功后返回规范名及本机统计的固定名称，继续使用当前令牌。
    nlohmann::json changeUsername(const nlohmann::json& input,
                                  std::int64_t          user)
    {
        const auto username = field(input, "username");
        if ( !validUsername(username) ) return error("invalid_username");
        // 身份只由会话提供，客户端的请求仅包含想使用的新名称。
        const auto result = m_store.changeUsername(user, username);
        if ( !result.empty() ) return error(result);
        // 事务提交后才回传名称，失败的名称不会覆盖客户端当前署名。
        const auto activityName = m_store.activityName(username);
        if ( activityName.empty() ) return error("storage_error");
        return { { "username", username }, { "activityName", activityName } };
    }

    /// @brief 为已认证会话验证旧密码，成功时仅确认更新，不签发新会话。
    /// @param input 携带当前密码和新密码，不接收客户端指定的用户名。
    /// @param user 从当前有效令牌解析的账号主键。
    /// @param now 用于与普通密码登录共享账户和全局尝试额度。
    nlohmann::json changePassword(const nlohmann::json& input,
                                  std::int64_t user, std::int64_t now)
    {
        // 无效输入在派生与计数前短路，保留可重试的当前会话。
        const auto replacement = field(input, "password");
        if ( !validPassword(replacement) ) return error("invalid_password");
        const auto current = field(input, "currentPassword");
        if ( !validPassword(current) ) return error("invalid_current_password");
        const auto username = m_store.accountName(user);
        if ( username.empty() ) return error("storage_error");
        // 账号名由会话导出，多个令牌也只能消耗同一个密码尝试额度。
        if ( !allowPasswordAttempt(username, now) )
            return error("login_rate_limited");
        // 复用邮箱重置的成功响应，已撤销的令牌不会被重新发到客户端。
        const auto result = m_store.changePassword(user, current, replacement);
        if ( !result.empty() ) return error(result);
        return { { "passwordReset", true }, { "username", username } };
    }

    /// @brief 保存当前账号的一项或多项外观偏好，并返回服务端的最终值。
    /// @details 严格限制取值，不允许用客户端提供的身份选择写入行。
    /// @param input 写入报文，只提交实际点击的属性。
    /// @param user 会话解析出的账户主键。
    /// @return 保存成功后的完整显示快照，或统一的账户协议错误。
    nlohmann::json updateAvatarDisplay(const nlohmann::json& input,
                                       std::int64_t          user)
    {
        // 使用 optional 区分禁用和未传，关闭头像显示也是持久化变更。
        std::optional<int>  placement;
        std::optional<bool> circular;
        if ( const auto it = input.find("avatarPlacement");
             it != input.end() ) {
            const auto value = nonnegative(*it);
            if ( value < 0 || value > 4 ) return error("invalid_avatar");
            placement = static_cast<int>(value);
        }
        if ( const auto it = input.find("avatarCircular"); it != input.end() ) {
            if ( !it->is_boolean() ) return error("invalid_avatar");
            circular = it->get<bool>();
        }
        // 仅把实际提交的属性覆盖到当前账号，另一设备的其他属性不丢失。
        if ( !placement && !circular ) return error("invalid_avatar");
        if ( !m_store.setAvatarDisplay(user, placement, circular) )
            return error("storage_error");
        const auto display = m_store.avatarDisplay(user);
        if ( !display ) return error("storage_error");
        return { { "avatarPlacement", display->m_placement },
                 { "avatarCircular", display->m_circular } };
    }

    /// @brief 读取账户资料或续读同一快照的头像页。
    /// @param input 账号业务帧；续读要求明确的偏移和之前页的摘要。
    /// @param user 已认证会话解析出的实际账户，不能从消息提供其它账户。
    /// @param continuation 为真时只返回图片数据，账户名与邮箱已在第一页提供。
    /// @param user 会话认证得到的账号主键，不能切换为正文指定的其他作者。
    /// @return 资料首段供设置页使用，续段只负责补全同一张头像。
    /// @details 私人入口调用 profileResponse，公开入口只使用 avatarPage。
    /// 两条路径的续传参数一致，但首段字段和身份来源不同。
    nlohmann::json profile(const nlohmann::json& input, std::int64_t user,
                           bool continuation = false)
    {
        // 先按已认证主键读一次快照，摘要和分片必须从同一个读取结果产生。
        const auto value = m_store.profile(user);
        if ( !value ) return error("storage_error");
        if ( !continuation ) {
            // 只有资料读取可省略图像，上传回执仍使用原有分块格式。
            return profileResponse(*value,
                                   field(input, "type") == "profile" &&
                                       input.contains("deferAvatar") &&
                                       input["deferAvatar"] == true);
        }
        const auto offset =
            nonnegative(input.value("offset", nlohmann::json{}));
        const auto supplied = field(input, "avatarDigest");
        if ( offset < 0 || supplied.size() != 64 )
            return error("invalid_avatar");
        // 先检查摘要。其他设备中途更换或删除头像时，拒绝旧快照的后续页。
        // 摘要只覆盖图像，不包含不断变化的时长。
        // 读取后续图片分片时，正常的创作活动不会导致图像校验失败。
        const auto hash = digest(value->m_avatarBase64);
        if ( hash.empty() ) return error("service_unavailable");
        if ( supplied != hash ) return error("avatar_changed");
        if ( static_cast<std::uint64_t>(offset) >=
             value->m_avatarBase64.size() )
            return error("invalid_avatar");
        return avatarPage(
            value->m_avatarBase64, static_cast<std::size_t>(offset), hash);
    }

    /// @brief 读取公开资料和头像首段，或按同一个公开标识续读头像。
    /// @details 访客不携带个人会话；输出只投影公开类型中的字段。
    /// @param input 首段只需要 creatorId，续段还需偏移和原图摘要。
    /// @param now 服务端取得的时间，不能由请求体指定。
    /// @return 首段包含公开身份。仅主页主动请求统计，后续只返回头像分片。
    /// @note ID 是地址而非验证凭据，公开资料分派不借用设备登录状态。
    /// @details 客户端可凭实名展览、关注或协作中的公开标识打开资料。
    /// 输入中的显示名可能已过期，查询只使用不可变标识。
    /// 服务端返回当前名称供主页展示，不改动发布时的作品署名。
    /// @par 兼容性
    /// 没有 includeActivity 的首段沿用完整的原字段集合。
    /// 旧版只在首段接收身份并继续取得头像，不需要解析图表。
    /// 新客户端收到缺少年度数据的成功应答时仍能展示身份。
    /// @par 数据边界
    /// 公开请求不接受访问者的自选统计区间。首日是公历日序，
    /// 日期数组提供按固定时区分组后的秒数，不携带个人事件或平台。
    /// @warning 年度聚合仅限显式主页请求，禁止在头像续传里调用。
    nlohmann::json publicCreator(const nlohmann::json& input, std::int64_t now)
    {
        const auto id = field(input, "creatorId");
        // 随机标识以固定长度的十六进制文本传输。拒绝用户名、邮箱和内部编号。
        if ( !validCreatorId(id) ) return error("not_found");
        // 查询只选择公开类型所需的列。私有活动名与邮箱不进入此作用域。
        // 不存在的标识在读取活动表之前返回，也不区分来自哪一种发布入口。
        // 对匿名楼层不提供由显示名反查标识的途径。
        const auto value = m_store.publicCreator(id);
        if ( !value ) return error("not_found");

        // 续段重查同一账户；头像变化时不让客户端拼接不同版本的图片。
        const auto hash = digest(value->m_avatarBase64);
        if ( hash.empty() ) return error("service_unavailable");
        // 首段与续段显式区分，避免畸形续页退化成另一种响应。
        if ( input.contains("offset") ) {
            const auto offset   = nonnegative(input["offset"]);
            const auto supplied = field(input, "avatarDigest");
            if ( offset <= 0 || supplied.size() != 64 )
                return error("invalid_avatar");
            // 摘要相同后才解释索引，避免旧客户端拿到新图的局部数据。
            if ( supplied != hash ) return error("avatar_changed");
            if ( static_cast<std::uint64_t>(offset) >=
                 value->m_avatarBase64.size() )
                return error("invalid_avatar");
            return avatarPage(
                value->m_avatarBase64, static_cast<std::size_t>(offset), hash);
        }

        // 用户名只出现在首段，头像不可用时仍能显示公开身份。
        auto result = avatarHeader(
            value->m_avatarBase64,
            hash,
            input.contains("deferAvatar") && input["deferAvatar"] == true);
        result["creatorId"] = id;
        result["username"]  = value->m_username;
        // 关注列表与展览里的头像共用此路由，不能为每个缩略图查询年度记录。
        // 使用显式布尔开关保留旧响应形状。续段早已返回，不重算或重传统计。
        // 日序长度固定为 365。每项至多五位十进制数字，
        // 即使每天都有活动，也能与头像首片共同放入资料帧预算。
        // 统计使用独立的字段，不改变后续头像偏移的计算方式。
        const auto include = input.find("includeActivity");
        if ( include != input.end() && *include == true ) {
            // 账号端点不接受访客指定日界或账户编号。只投影审核过的汇总字段，
            // 不能把登录后的 profile 或 activity_week 应答整体拼入访客响应。
            // 没有活动的账户会得到完整的零值数组。
            // 查询失败则保留可用的身份字段，客户端通过缺少统计区分这两种情况。
            // 累计来自历史里程碑，不能用本次查询的 365 项求和代替。
            if ( const auto activity = m_store.publicActivity(id, now) ) {
                result["firstDay"]        = activity->m_firstDay;
                result["days"]            = activity->m_days;
                result["lifetimeSeconds"] = activity->m_lifetimeSeconds;
            }
        }
        return result;
    }

    /// @brief 按完整用户名精确查找，使用认证后的视角读取关系。
    /// @param input 当前名称的精确查询，和以公开标识访问主页的语义不同。
    /// @param user 发起查找的已认证账号，用来判断当前关系。
    /// @param now 与列表相同的在线判断基准。
    /// @return 关系摘要不附带日历，避免在搜索和上下线刷新时重复请求统计。
    nlohmann::json findContact(const nlohmann::json& input, std::int64_t user,
                               std::int64_t now)
    {
        const auto username = field(input, "username");
        if ( !validUsername(username) ) return error("invalid_username");
        const auto contact = m_store.findContact(
            user, username, now, now - CREATOR_PRESENCE_SECONDS);
        return contact ? contactResponse(*contact) : error(contact.error());
    }

    /// @brief 返回有界的关系快照，首页同时更新当前设备的在线状态。
    /// @param user 联系人列表拥有者，关系的收发方向相对于该账户。
    /// @param session 已校验的设备会话摘要，用来更新本机在线时间。
    /// @param now 当前服务器时刻，多台设备都按同一时间尺度判断在线。
    /// @note 列表响应只传递轻量身份，主页使用其中的 creatorId 按需查询。
    nlohmann::json contacts(const nlohmann::json& input, std::int64_t user,
                            std::string_view session, std::int64_t now)
    {
        const auto after = field(input, "after");
        if ( input.contains("after") && !validCreatorId(after) )
            return error("invalid_cursor");
        const auto contacts = m_store.contacts(
            user, session, now, now - CREATOR_PRESENCE_SECONDS, after);
        if ( !contacts ) return error(contacts.error());
        auto rows = nlohmann::json::array();
        // 续页以最后传输的行作为游标；额外读取的那行由下一页正常返回。
        std::string_view next;
        for ( const auto& contact : *contacts ) {
            if ( rows.size() ==
                 static_cast<std::size_t>(CREATOR_CONTACT_PAGE_SIZE) )
                return { { "contacts", std::move(rows) }, { "next", next } };
            rows.push_back(contactResponse(contact));
            next = contact.m_creatorId;
        }
        return { { "contacts", std::move(rows) } };
    }

    /// @brief 写入当前会话的关注意愿，不再接受替别人批准关系的请求。
    /// @param input 必须同时给出公开标识与明确的布尔目标。
    /// @param user 由设备令牌解析的发起人。
    /// @param now 回执使用与后台列表相同的在线判断窗口。
    /// @return 完整联系人回执，客户端无需等待下一轮心跳。
    nlohmann::json setFollowing(const nlohmann::json& input, std::int64_t user,
                                std::int64_t now)
    {
        const auto id = field(input, "creatorId");
        if ( !validCreatorId(id) ) return error("not_found");
        const auto desired = input.find("following");
        // 忽略缺失参数会让旧客户端或损坏的数据意外变成取消关注。
        if ( desired == input.end() || !desired->is_boolean() )
            return error("invalid_follow");
        const auto result =
            m_store.setFollowing(user,
                                 id,
                                 desired->get<bool>(),
                                 now,
                                 now - CREATOR_PRESENCE_SECONDS);
        return result ? contactResponse(*result) : error(result.error());
    }

    /// @brief 拼接固定宽度内容摘要和原始署名。仅同名账号可为匹配的消息授权。
    static std::string chatAuthorKey(std::string_view fingerprint,
                                     std::string_view username)
    {
        return std::string(fingerprint).append(username);
    }

    /// @brief 用经过认证的本人身份登记已经发出的聊天内容摘要。
    nlohmann::json attestChatAuthor(const nlohmann::json& input,
                                    std::int64_t user, std::int64_t now)
    {
        const auto requested = input.find("fingerprints");
        if ( requested == input.end() || !requested->is_array() ||
             requested->empty() || requested->size() > MAX_CHAT_AUTHOR_BATCH )
            return error("invalid_request");
        for ( const auto& value : *requested ) {
            if ( !value.is_string() ) return error("invalid_request");
            const auto& hash = value.get_ref<const std::string&>();
            if ( hash.size() != 64 ||
                 hash.find_first_not_of(HEX) != std::string::npos )
                return error("invalid_request");
        }
        const auto username = m_store.accountName(user);
        const auto id       = m_store.publishedCreatorId(user, username);
        if ( id.empty() ) return error("not_found");
        // 一次批量写入先清出过期记录，公共读取路径只做索引点查。
        if ( now >= m_purgeChatAuthorsAt ) {
            std::erase_if(m_chatAuthors, [now](const auto& row) {
                return row.second.m_expires <= now;
            });
            m_purgeChatAuthorsAt = now + 60;
        }
        if ( m_chatAuthors.size() + requested->size() > MAX_CHAT_AUTHORS )
            return error("rate_limited");
        for ( const auto& value : *requested ) {
            // 不接受请求指定的发布者。一个假账号只能为自己的署名建立关联。
            m_chatAuthors.insert_or_assign(
                chatAuthorKey(value.get_ref<const std::string&>(), username),
                ChatAuthor{ id, now + CHAT_AUTHOR_TTL_SECONDS });
        }
        return { { "updated", true } };
    }

    /// @brief 将已知房间消息的摘要和署名换成经过验证的公开账号字段。
    nlohmann::json chatAuthors(const nlohmann::json& input, std::int64_t now)
    {
        const auto requests = input.find("messages");
        if ( requests == input.end() || !requests->is_array() ||
             requests->size() > MAX_CHAT_AUTHOR_BATCH )
            return error("invalid_request");
        auto authors = nlohmann::json::array();
        for ( const auto& message : *requests ) {
            const auto fingerprint = field(message, "fingerprint");
            const auto name        = field(message, "username");
            if ( fingerprint.size() != 64 ||
                 fingerprint.find_first_not_of(HEX) != std::string_view::npos ||
                 !validUsername(name) ) {
                authors.push_back(nullptr);
                continue;
            }
            const auto entry =
                m_chatAuthors.find(chatAuthorKey(fingerprint, name));
            if ( entry == m_chatAuthors.end() ||
                 entry->second.m_expires <= now ) {
                authors.push_back(nullptr);
                continue;
            }
            const auto creator = m_store.publicCreator(entry->second.m_id);
            // 改名后回显目前的名字。原始署名仅用于确保这条消息的凭证完整。
            authors.push_back(
                creator ? nlohmann::json{ { "creatorId", entry->second.m_id },
                                          { "username", creator->m_username },
                                          { "avatarDigest",
                                            digest(creator->m_avatarBase64) } }
                        : nlohmann::json(nullptr));
        }
        return { { "authors", std::move(authors) } };
    }

    /// @brief
    /// 仅向在线且互相关注的创作者发出当前工程的邀请，生成独立邀请标识及房间凭据。
    nlohmann::json inviteCreator(const nlohmann::json& input, std::int64_t user,
                                 std::int64_t now)
    {
        const auto peer    = field(input, "creatorId");
        const auto project = field(input, "projectName");
        if ( !validCreatorId(peer) || project.empty() || project.size() > 192 ||
             std::ranges::any_of(project, [](unsigned char byte) {
                 return byte < 0x20 || byte == 0x7f;
             }) )
            return error("invalid_invite");
        const auto id  = randomBytes<16>();
        const auto key = randomBytes<32>();
        if ( !id || !key ) return error("service_unavailable");
        const auto invite = hex(*id);
        const auto result =
            m_store.createRoomInvite(user,
                                     peer,
                                     invite,
                                     hex(*key),
                                     project,
                                     now,
                                     now - CREATOR_PRESENCE_SECONDS);
        return result.empty() ? nlohmann::json{ { "inviteId", invite } }
                              : error(result);
    }

    /// @brief
    /// 返回当前账号可见的受邀事件。由数据库按当事人角色筛除提前公布的凭据。
    nlohmann::json roomInvites(std::int64_t user, std::int64_t now)
    {
        const auto invitations = m_store.roomInvites(user, now);
        if ( !invitations ) return error(invitations.error());
        auto rows = nlohmann::json::array();
        for ( const auto& invite : *invitations ) {
            rows.push_back({ { "inviteId", invite.m_id },
                             { "creatorId", invite.m_peerId },
                             { "username", invite.m_peerName },
                             { "projectName", invite.m_projectName },
                             { "outgoing", invite.m_outgoing },
                             { "state", invite.m_state } });
            if ( !invite.m_roomId.empty() )
                rows.back()["roomId"] = invite.m_roomId;
            if ( !invite.m_key.empty() )
                rows.back()["inviteKey"] = invite.m_key;
        }
        return { { "invitations", std::move(rows) } };
    }

    /// @brief 受邀方处理邀请，或由原发件方公布已经创建的房间编号。
    nlohmann::json updateRoomInvite(const nlohmann::json& input,
                                    std::int64_t user, std::int64_t now,
                                    bool publish)
    {
        const auto id = field(input, "inviteId");
        if ( !validCreatorId(id) ) return error("not_found");
        std::string_view result;
        if ( publish ) {
            const auto room = field(input, "roomId");
            if ( room.size() != 10 ||
                 room.find_first_not_of(
                     "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ") !=
                     std::string_view::npos )
                return error("invalid_room");
            // 房间服务与账户服务各自校验自己的凭据。加入请求指定的编号仍需匹配私有房间。
            result = m_store.publishInviteRoom(user, id, room, now);
        } else {
            const auto accept = input.find("accept");
            if ( accept == input.end() || !accept->is_boolean() )
                return error("invalid_response");
            result =
                m_store.respondRoomInvite(user, id, accept->get<bool>(), now);
        }
        return result.empty() ? nlohmann::json{ { "updated", true } }
                              : error(result);
    }

    /// @brief 读取私有设置或用于二次确认的版本和时间。
    nlohmann::json cloudSettings(const nlohmann::json& input, std::int64_t user,
                                 bool download)
    {
        const auto snapshot = m_store.cloudSettings(user, download);
        if ( !snapshot ) return error(snapshot.error());
        auto result = nlohmann::json{ { "revision", snapshot->m_revision },
                                      { "updatedAt", snapshot->m_updatedAt } };
        if ( !download ) return result;
        if ( snapshot->m_revision == 0 ) return error("settings_missing");

        // 两次确认间如有其他设备修改，重新比较时间，避免应用用户未确认的版本。
        const auto expected = input.find("revision");
        if ( expected == input.end() ||
             nonnegative(*expected) != snapshot->m_revision )
            return error("settings_changed");
        auto settings =
            nlohmann::json::parse(snapshot->m_content, nullptr, false);
        if ( !settings.is_object() ) return error("storage_error");
        result["settings"] = std::move(settings);
        return result;
    }

    /// @brief 检查上传内容大小和并发版本，返回已经提交到数据库的时间。
    nlohmann::json saveCloudSettings(const nlohmann::json& input,
                                     std::int64_t user, std::int64_t now)
    {
        const auto revision = input.find("revision");
        const auto settings = input.find("settings");
        if ( revision == input.end() || nonnegative(*revision) < 0 ||
             settings == input.end() || !settings->is_object() ||
             settings->empty() )
            return error("invalid_settings");
        // 数据使用 JSON
        // 对象传输，存储为独立文本，避免服务按自身版本解释客户端偏好。
        const auto content = settings->dump();
        if ( content.size() > MAX_CLOUD_SETTINGS_BYTES )
            return error("request_too_large");
        const auto snapshot = m_store.saveCloudSettings(
            user, nonnegative(*revision), content, now);
        if ( !snapshot ) return error(snapshot.error());
        return { { "revision", snapshot->m_revision },
                 { "updatedAt", snapshot->m_updatedAt } };
    }

    /// @brief 校验并替换完整头像；省略图片字段不能代替显式空串。
    /// @param avatar 已收齐的原始 Base64 文本，可来自单帧或多帧。
    /// @return 保持读取与写入成功后的资料协议一致，带头像第一页。
    /// @note 保存及重新读取都发生在后台线程，信令循环只交付最终响应。
    nlohmann::json saveAvatar(const nlohmann::json& input, std::int64_t user,
                              std::string_view avatar)
    {
        // 无效或未完成的数据不会覆盖数据库里的原头像，空数据表示主动移除。
        if ( !validAvatar(avatar) ) return error("invalid_avatar");
        if ( !m_store.setAvatar(user, avatar) ) return error("storage_error");
        return profile(input, user);
    }

    /// @brief 将顺序到达的图片片段拼接在本连接中，直至整张图片校验完成。
    /// @param frame 提供 WebSocket 连接代次，不能跨连接续写未提交的上传。
    /// @param session 当前设备令牌摘要，连接内换用其它账户也不能共享临时数据。
    /// @param now 当前请求 UTC 秒，用于回收没有继续发送分片的上传。
    /// @param input 含当前分片和可选的偏移、总长，二者要么同时出现要么都缺省。
    /// @param user 会话对应的账户键，只有完整校验通过才用于更新。
    /// @return 未完成时返回下一偏移，完成后返回账户资料及头像首页。
    nlohmann::json setAvatar(const nlohmann::json& input,
                             const AccountFrame& frame, std::int64_t user,
                             std::string_view session, std::int64_t now)
    {
        const auto image = input.find("avatarBase64");
        if ( image == input.end() || !image->is_string() )
            return error("invalid_avatar");
        const auto part = field(input, "avatarBase64");
        if ( part.size() > AVATAR_CHUNK_BYTES ) return error("invalid_avatar");
        // 没有分页字段时，小图及显式删除仍可在一帧内立即提交。
        if ( !input.contains("offset") && !input.contains("total") )
            return saveAvatar(input, user, part);
        const auto offset =
            nonnegative(input.value("offset", nlohmann::json{}));
        const auto total = nonnegative(input.value("total", nlohmann::json{}));
        // 先校验总长度和差值范围；后续才能把外部整数转换为容器尺寸。
        if ( offset < 0 || total <= 0 || offset >= total || part.empty() ||
             static_cast<std::uint64_t>(total) > MAX_AVATAR_BASE64_BYTES ||
             total % 4 != 0 ||
             part.size() > static_cast<std::uint64_t>(total - offset) )
            return error("invalid_avatar");
        // 只有上传请求访问暂存表。过期记录在新的入站分片中惰性清理。
        std::erase_if(m_avatarUploads, [now](const AvatarUpload& pending) {
            return pending.m_expires <= now;
        });
        auto upload = std::ranges::find_if(
            m_avatarUploads, [&frame](const AvatarUpload& pending) {
                return pending.m_generation == frame.m_generation;
            });
        if ( offset == 0 ) {
            // 首片显式开始或重启本连接的上传。分片逐步增长，不按总大小预分配。
            if ( upload != m_avatarUploads.end() )
                m_avatarUploads.erase(upload);
            if ( m_avatarUploads.size() >= MAX_AVATAR_UPLOADS )
                return error("service_unavailable");
            upload =
                m_avatarUploads.insert(m_avatarUploads.end(),
                                       { frame.m_generation,
                                         std::string(session),
                                         {},
                                         static_cast<std::size_t>(total),
                                         now + AVATAR_UPLOAD_IDLE_SECONDS });
        }
        // 仅同连接、同账户、同总长、无间隙的分片可累积到既有上传中。
        if ( upload == m_avatarUploads.end() || upload->m_session != session ||
             upload->m_total != static_cast<std::uint64_t>(total) ||
             upload->m_base64.size() != static_cast<std::uint64_t>(offset) )
            return error("invalid_avatar");
        // 通过精确偏移验证后才追加，乱序请求不会破坏现有缓冲。
        upload->m_base64.append(part);
        upload->m_expires = now + AVATAR_UPLOAD_IDLE_SECONDS;
        if ( upload->m_base64.size() < upload->m_total )
            return { { "nextOffset", upload->m_base64.size() } };
        // 先移出临时数据，成功或失败都结束上传；只有最终验证通过才写数据库。
        auto complete = std::move(upload->m_base64);
        m_avatarUploads.erase(upload);
        return saveAvatar(input, user, complete);
    }

    /// @brief 解析单个 UTC 半开时段，限定未来偏差与每段跨度。
    /// @details 本机补传没有历史天数上限；旧单段协议保留原接纳窗口。
    /// @param input 客户端提交的单个时段对象。
    /// @param now 由服务端确认的 UTC 当前秒。
    /// @param historical 启用不受旧客户端 31 天窗口约束的补传规则。
    /// @return 端点顺序、跨度及平台一致时给出存储层 DTO。
    std::optional<ActivitySpan> parseSpan(const nlohmann::json& input,
                                          std::int64_t now, bool historical)
    {
        if ( !input.is_object() ) return std::nullopt;
        const auto platform =
            std::ranges::find(ACTIVITY_PLATFORMS, field(input, "platform"));
        // 平台由固定名称定位，客户端不能直接提供数据库位移索引。
        const auto start = nonnegative(input.value("start", nlohmann::json{}));
        const auto end   = nonnegative(input.value("end", nlohmann::json{}));
        if ( start < 0 || (!historical && start < now - 31 * 86400) ||
             end > now + 5 || end <= start || end - start > 120 ||
             platform == ACTIVITY_PLATFORMS.end() )
            return std::nullopt;
        return ActivitySpan{
            static_cast<int>(platform - ACTIVITY_PLATFORMS.begin()), start, end
        };
    }

    /// @brief 将本机待补传时段按并集合并至已存在账户统计。
    /// @param input 已由账户层限制总大小的请求，账户身份只从会话取得。
    /// @param user 已验证账号的数据库主键。
    /// @param now 服务端 UTC 秒，禁止客户端把未来时段提前入账。
    /// @param batch 是否使用允许跨长期离线补传的批量协议。
    /// @return 整批持久化成功才确认，断线后重复投递同样的区间安全。
    /// @param user 记录所属的会话账号，不能用访问主页时取得的标识替代。
    /// @param now 区间合法性的服务端基准，补传使用原来的创作时间。
    /// @param batch 选择单段或批量输入结构，不影响入库后的合并规则。
    /// @return 写入确认不携带重新计算的统计，读取端独立获取完整快照。
    nlohmann::json record(const nlohmann::json& input, std::int64_t user,
                          std::int64_t now, bool batch)
    {
        // 单段保留原消息形状；解析与存储仍走相同的增量事务。
        if ( !batch ) {
            const auto span = parseSpan(input, now, false);
            if ( !span ) return error("invalid_interval");
            if ( !m_store.record(user, std::span(&*span, 1)) )
                return error("storage_error");
            return { { "recorded", true } };
        }
        const auto intervals = input.find("intervals");
        // 先校验全部同批数据，再让数据库修改任何分钟桶。
        constexpr std::size_t MAX_ACTIVITY_BATCH = 32;
        if ( intervals == input.end() || !intervals->is_array() ||
             intervals->empty() || intervals->size() > MAX_ACTIVITY_BATCH )
            return error("invalid_interval");
        // 分配空间由协议常量决定，外部数组长度只用于提前拒绝超限输入。
        std::array<ActivitySpan, MAX_ACTIVITY_BATCH> spans{};
        std::size_t                                  count = 0;
        for ( const auto& interval : *intervals ) {
            const auto span = parseSpan(interval, now, true);
            if ( !span ) return error("invalid_interval");
            spans[count++] = *span;
        }
        // 批次中每项合法后才进入一个事务，提交失败时没有部分成功的确认状态。
        if ( !m_store.record(user, std::span(spans).first(count)) )
            return error("storage_error");
        return { { "recorded", true } };
    }

    /// @brief 读取连续七天的 UTC 日界线。夏令时切换日可以是 23 或 25 小时。
    /// @param input 客户端按本地周历计算的八个日界点，按秒传输。
    /// @param user 已认证账户，活动日历不能用于读取其他用户的记录。
    /// @param now 服务端时间，为过远的未来日界点设置上限。
    /// @details 由客户端提供日界点，使数据库不依赖服务器所在时区。
    /// @param input 七天的顺序由请求中八个合法日界确定。
    /// @param user 只允许认证用户查看自己的分平台信息。
    /// @param now 服务器使用该时刻限定可接受的统计窗口。
    /// @return 成功时返回整份周报，不作为公开累计字段的中间格式。
    nlohmann::json summarize(const nlohmann::json& input, std::int64_t user,
                             std::int64_t now)
    {
        const auto boundaries = input.find("dayBoundaries");
        // 七个半开日区间需要首尾共八个端点，长度误差不得静默截断。
        if ( boundaries == input.end() || !boundaries->is_array() ||
             boundaries->size() != 8 )
            return error("invalid_week");
        std::array<std::int64_t, 8> days{};
        for ( std::size_t index = 0; index < days.size(); ++index ) {
            const auto time = nonnegative((*boundaries)[index]);
            // 单点合法后才计算相邻差值；拒绝逆序、重叠或无法解释的长间隔。
            if ( time < 0 || time > now + 8 * 86400 )
                return error("invalid_week");
            if ( index > 0 && (time - days[index - 1] < 23 * 3600 ||
                               time - days[index - 1] > 25 * 3600) ) {
                return error("invalid_week");
            }
            days[index] = time;
        }
        const auto week = m_store.summarize(user, days);
        if ( !week ) return error("storage_error");
        // 周报与累计来自同一次存储查询，减少客户端混用不同版本结果的机会。
        auto response = weekResponse(*week);
        // 给客户端一个服务端时钟锚点，离线电脑时钟过快的批次保留至可接纳时。
        // 补传基线使用 UTC，用户当前时区仅影响周报日期范围。
        response["serverNow"] = now;
        // 已登录客户端本就周期获取统计，附带两个标量即可跟随其他设备修改。
        if ( const auto display = m_store.avatarDisplay(user) ) {
            response["avatarPlacement"] = display->m_placement;
            response["avatarCircular"]  = display->m_circular;
        }
        return response;
    }

    /// @brief 返回最近 365 个当地日各自已确认的创作秒数。
    /// @param input 首个 UTC 日界和每个当地日的实际秒数。
    /// @param user 由当前令牌确定的账号 ID。
    /// @param now 服务端时钟，用于限制可查询的范围。
    /// @details 传长度而非 366 个长时间戳，夏令时精度与周报一致，
    /// 消息仍能使用现有 4 KiB 控制帧限制。
    /// @param input 查看设备的午夜和从首日起的真实日长。
    /// @param user 本人账号的内部主键，从登录状态取得。
    /// @param now 用于限制日历范围，客户端不能借此接口任意选择历史区间。
    /// @return 私人日历由请求本身确定首日，成功时只需返回每日秒数。
    /// @details 允许所有者按当地时区观察自己的数据。访客没有这种权限，
    /// 公开主页使用存储层确定的 UTC+8 日期，不复用这里的自选边界。
    nlohmann::json calendar(const nlohmann::json& input, std::int64_t user,
                            std::int64_t now)
    {
        const auto lengths = input.find("dayLengths");
        const auto start = nonnegative(input.value("start", nlohmann::json{}));
        // 仅允许覆盖最近一年的窗口，且必须先验证起点再累加，防止整数溢出。
        if ( lengths == input.end() || !lengths->is_array() ||
             lengths->size() != ACTIVITY_CALENDAR_DAYS || start < 0 ||
             start < now - 367 * 86400 || start > now )
            return error("invalid_calendar");
        std::array<std::int64_t, ACTIVITY_CALENDAR_DAYS + 1> boundaries{};
        // 先校验窗口起点和天数，每次只累加受限的日长。
        // 首尾之间始终覆盖连续的自然日，不接受缺天的稀疏日期序列。
        boundaries.front() = start;
        for ( std::size_t index = 0; index < lengths->size(); ++index ) {
            // 与现有周报一样允许夏令时产生的长短日，拒绝倒序或超长区间。
            const auto length = nonnegative((*lengths)[index]);
            if ( length < 23 * 3600 || length > 25 * 3600 )
                return error("invalid_calendar");
            boundaries[index + 1] = boundaries[index] + length;
        }
        // 留出本地日期与服务器时钟差，只接纳结束于当前日期附近的窗口。
        if ( boundaries.back() < now - 2 * 86400 ||
             boundaries.back() > now + 2 * 86400 )
            return error("invalid_calendar");
        if ( const auto days = m_store.calendar(user, boundaries) )
            return { { "days", *days } };
        return error("storage_error");
    }

    /// @brief 解析协议并将认证与持久化分派给不同操作，客户端不能指定账户 ID。
    /// @param frame 携带信令层限制过的正文及 WebSocket 连接代次。
    /// @param recovery 可选重置邮件，供线程在公布应答后投递。
    /// @return 所有路径均返回可序列化的业务对象，非法帧也会收到稳定错误。
    /// @details 先识别协议和请求大小，再区分公开与需要认证的操作。
    /// 公开主页位于登录之前，必须自行约束每个可选字段的可见性。
    /// 私人日历和工作区偏好只能在成功解析设备会话后访问。
    /// @note 这两类请求不能按是否存在某个正文键来推断授权。
    /// 例如携带 creatorId 的私人活动请求仍需要原有会话验证。
    nlohmann::json request(const AccountFrame&              frame,
                           std::optional<RecoveryDelivery>& recovery)
    {
        const auto input = nlohmann::json::parse(frame.m_body, nullptr, false);
        // 语法错误、非对象或版本不匹配都在访问数据库之前拒绝。
        if ( !input.is_object() ||
             nonnegative(input.value("version", nlohmann::json{})) !=
                 VERSION ) {
            return error("unsupported_protocol");
        }
        const auto now =
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        // 注册、登录和邮件挑战兑换不要求已有会话；密码重置不会产生新会话。
        const auto action = field(input, "type");
        // 大消息只用于头像和显式设置上传，认证和统计仍沿用小消息限制。
        if ( frame.m_body.size() > MAX_ACCOUNT_CONTROL_BYTES &&
             action != "set_avatar" && action != "creator_settings_put" )
            return error("request_too_large");
        // 公开资料仍经过版本和请求大小校验，但可在登录前查看。
        if ( action == "public_creator" ) return publicCreator(input, now);
        if ( action == "creator_chat_authors" ) return chatAuthors(input, now);
        if ( action == "login" && input.contains("password") )
            return login(input, now);
        if ( action == "register" )
            return challenge(
                input, AccountChallengePurpose::Register, now, recovery);
        if ( action == "login" )
            return challenge(
                input, AccountChallengePurpose::LegacyLogin, now, recovery);
        // 既有 register、login 和 verify 客户端继续使用原来的协议类型。
        if ( action == "reset_password" )
            return challenge(
                input, AccountChallengePurpose::ResetPassword, now, recovery);
        if ( action == "verify" || action == "verify_password_reset" )
            return verify(input, now, action == "verify_password_reset");

        // 会话通过显式随机凭据传递；不会从房间身份或浏览器 Cookie 推导。
        const auto token = field(input, "token");
        if ( token.size() != 64 ) return error("unauthorized");
        // 用摘要尝试解析账户标识，令牌不进入存储层也不附在错误应答上。
        const auto tokenDigest = digest(token);
        // 资料读取立即续期。日常周报、补传和头像分片由存储层节流。
        // 创建挑战与密码登录先于此处分派，未认证的报文不能刷新别人的会话。
        const auto user =
            m_store.sessionUser(tokenDigest, now, action == "profile");
        // 数据库不可用与凭据已失效使用不同错误码，供客户端决定是否退出。
        if ( !user ) return error(user.error());
        if ( action == "set_avatar_display" )
            return updateAvatarDisplay(input, *user);
        // 旧密码只允许修改当前已登录账号，邮件找回保留独立入口。
        if ( action == "change_password" )
            return changePassword(input, *user, now);
        if ( action == "change_username" ) return changeUsername(input, *user);
        if ( action == "creator_attest_chat" )
            return attestChatAuthor(input, *user, now);
        if ( action == "creator_find" ) return findContact(input, *user, now);
        if ( action == "creator_contacts" )
            return contacts(input, *user, tokenDigest, now);
        if ( action == "creator_set_follow" )
            return setFollowing(input, *user, now);
        if ( action == "creator_invite_room" )
            return inviteCreator(input, *user, now);
        if ( action == "creator_room_invites" ) return roomInvites(*user, now);
        if ( action == "creator_respond_room_invite" ||
             action == "creator_publish_invite_room" )
            return updateRoomInvite(
                input, *user, now, action == "creator_publish_invite_room");
        if ( action == "creator_settings_meta" ||
             action == "creator_settings_get" )
            return cloudSettings(
                input, *user, action == "creator_settings_get");
        if ( action == "creator_settings_put" )
            return saveCloudSettings(input, *user, now);
        // 头像入口与普通资料共享账户认证，客户端不能选择其它用户的头像键。
        if ( action == "set_avatar" )
            return setAvatar(input, frame, *user, tokenDigest, now);
        if ( action == "profile" || action == "get_avatar" )
            return profile(input, *user, action == "get_avatar");
        if ( action == "record_activity" || action == "record_activity_batch" )
            return record(input, *user, now, action == "record_activity_batch");
        if ( action == "activity_week" ) return summarize(input, *user, now);
        // 日历独立于周报，旧客户端无需查询一年历史来更新状态栏。
        if ( action == "activity_calendar" ) return calendar(input, *user, now);
        if ( action == "logout" ) {
            // 只吊销请求携带的设备会话，不影响同一账号在其他设备的登录。
            return m_store.revoke(tokenDigest)
                       ? nlohmann::json{ { "revoked", true } }
                       : error("storage_error");
        }
        return error("unknown_action");
    }

    /// @brief 独立连接的暂存头像，由账户线程独占。
    struct AvatarUpload {
        /// @brief 信令服务唯一分配的 WebSocket 连接代次，句柄复用不会混用数据。
        std::uint64_t m_generation;
        /// @brief 当前设备令牌的摘要。WebSocket
        /// 可在两帧中传入不同令牌，需单独验证。
        std::string m_session;
        /// @brief 依次到达、尚未向 SQLite 发布的 Base64 字节。
        std::string m_base64;
        /// @brief 第一帧声明的完整编码大小，续帧不得修改。
        std::size_t m_total;
        /// @brief 最后一帧到达后允许继续上传的 UTC 时间上界。
        std::int64_t m_expires;
    };
    /// @brief 至多保留 MAX_AVATAR_UPLOADS 个有大小上限的临时上传。
    std::deque<AvatarUpload> m_avatarUploads;
    /// @brief 只保存有界的摘要证明，不保存房间编号、聊天正文或设备凭据。
    struct ChatAuthor {
        std::string  m_id;       ///< @brief 认证账户的稳定公开标识。
        std::int64_t m_expires;  ///< @brief 过期秒数由服务端控制。
    };
    /// @brief 签发和读取都在账户线程内完成，无需追加跨线程锁。
    std::unordered_map<std::string, ChatAuthor> m_chatAuthors;
    /// @brief 每分钟最多遍历一次缓存来移除过期证明。
    std::int64_t m_purgeChatAuthorsAt = 0;
    /// @brief 账户工作线程私有的密码尝试记录，最多保留两道额度窗口所需的行。
    struct PasswordAttempt {
        /// @brief 按查重规则规范化的名字，覆盖大小写变体。
        std::string m_username;
        /// @brief 此次尝试的服务端 UTC 秒。
        std::int64_t m_time;
    };
    /// @brief 短期密码尝试队列，注册邮件仍由 SQLite 持久化限流。
    std::deque<PasswordAttempt> m_passwordAttempts;
    /// @brief 仅后台线程使用，主线程只在启动阶段完成句柄初始化。
    ActivityStore m_store;
    /// @brief 冷加载的 SMTP 配置，正常运行只读。
    /// @details 实际发信由账户工作线程调用，信令线程不接触中继参数。
    RegistrationMailer m_mailer;
    /// @brief 仅保护两条内存队列，绝不涵盖数据库和邮件调用。
    /// @details 提交、取件及回收应答均在同一把锁上建立各帧转移顺序。
    std::mutex m_mutex;
    /// @brief 允许 stop_token 唤醒空闲工作线程。
    /// @details 常规入队只需唤醒一个消费者，因为没有其他账户工作线程。
    std::condition_variable_any m_work;
    /// @brief 接收从信令线程转移来的账户请求。
    /// @details 先进先出，同一连接发起的后续请求不会越过前一条请求。
    std::deque<AccountFrame> m_incoming;
    /// @brief 等待信令线程送达的账户响应。
    /// @details 只存放已序列化帧，连接有效性留给信令线程按代次确认。
    std::deque<AccountFrame> m_ready;
    /// @brief 最后声明，保证数据库和邮件配置活得比工作线程更久。
    std::jthread m_worker;
};
}  // namespace

/// @details 先构造独立实例，冷加载失败时只销毁该实例。
/// @return 返回值为空表示账户子服务未启动，启用账户的调用方据此终止启动。
std::unique_ptr<AccountEndpoint> createAccountEndpoint(
    const nlohmann::json& config)
{
    auto service = std::make_unique<AccountService>();
    if ( !service->start(config) ) return {};
    return service;
}
}  // namespace MMM::Network::CollaborationServer
