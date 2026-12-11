#include "network/collaboration/CollaborationProtocol.h"
#include "config/CreatorIdentity.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>

namespace MMM::Network::Collaboration
{
namespace
{
/// @brief 协作帧固定魔数，对应 ASCII `MMMC` 的小端表示。
/// @note 解码器在读取消息类型前校验，避免把任意二进制误判为协议帧。
constexpr std::uint32_t PROTOCOL_MAGIC = 0x434D4D4DU;
/// @brief 帧头固定字节数。
/// @note 布局为魔数 4、版本 2、类型 1、保留 1、正文长度 4 字节。
/// @note 正文长度不包含本身及其他头字段。
constexpr std::size_t PROTOCOL_HEADER_BYTES = 12;

/// @brief 以小端序追加 16 位无符号整数。
/// @param output 目标字节序列。
/// @param value 待写入数值。
/// @note 仅在已完成容量或长度上限校验的编码路径调用。
void appendUint16(ByteBuffer& output, std::uint16_t value)
{
    // 低字节先写入，显式掩码避免整数提升影响窄化结果。
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
}

/// @brief 以小端序追加 32 位无符号整数。
/// @param output 目标字节序列。
/// @param value 待写入数值。
/// @note 用于魔数、正文长度、资源索引和权限掩码。
void appendUint32(ByteBuffer& output, std::uint32_t value)
{
    // 每轮追加下一个低有效字节，产生与主机端序无关的线格式。
    for ( std::uint32_t shift = 0; shift < 32U; shift += 8U ) {
        output.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
}

/// @brief 以小端序追加 64 位无符号整数。
/// @param output 目标字节序列。
/// @param value 待写入数值。
/// @note 用于修订、序号、PeerId、代次和资源偏移。
void appendUint64(ByteBuffer& output, std::uint64_t value)
{
    // 完整八轮保留序号、修订号和偏移量的全部 64 位。
    for ( std::uint32_t shift = 0; shift < 64U; shift += 8U ) {
        output.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
}

/// @brief 以 IEEE 754 位模式追加 64 位浮点数。
/// @param output 目标字节序列。
/// @param value 待写入数值。
/// @note 数值有限性和范围必须由消息级校验器先行证明。
void appendDouble(ByteBuffer& output, double value)
{
    // bit_cast 保留 IEEE 754 位模式，不执行数值或文本转换。
    appendUint64(output, std::bit_cast<std::uint64_t>(value));
}

/// @brief 追加带 32 位长度的操作负载。
/// @param output 目标字节序列。
/// @param payload 操作负载。
/// @note 输出布局固定为长度字段后紧跟等长原始字节。
void appendPayload(ByteBuffer& output, const ByteBuffer& payload)
{
    // 调用方必须先证明大小可表示为 uint32_t，避免此处截断。
    appendUint32(output, static_cast<std::uint32_t>(payload.size()));
    // 长度之后紧跟原始字节，解码器按相同顺序读取。
    output.insert(output.end(), payload.begin(), payload.end());
}

/// @brief 追加带 16 位长度的短 UTF-8 字符串。
/// @param output 目标字节序列。
/// @param value 待写入字符串。
/// @note 不负责 UTF-8 校验，调用分支必须先完成内容规范化。
void appendShortString(ByteBuffer& output, std::string_view value)
{
    // Creator 和聊天上限均不超过 uint16_t，校验由具体消息分支完成。
    appendUint16(output, static_cast<std::uint16_t>(value.size()));
    // 字符串按 UTF-8 原始字节传输，不附加零终止符。
    output.insert(output.end(), value.begin(), value.end());
}

/// @brief 追加一个已经规范化的固定长度协作稳定标识。
/// @param output 目标字节序列。
/// @param identity 32 字符小写十六进制标识。
/// @note 不写长度字段，协议版本固定其字符数和编码。
void appendStableIdentity(ByteBuffer& output, std::string_view identity)
{
    // 稳定标识已经规范化为固定 32 字符，因此无需额外长度字段。
    output.insert(output.end(), identity.begin(), identity.end());
}

/// @brief 对二进制帧执行有界小端读取。
/// @note 所有失败读取保持 offset 不变，便于调用方准确分类错误。
class ByteReader
{
public:
    /// @brief 创建读取器。
    /// @param bytes 待读取字节视图。
    explicit ByteReader(std::span<const std::uint8_t> bytes) : m_bytes(bytes)
    {
        // reader 不拥有输入，调用方保证整个解码期间 span 保持有效。
    }

    /// @brief 读取 8 位无符号整数。
    /// @param value 输出数值。
    /// @return 剩余字节足够时返回 true。
    /// @warning 协议热路径使用，只执行边界检查和一次字节读取。
    [[nodiscard]] bool readUint8(std::uint8_t& value)
    {
        // 边界检查先于索引与偏移推进，失败不会改变读取位置。
        if ( remaining() < 1 ) {
            return false;
        }
        // 单字节直接复制并只在成功路径推进一位。
        value = m_bytes[m_offset++];
        return true;
    }

    /// @brief 读取小端 16 位无符号整数。
    /// @param value 输出数值。
    /// @return 剩余字节足够时返回 true。
    /// @warning 协议热路径使用，不分配、不阻塞。
    [[nodiscard]] bool readUint16(std::uint16_t& value)
    {
        // 固定宽度读取不允许部分消费截断输入。
        if ( remaining() < 2 ) {
            return false;
        }
        // 每个字节先提升后移位，避免窄类型溢出。
        value = static_cast<std::uint16_t>(m_bytes[m_offset]) |
                static_cast<std::uint16_t>(m_bytes[m_offset + 1]) << 8U;
        m_offset += 2;
        return true;
    }

    /// @brief 读取小端 32 位无符号整数。
    /// @param value 输出数值。
    /// @return 剩余字节足够时返回 true。
    /// @warning 协议热路径使用，循环次数固定为四。
    [[nodiscard]] bool readUint32(std::uint32_t& value)
    {
        // 四字节必须完整存在，失败时输出和 offset 都保持原值。
        if ( remaining() < 4 ) {
            return false;
        }
        // 从零累积各小端分量，与 appendUint32 的写入顺序互逆。
        value = 0;
        for ( std::uint32_t shift = 0; shift < 32U; shift += 8U ) {
            value |= static_cast<std::uint32_t>(m_bytes[m_offset++]) << shift;
        }
        return true;
    }

    /// @brief 读取小端 64 位无符号整数。
    /// @param value 输出数值。
    /// @return 剩余字节足够时返回 true。
    /// @warning 协议热路径使用，循环次数固定为八。
    [[nodiscard]] bool readUint64(std::uint64_t& value)
    {
        // 八字节预检保证循环内部每次索引均在 span 范围内。
        if ( remaining() < 8 ) {
            return false;
        }
        // uint64_t 提升发生在移位之前，保留最高有效字节。
        value = 0;
        for ( std::uint32_t shift = 0; shift < 64U; shift += 8U ) {
            value |= static_cast<std::uint64_t>(m_bytes[m_offset++]) << shift;
        }
        return true;
    }

    /// @brief 读取 IEEE 754 位模式编码的 64 位浮点数。
    /// @param value 输出数值。
    /// @return 剩余字节足够时返回 true。
    /// @note 只恢复位模式，不接受或拒绝 NaN/Inf。
    [[nodiscard]] bool readDouble(double& value)
    {
        // 先读取完整整数位模式，截断时不改写目标浮点值。
        std::uint64_t bits = 0;
        if ( !readUint64(bits) ) return false;
        // bit_cast 恢复原始浮点表示，有限性由视口校验器单独检查。
        value = std::bit_cast<double>(bits);
        return true;
    }

    /// @brief 读取指定长度的字节序列。
    /// @param length 读取字节数。
    /// @param output 输出缓冲区。
    /// @return 剩余字节足够时返回 true。
    /// @warning 会按已验证远端长度分配输出，调用前必须应用产品上限。
    [[nodiscard]] bool readBytes(std::size_t length, ByteBuffer& output)
    {
        // 从 remaining 做减法式边界判断，避免 offset + length 溢出。
        if ( remaining() < length ) {
            return false;
        }
        // 只在长度验证后构造迭代器，确保 ptrdiff_t 偏移有效。
        const auto begin =
            m_bytes.begin() + static_cast<std::ptrdiff_t>(m_offset);
        output.assign(begin, begin + static_cast<std::ptrdiff_t>(length));
        // 输出复制成功后才推进读取器位置。
        m_offset += length;
        return true;
    }

    /// @brief 读取指定长度的 UTF-8 字符串字节。
    /// @param length 读取字节数。
    /// @param output 输出字符串。
    /// @return 剩余字节足够时返回 true。
    /// @warning 会复制字符串，调用前必须限制 length。
    [[nodiscard]] bool readString(std::size_t length, std::string& output)
    {
        // 协议长度不足时保留原输出，交由消息分支选择错误类型。
        if ( remaining() < length ) {
            return false;
        }
        // 将当前字节地址解释为 char 仅用于原样复制 UTF-8 数据。
        const auto* begin = reinterpret_cast<const char*>(m_bytes.data()) +
                            static_cast<std::ptrdiff_t>(m_offset);
        output.assign(begin, length);
        // 字符串不依赖输入 span 生命周期，随后推进精确字节数。
        m_offset += length;
        return true;
    }

    /// @brief 返回尚未读取的字节数。
    /// @return 剩余字节数。
    [[nodiscard]] std::size_t remaining() const
    {
        // 所有成功读取都维持 m_offset <= m_bytes.size() 不变量。
        return m_bytes.size() - m_offset;
    }

private:
    /// @brief 完整只读字节视图。
    /// @note 生命周期由 decodeCollaborationMessage 的输入参数覆盖。
    std::span<const std::uint8_t> m_bytes;
    /// @brief 当前读取偏移。
    /// @note 只在一次完整读取成功后单调递增。
    std::size_t m_offset = 0;
};

/// @brief 校验操作负载能否进入线协议的 32 位长度字段。
/// @param payloadBytes 实际负载字节数。
/// @param maxOperationBytes 配置的负载上限。
/// @return 负载合法时返回 true。
/// @note maxOperationBytes 可比协议硬上限更严格，但不能放宽硬上限。
/// @warning 接收路径在任何按远端长度分配前调用。
[[nodiscard]] bool isOperationSizeValid(std::size_t payloadBytes,
                                        std::size_t maxOperationBytes)
{
    // 同时应用运行时策略上限和线协议 32 位长度字段硬上限。
    return payloadBytes <= maxOperationBytes &&
           payloadBytes <= std::numeric_limits<std::uint32_t>::max();
}

/// @brief 读取并规范化一个固定长度协作稳定标识。
/// @param reader 当前帧读取器。
/// @param identity 输出小写十六进制标识。
/// @return 字节完整且满足稳定标识格式时返回 true。
/// @note 格式错误和固定字节截断均以 false 返回给具体消息分支。
/// @note 成功输出始终为协议统一的小写十六进制表示。
[[nodiscard]] bool readStableIdentity(ByteReader& reader, std::string& identity)
{
    // 固定读取 32 字节，不信任帧提供可变身份长度。
    if ( !reader.readString(Config::COLLABORATION_STABLE_ID_CHARACTERS,
                            identity) ) {
        return false;
    }
    // 规范化同时验证十六进制格式，并统一为小写表示。
    identity = Config::normalizeCollaborationStableId(identity);
    return !identity.empty();
}

/// @brief 校验远端主画布视口状态是否适合进入房间状态表。
/// @param viewport 待校验状态。
/// @return 标识、序号与全部数值有限且范围有界时返回 true。
/// @note 校验不修改视口起止顺序，只用最小值和最大值计算跨度。
/// @warning 高频接收路径调用，只执行固定数量数值比较。
[[nodiscard]] bool isViewportStateValid(const ParticipantViewport& viewport)
{
    // 时间范围允许前后七天，足以覆盖编辑视野同时限制异常数值。
    constexpr double MAX_TIME_MAGNITUDE = 7.0 * 24.0 * 60.0 * 60.0;
    // 单个可见窗口最多一天，阻止极端跨度污染远端视图状态。
    constexpr double MAX_VISIBLE_SPAN = 24.0 * 60.0 * 60.0;
    // 横向偏移允许宽范围但仍拒绝无界输入。
    constexpr double MAX_OFFSET_RATIO = 100.0;
    // 起止可反向传入，校验统一使用排序后的范围。
    const double visibleMinimum =
        std::min(viewport.visibleTimeStart, viewport.visibleTimeEnd);
    const double visibleMaximum =
        std::max(viewport.visibleTimeStart, viewport.visibleTimeEnd);
    // 身份与序号零值保留为无效，所有 double 必须有限且有界。
    return viewport.peerId != 0 && viewport.sequence != 0 &&
           std::isfinite(viewport.playbackTime) &&
           std::isfinite(viewport.visualTime) &&
           std::isfinite(viewport.visibleTimeStart) &&
           std::isfinite(viewport.visibleTimeEnd) &&
           std::isfinite(viewport.horizontalOffsetRatio) &&
           // 倍率严格为正且有界，防止非法输入污染播放时间外推。
           std::isfinite(viewport.playbackRate) &&
           viewport.playbackRate > 0.0 && viewport.playbackRate <= 10.0 &&
           std::isfinite(viewport.sampledAt) && viewport.sampledAt >= 0.0 &&
           std::abs(viewport.playbackTime) <= MAX_TIME_MAGNITUDE &&
           std::abs(viewport.visualTime) <= MAX_TIME_MAGNITUDE &&
           std::abs(visibleMinimum) <= MAX_TIME_MAGNITUDE &&
           std::abs(visibleMaximum) <= MAX_TIME_MAGNITUDE &&
           visibleMaximum - visibleMinimum <= MAX_VISIBLE_SPAN &&
           std::abs(viewport.horizontalOffsetRatio) <= MAX_OFFSET_RATIO;
}

/// @brief 检查聊天附件的编码签名及会话负载预算。
/// @param image 完整的压缩字节，不含外部资源地址或文件名。
/// @param maxOperationBytes 协作者的单帧负载限制。
/// @return 长度与签名均合法时返回 true。
/// @note 网络层只检查固定头和长度；完整图片解码由低频后台任务执行。
[[nodiscard]] bool isChatImageValid(std::span<const std::uint8_t> image,
                                    std::size_t maxOperationBytes)
{
    // 使用原负载预算，保证图片也服从房间更严格的配置。
    if ( image.size() > MAX_COLLABORATION_CHAT_IMAGE_BYTES ||
         !isOperationSizeValid(image.size(), maxOperationBytes) ) {
        return false;
    }
    // 探测只查看受支持格式的标准前缀，整个消息无需逐字节扫描。
    // 允许空标题的图片消息也必须命中签名，防止空帧被识别为有效聊天。
    // 图片长度由完整帧的正文长度推导，前缀之后仍有编码体才有效。
    // 底层转发不把媒体识别为文件路径或请求其他资源，所有字节来自当前房间。
    // GIF 的两个历史签名都有效，PNG 与 JPEG 沿用各自固定魔数。
    // 像素尺寸与动画帧的解压上限由接收客户端后台解码阶段进一步校验。
    constexpr std::array<std::uint8_t, 8> png{ 0x89U, 'P',   'N',   'G',
                                               0x0DU, 0x0AU, 0x1AU, 0x0AU };
    constexpr std::array<std::uint8_t, 3> jpeg{ 0xFFU, 0xD8U, 0xFFU };
    constexpr std::array<std::uint8_t, 6> gif87{ 'G', 'I', 'F', '8', '7', 'a' };
    constexpr std::array<std::uint8_t, 6> gif89{ 'G', 'I', 'F', '8', '9', 'a' };
    const auto startsWith = [image](const auto& signature) {
        return image.size() > signature.size() &&
               std::equal(signature.begin(), signature.end(), image.begin());
    };
    return startsWith(png) || startsWith(jpeg) || startsWith(gif87) ||
           startsWith(gif89);
}

/// @brief 校验单行聊天文本的 UTF-8、控制字符和长度边界。
/// @param text 待进入协议的聊天正文。
/// @return 文本非空、含可见内容且每个 UTF-8 序列合法时返回 true。
/// @note 不执行 Unicode 归一化，线协议保留用户输入的合法字节序列。
/// @warning 扫描复杂度与受上限约束的文本字节数线性相关。
[[nodiscard]] bool isChatTextValid(std::string_view text)
{
    // 空消息和超过 uint16_t/产品限制的消息在扫描前直接拒绝。
    if ( text.empty() || text.size() > MAX_COLLABORATION_CHAT_MESSAGE_BYTES ) {
        return false;
    }

    // 纯 ASCII 空格不算可见内容，合法非 ASCII 序列则视为可见。
    bool        hasVisibleContent = false;
    std::size_t offset            = 0;
    auto        isContinuation    = [](std::uint8_t value) {
        // UTF-8 延续字节固定落在 10xxxxxx 范围。
        return value >= 0x80U && value <= 0xBFU;
    };
    // 按 Unicode 标量序列逐段前进，任何非法首字节立即拒绝整条消息。
    while ( offset < text.size() ) {
        const auto first = static_cast<std::uint8_t>(text[offset]);
        if ( first <= 0x7FU ) {
            // C0 控制字符和 DEL 禁止进入单行聊天协议。
            if ( first < 0x20U || first == 0x7FU ) return false;
            // ASCII 空格允许用于排版，但不能单独构成消息内容。
            hasVisibleContent = hasVisibleContent || first != 0x20U;
            ++offset;
            continue;
        }

        // 首字节范围同时排除过长编码的 C0/C1 和超出 Unicode 的 F5-FF。
        std::size_t sequenceBytes = 0;
        if ( first >= 0xC2U && first <= 0xDFU ) {
            sequenceBytes = 2;
        } else if ( first >= 0xE0U && first <= 0xEFU ) {
            sequenceBytes = 3;
        } else if ( first >= 0xF0U && first <= 0xF4U ) {
            sequenceBytes = 4;
        } else {
            return false;
        }
        // 剩余字节不足完整序列时拒绝截断文本。
        if ( text.size() - offset < sequenceBytes ) return false;

        // 第二字节承担过长编码、代理项和 Unicode 上界的附加限制。
        const auto second = static_cast<std::uint8_t>(text[offset + 1U]);
        if ( !isContinuation(second) || (first == 0xE0U && second < 0xA0U) ||
             (first == 0xEDU && second > 0x9FU) ||
             (first == 0xF0U && second < 0x90U) ||
             (first == 0xF4U && second > 0x8FU) ) {
            return false;
        }
        // 第三、第四字节只需满足标准延续字节范围。
        for ( std::size_t index = 2U; index < sequenceBytes; ++index ) {
            if ( !isContinuation(
                     static_cast<std::uint8_t>(text[offset + index])) ) {
                return false;
            }
        }
        // 任意合法非 ASCII 标量均视为可见内容。
        hasVisibleContent = true;
        offset += sequenceBytes;
    }
    // 全空格 ASCII 文本即使编码合法也不允许发送。
    return hasVisibleContent;
}
}  // namespace

/// @brief 将类型安全协作消息编码为固定头和小端正文。
/// @param message 待编码的消息变体。
/// @param maxOperationBytes 操作及资源负载的运行时上限。
/// @return 成功时返回完整帧，字段非法时返回精确协议错误。
/// @warning 协作发送热路径；允许构造单帧缓冲，禁止文件 I/O、等待和异常。
std::expected<ByteBuffer, ProtocolError> encodeCollaborationMessage(
    const CollaborationMessage& message, std::size_t maxOperationBytes)
{
    // 先独立构造正文并确定消息类型，验证失败不会产生部分帧头。
    ByteBuffer               body;
    CollaborationMessageKind kind{};

    if ( const auto* request = std::get_if<EditRequest>(&message) ) {
        // 编辑请求在线协议入口再次规范化持久参与者与本次会话身份。
        const auto participantId =
            Config::normalizeCollaborationStableId(request->participantId);
        const auto sessionId =
            Config::normalizeCollaborationStableId(request->sessionId);
        if ( participantId.empty() || sessionId.empty() ||
             request->clientSequence == 0 ) {
            // 身份或序号无效时不允许产生可进入房主排序器的请求。
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        // 可变操作负载必须同时满足配置上限和 uint32_t 表示范围。
        if ( !isOperationSizeValid(request->payload.size(),
                                   maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        kind = CollaborationMessageKind::EditRequest;
        // 固定字段 32+32+8+4 字节，再加操作负载。
        body.reserve(76U + request->payload.size());
        appendStableIdentity(body, participantId);
        appendStableIdentity(body, sessionId);
        appendUint64(body, request->clientSequence);
        // payload 作为不透明文档操作字节，协议层不解析内部格式。
        appendPayload(body, request->payload);
    } else if ( const auto* committed =
                    std::get_if<CommittedOperation>(&message) ) {
        // 已提交操作额外携带房主分配的全局 revision。
        const auto participantId =
            Config::normalizeCollaborationStableId(committed->participantId);
        const auto sessionId =
            Config::normalizeCollaborationStableId(committed->sessionId);
        if ( participantId.empty() || sessionId.empty() ||
             committed->revision == 0 || committed->clientSequence == 0 ) {
            // 修订和客户端序号均从一开始，零值不能参与去重或排序。
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        if ( !isOperationSizeValid(committed->payload.size(),
                                   maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        kind = CollaborationMessageKind::CommittedOperation;
        // 固定字段比 EditRequest 多一个八字节 revision。
        body.reserve(84U + committed->payload.size());
        appendUint64(body, committed->revision);
        // 身份字段紧跟 revision，便于接收端建立操作来源和幂等键。
        appendStableIdentity(body, participantId);
        appendStableIdentity(body, sessionId);
        appendUint64(body, committed->clientSequence);
        appendPayload(body, committed->payload);
        // 房主补偿修订携带原始动作身份，供在线成员同步本地历史。
        // 显式 presence 字节保持普通提交与补偿提交同一消息类型，接收端
        // 不需要根据发送者名称或 payload 内容猜测操作语义。
        // 协议版本已提升，旧客户端不会把新增尾字段误当有效旧帧。
        body.push_back(committed->historyCorrection ? 1U : 0U);
        if ( const auto& correction = committed->historyCorrection ) {
            const auto originalParticipantId =
                Config::normalizeCollaborationStableId(
                    correction->participantId);
            const auto originalSessionId =
                Config::normalizeCollaborationStableId(correction->sessionId);
            if ( originalParticipantId.empty() || originalSessionId.empty() ||
                 correction->clientSequence == 0 ) {
                // 原身份不合法时整个权威提交都不能编码，避免两端历史分歧。
                return std::unexpected(ProtocolError::InvalidStableIdentity);
            }
            // 顺序固定为参与者、连接会话、客户端序号与恢复方向。
            appendStableIdentity(body, originalParticipantId);
            appendStableIdentity(body, originalSessionId);
            appendUint64(body, correction->clientSequence);
            body.push_back(correction->redo ? 1U : 0U);
        }
    } else if ( const auto* ack = std::get_if<RevisionAck>(&message) ) {
        // Ack 正文只含接收方已连续应用到的修订号。
        kind = CollaborationMessageKind::RevisionAck;
        appendUint64(body, ack->revision);
        // revision 的零值处理由房间状态机决定，协议保持固定宽度透传。
    } else if ( const auto* resync = std::get_if<ResyncRequest>(&message) ) {
        // 重同步请求指定希望开始补发的第一条修订号。
        kind = CollaborationMessageKind::ResyncRequest;
        appendUint64(body, resync->fromRevision);
        // fromRevision 可表达从初始状态开始重建，不在协议层强制非零。
    } else if ( const auto* identity =
                    std::get_if<ParticipantIdentity>(&message) ) {
        // Creator 使用展示身份规范，参与者与会话使用固定稳定标识规范。
        const auto creator =
            Config::normalizeCreatorIdentity(identity->creator);
        const auto participantId =
            Config::normalizeCollaborationStableId(identity->participantId);
        const auto sessionId =
            Config::normalizeCollaborationStableId(identity->sessionId);
        if ( identity->peerId == 0 || participantId.empty() ||
             sessionId.empty() ) {
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        if ( creator.empty() ) {
            // 展示身份无效与稳定身份无效使用不同错误，便于调用方提示。
            return std::unexpected(ProtocolError::InvalidCreatorIdentity);
        }
        kind = CollaborationMessageKind::ParticipantIdentity;
        // Creator 有独立产品字节上限，可安全写入 16 位短字符串字段。
        body.reserve(74U + creator.size());
        appendUint64(body, identity->peerId);
        // 两个固定身份后再写变长 Creator，解码无需扫描分隔符。
        appendStableIdentity(body, participantId);
        appendStableIdentity(body, sessionId);
        appendShortString(body, creator);
    } else if ( const auto* participantLeft =
                    std::get_if<ParticipantLeft>(&message) ) {
        // peerId 零值没有可移除对象，因此按固定消息长度语义拒绝。
        if ( participantLeft->peerId == 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        kind = CollaborationMessageKind::ParticipantLeft;
        // 离开消息不携带原因，断开与主动退出由上层事件区分。
        appendUint64(body, participantLeft->peerId);
    } else if ( const auto* snapshot = std::get_if<StateSnapshot>(&message) ) {
        // 快照必须关联非零修订，并复用操作负载大小上限。
        if ( snapshot->revision == 0 ||
             !isOperationSizeValid(snapshot->payload.size(),
                                   maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        kind = CollaborationMessageKind::StateSnapshot;
        // 正文为八字节修订号、四字节长度和快照字节。
        body.reserve(12U + snapshot->payload.size());
        appendUint64(body, snapshot->revision);
        // 快照载荷内容由 BeatmapDocumentCodec 负责验证。
        appendPayload(body, snapshot->payload);
    } else if ( const auto* manifest =
                    std::get_if<ResourceManifest>(&message) ) {
        // 资源代次和清单正文都必须非空，防止覆盖为无效资源状态。
        if ( manifest->generation == 0 || manifest->payload.empty() ||
             !isOperationSizeValid(manifest->payload.size(),
                                   maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        kind = CollaborationMessageKind::ResourceManifest;
        body.reserve(12U + manifest->payload.size());
        appendUint64(body, manifest->generation);
        // 清单载荷保持不透明，资源同步层负责 JSON 及路径安全校验。
        appendPayload(body, manifest->payload);
    } else if ( const auto* request = std::get_if<ResourceRequest>(&message) ) {
        // 请求长度非零且不能超过单消息操作上限，偏移由资源层继续校验。
        if ( request->generation == 0 || request->requestedBytes == 0 ||
             request->requestedBytes > maxOperationBytes ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        kind = CollaborationMessageKind::ResourceRequest;
        // 固定 24 字节依次承载代次、资源索引、偏移与请求长度。
        body.reserve(24U);
        appendUint64(body, request->generation);
        appendUint32(body, request->resourceIndex);
        // offset 允许指向大文件任意协议块边界，资源层验证对齐。
        appendUint64(body, request->offset);
        appendUint32(body, request->requestedBytes);
    } else if ( const auto* chunk = std::get_if<ResourceChunk>(&message) ) {
        // 分块载荷必须非空，代次用于丢弃过期资源传输数据。
        if ( chunk->generation == 0 || chunk->payload.empty() ||
             !isOperationSizeValid(chunk->payload.size(), maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        kind = CollaborationMessageKind::ResourceChunk;
        // 固定定位字段后追加带 32 位长度的实际资源字节。
        body.reserve(24U + chunk->payload.size());
        appendUint64(body, chunk->generation);
        appendUint32(body, chunk->resourceIndex);
        // offset 与 payload 长度共同描述本次返回区间。
        appendUint64(body, chunk->offset);
        appendPayload(body, chunk->payload);
    } else if ( const auto* viewport =
                    std::get_if<ParticipantViewport>(&message) ) {
        // 高频视口消息在分配正文前验证身份、序号和所有浮点边界。
        if ( !isViewportStateValid(*viewport) ) {
            return std::unexpected(ProtocolError::InvalidViewportState);
        }
        kind = CollaborationMessageKind::ParticipantViewport;
        // 自协议九起视口追加播放标志、倍率与单调采样时刻，保持 73 字节。
        body.reserve(73U);
        appendUint64(body, viewport->peerId);
        appendUint64(body, viewport->sequence);
        appendDouble(body, viewport->playbackTime);
        appendDouble(body, viewport->visualTime);
        appendDouble(body, viewport->visibleTimeStart);
        appendDouble(body, viewport->visibleTimeEnd);
        // 水平偏移作为最后一个 double，固定布局便于高频解码。
        appendDouble(body, viewport->horizontalOffsetRatio);
        body.push_back(viewport->playing ? 1U : 0U);
        // 使用单字节布尔而非 C++ bool 内存布局，跨平台线格式保持确定。
        appendDouble(body, viewport->playbackRate);
        // 采样时刻对应播放位置，发送限频期间位置仍能按原时刻正确外推。
        // receivedAt 属于接收端私有时钟，不写入正文，房主转发保留原采样值。
        appendDouble(body, viewport->sampledAt);
    } else if ( const auto* follow =
                    std::get_if<ParticipantFollowState>(&message) ) {
        // 两个端点必须绑定稳定身份和加入会话，不能只传可复用路由槽位。
        // 固定身份规范化发生在分配正文前，格式错误不能形成半帧。
        // 来源的稳定身份与加入会话各占三十二字符，二者必须独立验证。
        const auto participant =
            Config::normalizeCollaborationStableId(follow->participantId);
        const auto session =
            Config::normalizeCollaborationStableId(follow->sessionId);
        // 目标可能已在传输期间退出；协议只验证字节形状，在线性由房主决定。
        // 即使路由槽位相同，新的加入会话也不能继承旧目标的授权含义。
        const auto targetParticipant =
            Config::normalizeCollaborationStableId(follow->targetParticipantId);
        const auto targetSession =
            Config::normalizeCollaborationStableId(follow->targetSessionId);
        // 取消必须使用真正的空身份，禁止携带残留目标字符串。
        // 非零目标则要求两层身份均有效，不能以单一参与者身份推断当前会话。
        const bool targetValid =
            follow->targetPeerId == 0
                ? follow->targetParticipantId.empty() &&
                      follow->targetSessionId.empty()
                : !targetParticipant.empty() && !targetSession.empty();
        // 零请求序号表示无请求的权威快照，不能附带拒绝语义。
        // 来源与目标相等可以直接判定自环，长链仍需房主查图。
        if ( follow->peerId == 0 || follow->peerId == follow->targetPeerId ||
             participant.empty() || session.empty() || !targetValid ||
             (follow->requestSequence == 0 && !follow->accepted) )
            return std::unexpected(ProtocolError::InvalidFollowState);
        kind = CollaborationMessageKind::ParticipantFollowState;
        // 固定前缀后接来源双身份；仅非零目标携带目标双身份。
        // 正文仅有取消和非零目标两种确定布局，不写任意长度身份字段。
        // 操作负载上限不作用于这些固定控制字段，避免短测试上限影响成员状态。
        body.reserve(follow->targetPeerId == 0 ? 89U : 153U);
        appendUint64(body, follow->peerId);
        appendUint64(body, follow->targetPeerId);
        appendUint64(body, follow->requestSequence);
        // 来源身份在所有方向都传输，新会话收到旧房主状态也能拒绝。
        // 房主拒绝时重建当前权威目标身份，不回显已经过期的请求目标。
        appendStableIdentity(body, participant);
        appendStableIdentity(body, session);
        // 目标为零时不编码占位身份，接收端据目标值确定剩余字段数。
        // 这也让离线清理保留明确的空目标语义，而不冒充有效加入会话。
        if ( follow->targetPeerId != 0 ) {
            appendStableIdentity(body, targetParticipant);
            appendStableIdentity(body, targetSession);
        }
        // 接受结果必须显式传输，不能根据清理后图的最终零值猜测请求结果。
        body.push_back(follow->accepted ? 1U : 0U);
    } else if ( const auto* probe =
                    std::get_if<PlaybackClockProbe>(&message) ) {
        // 时钟探测只承载有限单调时间，身份与请求匹配由 Peer 再验证。
        if ( probe->source == 0 || probe->target == 0 ||
             !std::isfinite(probe->sentAt) || probe->sentAt < 0.0 ||
             !std::isfinite(probe->receivedAt) || probe->receivedAt < 0.0 ||
             !std::isfinite(probe->repliedAt) || probe->repliedAt < 0.0 )
            return std::unexpected(ProtocolError::InvalidViewportState);
        kind = CollaborationMessageKind::PlaybackClockProbe;
        // 身份是端到端源和目标，传输头的直接发送者仍由连接提供。
        // 两跳路由必须保留这两个值，接收器据此拒绝访客伪造另一成员。
        appendUint64(body, probe->source);
        appendUint64(body, probe->target);
        body.push_back(probe->reply ? 1U : 0U);
        appendDouble(body, probe->sentAt);
        // 请求携带零值远端时间，回复再补齐；字段数量不因方向而改变。
        appendDouble(body, probe->receivedAt);
        appendDouble(body, probe->repliedAt);
        // 不附带文档或资源数据，探测消息大小始终为常量。
    } else if ( const auto* chat =
                    std::get_if<CollaborationChatMessage>(&message) ) {
        const bool hasImage = !chat->image.empty();
        const bool validText =
            (hasImage && chat->text.empty()) || isChatTextValid(chat->text);
        if ( chat->peerId == 0 || chat->sequence == 0 || !validText ||
             (hasImage && !isChatImageValid(chat->image, maxOperationBytes)) ) {
            return std::unexpected(ProtocolError::InvalidChatMessage);
        }
        // 文字专用帧的类型和正文布局保持不变。图片使用同版本新类型，
        // 原样附在短字符串之后，无需重复编码长度或引入资源 URL。
        kind = hasImage ? CollaborationMessageKind::ChatImage
                        : CollaborationMessageKind::ChatMessage;
        body.reserve(18U + chat->text.size() + chat->image.size());
        appendUint64(body, chat->peerId);
        appendUint64(body, chat->sequence);
        appendShortString(body, chat->text);
        body.insert(body.end(), chat->image.begin(), chat->image.end());
    } else if ( const auto* permissions =
                    std::get_if<ParticipantPermissions>(&message) ) {
        // 权限位掩码必须只包含当前协议定义的位。
        if ( permissions->peerId == 0 ||
             !isCollaborationPermissionMaskValid(permissions->permissions) ) {
            return std::unexpected(ProtocolError::InvalidPermissions);
        }
        kind = CollaborationMessageKind::ParticipantPermissions;
        // 正文固定为八字节 peerId 与四字节权限掩码。
        body.reserve(12U);
        appendUint64(body, permissions->peerId);
        // 掩码原样传输，合法位集合已在前置校验确认。
        appendUint32(body, permissions->permissions);
    } else {
        // variant 若未来新增类型而编码器未更新，必须显式报未知类型。
        return std::unexpected(ProtocolError::UnknownMessageKind);
    }

    // 最终正文长度仍做统一硬校验，防止新增分支遗漏自身限制。
    if ( body.size() > std::numeric_limits<std::uint32_t>::max() ) {
        return std::unexpected(ProtocolError::InvalidMessageLength);
    }

    // 头与正文一次组装到最终缓冲，预留容量避免增长时多次重分配。
    ByteBuffer output;
    output.reserve(PROTOCOL_HEADER_BYTES + body.size());
    appendUint32(output, PROTOCOL_MAGIC);
    // 固定版本紧跟魔数，接收方在读取正文前完成兼容性判断。
    appendUint16(output, COLLABORATION_PROTOCOL_VERSION);
    output.push_back(static_cast<std::uint8_t>(kind));
    // 保留字节当前必须为零，为未来兼容扩展保留明确拒绝边界。
    output.push_back(0);
    appendUint32(output, static_cast<std::uint32_t>(body.size()));
    output.insert(output.end(), body.begin(), body.end());
    // 成功结果始终包含完整 12 字节帧头和声明长度一致的正文。
    return output;
}

/// @brief 校验固定帧头并把正文解码为类型安全消息变体。
/// @param bytes 单个完整可靠有序传输帧。
/// @param maxOperationBytes 操作及资源负载的运行时上限。
/// @return 成功时返回具体消息，失败时返回精确协议错误。
/// @warning 协作接收热路径；仅处理单帧有界内存，禁止等待和文件系统访问。
std::expected<CollaborationMessage, ProtocolError> decodeCollaborationMessage(
    std::span<const std::uint8_t> bytes, std::size_t maxOperationBytes)
{
    // ByteReader 对所有字段执行剩余长度检查，不进行未对齐指针解引用。
    ByteReader    reader(bytes);
    std::uint32_t magic     = 0;
    std::uint16_t version   = 0;
    std::uint8_t  rawKind   = 0;
    std::uint8_t  reserved  = 0;
    std::uint32_t bodyBytes = 0;
    // 局部字段先零初始化，失败解析不会泄漏未定义值到错误分支。
    // 固定头任何字段截断都统一归类为 TruncatedMessage。
    if ( !reader.readUint32(magic) || !reader.readUint16(version) ||
         !reader.readUint8(rawKind) || !reader.readUint8(reserved) ||
         !reader.readUint32(bodyBytes) ) {
        return std::unexpected(ProtocolError::TruncatedMessage);
    }
    // 魔数、版本和保留字段分别报告，便于诊断对端不兼容原因。
    if ( magic != PROTOCOL_MAGIC ) {
        // 非本协议数据无需继续解释版本或正文类型。
        return std::unexpected(ProtocolError::InvalidMagic);
    }
    if ( version != COLLABORATION_PROTOCOL_VERSION ) {
        // 不兼容版本必须在任何消息级分配或规范化之前拒绝。
        return std::unexpected(ProtocolError::UnsupportedVersion);
    }
    if ( reserved != 0 ) {
        // 当前版本不定义扩展标志，非零值不能静默忽略。
        return std::unexpected(ProtocolError::InvalidReservedField);
    }
    // 可靠传输的一帧必须恰好包含声明正文，拒绝截断和尾随字节。
    if ( reader.remaining() != bodyBytes ) {
        return std::unexpected(ProtocolError::InvalidMessageLength);
    }

    // rawKind 先转枚举，未知数值在 switch 末尾统一拒绝。
    const auto kind = static_cast<CollaborationMessageKind>(rawKind);
    switch ( kind ) {
    case CollaborationMessageKind::EditRequest: {
        // 编辑请求按固定身份、会话、客户端序号、负载长度和负载顺序读取。
        EditRequest   request;
        std::uint32_t payloadBytes = 0;
        if ( !readStableIdentity(reader, request.participantId) ||
             !readStableIdentity(reader, request.sessionId) ||
             !reader.readUint64(request.clientSequence) ||
             !reader.readUint32(payloadBytes) ) {
            // 固定身份字段失败优先按身份错误报告，避免使用部分 DTO。
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        // 零客户端序号不能参与幂等去重。
        if ( request.clientSequence == 0 ) {
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        // 在按远端长度分配 ByteBuffer 前应用本地运行时上限。
        if ( !isOperationSizeValid(payloadBytes, maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        // 声明长度合法但实际字节不足属于帧截断。
        if ( !reader.readBytes(payloadBytes, request.payload) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 具体消息解析后必须耗尽正文，拒绝隐藏的扩展或拼接字段。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // 完整 DTO 按值移动进 variant，避免复制操作负载。
        return CollaborationMessage(std::move(request));
    }
    case CollaborationMessageKind::CommittedOperation: {
        // 已提交操作在编辑请求字段前额外携带全局 revision。
        CommittedOperation committed;
        std::uint32_t      payloadBytes = 0;
        if ( !reader.readUint64(committed.revision) ||
             !readStableIdentity(reader, committed.participantId) ||
             !readStableIdentity(reader, committed.sessionId) ||
             !reader.readUint64(committed.clientSequence) ||
             !reader.readUint32(payloadBytes) ) {
            // 任一固定字段截断或身份格式错误都不能产生部分提交记录。
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        // revision 与 clientSequence 都以零作为未初始化保留值。
        if ( committed.revision == 0 || committed.clientSequence == 0 ) {
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        // 校验长度上限先于 payload 分配与复制。
        if ( !isOperationSizeValid(payloadBytes, maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        // 实际帧不足声明长度时返回截断，而不是操作过大。
        if ( !reader.readBytes(payloadBytes, committed.payload) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        std::uint8_t hasHistoryCorrection = 0;
        // 即使普通操作也必须带零标记；截断的尾部不能默认解释为无补偿。
        if ( !reader.readUint8(hasHistoryCorrection) ||
             hasHistoryCorrection > 1U ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        if ( hasHistoryCorrection != 0U ) {
            // 稳定身份三元组只用来定位原作者历史，不改变外层权威来源。
            // 无标记的正常提交不消耗下列字段。
            CollaborationHistoryCorrection correction;
            std::uint8_t                   redo = 0;
            if ( !readStableIdentity(reader, correction.participantId) ||
                 !readStableIdentity(reader, correction.sessionId) ||
                 !reader.readUint64(correction.clientSequence) ||
                 !reader.readUint8(redo) || correction.clientSequence == 0 ||
                 redo > 1U ) {
                // 方向只接受 0/1；任何半字段都视为无效修订。
                return std::unexpected(ProtocolError::InvalidStableIdentity);
            }
            // 验证全部字段后才向上层暴露可选补偿信息。
            correction.redo             = redo != 0U;
            committed.historyCorrection = std::move(correction);
        }
        // 提交消息没有可选尾随字段，剩余字节必须为零。
        // 对额外尾部保守拒绝，避免未来协议扩展被当前实现静默吞掉。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // payload 所有权随 DTO 一并移动到消息变体。
        return CollaborationMessage(std::move(committed));
    }
    case CollaborationMessageKind::RevisionAck: {
        // Ack 正文固定八字节，不含身份或可变负载。
        RevisionAck ack;
        if ( !reader.readUint64(ack.revision) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 固定消息必须精确八字节，额外内容按长度错误拒绝。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // Ack 是固定大小值类型，无需移动动态资源。
        return CollaborationMessage(ack);
    }
    case CollaborationMessageKind::ResyncRequest: {
        // 重同步起点允许由上层解释零值语义，协议层只验证固定宽度。
        ResyncRequest resync;
        if ( !reader.readUint64(resync.fromRevision) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 不接受未定义的扩展字段，保证版本一布局唯一。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // 重同步请求按值返回，由房间层决定补发或快照策略。
        return CollaborationMessage(resync);
    }
    case CollaborationMessageKind::ParticipantIdentity: {
        // 身份消息先读取 peerId、两个固定 ID，再读取 Creator 字节长度。
        ParticipantIdentity identity;
        std::uint16_t       creatorBytes = 0;
        if ( !reader.readUint64(identity.peerId) ||
             !readStableIdentity(reader, identity.participantId) ||
             !readStableIdentity(reader, identity.sessionId) ||
             !reader.readUint16(creatorBytes) ) {
            // 固定身份解析失败使用 InvalidStableIdentity，与 Creator 错误区分。
            return std::unexpected(ProtocolError::InvalidStableIdentity);
        }
        // Creator 长度在字符串分配前应用产品上限，peerId 零值也拒绝。
        if ( identity.peerId == 0 || creatorBytes == 0 ||
             creatorBytes > Config::MAX_CREATOR_IDENTITY_BYTES ) {
            return std::unexpected(ProtocolError::InvalidCreatorIdentity);
        }
        // 长度字段合法但正文不足属于截断帧。
        if ( !reader.readString(creatorBytes, identity.creator) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 规范化负责 UTF-8 与展示身份内容约束，并产生统一形式。
        identity.creator = Config::normalizeCreatorIdentity(identity.creator);
        if ( identity.creator.empty() ) {
            return std::unexpected(ProtocolError::InvalidCreatorIdentity);
        }
        // Creator 后不允许附加版本一未定义字段。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // 三个字符串均已独立拥有，可安全移动出 reader 输入生命周期。
        return CollaborationMessage(std::move(identity));
    }
    case CollaborationMessageKind::ParticipantLeft: {
        // 离开通知只携带待移除的非零 peerId。
        ParticipantLeft participantLeft;
        if ( !reader.readUint64(participantLeft.peerId) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 零身份和任意尾随字节都违反固定消息布局。
        if ( participantLeft.peerId == 0 || reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // 合法离开通知只表达身份，不包含需要转移的所有权。
        return CollaborationMessage(participantLeft);
    }
    case CollaborationMessageKind::StateSnapshot: {
        // 快照正文为非零 revision、32 位 payload 长度和完整文档字节。
        StateSnapshot snapshot;
        std::uint32_t payloadBytes = 0;
        if ( !reader.readUint64(snapshot.revision) ||
             !reader.readUint32(payloadBytes) ) {
            // 固定前缀不足时没有足够信息判定负载上限。
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // revision 零或负载超过上限都不能进入文档替换路径。
        if ( snapshot.revision == 0 ||
             !isOperationSizeValid(payloadBytes, maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        // 按已验证长度复制快照，短读明确报告 TruncatedMessage。
        if ( !reader.readBytes(payloadBytes, snapshot.payload) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 快照 payload 必须占据正文全部剩余字节。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // 大型 payload 通过移动转交状态机。
        return CollaborationMessage(std::move(snapshot));
    }
    case CollaborationMessageKind::ResourceManifest: {
        // 清单正文包含非零资源代次和带长度 JSON/二进制载荷。
        ResourceManifest manifest;
        std::uint32_t    payloadBytes = 0;
        if ( !reader.readUint64(manifest.generation) ||
             !reader.readUint32(payloadBytes) ) {
            // 固定字段截断时尚不能信任 generation 或 payloadBytes。
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 空代次、空清单与超限清单统一阻止资源状态切换。
        if ( manifest.generation == 0 || payloadBytes == 0 ||
             !isOperationSizeValid(payloadBytes, maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        // 只有通过上限检查后才分配并读取清单内容。
        if ( !reader.readBytes(payloadBytes, manifest.payload) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 版本一清单帧不允许尾随第二份载荷。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // 载荷按值移动给资源同步器。
        return CollaborationMessage(std::move(manifest));
    }
    case CollaborationMessageKind::ResourceRequest: {
        // 资源请求使用全固定宽度字段，不携带可变 payload。
        ResourceRequest request;
        // 字段顺序与编码端保持代次、索引、偏移、请求长度一致。
        if ( !reader.readUint64(request.generation) ||
             !reader.readUint32(request.resourceIndex) ||
             !reader.readUint64(request.offset) ||
             !reader.readUint32(request.requestedBytes) ) {
            // 任一字段不足都表示可靠传输帧被截断。
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 代次和请求长度必须非零，长度还受当前房间策略上限约束。
        if ( request.generation == 0 || request.requestedBytes == 0 ||
             request.requestedBytes > maxOperationBytes ) {
            // 使用 OperationTooLarge 统一表达零长度和超限资源请求。
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        // 固定 24 字节正文之外不接受任何尾随内容。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // DTO 不持有动态载荷，可直接按值放入变体。
        return CollaborationMessage(request);
    }
    case CollaborationMessageKind::ResourceChunk: {
        // 资源分块在固定定位字段后携带带长度的密文或资源字节。
        ResourceChunk chunk;
        std::uint32_t payloadBytes = 0;
        if ( !reader.readUint64(chunk.generation) ||
             !reader.readUint32(chunk.resourceIndex) ||
             !reader.readUint64(chunk.offset) ||
             !reader.readUint32(payloadBytes) ) {
            // 固定前缀不足时不能安全计算或读取 payload。
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 资源代次和分块均不可为空，大小校验先于缓冲分配。
        if ( chunk.generation == 0 || payloadBytes == 0 ||
             !isOperationSizeValid(payloadBytes, maxOperationBytes) ) {
            return std::unexpected(ProtocolError::OperationTooLarge);
        }
        // 声明载荷未完整到达时返回截断错误。
        if ( !reader.readBytes(payloadBytes, chunk.payload) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 分块帧必须恰好消费全部正文，偏移连续性由资源状态机检查。
        if ( reader.remaining() != 0 ) {
            return std::unexpected(ProtocolError::InvalidMessageLength);
        }
        // payload 通过移动避免一次额外大块复制。
        return CollaborationMessage(std::move(chunk));
    }
    case CollaborationMessageKind::ParticipantViewport: {
        // 播放标志独立读取，拒绝除零和一以外的位模式。
        ParticipantViewport viewport;
        std::uint8_t        playing = 0;
        if ( !reader.readUint64(viewport.peerId) ||
             !reader.readUint64(viewport.sequence) ||
             !reader.readDouble(viewport.playbackTime) ||
             !reader.readDouble(viewport.visualTime) ||
             !reader.readDouble(viewport.visibleTimeStart) ||
             !reader.readDouble(viewport.visibleTimeEnd) ||
             !reader.readDouble(viewport.horizontalOffsetRatio) ||
             !reader.readUint8(playing) ||
             !reader.readDouble(viewport.playbackRate) ||
             !reader.readDouble(viewport.sampledAt) ) {
            // 任一浮点位模式不足都属于截断，而非数值范围错误。
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 固定正文必须耗尽，随后统一检查有限性、跨度和幅度边界。
        viewport.playing = playing == 1U;
        // 非零位模式不能任意转换为 true，必须显式拒绝未定义布尔值。
        // 时间样本与播放位置一起验证，确保后续外推不会产生 NaN。
        if ( playing > 1U || reader.remaining() != 0 ||
             !isViewportStateValid(viewport) ) {
            // 尾随字段和非法数值都不能进入高频远端视口表。
            return std::unexpected(ProtocolError::InvalidViewportState);
        }
        // 验证后的轻量视口对象按值进入消息变体。
        return CollaborationMessage(viewport);
    }
    case CollaborationMessageKind::ParticipantFollowState: {
        ParticipantFollowState follow;
        std::uint8_t           accepted = 0;
        // 固定来源身份先读完，目标零明确表示没有任何目标身份字段。
        if ( !reader.readUint64(follow.peerId) ||
             !reader.readUint64(follow.targetPeerId) ||
             !reader.readUint64(follow.requestSequence) ||
             !readStableIdentity(reader, follow.participantId) ||
             !readStableIdentity(reader, follow.sessionId) )
            return std::unexpected(ProtocolError::TruncatedMessage);
        // 固定来源字段已完整，只有目标非零才继续读取两层目标身份。
        // 取消帧若塞入额外目标身份，会在最终尾随字节检查中失败。
        if ( follow.targetPeerId != 0 &&
             (!readStableIdentity(reader, follow.targetParticipantId) ||
              !readStableIdentity(reader, follow.targetSessionId)) )
            return std::unexpected(ProtocolError::TruncatedMessage);
        // 接受结果使用明确的一字节零或一，不能依赖 C++ bool 内存表示。
        // 完整确认身份必须与结果一并到达，短读不能触发本地恢复意图更新。
        if ( !reader.readUint8(accepted) )
            return std::unexpected(ProtocolError::TruncatedMessage);
        // 固定身份读取器校验字节形状，具体在线会话仍由 Peer 比对。
        // 快照不能表达请求失败；明确拒绝必须携带非零请求序号。
        if ( reader.remaining() != 0 || follow.peerId == 0 ||
             follow.peerId == follow.targetPeerId || accepted > 1U ||
             (follow.requestSequence == 0 && accepted == 0U) )
            return std::unexpected(ProtocolError::InvalidFollowState);
        // 结果原样交给 Peer，匹配请求时立即保存完整身份快照。
        // 后续成员离开可以清理图，但不能把已接受结果重新解释为明确取消。
        follow.accepted = accepted == 1U;
        return CollaborationMessage(std::move(follow));
    }
    case CollaborationMessageKind::PlaybackClockProbe: {
        // 路由消息没有任意长度负载，未知或额外字节必须在本入口拒绝。
        // 原发送时刻按 double 位模式回传，用于匹配尚未完成的请求。
        // 探测不计入操作 payload 上限，但必须遵守固定长度和数值约束。
        // 时钟可处于不同启动纪元，因此只检查有限与非负，不限制相对偏移。
        PlaybackClockProbe probe;
        std::uint8_t       reply = 0;
        // 四十一个固定字节不允许尾随内容，避免不同版本误解字段。
        if ( !reader.readUint64(probe.source) ||
             !reader.readUint64(probe.target) || !reader.readUint8(reply) ||
             !reader.readDouble(probe.sentAt) ||
             !reader.readDouble(probe.receivedAt) ||
             !reader.readDouble(probe.repliedAt) )
            return std::unexpected(ProtocolError::TruncatedMessage);
        if ( reader.remaining() != 0 || reply > 1U || probe.source == 0 ||
             probe.target == 0 || !std::isfinite(probe.sentAt) ||
             probe.sentAt < 0.0 || !std::isfinite(probe.receivedAt) ||
             probe.receivedAt < 0.0 || !std::isfinite(probe.repliedAt) ||
             probe.repliedAt < 0.0 )
            return std::unexpected(ProtocolError::InvalidViewportState);
        // 不同设备使用各自启动纪元，解码器不直接比较两端绝对时间。
        // 倒序和超时要等当前请求配对完成后再由四时间估计判断。
        probe.reply = reply == 1U;
        // 是否为当前未完成请求由 Peer 判定，编解码器不保存会话状态。
        return CollaborationMessage(probe);
    }
    case CollaborationMessageKind::ChatMessage:
    case CollaborationMessageKind::ChatImage: {
        // 两类消息共用前缀；旧文字帧必须准确耗尽正文。
        // 正文是声明的完整帧范围。未消耗部分必须要么为空，要么构成整张有界图像。
        // 采用并行消息类型而非给旧文字帧追加字段，旧版的剩余长度校验仍成立。
        // 旧端跳过不认识的类型后保持连接，可继续处理同一房间后续文字和文档消息。
        // 新端先按实际类型决定是否允许空说明，再验证传输身份字段。
        const bool hasImage = kind == CollaborationMessageKind::ChatImage;
        CollaborationChatMessage chat;
        std::uint16_t            textBytes = 0;
        if ( !reader.readUint64(chat.peerId) ||
             !reader.readUint64(chat.sequence) ||
             !reader.readUint16(textBytes) ) {
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        if ( chat.peerId == 0 || chat.sequence == 0 ||
             (!hasImage && textBytes == 0) ||
             textBytes > MAX_COLLABORATION_CHAT_MESSAGE_BYTES ||
             !reader.readString(textBytes, chat.text) ||
             (!chat.text.empty() && !isChatTextValid(chat.text)) ) {
            // 空文字仅对图片有效，非空说明沿用单行 UTF-8 限制。
            return std::unexpected(ProtocolError::InvalidChatMessage);
        }
        const auto imageBytes = reader.remaining();
        if ( hasImage ) {
            // 先验证相同的类型和大小限制，再从原始帧复制图片。
            if ( !isChatImageValid(bytes.last(imageBytes), maxOperationBytes) ||
                 !reader.readBytes(imageBytes, chat.image) ) {
                return std::unexpected(ProtocolError::InvalidChatMessage);
            }
        } else if ( imageBytes != 0 ) {
            return std::unexpected(ProtocolError::InvalidChatMessage);
        }
        return CollaborationMessage(std::move(chat));
    }
    case CollaborationMessageKind::ParticipantPermissions: {
        // 权限消息固定携带目标 peerId 和 32 位权限掩码。
        ParticipantPermissions permissions;
        if ( !reader.readUint64(permissions.peerId) ||
             !reader.readUint32(permissions.permissions) ) {
            // 固定 12 字节不足时报告帧截断。
            return std::unexpected(ProtocolError::TruncatedMessage);
        }
        // 不允许尾随内容、零 peerId 或协议未定义的权限位。
        if ( reader.remaining() != 0 || permissions.peerId == 0 ||
             !isCollaborationPermissionMaskValid(permissions.permissions) ) {
            // 未知权限位不允许向后猜测，必须由协议版本升级承载。
            return std::unexpected(ProtocolError::InvalidPermissions);
        }
        // 验证后的固定大小 DTO 直接按值返回。
        return CollaborationMessage(permissions);
    }
    }
    // rawKind 未匹配任何当前枚举项时显式拒绝，不能猜测正文布局。
    return std::unexpected(ProtocolError::UnknownMessageKind);
}
}  // namespace MMM::Network::Collaboration
