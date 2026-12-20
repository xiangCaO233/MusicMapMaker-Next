#include "GalleryAssetStore.h"

#include <curl/curl.h>
#include <mbedtls/base64.h>
#include <mbedtls/entropy.h>
#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

/// @file
/// @brief 展览帖元数据之外的二进制资产后端。
///
/// 上传状态按以下顺序变化，每一步拥有自己的回收依据。
/// - 开始请求预占全量容量，并在任何原始字节写入之前创建待处理期刊。
/// - 分片写入只确认已落到暂存文件的前缀，允许调用方原样重传已确认的区间。
/// - 确认上传完成后把写入意图追加到期刊，再在存储后端建立稳定资产键。
/// - SQLite 帖子事务提交后，客户端才可读取对象。写帖失败的草稿仍可继续发表。
/// -
/// 回收检查以数据库引用为准。这使进程写入对象而未完成发表时不会留下可公开对象，
///   也使已经提交但尚未清理期刊的对象不会被下一进程误删。
///
/// 工作线程外部只收发 JSON，不持有二进制缓冲或后端句柄。
/// 服务器以生成的键管理物件，原文件名仅属于帖子资源清单。
namespace MMM::Network::CollaborationServer
{
namespace
{
using Json   = nlohmann::json;
namespace Fs = std::filesystem;

/// @brief 每块最多 24000 字节原始数据，Base64 后仍远低于 WebSocket 帧限额。
/// @details 固定上限对客户端单片回读和后端 Range 检查都有效。
/// 额外的账户凭据和请求字段无需占用这部分正文容量。
constexpr std::size_t CHUNK_BYTES = 24000;
/// @brief 文件系统只接收受界定的草稿空间；声明大小在开始时即占额度。
/// @details 使用二进制 MiB 定义配置无关的额度，避免磁盘容量与传输体积混淆。
constexpr std::uint64_t MIB               = 1024 * 1024;
constexpr std::uint64_t TOTAL_DRAFT_BYTES = 512 * MIB;
constexpr std::uint64_t OWNER_DRAFT_BYTES = 320 * MIB;
/// @brief 同时存在的上传数量上界，防止大量小文件耗尽进程表和目录空间。
/// @details 计数和字节额度相互独立，极小的配套资源也必须占一个待发表名额。
/// 单用户限制保留其他创作者共享同一展览服务的空间。
constexpr std::size_t MAX_DRAFTS       = 64;
constexpr std::size_t MAX_OWNER_DRAFTS = 32;
/// @brief 最近操作一小时后可回收，暂停的客户端可重新上传。
/// @details 期限以服务时钟计算，客户端没有延长服务器配额的自定义参数。
constexpr std::int64_t DRAFT_TTL = 3600;
/// @brief 每次巡检限制后端删除次数；远端超时最多拖延当前展览任务。
/// @details 本地清理和元数据核对没有网络等待，不计入远端删除预算。
constexpr std::size_t MAX_COLLECTION_OBJECTS = 4;

/// @brief 使用文件类别分配保护上限，所有类型共享同一个存储后端。
/// @details
/// 类别通过公开协议字符串表达，通过对象键的固定前缀在服务器重启后恢复。
/// 只用于提示和大小边界，不把客户端文件扩展名解释为存储路径。
struct AssetKind {
    /// @brief 服务协议使用的标准类别名称。
    std::string_view m_name;
    /// @brief 物件键提交后的稳定类别码。
    char m_prefix;
    /// @brief 该类别允许的对象字节数。
    std::uint64_t m_maximum;
};

/// @brief 分类上限在配置后也保持有效，封面无需占用主音轨级别的体积。
/// @details 键前缀属于持久化对象名称，后续调整容量时应保留这组映射。
/// 表中增加种类时，新前缀不能和现有种类相同。
constexpr std::array<AssetKind, 6> KINDS{ {
    { "chart", 't', 64 * MIB },
    // 用独立的对象键区分匿名副本和原谱，即使同一帖子切换展示状态也不重用摘要。
    { "anonymous_chart", 'n', 64 * MIB },
    { "audio", 'a', 256 * MIB },
    { "cover", 'c', 8 * MIB },
    { "resource", 'r', 64 * MIB },
    // 只有评论发表可以消费该类草稿，公开读写仍经过同一套对象键与大小检查。
    { GALLERY_COMMENT_IMAGE_KIND, 'i', GALLERY_COMMENT_IMAGE_MAX_BYTES },
} };

/// @brief 仅存储一处后端；凭据从服务环境读入，不发给客户端。
/// @details 配置采用路径与 URL 互斥分支。路径非空表示文件系统后端，URL
/// 非空表示远端后端。 对象从未根据请求中的任意域名、参数或凭据确定地址。
struct Backend {
    /// @brief 本地后端的专用绝对目录，启用远端时为空。
    Fs::path m_path;
    /// @brief 经过验证的对象前缀，启用本地路径时为空。
    std::string m_url;
    /// @brief 可选 Bearer 值，绝不提供给客户机。
    std::string m_token;
};

/// @brief 本进程中的未发布资源占位，与客户端连接生命周期无关。
/// @details 进程内状态用于继续分片上传，持久化期刊只负责回收。
/// 意外重启后客户端重新上传，不能把本地旧草稿当作已发表对象。
/// @details 暂存容量绑定完备的对象，而不是 TCP
/// 连接。写请求可在同一会话断线后续接，
/// 只有持有同一账户会话的客户端可以继续更新确认游标。
struct Draft {
    /// @brief 由认证层决定的账户主键。
    std::int64_t m_owner = 0;
    /// @brief 开始时确认的长度，用于分配临时空间。
    std::uint64_t m_size = 0;
    /// @brief 已经成功写入并确认过的前缀长度。
    std::uint64_t m_received = 0;
    /// @brief 进程内的草稿到期 Unix 时间。
    std::int64_t m_expires = 0;
    /// @brief 最终后端确认完成后才保存的可信 SHA-256，空字符串代表尚未完成。
    std::string m_sha256;
};

using Curl     = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>;
using CurlUrl  = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;
using CurlText = std::unique_ptr<char, decltype(&curl_free)>;
using File     = std::unique_ptr<std::FILE, decltype(&std::fclose)>;

/// @brief 统一返回客户端可处理的稳定错误码，不暴露路径或配置。
/// @param code 协议允许的错误标识。
/// @return 只含单个错误字段的 JSON 对象。
Json error(std::string_view code)
{
    return { { "error", code } };
}

/// @brief 借用协议对象中的文本字段；缺失或类型错误返回空视图。
/// @param input 已经解析的请求对象或部署配置。
/// @param key 待借用的字段名。
/// @return 借用期与 input 一致的文本，复制或变更原对象后不能再使用。
std::string_view field(const Json& input, std::string_view key)
{
    const auto value = input.find(key);
    if ( value == input.end() || !value->is_string() ) return {};
    return value->get_ref<const std::string&>();
}

/// @brief 数字字段只接受非负整数，避免有符号转换与 JSON 浮点截断。
/// @param input 同一控制请求中持有的原值。
/// @param key 路由声明的字段名，一般为大小或分片偏移。
/// @return 缺失、负数、布尔值或浮点数均返回空。
std::optional<std::uint64_t> number(const Json& input, std::string_view key)
{
    const auto value = input.find(key);
    if ( value == input.end() ) return std::nullopt;
    if ( value->is_number_unsigned() ) return value->get<std::uint64_t>();
    if ( value->is_number_integer() ) {
        const auto integer = value->get<std::int64_t>();
        if ( integer >= 0 ) return static_cast<std::uint64_t>(integer);
    }
    return std::nullopt;
}

/// @brief 将字符串资源类别映射为固定的类别索引。
/// @param name 客户端传入的分类文字，按协议区分大小写。
/// @return 对应 KINDS 表中索引；未知类别没有回退身份。
std::optional<std::size_t> kindIndex(std::string_view name)
{
    for ( std::size_t index = 0; index < KINDS.size(); ++index ) {
        if ( name == KINDS[index].m_name ) return index;
    }
    return std::nullopt;
}

/// @brief 解析物件键。键只由单个类别前缀和 128 位小写十六进制组成。
/// @param id 来自已解析请求或待回收期刊的对象名。
/// @return 有效对象名中嵌入的类别索引，否则为空。
/// @pre 不要求调用方提前信任该对象名；此函数是构造磁盘和 URL 路径之前的边界。
/// @details 读写磁盘、构造存储 URL 之前都使用已验证的键，斜杠等路径符号无效。
std::optional<std::size_t> objectKind(std::string_view id)
{
    if ( id.size() != 33 || !std::ranges::all_of(id.substr(1), [](char c) {
             return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         }) )
        return std::nullopt;
    for ( std::size_t index = 0; index < KINDS.size(); ++index ) {
        if ( id.front() == KINDS[index].m_prefix ) return index;
    }
    return std::nullopt;
}

/// @brief 按协议的小写十六进制格式输出对象键或内容摘要。
/// @param bytes 需要编码的固定长度随机字节或 SHA-256 输出。
/// @return 结果不依赖系统区域设置，可直接用于发表清单比较。
std::string hex(std::span<const unsigned char> bytes)
{
    constexpr std::string_view HEX = "0123456789abcdef";
    std::string                output;
    output.reserve(bytes.size() * 2);
    for ( const auto byte : bytes ) {
        output.push_back(HEX[byte >> 4U]);
        output.push_back(HEX[byte & 15U]);
    }
    return output;
}

/// @brief 从系统熵源生成与账户、文件名和内容都无关的物件键。
/// @param prefix 已从 KINDS 表选定的类别字母。
/// @return 随机键或空串。随机源失败时不自行降级为时间戳。
/// @note 随机键不等同于访问授权，公开读取仍由数据库发布状态决定。
std::string newObjectId(char prefix)
{
    std::array<unsigned char, 16> random{};
    mbedtls_entropy_context       entropy;
    mbedtls_entropy_init(&entropy);
    const int result =
        mbedtls_entropy_func(&entropy, random.data(), random.size());
    mbedtls_entropy_free(&entropy);
    if ( result != 0 ) return {};

    return prefix + hex(random);
}

/// @brief 仅使用绝对部署目录，避免因进程工作目录改变而分流资源。
/// @param path 由管理员配置或从配置中的绝对根路径拼接取得。
/// @return 已存在目录或成功创建目录时返回真，非目录文件和访问错误返回假。
bool prepareDirectory(const Fs::path& path)
{
    if ( !path.is_absolute() ) return false;
    std::error_code failure;
    Fs::create_directories(path, failure);
    return !failure && Fs::is_directory(path, failure) && !failure;
}

/// @brief 删除单个已验证的对象路径；文件不存在也表示清理成功。
/// @param path 仅使用程序构造的期刊、暂存文件或对象路径。
/// @return 只要路径已经不存在就可以推进回收，失败时应保留后续重试依据。
bool removeFile(const Fs::path& path)
{
    std::error_code failure;
    Fs::remove(path, failure);
    return !failure;
}

/// @brief 从 curl URL 结构拷贝规范化字段，不借用解析器内部存储。
/// @param url 在外部已经成功解析的 URL 对象。
/// @param part 欲取的 CURLUPart 枚举值。
/// @return 拥有自身存储的字段，curl 缓冲在返回前释放。
std::string urlPart(CURLU* url, CURLUPart part)
{
    char* buffer = nullptr;
    if ( curl_url_get(url, part, &buffer, 0) != CURLUE_OK ) return {};
    const CurlText storage(buffer, curl_free);
    return std::string{ storage.get() };
}

/// @brief 只接受管理员提供的 HTTPS 对象前缀。明文 HTTP 保留给回环存储服务。
/// @param input cold-load 配置中的固定对象前缀，而非用户提交的资源地址。
/// @return 可追加一个斜杠和对象键的前缀，不能安全归一化时为空。
/// @note HTTPS 使用 libcurl 自身的主机与证书校验，前缀不支持签名查询参数。
/// @details 不允许内联凭据、查询或锚点，因为对象键需要按同一前缀拼接。
std::string normalizeBackendUrl(std::string_view input)
{
    if ( input.empty() || input.size() > 2048 ||
         std::ranges::any_of(input, [](unsigned char c) {
             return c <= 32U || c == 127U || c == '?' || c == '#' || c == '\\';
         }) )
        return {};
    // 前置检查拒绝控制字符。再交给 curl 处理主机和端口，例如带端口的 IPv6
    // 回环。 手动匹配字符串前缀不足以区分 URL 的真正主机、用户名或路径。
    const std::string text(input);
    const CurlUrl     url(curl_url(), curl_url_cleanup);
    if ( !url || curl_url_set(url.get(),
                              CURLUPART_URL,
                              text.c_str(),
                              CURLU_DISALLOW_USER) != CURLUE_OK )
        return {};
    const auto scheme = urlPart(url.get(), CURLUPART_SCHEME);
    const auto host   = urlPart(url.get(), CURLUPART_HOST);
    const bool local =
        host == "127.0.0.1" || host == "localhost" || host == "[::1]";
    if ( host.empty() || (scheme != "https" && !(scheme == "http" && local)) )
        return {};
    auto normalized = urlPart(url.get(), CURLUPART_URL);
    while ( normalized.ends_with('/') ) normalized.pop_back();
    return normalized;
}

/// @brief 从环境配置提取 Bearer 值。拒绝空值、控制符和异常长度。
/// @param name 配置中用于引用凭据的环境变量名。
/// @return 服务端持有的凭据副本；显式引用不存在的变量时拒绝加载。
/// @note 错误应答和日志不能输出该返回值。
std::optional<std::string> tokenFromEnvironment(std::string_view name)
{
    if ( name.empty() || name.size() > 128 ||
         !std::ranges::all_of(name, [](unsigned char c) {
             return std::isalnum(c) != 0 || c == '_';
         }) )
        return std::nullopt;
    // 先验证变量名，再借用进程环境；配置本身只保存引用而不保存明文凭据。
    const std::string variable(name);
    const char*       value = std::getenv(variable.c_str());
    if ( !value ) return std::nullopt;
    const std::string_view token(value);
    if ( token.empty() || token.size() > 4096 ||
         std::ranges::any_of(
             token, [](unsigned char c) { return c <= 32 || c >= 127; }) )
        return std::nullopt;
    return std::string(token);
}

/// @brief 创建限定协议和时限的对象连接。所有调用方都传入已验证的对象键。
/// @param backend 服务端冷加载的单一远端后端。
/// @param id 已验证为对象名的 ASCII 键，直接附加到固定前缀。
/// @param timeout 整个网络请求的秒上限，包含后端传输的时间。
/// @return 独占句柄。任一必需选项设置失败时返回空。
/// @details 禁止跳转，凭据仅交给配置的最终主机。保留 HTTPS 系统证书校验。
Curl remoteHandle(const Backend& backend, std::string_view id, long timeout)
{
    Curl curl(curl_easy_init(), curl_easy_cleanup);
    if ( !curl ) return curl;
    const std::string url   = backend.m_url + '/' + std::string(id);
    const bool        plain = backend.m_url.starts_with("http://");
    // 连接和整个请求分别限时，以免 DNS 或对象服务长时间占用展览线程。
    // 不依赖宿主的 netrc，资产认证只使用本服务明确配置的 Bearer 值。
    if ( curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str()) != CURLE_OK ||
         curl_easy_setopt(curl.get(),
                          CURLOPT_PROTOCOLS_STR,
                          plain ? "http" : "https") != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 4L) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, timeout) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYPEER, 1L) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_SSL_VERIFYHOST, 2L) != CURLE_OK ||
         curl_easy_setopt(curl.get(),
                          CURLOPT_NETRC,
                          static_cast<long>(CURL_NETRC_IGNORED)) != CURLE_OK )
        curl.reset();
    if ( !curl ) return curl;
    // 禁用回环明文连接的代理；避免将只用于同机存储的流量交给环境代理。
    if ( plain && curl_easy_setopt(curl.get(), CURLOPT_PROXY, "") != CURLE_OK )
        curl.reset();
    if ( curl && !backend.m_token.empty() &&
         (curl_easy_setopt(curl.get(), CURLOPT_HTTPAUTH, CURLAUTH_BEARER) !=
              CURLE_OK ||
          curl_easy_setopt(curl.get(),
                           CURLOPT_XOAUTH2_BEARER,
                           backend.m_token.c_str()) != CURLE_OK) )
        curl.reset();
    return curl;
}

/// @brief PUT 与 DELETE 不使用响应正文；消费字节但不缓存在内存。
/// @param size libcurl 的数据元素宽度。
/// @param count 本次响应交付的元素数量。
/// @return 声明本次数据已经消费，由 libcurl 处理传输错误和超时。
/// @note 回调不解析后端输出，避免把运维错误文本传给客户端。
std::size_t discardBody(char*, std::size_t size, std::size_t count, void*)
{
    return size * count;
}

/// @brief 执行一次对象请求并取得 HTTP 状态，传输失败返回零。
/// @param curl 已完整设置请求与超时的有效句柄。
/// @return HTTP 状态码，未知连接状态和接口错误表示为零。
/// @details 由调用者按操作类型分别处理 2xx、404 和 Range 状态。
long perform(CURL* curl)
{
    long status = 0;
    if ( curl_easy_perform(curl) != CURLE_OK ||
         curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) != CURLE_OK )
        return 0;
    return status;
}

/// @brief 将同一暂存文件完整 PUT 到稳定键。失败后重试仍使用同一个键。
/// @param backend 从服务端配置生成的对象存储选项。
/// @param id 只包含已验证的安全对象键。
/// @param part 完整暂存文件路径；传输期间保持文件和内容不变。
/// @param bytes 服务端已确认且不大于对应类别上限的文件长度。
/// @return 收到 2xx 时返回真。超时或失败时调用方保留写入意图并允许重试。
/// @warning 只在展览工作线程运行，最慢阻塞 90 秒。
bool storeRemote(const Backend& backend, std::string_view id,
                 const Fs::path& part, std::uint64_t bytes)
{
    // libcurl
    // 直接从暂存文件读取正文。上传完整大音轨也不需要把文件复制到内存缓冲。 固定
    // Content-Length 可供后端检测端点收到的字节数。
    auto       curl = remoteHandle(backend, id, 90L);
    const File source(std::fopen(part.c_str(), "rb"), std::fclose);
    if ( !curl || !source ) return false;
    if ( curl_easy_setopt(curl.get(), CURLOPT_UPLOAD, 1L) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_READDATA, source.get()) !=
             CURLE_OK ||
         curl_easy_setopt(curl.get(),
                          CURLOPT_INFILESIZE_LARGE,
                          static_cast<curl_off_t>(bytes)) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, discardBody) !=
             CURLE_OK )
        return false;
    const auto status = perform(curl.get());
    return status >= 200 && status < 300;
}

/// @brief 远端回收允许重复执行，HTTP 404 与成功删除等价。
/// @param backend 物件创建时使用的存储前缀。
/// @param id 尚无数据库发表引用的对象键。
/// @return 对象删除成功或已不存在；服务器错误须保留期刊继续回收。
/// @warning 巡检在展览线程执行且每次有网络请求数量上限。
bool removeRemote(const Backend& backend, std::string_view id)
{
    auto curl = remoteHandle(backend, id, 4L);
    if ( !curl ||
         curl_easy_setopt(curl.get(), CURLOPT_CUSTOMREQUEST, "DELETE") !=
             CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, discardBody) !=
             CURLE_OK )
        return false;
    const auto status = perform(curl.get());
    return status == 404 || (status >= 200 && status < 300);
}

/// @brief 单次 Range 读取的缓冲与 Content-Range，均由接收回调有界维护。
/// @details 未收到合法 HTTP 状态和区间前，不能将缓冲内容返回给客户端。
/// 回调的缓冲与句柄同处一次请求栈中，传输结束后统一释放。
struct RemoteChunk {
    /// @brief 有界的原始字节，允许包含零字节。
    std::vector<unsigned char> m_bytes;
    /// @brief 唯一 Content-Range 值，不保留远端其他首部。
    std::string m_range;
};

/// @brief 若后端无视 Range，则立即中止超出该分片的数据。
/// @param bytes libcurl 借出的响应正文，只在调用期间可读。
/// @param size 每个数据元素的大小。
/// @param count 元素总数。
/// @param state 当前远端分片，不得跨两个传输共用。
/// @return 本次接受的字节数，零使 curl 立即结束超界响应。
std::size_t captureBody(char* bytes, std::size_t size, std::size_t count,
                        void* state)
{
    const auto length = size * count;
    auto&      chunk  = *static_cast<RemoteChunk*>(state);
    if ( length > CHUNK_BYTES - chunk.m_bytes.size() ) return 0;
    const auto* start = reinterpret_cast<const unsigned char*>(bytes);
    chunk.m_bytes.insert(chunk.m_bytes.end(), start, start + length);
    return length;
}

/// @brief 仅截取下载校验所需的 Content-Range，防止伪造偏移或后端忽略区间。
/// @param bytes libcurl 交付的单条首部行，可能不是 NUL 终止文本。
/// @param size 每项字节数。
/// @param count 项数。
/// @param state 与当前下载请求成对的分片缓冲。
/// @return 接受的首部长度，异常的 Content-Range 会立即终止读取。
std::size_t captureRange(char* bytes, std::size_t size, std::size_t count,
                         void* state)
{
    const auto             length = size * count;
    auto&                  range  = static_cast<RemoteChunk*>(state)->m_range;
    const std::string_view line(bytes, length);
    // HTTPS 代理和继续响应可能先产生其他首部块，最终 HTTP
    // 响应应从空的范围开始。 每个响应块最多保留一个 Range
    // 字段，避免同一响应内含歧义。
    if ( line.starts_with("HTTP/") ) range.clear();
    constexpr std::string_view HEADER = "content-range:";
    if ( line.size() < HEADER.size() ||
         !std::ranges::equal(line.substr(0, HEADER.size()),
                             HEADER,
                             [](unsigned char left, unsigned char right) {
                                 return std::tolower(left) == right;
                             }) )
        return length;
    const auto value = line.substr(HEADER.size());
    // 保留数字和分隔符原样，只裁剪首尾 HTTP
    // 空白，不允许范围中的字符被隐式规范化。
    const auto first = value.find_first_not_of(" \t");
    const auto last  = value.find_last_not_of("\r\n \t");
    if ( !range.empty() || first == std::string_view::npos ||
         last == std::string_view::npos || last < first || last - first > 95 )
        return 0;
    range.assign(value.substr(first, last - first + 1));
    return length;
}

/// @brief 不使用抛异常的数字转换，且必须消费整个 Content-Range 数字段。
/// @param text 不含分隔符的十进制片段。
/// @return 数值无法表示或包含额外字符时为空。
std::optional<std::uint64_t> parseInteger(std::string_view text)
{
    std::uint64_t result = 0;
    const auto    converted =
        std::from_chars(text.data(), text.data() + text.size(), result);
    if ( converted.ec != std::errc{} ||
         converted.ptr != text.data() + text.size() )
        return std::nullopt;
    return result;
}

/// @brief 认定远端实际返回的字节跨度和完整资源大小。
/// @param chunk 当前 206 响应的首部及主体。
/// @param offset 请求中已校验的起始偏移。
/// @param maximum 对应类别可接纳的资源上限。
/// @return 已证明与本次分片一致的远端总长度，否则为空。
/// @details 后端必须回复 206 并提供确定总长度，下一片可据此继续读取。
std::optional<std::uint64_t> validateRange(const RemoteChunk& chunk,
                                           std::uint64_t      offset,
                                           std::uint64_t      maximum)
{
    constexpr std::string_view UNIT = "bytes ";
    std::string_view           range(chunk.m_range);
    if ( !range.starts_with(UNIT) || chunk.m_bytes.empty() )
        return std::nullopt;
    range.remove_prefix(UNIT.size());
    const auto separator = range.find('-');
    const auto slash     = range.find('/');
    if ( separator == std::string_view::npos ||
         slash == std::string_view::npos || slash <= separator )
        return std::nullopt;
    // 先验证字段间的分隔顺序，再解释末尾的完整大小。
    // 连续分片只接受请求偏移对应的完整范围，末片例外由总长度计算。
    const auto first = parseInteger(range.substr(0, separator));
    const auto last =
        parseInteger(range.substr(separator + 1, slash - separator - 1));
    const auto total = parseInteger(range.substr(slash + 1));
    if ( !first || !last || !total || *first != offset || *total > maximum ||
         *last >= *total || *last < *first ||
         *last - *first + 1 != chunk.m_bytes.size() ||
         chunk.m_bytes.size() !=
             std::min<std::uint64_t>(CHUNK_BYTES, *total - offset) )
        return std::nullopt;
    return total;
}

/// @brief 只为通过校验的二进制分片创建 Base64 响应，报告实际偏移和总长度。
/// @param bytes 已读取的一个小分片。
/// @param offset 此分片的首字节位置。
/// @param total 完整对象长度，客户端可用于停止继续请求。
/// @return 没有编码异常时返回与本地和远端两种后端共用的 JSON 形状。
Json assetReply(std::span<const unsigned char> bytes, std::uint64_t offset,
                std::uint64_t total)
{
    // 编码缓冲包含编解码器所需的字符串终止位，终止位不属于 RPC 数据。
    // 固定的分片上限保证乘除运算不会产生无界的 JSON 字符串。
    std::string base64((bytes.size() + 2) / 3 * 4 + 1, '\0');
    std::size_t written = 0;
    if ( mbedtls_base64_encode(reinterpret_cast<unsigned char*>(base64.data()),
                               base64.size(),
                               &written,
                               bytes.data(),
                               bytes.size()) != 0 )
        return error("storage_error");
    base64.resize(written);
    return { { "data", std::move(base64) },
             { "offset", offset },
             { "total", total } };
}

/// @brief 对指定对象抓取一个 HTTP 范围，保持只读操作的应答形状与本地一致。
/// @param backend 以固定 URL 提供不可变对象的远端后端。
/// @param id 数据库已经授权读取的对象键。
/// @param offset 调用方验证过的首字节位置。
/// @param maximum 对应类别的保护边界。
/// @return Base64 数据、起点和总长度，或不包含远端正文的错误对象。
/// @warning 只在展览工作线程访问网络。
Json readRemote(const Backend& backend, std::string_view id,
                std::uint64_t offset, std::uint64_t maximum)
{
    auto curl = remoteHandle(backend, id, 10L);
    if ( !curl ) return error("storage_error");
    // 一次 HTTP
    // 读取最多包含一个连续范围。偏移已经低于类别上限，计算句点不会溢出。
    // 最后一块无需知道总长度即可请求，由远端按对象末尾截断。
    const auto range =
        std::to_string(offset) + '-' + std::to_string(offset + CHUNK_BYTES - 1);
    RemoteChunk chunk;
    chunk.m_bytes.reserve(CHUNK_BYTES);
    if ( curl_easy_setopt(curl.get(), CURLOPT_RANGE, range.c_str()) !=
             CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, captureBody) !=
             CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &chunk) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_HEADERFUNCTION, captureRange) !=
             CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_HEADERDATA, &chunk) != CURLE_OK ||
         curl_easy_setopt(curl.get(), CURLOPT_HTTP_CONTENT_DECODING, 0L) !=
             CURLE_OK )
        return error("storage_error");
    // 先限制首部和正文缓冲，再根据 HTTP 状态判断是否可以接受分片。
    // 只检查正文长度仍可能把一个错误页面当成谱面内容。
    const auto status = perform(curl.get());
    if ( status == 404 ) return error("asset_not_found");
    if ( status == 416 ) return error("invalid_offset");
    const auto total =
        status == 206 ? validateRange(chunk, offset, maximum) : std::nullopt;
    if ( !total ) return error("storage_error");
    return assetReply(chunk.m_bytes, offset, *total);
}

/// @brief 读取已验证文件的一段数据，或供重传比较。
/// @param path 由服务端对合法对象标识推导的路径。
/// @param offset 本次读取在对象中的起始字节。
/// @param bytes 调用者提供的有界接收区。
/// @return 成功时恰好读取请求字节数，否则返回假。
bool readFile(const Fs::path& path, std::uint64_t offset,
              std::span<unsigned char> bytes)
{
    // 选择二进制流，换行和 NUL 都计入公开文件大小与重传比较。
    // 精确读取可让挂载点发生变化时返回错误，避免客户端拼接截断对象。
    std::ifstream input(path, std::ios::binary);
    if ( !input.seekg(static_cast<std::streamoff>(offset)) ) return false;
    return static_cast<bool>(
        input.read(reinterpret_cast<char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size())));
}

/// @brief 用固定缓冲计算服务器暂存资产的 SHA-256。
/// @param path 最终对象写入前由展览线程独占的完整暂存文件。
/// @param expected 已确认的上传长度，读取不完整时不能生成可信的清单摘要。
/// @return 小写十六进制完整摘要；空值表示流读取或哈希计算失败。
/// @warning 只在展览线程执行，不阻塞协作信令和界面线程。
std::string hashSpoolFile(const Fs::path& path, std::uint64_t expected)
{
    std::ifstream input(path, std::ios::binary);
    if ( !input ) return {};

    // 读取错误和正常返回共用清理器，提前退出也会释放摘要状态。
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    const std::unique_ptr<mbedtls_sha256_context,
                          decltype(&mbedtls_sha256_free)>
        cleanup(&context, &mbedtls_sha256_free);
    if ( mbedtls_sha256_starts(&context, 0) != 0 ) return {};

    // 按已确认的文件长度读取，不能以提前到达 EOF 为成功。
    // 复用固定块存储，长音轨不会增大内存占用。
    std::array<unsigned char, CHUNK_BYTES> buffer;
    while ( expected != 0 ) {
        const auto count = std::min<std::uint64_t>(expected, buffer.size());
        if ( !input.read(reinterpret_cast<char*>(buffer.data()),
                         static_cast<std::streamsize>(count)) ||
             mbedtls_sha256_update(&context,
                                   buffer.data(),
                                   static_cast<std::size_t>(count)) != 0 )
            return {};
        expected -= count;
    }

    // 已截断的暂存路径如果出现多余字节，也不能与待存储的对象使用同一摘要。
    if ( input.peek() != std::char_traits<char>::eof() || input.bad() )
        return {};
    std::array<unsigned char, 32> digest;
    if ( mbedtls_sha256_finish(&context, digest.data()) != 0 ) return {};
    return hex(digest);
}

/// @brief 检查小块上传是否为受限的 Base64，并解码成准备写盘的二进制。
/// @param input 客户端声明的一个完整编码片段，不能夹带空白或多片内容。
/// @return 数据不合法时返回空。协议规定空分片不能推进上传。
std::vector<unsigned char> decodeChunk(std::string_view input)
{
    // 在调用解码器前验证最宽支持的输入，拒绝自由换行及空白造成的额外格式体积。
    // 解码长度还必须由上层和上传声明的剩余字节数比较。
    constexpr auto MAX_BASE64_BYTES = (CHUNK_BYTES + 2) / 3 * 4;
    if ( input.empty() || input.size() > MAX_BASE64_BYTES ||
         input.size() % 4 != 0 || !std::ranges::all_of(input, [](char c) {
             return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '+' || c == '/' || c == '=';
         }) )
        return {};
    std::vector<unsigned char> bytes(input.size() / 4 * 3);
    std::size_t                written = 0;
    if ( mbedtls_base64_decode(
             bytes.data(),
             bytes.size(),
             &written,
             reinterpret_cast<const unsigned char*>(input.data()),
             input.size()) != 0 )
        return {};
    bytes.resize(written);
    return bytes;
}
}  // namespace

/// @details
/// 全部可变状态只在展览工作线程操作，普通协作信令和账号统计不共用这些草稿。
/// 启动由配置准备目录，不向对象存储发测试写入；运维可在无远端服务时先启动服务器。
class GalleryAssetStore::Impl
{
public:
    /// @brief 验证单一展览资产后端，并隔离发布前的暂存目录。
    /// @param config 已完成上层 JSON 节点检查的 gallery 配置。
    /// @return 后端和暂存路径可用、配置格式正确时返回真。
    /// @pre 调用方仅在冷启动时执行；切换后端不得复用活动上传状态。
    /// @details 缺省时将最终物件存放在 spoolPath/objects，按类型只调整上限。
    bool open(const Json& config)
    {
        if ( !config.is_object() ) return false;
        const std::string spool(field(config, "spoolPath"));
        if ( spool.empty() || spool.find('\0') != std::string::npos )
            return false;
        const Fs::path root(spool);
        m_pending = root / "pending";
        if ( !prepareDirectory(m_pending) ) return false;
        // 暂存既未发表又尚可重传，只允许本进程的宿主用户访问。
        std::error_code privateDirectory;
        Fs::permissions(m_pending,
                        Fs::perms::owner_all,
                        Fs::perm_options::replace,
                        privateDirectory);
        if ( privateDirectory ) return false;

        // 配置只在启动时读取。更换后端时需迁移已发表对象并保持对象键不变，
        // 因为数据库清单引用的是稳定的键而不是会随配置变化的 URL。
        const auto settings = config.find("storage");
        if ( settings == config.end() ) {
            // 没有另配存储时，所有资产走同一个本地目录，独立于草稿文件。
            m_backend.m_path = root / "objects";
            return prepareDirectory(m_backend.m_path);
        }
        if ( !settings->is_object() ||
             settings->contains("path") == settings->contains("url") )
            return false;
        if ( settings->contains("path") ) {
            const std::string path(field(*settings, "path"));
            if ( path.empty() || path.find('\0') != std::string::npos ||
                 settings->contains("tokenEnv") )
                return false;
            m_backend.m_path = Fs::path(path);
            return prepareDirectory(m_backend.m_path);
        }

        m_backend.m_url = normalizeBackendUrl(field(*settings, "url"));
        if ( m_backend.m_url.empty() ) return false;
        // 显式引用的凭据缺失时拒绝配置，避免本应私有的后端退回匿名访问。
        if ( settings->contains("tokenEnv") ) {
            auto token = tokenFromEnvironment(field(*settings, "tokenEnv"));
            if ( !token ) return false;
            m_backend.m_token = std::move(*token);
        }
        return true;
    }

    /// @brief 精确匹配上传的所有者与服务器授予的类别和字节数。
    /// @param user 刚通过会话认证的账号主键。
    /// @param id 待发布清单引用的上传标识。
    /// @param kind 清单中展示给浏览者的类型。
    /// @param bytes 清单声明的完整文件长度。
    /// @param sha256 清单声明的 SHA-256，必须和服务端可信摘要一致。
    /// @param now 服务时钟，用于排除到期草稿。
    /// @return 只有完整落到资产后端而且尚未领取的上传才返回真。
    bool ready(std::int64_t user, std::string_view id, std::string_view kind,
               std::uint64_t bytes, std::string_view sha256,
               std::int64_t now) const
    {
        const auto index = objectKind(id);
        if ( !index || kind != KINDS[*index].m_name ) return false;
        const auto draft = m_drafts.find(std::string(id));
        return draft != m_drafts.end() && draft->second.m_owner == user &&
               draft->second.m_expires > now &&
               !draft->second.m_sha256.empty() &&
               draft->second.m_size == bytes &&
               draft->second.m_sha256 == sha256;
    }

    /// @brief 发表后将持久化物件与草稿分离。
    /// @param id SQLite 帖子发布事务已引用的资源键。
    /// @pre 数据库写入成功后调用，失败路径仍保留草稿便于重试。
    /// @details 不改动最终对象本身，只有发布引用允许后续公开读取。
    void markPublished(std::string_view id)
    {
        if ( !objectKind(id) ) return;
        m_drafts.erase(std::string(id));
        // 若删除暂存文件失败，则保留期刊供巡检回收，不能删掉已发表的对象。
        if ( removeFile(partPath(id)) )
            static_cast<void>(removeFile(journalPath(id)));
    }

    /// @brief 在独立账户会话检查后分派受限的对象命令。
    /// @param request 上层路由验证版本后的操作对象。
    /// @param user 已认证账户，零表示仅允许公开读取。
    /// @param now 用于续租或拒绝过期的服务端秒数。
    /// @return 成功的协议对象或不包含所有者识别信息的错误。
    Json handle(const Json& request, std::int64_t user, std::int64_t now)
    {
        const auto action = field(request, "type");
        if ( action == "gallery_asset_chunk" ) return read(request);
        if ( user < 1 ) return error("unauthorized");
        if ( action == "gallery_upload_begin" )
            return begin(request, user, now);

        // 随机键本身不代表上传权限。读取映射前先拒绝畸形键，并按本次会话再绑定所有者。
        // 不同账户猜到同一键时使用不存在错误，不能借此区分其他创作者的草稿状态。
        const auto id    = field(request, "assetId");
        const auto index = objectKind(id);
        if ( !index ) return error("invalid_asset");
        const auto draft = m_drafts.find(std::string(id));
        if ( draft == m_drafts.end() || draft->second.m_owner != user ||
             draft->second.m_expires <= now )
            return error("asset_not_found");
        if ( action == "gallery_upload_chunk" )
            return write(request, id, draft->second, now);
        if ( action == "gallery_upload_finish" )
            return finish(id, draft->second, now);
        return error("unknown_action");
    }

    /// @brief 为原已发布对象补回写入意图，复用草稿的回收及重试路径。
    /// @return 两个期刊阶段都落盘后才可从元数据库移除回收任务。
    bool queueRemoval(std::string_view id)
    {
        // 不信任外部保存的对象键，非法路径及仍在上传中的键不能接管。
        // 即便同一键重复移交，清理前仍会核实数据库中没有现存引用。
        return objectKind(id) && !m_drafts.contains(std::string(id)) &&
               journalStage(id, '0') && journalStage(id, '1');
    }

    /// @brief 扫描草稿期刊，且只删除确定没有发表的物件。
    /// @param now 当前 Unix 秒，用于排除本进程尚活动的草稿。
    /// @param isPublished 上层元数据数据库查询，错误时保守保留待检查对象。
    /// @warning 通过 HTTP 删除对象可能阻塞，不能在协作信令线程内运行。
    /// @details 进程崩溃于数据库提交之后、删除期刊之前时，数据库发布引用优先。
    void collect(
        std::int64_t                                                now,
        const std::function<std::optional<bool>(std::string_view)>& isPublished)
    {
        // 清除过期进程状态，下一次尝试仍由磁盘期刊维护，不提前释放未清除的磁盘配额。
        std::size_t                  remoteRemovals = 0;
        std::error_code              failure;
        Fs::directory_iterator       entry(m_pending, failure);
        const Fs::directory_iterator end;
        for ( ; !failure && entry != end; entry.increment(failure) ) {
            // 巡检只识别自己的期刊后缀和合法名称，不能依据外部可控内容删除任意文件。
            // ".part" 和正式文件都从这个经过验证的键重新计算。
            const auto file = entry->path().filename().string();
            if ( !file.ends_with(".pending") ) continue;
            const std::string id    = file.substr(0, file.size() - 8);
            const auto        index = objectKind(id);
            if ( !index ) continue;
            const auto draft = m_drafts.find(id);
            if ( draft != m_drafts.end() && draft->second.m_expires > now )
                continue;
            // 调用方只有成功访问 SQLite 才知道此物件是否未发表。
            // 可选结果为空时暂不删除磁盘内容，避免在数据库临时忙或失联时破坏正式资产。
            const auto published = isPublished(id);
            if ( !published ) continue;
            if ( !removeFile(partPath(id)) ) continue;
            // 草稿正文释放后才释放字节额度。远端删除失败留下的是小期刊，不继续占用草稿正文。
            // 下一轮扫描使用相同键重试，数据库仍将在每次删除前重新确认引用。
            m_drafts.erase(id);

            // 第一次 PUT 或本地复制前会记录写入意图，略过只收到部分数据的草稿。
            std::ifstream journal(entry->path(), std::ios::binary);
            if ( !journal ) continue;
            std::array<char, 2> stages{};
            journal.read(stages.data(), stages.size());
            // 期刊在任何对象产生前已创建。读取设备异常需保留；空日志代表未启动上传。
            if ( journal.bad() ) continue;
            if ( !*published && stages[1] == '1' ) {
                if ( !m_backend.m_url.empty() ) {
                    // 故障远端不能成为无穷清理步骤的来源，未尝试的期刊将在以后继续保留。
                    // 本地存储不需要这段网络预算。
                    if ( remoteRemovals >= MAX_COLLECTION_OBJECTS ) continue;
                    ++remoteRemovals;
                    if ( !removeRemote(m_backend, id) ) continue;
                } else {
                    if ( !removeFile(m_backend.m_path / id) ||
                         !removeFile(m_backend.m_path / (id + ".staged")) )
                        continue;
                }
            }
            journal.close();
            static_cast<void>(removeFile(journalPath(id)));
        }
    }

private:
    /// @brief 所有分片先流入同一暂存位置，确保完成前不暴露到对象后端。
    /// @param id 已验证的键，不能附带任意文件后缀。
    /// @return 开放上传期间用于读写的二进制路径。
    Fs::path partPath(std::string_view id) const
    {
        return m_pending / (std::string(id) + ".part");
    }

    /// @brief 期刊先于暂存文件与最终对象创建，供失败后安全重试和清理。
    /// @param id 已验证的键，与其暂存正文同名而后缀不同。
    /// @return 不与正式对象重叠的期刊路径。
    Fs::path journalPath(std::string_view id) const
    {
        return m_pending / (std::string(id) + ".pending");
    }

    /// @brief 记录后续可能写入物件的事实，失败时不能继续写入物件。
    /// @param id 已验证的待发布资源键。
    /// @param stage 初始状态为 0，进入写入终端时追加 1。
    /// @return 期刊可供之后清理时读取才返回真。
    /// @details 两个状态分开追加，第二阶段重试不覆盖已有记录。
    bool journalStage(std::string_view id, char stage) const
    {
        const auto path = journalPath(id);
        // 初始档只有一字节，完成前追加意图。重试不截断旧意图，防止丢失失败 PUT
        // 的清理依据。
        if ( stage == '1' ) {
            std::ifstream existing(path, std::ios::binary);
            if ( existing.get() != '0' ) return false;
            if ( existing.get() == '1' ) return true;
            if ( existing.bad() ) return false;
        }
        // 初始新文件和追加操作各自处理失败，调用方只接受操作已经成功关闭的日志流。
        const auto    mode = stage == '1' ? std::ios::app : std::ios::trunc;
        std::ofstream journal(path, std::ios::binary | mode);
        journal.put(stage);
        journal.close();
        return static_cast<bool>(journal);
    }

    /// @brief 预占单人和服务配额后产生一个完全独立的上传标识。
    /// @param request 至少包含类别和非零完整大小。
    /// @param user 已认证的上传所有者。
    /// @param now 决定第一阶段的草稿期限。
    /// @return 随机生成的新键和初始偏移，或超出配置和配额的错误。
    Json begin(const Json& request, std::int64_t user, std::int64_t now)
    {
        const auto index = kindIndex(field(request, "kind"));
        const auto size  = number(request, "size");
        if ( !index || !size || *size == 0 || *size > KINDS[*index].m_maximum )
            return error("invalid_asset");
        // 先检查全局条数再累计实际声明容量；每次扫描最多访问固定上限的草稿表。
        // 累计用已知单文件上限，避免先建文件再发现尺寸或同时操作的创作者已超额。
        if ( m_drafts.size() >= MAX_DRAFTS ) return error("quota_exceeded");
        std::uint64_t total = 0;
        std::uint64_t owner = 0;
        std::size_t   count = 0;
        for ( const auto& [id, draft] : m_drafts ) {
            total += draft.m_size;
            if ( draft.m_owner == user ) {
                owner += draft.m_size;
                ++count;
            }
        }
        if ( count >= MAX_OWNER_DRAFTS || total + *size > TOTAL_DRAFT_BYTES ||
             owner + *size > OWNER_DRAFT_BYTES )
            return error("quota_exceeded");
        // 本地碰撞在建立草稿前检查。不能因为极罕见的熵碰撞覆盖已发表资产。
        // 远端不查询是否存在才开始接收；随机键空间足够且对象端不可由客户端选键。
        const auto      id = newObjectId(KINDS[*index].m_prefix);
        std::error_code failure;
        if ( id.empty() || Fs::exists(journalPath(id), failure) || failure ||
             (!m_backend.m_path.empty() &&
              (Fs::exists(m_backend.m_path / id, failure) || failure)) ||
             !journalStage(id, '0') )
            return error("storage_error");
        std::ofstream part(partPath(id), std::ios::binary);
        part.close();
        // 构建后端拷贝时沿用源权限。物件即使位于共享挂载，也不暴露未发表的草稿。
        Fs::permissions(partPath(id),
                        Fs::perms::owner_read | Fs::perms::owner_write,
                        Fs::perm_options::replace,
                        failure);
        if ( !part || failure ) {
            if ( removeFile(partPath(id)) )
                static_cast<void>(removeFile(journalPath(id)));
            return error("storage_error");
        }
        // 只有初始化路径和权限都确认后才发布上传标识，这样客户端收到的键可以立即写入。
        m_drafts.emplace(id, Draft{ user, *size, 0, now + DRAFT_TTL, {} });
        return { { "assetId", id }, { "offset", 0 } };
    }

    /// @brief 按已确认字节数续写。重复发送已接收片段必须与原有内容一致。
    /// @param request 包含声明偏移和编码内容。
    /// @param id 通过状态表确认归属的资产键。
    /// @param draft 后续写入所有者与进度游标。
    /// @param now 成功重试时也从服务端时钟续租。
    /// @return 下一片可写入的偏移；错位的片段失败而不改变确认长度。
    Json write(const Json& request, std::string_view id, Draft& draft,
               std::int64_t now)
    {
        // 只允许向当前确认边界续写或核对已接收区间。跳过区间会造出稀疏文件，
        // 不能通过声明一个很大的偏移避开实际数据。
        const auto offset = number(request, "offset");
        if ( !offset || *offset > draft.m_size ) return error("invalid_offset");
        if ( *offset > draft.m_received )
            return { { "error", "offset_mismatch" },
                     { "offset", draft.m_received } };
        const auto bytes = decodeChunk(field(request, "data"));
        if ( bytes.empty() || bytes.size() > draft.m_size - *offset )
            return error("invalid_chunk");
        const auto path = partPath(id);
        if ( *offset < draft.m_received ) {
            // 客户端可能未收到上一片应答。只确认原数据相同的原范围，不改已接收数据。
            if ( bytes.size() > draft.m_received - *offset )
                return error("invalid_chunk");
            std::vector<unsigned char> existing(bytes.size());
            if ( !readFile(path, *offset, existing) )
                return error("storage_error");
            if ( existing != bytes ) return error("invalid_chunk");
        } else {
            // 暂存文件由同一线程独占；重试从已确认位置覆盖上一次可能的部分写入。
            std::fstream output(
                path, std::ios::binary | std::ios::in | std::ios::out);
            output.seekp(static_cast<std::streamoff>(*offset));
            output.write(reinterpret_cast<const char*>(bytes.data()),
                         static_cast<std::streamsize>(bytes.size()));
            // 关闭会提交流缓冲；缓冲写入失败时不能先推进确认字节数。
            // 下一片或重传必须从之前已经明确成功的位置重新写入。
            output.close();
            if ( !output ) return error("storage_error");
            draft.m_received += bytes.size();
        }
        draft.m_expires = now + DRAFT_TTL;
        return { { "offset", draft.m_received } };
    }

    /// @brief 将确认完整的暂存文件放到最终后端，发表后才允许公开读取。
    /// @param id 将来由 SQLite 发表引用的随机键。
    /// @param draft 调用者已经查明归属的草稿。
    /// @param now 成功完成后延长状态期限，给元数据发布事务留出时间。
    /// @return 资产标识、固定长度、由服务端独立计算的摘要，足以建立发表清单。
    Json finish(std::string_view id, Draft& draft, std::int64_t now)
    {
        if ( draft.m_received != draft.m_size )
            return error("incomplete_upload");
        if ( draft.m_sha256.empty() ) {
            const auto      kind = objectKind(id);
            const auto      part = partPath(id);
            std::error_code failure;
            const auto      actual = Fs::file_size(part, failure);
            if ( !kind || failure || actual < draft.m_size )
                return error("storage_error");
            // 只截去部分失败的写入留下的多余尾部；短读不能用补零伪造成完整资产。
            if ( actual > draft.m_size )
                Fs::resize_file(part, draft.m_size, failure);
            if ( failure ) return error("storage_error");

            if ( KINDS[*kind].m_name == GALLERY_COMMENT_IMAGE_KIND ) {
                // 仅检查位于确认范围内的格式头。尺寸约束和像素解码在客户端单独执行。
                // 即使文件名声称是图片，普通文件、SVG
                // 或任意脚本也不能取得可发表句柄。
                constexpr std::array<unsigned char, 8> PNG{ 0x89, 0x50, 0x4E,
                                                            0x47, 0x0D, 0x0A,
                                                            0x1A, 0x0A };
                constexpr std::array<unsigned char, 3> JPEG{ 0xFF, 0xD8, 0xFF };
                constexpr std::array<unsigned char, 6> GIF87{ 'G', 'I', 'F',
                                                              '8', '7', 'a' };
                constexpr std::array<unsigned char, 6> GIF89{ 'G', 'I', 'F',
                                                              '8', '9', 'a' };
                std::array<unsigned char, PNG.size()>  header{};
                // 所有支持的容器头都至少有八字节；短草稿不进行部分格式匹配。
                if ( draft.m_size < header.size() )
                    return error("invalid_image");
                // 校验在登记外部写入意图前执行。失败对象只留下草稿，正常到期回收。
                if ( !readFile(part, 0, header) ) return error("storage_error");
                // 允许两种 GIF 修订号，由接收端的有界帧解码器验证后续结构。
                // 保存前不改写编码字节，校验所得摘要与下载缓存校验保持一致。
                const auto gif = std::span(header).first<GIF87.size()>();
                if ( header != PNG && !std::ranges::equal(GIF87, gif) &&
                     !std::ranges::equal(GIF89, gif) &&
                     !std::ranges::equal(
                         JPEG, std::span(header).first<JPEG.size()>()) )
                    return error("invalid_image");
            }

            // 从已确认的服务器暂存内容重新计算摘要，不信任上传者提供的缓存标识。
            // 摘要可用于拒绝发帖时被篡改的资产清单，也供读者比较本地缓存。
            auto digest = hashSpoolFile(part, draft.m_size);
            if ( digest.empty() || !journalStage(id, '1') )
                return error("storage_error");
            // 发布开始之前先到达最终存储。远端收到请求但应答丢失时，
            // 重复完成仍 PUT 同一文件和键，也不会导致 SQLite 的发表事务重复。
            if ( !m_backend.m_url.empty() ) {
                if ( !storeRemote(m_backend, id, part, draft.m_size) )
                    return error("storage_error");
            } else {
                // 两个存储目录可能位于不同挂载点。先拷贝到目标盘，再原子改名。
                const auto staged =
                    m_backend.m_path / (std::string(id) + ".staged");
                if ( !Fs::copy_file(part,
                                    staged,
                                    Fs::copy_options::overwrite_existing,
                                    failure) ||
                     failure )
                    return error("storage_error");
                Fs::rename(staged, m_backend.m_path / id, failure);
                if ( failure ) return error("storage_error");
            }
            // 成功后继续保留草稿给发表请求，调用者可据所有者核对清单。
            // 同一完成请求的重传只回复已确定结果，不再覆盖后端的对象。
            draft.m_sha256 = std::move(digest);
        }
        draft.m_expires = now + DRAFT_TTL;
        return { { "assetId", id },
                 { "size", draft.m_size },
                 { "sha256", draft.m_sha256 } };
    }

    /// @brief 在调用方确认公开引用后，按校验过的键和偏移读取一个分片。
    /// @param request 只使用 assetId 和 offset，不接受外部 URL 或文件路径。
    /// @return 有效的分片应答或偏移、不存在及存储错误。
    /// @pre 调用方已检查对应对象对浏览者公开。
    Json read(const Json& request) const
    {
        const auto id     = field(request, "assetId");
        const auto offset = number(request, "offset");
        const auto index  = objectKind(id);
        if ( !index || !offset || *offset >= KINDS[*index].m_maximum )
            return error("invalid_asset");
        // 范围由受限的类别大小推导，客户端不能添加第二个 HTTP Range
        // 或放宽响应上限。
        // 每次请求返回实际后端长度，客户端应将其和清单中既定大小保持一致。
        const auto maximum = KINDS[*index].m_maximum;
        if ( !m_backend.m_url.empty() )
            return readRemote(m_backend, id, *offset, maximum);

        const auto      path = m_backend.m_path / id;
        std::error_code failure;
        // 磁盘读走同样的索引和大小边界，文件丢失时不返回空白的成功片。
        const auto total = Fs::file_size(path, failure);
        if ( failure ) return error("asset_not_found");
        if ( *offset >= total || total > maximum )
            return error("invalid_offset");
        std::vector<unsigned char> bytes(
            std::min<std::uint64_t>(CHUNK_BYTES, total - *offset));
        if ( !readFile(path, *offset, bytes) ) return error("storage_error");
        return assetReply(bytes, *offset, total);
    }

    /// @brief 小型草稿期刊与未完整发表的正文存放处。
    Fs::path m_pending;
    /// @brief 仅由配置指定，与客户端上报的文件名和数据完全隔离。
    Backend m_backend;
    /// @brief 进程内草稿上限通过开始操作固定，其他连接不能抢占所有者身份。
    std::unordered_map<std::string, Draft> m_drafts;
};

/// @brief 创建工作线程独占的暂存表和后端配置。
GalleryAssetStore::GalleryAssetStore() : m_impl(std::make_unique<Impl>()) {}

/// @brief 正常关闭与进程异常退出均保留未发表的期刊，供重启后回收。
GalleryAssetStore::~GalleryAssetStore() = default;

/// @brief 在启动时验证提供给展览资产服务的后端，失败由调用方停止启用展览。
bool GalleryAssetStore::open(const Json& config)
{
    return m_impl->open(config);
}

/// @brief 由持有已认证账户的展览队列调用受限资源入口。
Json GalleryAssetStore::handle(const Json& request, std::int64_t user,
                               std::int64_t now)
{
    return m_impl->handle(request, user, now);
}

/// @brief 验证待发表清单是否引用完整且未被领取的上传。
bool GalleryAssetStore::ready(std::int64_t user, std::string_view id,
                              std::string_view kind, std::uint64_t bytes,
                              std::string_view sha256, std::int64_t now) const
{
    return m_impl->ready(user, id, kind, bytes, sha256, now);
}

/// @brief 帖子引用已持久化时，停止维护临时上传状态。
void GalleryAssetStore::markPublished(std::string_view id)
{
    m_impl->markPublished(id);
}

/// @brief 将回收意图交给与上传共用的存储实例，不在请求中执行网络删除。
bool GalleryAssetStore::queueRemoval(std::string_view id)
{
    return m_impl->queueRemoval(id);
}

/// @brief 检查数据库引用后回收，过期未发表对象不会泄漏到后端。
void GalleryAssetStore::collect(
    std::int64_t                                                now,
    const std::function<std::optional<bool>(std::string_view)>& isPublished)
{
    m_impl->collect(now, isPublished);
}
}  // namespace MMM::Network::CollaborationServer
