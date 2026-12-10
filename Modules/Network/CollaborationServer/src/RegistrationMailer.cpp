#include "RegistrationMailer.h"

#include "log/colorful-log.h"

#include <curl/curl.h>
#include <mbedtls/base64.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>

namespace MMM::Network::CollaborationServer
{
namespace
{
/// @details 配置和渲染共用同一个标记，避免校验接受投递端不能处理的格式。
/// 不为标题提供插值，确保标题的折行规则与业务数据无关。
/// @brief 验证码占位符，按字面值替换，不支持任意字符串插值。
constexpr std::string_view CODE_MARKER = "{{code}}";

/// @brief MIME 两个候选正文的分隔符。下划线不会出现在正文的 Base64 字符表中。
/// @details 每封邮件只有一层 multipart，编码正文也不会产生同名分隔行。
/// 固定边界无需在每次投递时生成随机数。
constexpr std::string_view ALTERNATIVE_BOUNDARY = "=_MMMVerification";

/// @brief 读取进程启动时提供的环境变量。
/// @return 环境未设置时返回空值，凭据副本只在邮件服务内持有。
/// @note 只在启动时读取，避免运行中的更改使信封与中继凭据来自不同配置快照。
std::string environment(const char* key)
{
    const auto* value = std::getenv(key);
    return value ? value : "";
}

/// @brief 判定是否为 ASCII 地址字母或数字，调用不受系统区域设置影响。
bool asciiAlnum(char value)
{
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
           (value >= '0' && value <= '9');
}

/// @brief 编码邮件正文或单个标题分片；容量为 Base64 全长加终止符。
/// @param raw 邮件头分片或正文的原始 UTF-8。
/// @return RFC Base64 文本，不包含 C 字符串终止符；编码失败返回空字符串。
/// @details 同一 Base64 变换同时用于标题编码词和正文，换行在上层处理。
std::string encode(std::string_view raw)
{
    std::string result(4 * ((raw.size() + 2) / 3) + 1, '\0');
    // mbedTLS 的输出缓冲要求预留终止符，但其书面 MIME 内容不包括该字节。
    std::size_t written = 0;
    if ( mbedtls_base64_encode(
             reinterpret_cast<unsigned char*>(result.data()),
             result.size(),
             &written,
             reinterpret_cast<const unsigned char*>(raw.data()),
             raw.size()) != 0 )
        return {};
    result.resize(written);
    return result;
}

/// @brief 按 RFC 2047 生成折行标题，避免在 UTF-8 字符中间切分。
/// @note 已通过 JSON 解析验证字符编码，且配置校验禁止 CR/LF。
/// 单个 encoded-word 必须小于 75 字符，UTF-8 片段大小预留编码包裹开销。
/// 下一 encoded-word 通过合法的邮件头折行分隔，解码时不会多出显示用空格。
std::string encodeSubject(std::string_view text)
{
    std::string encoded;
    while ( !text.empty() ) {
        // 42 个原始字节最多生成 56 个 Base64 字符，包含前缀和后缀后仍在限制内。
        // 这个分片上限同样适用于 ASCII 标题，不依赖用户的当前语言。
        auto count = std::min<std::size_t>(42, text.size());
        // 原始标题不是 ASCII 时，截点只能落在字符起始字节。
        // 从续字节向回找，不转换已验证的字符序列。
        while ( count < text.size() && (text[count] & 0xc0) == 0x80 ) --count;
        if ( !encoded.empty() ) encoded += "\r\n ";
        // 折行空格由 RFC 2047 解码端忽略，原始空格仍由 Base64 表达。
        encoded += "=?UTF-8?B?" + encode(text.substr(0, count)) + "?=";
        text.remove_prefix(count);
    }
    return encoded;
}

/// @brief 渲染纯文本模板；保留原始换行和标点，供无法显示 HTML 的客户端使用。
/// @param source 冷加载模板，或待转为 HTML 的后续正文。
/// @param code 账户端点生成的六位 ASCII 验证码，前导零属于验证码。
/// @details 每封邮件使用自己的副本，模板不保留上一次的验证码。
std::string renderBody(std::string_view source, std::string_view code)
{
    std::string body(source);
    // 逐个替换同一验证码；从已插入的值末尾继续，避免重新扫描插入内容。
    for ( auto offset = body.find(CODE_MARKER); offset != std::string::npos;
          offset      = body.find(CODE_MARKER, offset + code.size()) ) {
        body.replace(offset, CODE_MARKER.size(), code);
    }
    return body;
}

/// @brief 将配置中的纯文本写入 HTML 文本节点，保留换行并转义标记字符。
/// @param html 接收已转义文本的邮件缓冲。
/// @param text UTF-8 文本，只插入元素内容，不用作属性值。
void appendHtmlText(std::string& html, std::string_view text)
{
    // 转义目标都是单字节 ASCII，其余 UTF-8 字节按原顺序复制。
    // 引号在文本节点没有语法意义，可以保留配置里的标点。
    for ( const auto character : text ) {
        // 内容只进入文本节点；管理员配置的尖括号也不能变成图片、链接或标签。
        switch ( character ) {
        case '&': html += "&amp;"; break;
        case '<': html += "&lt;"; break;
        case '>': html += "&gt;"; break;
        case '\n': html += "<br>"; break;
        case '\r': break;  // CRLF 以 LF 统一表示一个换行。
        default: html += character;
        }
    }
}

/// @brief 用冷加载标题和正文构造验证码卡片，第一个占位符作为可复制的主视觉。
/// @note 采用展示用表格和内联样式，适配会移除样式表的邮件客户端。
/// @param subject 同时用于邮件列表和卡片内标题的配置文字。
/// @param body 含至少一个占位符的纯文本模板。
/// @param code 本次账户挑战生成的验证码。
/// @return 可作为独立 MIME 候选的完整 HTML 文档。
std::string renderHtml(std::string_view subject, std::string_view body,
                       std::string_view code)
{
    // configure 保证占位符存在。首个位置独占一行，后续占位符保持正文行内显示。
    const auto marker = body.find(CODE_MARKER);
    const auto prefix = body.substr(0, marker);
    auto       suffix = body.substr(marker + CODE_MARKER.size());
    // 旧模板常在验证码后紧接句号。卡片已用换行断句，略过挂在说明行首的句号。
    if ( suffix.starts_with("。") )
        suffix.remove_prefix(std::string_view("。").size());
    const auto first = suffix.find_first_not_of(" \t\r\n");
    suffix.remove_prefix(first == std::string_view::npos ? suffix.size()
                                                         : first);

    // 明确设置单元格背景与文字颜色，使邮件客户端保留整张卡片的对比度。
    // 两层表格分别适配阅读窗宽度和限制卡片行宽，避免窄屏上的横向滚动。
    // 卡片不加载远程图片或字体，客户端关闭远程资源时仍可阅读。
    std::string html =
        R"HTML(<!doctype html><html lang="zh-CN">
<head><meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1"></head>
<body style="margin:0;background-color:#f2f5fb">
<table role="presentation" width="100%" cellspacing="0" cellpadding="0" style="background-color:#f2f5fb">
<tr><td align="center" style="padding:24px 12px;font-family:Arial,'Microsoft YaHei',sans-serif">
<!--[if mso]><table role="presentation" width="520" cellspacing="0" cellpadding="0"><tr><td><![endif]-->
<table role="presentation" width="100%" cellspacing="0" cellpadding="0" style="max-width:520px;background-color:#fff;border:1px solid #dce5f3;border-radius:16px">
<tr><td style="padding:28px 28px 8px;color:#18263f">
<h1 style="margin:0;font-size:22px;line-height:30px;font-weight:700">)HTML";
    // 卡片和邮件列表共用标题，避免运维只更新一处名称。
    appendHtmlText(html, subject);
    html +=
        R"HTML(</h1></td></tr><tr><td style="padding:8px 28px 12px;color:#40516d;font-size:15px;line-height:24px">)HTML";
    // 分隔占位符的首尾空白由单元格间距代替，段落中的换行照常保留。
    const auto last = prefix.find_last_not_of(" \t\r\n");
    appendHtmlText(
        html, prefix.substr(0, last == std::string_view::npos ? 0 : last + 1));
    // 位间距由 CSS 提供，复制时仍得到连续的六位数字。
    html += R"HTML(</td></tr><tr><td style="padding:0 28px">
<table role="presentation" width="100%" cellspacing="0" cellpadding="0"><tr><td align="center" dir="ltr" style="padding:14px 8px;background-color:#edf3ff;border-radius:10px;color:#174bb2;font-family:Consolas,'Courier New',monospace;font-size:34px;line-height:44px;font-weight:700;letter-spacing:5px">)HTML";
    // 显式指定展示方向，避免从右向左的客户端界面影响数字阅读。
    appendHtmlText(html, code);
    html +=
        R"HTML(</td></tr></table></td></tr><tr><td style="padding:16px 28px 26px;color:#51617c;font-size:14px;line-height:22px">)HTML";
    // 说明文本里的后续占位符保留为行内数字；整个结果转义后才进入文档。
    appendHtmlText(html, renderBody(suffix, code));
    // 旧 Outlook 用条件表格限制卡片宽度，其余客户端使用可收缩的 max-width。
    html += R"HTML(</td></tr></table>
<!--[if mso]></td></tr></table><![endif]-->
</td></tr></table></body></html>)HTML";
    return html;
}

/// @brief 增加一个 Base64 编码的 UTF-8 MIME 候选；每行最多 76 个字节。
/// @param payload 已有外层消息头的缓冲，候选之前会写入分隔行。
/// @param mediaType 候选的 MIME 类型，字符集统一为 UTF-8。
/// @param content 完整的候选正文。
/// @return 成功追加时为真，编码失败时整封邮件都不会开始传输。
bool appendAlternative(std::string& payload, std::string_view mediaType,
                       std::string_view content)
{
    const auto encoded = encode(content);
    if ( encoded.empty() ) return false;
    // 保留 MIME 头与正文之间的空行。每个分片结束后才开始下一条边界线。
    // 在编码后再折行，不会切断 UTF-8 字符，也不依赖 SMTP 的 8BITMIME。
    payload.append("--").append(ALTERNATIVE_BOUNDARY).append("\r\n");
    payload.append("Content-Type: ")
        .append(mediaType)
        .append("; charset=UTF-8\r\n");
    payload += "Content-Transfer-Encoding: base64\r\n\r\n";
    for ( std::size_t offset = 0; offset < encoded.size(); offset += 76 ) {
        payload.append(encoded, offset, 76);
        payload += "\r\n";
    }
    return true;
}

/// @brief libcurl 逐段读取同一次传输的完整邮件，回调不做编码或 I/O。
/// @param target libcurl 请求填充的输出缓冲。
/// @param size 单个输出元素的字节数。
/// @param count 输出缓冲可容纳的元素数。
/// @param user 指向剩余载荷视图。其字符串底层数据在传输结束前不可移动。
/// @return 已复制字节数。零表示没有正文可供进一步读取。
std::size_t readPayload(char* target, std::size_t size, std::size_t count,
                        void* user)
{
    auto& remaining = *static_cast<std::string_view*>(user);
    // libcurl 可以改变每次请求的缓冲大小，但一次读取不能移动到消息结尾之后。
    // 空缓冲不复制字节，也不修改剩余视图。
    const auto copied = std::min(size * count, remaining.size());
    if ( copied ) std::memcpy(target, remaining.data(), copied);
    // 回调可能按较小缓冲多次读取，进度用视图而非整数下标同步。
    remaining.remove_prefix(copied);
    return copied;
}
}  // namespace

/// @details 地址被直接用于 SMTP 信封和邮件头，只支持未加引号的 ASCII 本地部分。
/// 域名必须是带顶级标签的合法 DNS 文本。国际化域名可以用 ASCII 编码。
/// 不在此处查 DNS 或验证邮箱归属，所有权由发送到该邮箱的验证码确认。
/// @param email 已从 JSON 字段分离出的地址文本，允许显式提供加号别名。
/// @return 地址可直接嵌入邮件信封时为真。
bool validAccountEmail(std::string_view email)
{
    if ( email.empty() || email.size() > 254 ) return false;
    // 检查各部分边界后才做切片，避免把地址分隔符解释成正文内容。
    const auto at = email.find('@');
    if ( at == std::string_view::npos || at == 0 || at > 64 ||
         email.find('@', at + 1) != std::string_view::npos )
        return false;
    const auto local  = email.substr(0, at);
    const auto domain = email.substr(at + 1);
    // 允许常见 dot-atom 地址，连续点与首尾点需要引号语法，因此不接受。
    // 账号服务只投递可配置中继的网络地址，拒绝没有域后缀的本地邮箱。
    if ( domain.empty() || domain.find('.') == std::string_view::npos ||
         local.front() == '.' || local.back() == '.' || local.contains("..") )
        return false;
    // 禁止邮件头特殊分隔符、空白和控制字符，允许普通别名使用的加号。
    if ( !std::ranges::all_of(local, [](char c) {
             return asciiAlnum(c) ||
                    std::string_view(".!#$%&'*+-/=?^_`{|}~").contains(c);
         }) )
        return false;
    // 域名分段检查允许 IDN 的 ASCII 形式，并拒绝不合法的连字符和空段。
    auto labels = domain;
    while ( true ) {
        const auto dot   = labels.find('.');
        const auto label = labels.substr(0, dot);
        // 点不会进入正在校验的标签；每段只能用 ASCII 字母或数字收尾。
        // 尾部点会让下一段为空，不会被解释为省略的标签。
        if ( label.empty() || label.size() > 63 || !asciiAlnum(label.front()) ||
             !asciiAlnum(label.back()) ||
             !std::ranges::all_of(
                 label, [](char c) { return asciiAlnum(c) || c == '-'; }) )
            return false;
        if ( dot == std::string_view::npos ) return true;
        labels.remove_prefix(dot + 1);
    }
}

/// @details 冷加载同时审核格式、认证字段和 TLS 配置。失败时服务拒绝启用账户。
/// 配置文件只描述邮件模板，部署环境持有中继口令，二者均不进入诊断日志。
/// @param config 账户配置中的 mail 子对象。纯文本正文供两个 MIME 候选共用。
/// @return 配置和运行库支持完整投递时为真。
bool RegistrationMailer::configure(const nlohmann::json& config)
{
    if ( !config.is_object() ) return false;
    const auto subject = config.find("subject");
    const auto body    = config.find("body");
    // 使用显式 JSON 类型校验后再取值，避免配置损坏走异常路径。
    // 模板字段缺失等同于配置无效，禁止退回到内容未知的内置模板。
    if ( subject == config.end() || !subject->is_string() ||
         body == config.end() || !body->is_string() )
        return false;
    // 即使使用可信的配置文件也先验证标题长度和模板占位符。
    // 没包含验证码的邮件不能完成注册，启动阶段即可发现该配置错误。
    m_subject = subject->get<std::string>();
    m_body    = body->get<std::string>();
    // 限制冷加载模板大小也给每次 SMTP 的临时缓冲设定上界。
    // 邮件标题禁止 CR/LF，正文可保留作者配置的换行。
    if ( m_subject.empty() || m_subject.size() > 256 ||
         m_subject.find_first_of("\r\n") != std::string::npos ||
         !m_body.contains(CODE_MARKER) || m_body.size() > 16384 )
        return false;

    // 沿用 Fider 的变量命名，可在两项服务的独立环境配置中使用同一中继。
    // 保留 Fider 的提供者选择优先级语义，避免读取 Mailgun/SES 环境时错误尝试
    // SMTP。 显式选择 smtp 时允许部署环境中存在未使用的变量。
    const auto provider = environment("EMAIL");
    if ( (!provider.empty() && provider != "smtp") ||
         (provider.empty() &&
          (!environment("EMAIL_MAILGUN_API").empty() ||
           !environment("EMAIL_AWSSES_ACCESS_KEY_ID").empty())) ) {
        return false;
    }
    const auto host     = environment("EMAIL_SMTP_HOST");
    const auto port     = environment("EMAIL_SMTP_PORT");
    const auto implicit = environment("EMAIL_SMTP_ENABLE_IMPLICIT_TLS");
    const auto starttls = environment("EMAIL_SMTP_ENABLE_STARTTLS");
    // URL 中只接受 DNS/IPv4 的主机标签，禁止内嵌帐密、路径或查询部分。
    // 端口必须完整匹配十进制数，不能仅从更长的文本中消费数字前缀。
    int        number = 0;
    const auto parsed =
        std::from_chars(port.data(), port.data() + port.size(), number);
    if ( host.empty() ||
         !std::ranges::all_of(
             host,
             [](char c) { return asciiAlnum(c) || c == '.' || c == '-'; }) ||
         parsed.ec != std::errc{} || parsed.ptr != port.data() + port.size() ||
         number < 1 || number > 65535 )
        return false;
    // 保持账户凭据在加密信道中，隐式 TLS 与 STARTTLS 都验证服务端证书。
    if ( implicit != "true" && !starttls.empty() && starttls != "true" )
        return false;
    // 未显式选用隐式 TLS 时，从 SMTP 连接发起强制升级。
    // 交互中继若不支持 STARTTLS，投递失败也不再尝试明文。
    m_url = (implicit == "true" ? "smtps://" : "smtp://") + host + ":" + port;
    // 部分 libcurl 构建只支持 HTTP。启动时识别缺失能力，避免到首次注册才失败。
    // libcurl 在一个应用中可以针对不同传输编译不同的协议集合。
    // 版本号相同也不能假设某个协议已经编入。
    const auto* protocol = curl_version_info(CURLVERSION_NOW)->protocols;
    const std::string_view needed = implicit == "true" ? "smtps" : "smtp";
    while ( protocol && *protocol && std::string_view(*protocol) != needed )
        ++protocol;
    if ( !protocol || !*protocol ) {
        XERROR("System libcurl lacks the configured SMTP protocol");
        return false;
    }
    m_from     = environment("EMAIL_NOREPLY");
    m_username = environment("EMAIL_SMTP_USERNAME");
    m_password = environment("EMAIL_SMTP_PASSWORD");
    // 可以提供内网中继的专用签发根。未覆盖时沿用 Debian 系统信任存储。
    // 直接提交信任锚文件而非禁用校验，保证中继主机名仍会受到验证。
    m_caFile = environment("SSL_CERT_FILE");
    if ( m_caFile.empty() ) m_caFile = "/etc/ssl/certs/ca-certificates.crt";
    return validAccountEmail(m_from) &&
           m_username.empty() == m_password.empty();
}

/// @details 信封、消息头和正文分别生成。所有可控文本均经过地址校验或 MIME
/// 编码。 函数只持有本次发送的数据，不将验证码缓存到重试队列。
/// @param email 调用方已验证的唯一收件人。
/// @param code 本次挑战的验证码，由账户服务生成，生命周期仅覆盖当前投递。
/// @warning 此函数需要访问网络，只允许由后台工作线程调用。
/// @return 邮件中继接受本次传输时为真。收件箱归属仍由后续验证证明。
bool RegistrationMailer::send(std::string_view email,
                              std::string_view code) const
{
    const auto from = "<" + m_from + ">";
    const auto to   = "<" + std::string(email) + ">";
    // 两个候选共用同一份配置和验证码，任何一份组装失败都不提交 SMTP DATA。
    // 候选按 MIME 约定从简单到丰富排列，客户端自行选择纯文本或 HTML。
    auto payload = "From: " + from + "\r\nTo: " + to +
                   "\r\nSubject: " + encodeSubject(m_subject) +
                   "\r\nMIME-Version: 1.0\r\nContent-Type: "
                   "multipart/alternative; boundary=\"";
    payload.append(ALTERNATIVE_BOUNDARY).append("\"\r\n\r\n");
    if ( !appendAlternative(payload, "text/plain", renderBody(m_body, code)) ||
         !appendAlternative(
             payload, "text/html", renderHtml(m_subject, m_body, code)) )
        return false;
    payload.append("--").append(ALTERNATIVE_BOUNDARY).append("--\r\n");
    // 邮件已拼装完成，此后不修改 payload，读取回调才能安全借用字节。
    std::string_view remaining(payload);
    // easy 句柄和收件人链表各自由 libcurl 的释放函数接管。
    // 发送完成前两者均保持有效，底层可以在异步网络读写中重复访问链表。
    const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(
        curl_easy_init(), curl_easy_cleanup);
    const std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>
        recipients(curl_slist_append(nullptr, to.c_str()), curl_slist_free_all);
    if ( !curl || !recipients ) return false;

    // SMTP 信封用独立收件人链表，正文中的 To/From 仅决定邮箱显示。
    // 两者使用同一校验过的地址，防止显示收件人与实际投递不一致。
    auto* transfer = curl.get();
    // 强制限定协议与时限，不继承代理环境，避免将账户邮件误交给通用代理。
    // 所有选项设置成功后才发起网络操作，配置错误不会发送半成品邮件。
    // 连接上限单独约束 DNS 和握手，整个操作上限同时覆盖中继处理与 DATA 上传。
    // 禁用信号使超时处理不影响同一进程中的协作监听线程。
    const bool options =
        curl_easy_setopt(transfer, CURLOPT_URL, m_url.c_str()) == CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_PROXY, "") == CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_USE_SSL, CURLUSESSL_ALL) ==
            CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_CAINFO, m_caFile.c_str()) ==
            CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_MAIL_FROM, from.c_str()) ==
            CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_MAIL_RCPT, recipients.get()) ==
            CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_READFUNCTION, &readPayload) ==
            CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_READDATA, &remaining) == CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_UPLOAD, 1L) == CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_NOSIGNAL, 1L) == CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_CONNECTTIMEOUT_MS, 5000L) ==
            CURLE_OK &&
        curl_easy_setopt(transfer, CURLOPT_TIMEOUT_MS, 12000L) == CURLE_OK;
    if ( !options ) return false;
    // 认证选项成对设置。依赖中继 TLS，即使服务不要求认证也不发送明文验证码。
    if ( !m_username.empty() &&
         (curl_easy_setopt(transfer, CURLOPT_USERNAME, m_username.c_str()) !=
              CURLE_OK ||
          curl_easy_setopt(transfer, CURLOPT_PASSWORD, m_password.c_str()) !=
              CURLE_OK) ) {
        return false;
    }
    const auto outcome = curl_easy_perform(transfer);
    // libcurl 的成功只代表中继接受投递。注册是否成功由验证码回传决定。
    if ( outcome != CURLE_OK ) {
        // 只记录 libcurl 稳定错误名，避免暴露投递地址或中继应答正文。
        XWARN("Registration SMTP delivery failed: {}",
              curl_easy_strerror(outcome));
    }
    return outcome == CURLE_OK;
}
}  // namespace MMM::Network::CollaborationServer
