#include "VoiceInput.h"

#include "config/Utf8Path.h"

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_init.h>
#include <mbedtls/base64.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <system_error>
#include <utility>

/// @file VoiceInput.cpp
/// @brief 分离麦克风采集与聊天文件附件读取。
/// @details 录音对象只在 UI 线程使用，底层音频流由 SDL 拥有并负责采集。
/// 文件附件由请求工作线程显式读取，避免聊天窗口的常态绘制触及磁盘或设备。
/// 两种输入都在请求前转换过一次，不进行文件转码或向编辑器工程写入产物。
namespace MMM::UI::Agent
{
namespace
{
/// @brief 十六位单声道，每秒两倍采样率字节。
/// 转写使用固定采样格式，使录音文件头与设备本身采样率无关。
/// 设备到目标格式的转换由 SDL 流提供。
constexpr int RATE = 16000;
/// @brief 防止未停止的录音占满内存，也限制远端转写成本。
constexpr int SECONDS = 60;
/// @brief 预留 Base64、工具、文本和供应商封装开销。
/// 此限制按已选择的全部原始文件合计计算，不按单个文件独立限制。
/// Base64 由库负责扩展，转换后的内容只用于本次请求。
constexpr std::size_t MAX_MEDIA = 12 * 1024 * 1024;

/// @brief WAV 的整数始终按小端写，避免依赖宿主字节序与结构对齐。
/// @param bytes 已包含前序字段的输出缓冲。
/// @param value 待写的整数，已由调用方限制在对应字段的范围内。
/// @param width 字段字节数，WAV 中仅传 2 或 4。
void little(std::string& bytes, std::uint32_t value, unsigned width)
{
    for ( unsigned i = 0; i < width; ++i )
        bytes.push_back(static_cast<char>(value >> (8 * i)));
}
/// @brief Base64 编码后不保留终止符，供不同供应商适配器使用。
/// @param msg 模型请求的单条消息，附件仅在编码成功后追加。
/// @param mime 已判定的媒体类型。
/// @param bytes 待编码的原始内容，由本次请求持有。
/// @return 完整编码并写入 JSON 时返回 true，失败不增加不完整附件。
bool encode(nlohmann::json& msg, std::string_view mime, std::string_view bytes)
{
    // 向上取整为每组三字节四字符，并为库写入的结尾零预留一字节。
    std::string encoded((bytes.size() + 2) / 3 * 4 + 1, '\0');
    std::size_t count = 0;
    if ( mbedtls_base64_encode(
             reinterpret_cast<unsigned char*>(encoded.data()),
             encoded.size(),
             &count,
             reinterpret_cast<const unsigned char*>(bytes.data()),
             bytes.size()) != 0 )
        return false;
    // 输出只按库返回的长度写入，适配器不需要传递 C 字符串哨兵。
    encoded.resize(count);
    msg["attachments"].push_back(
        { { "mime", mime }, { "data", std::move(encoded) } });
    return true;
}
/// @brief 按内容检查支持的容器，避免把改名的文本或未知文件上传。
/// @param data 已经读入内存、受本轮大小预算限制的完整输入。
/// @return 媒体类型；头部不足或未知时返回空。
/// 这里仅判定传输的媒体类型，不进行轨道解码；如需支持新的容器须同步
/// 核对各提供方接受的类型及 MIME 映射，不能只修改文件选择器的名称。
std::string_view mediaType(std::string_view data)
{
    if ( data.starts_with("\x89PNG\r\n\x1a\n") ) return "image/png";
    if ( data.starts_with("\xff\xd8\xff") ) return "image/jpeg";
    if ( data.starts_with("GIF87a") || data.starts_with("GIF89a") )
        return "image/gif";
    if ( data.size() >= 12 && data.starts_with("RIFF") &&
         data.substr(8, 4) == "WEBP" )
        return "image/webp";
    // RIFF 前缀也用于 WebP 和 AVI；文件类型位于长度字段之后。
    // 这里只负责选择请求的媒体类型，解码能力由所选模型决定。
    if ( data.size() >= 12 && data.starts_with("RIFF") &&
         data.substr(8, 4) == "WAVE" )
        return "audio/wav";
    if ( data.starts_with("fLaC") ) return "audio/flac";
    // Ogg 也可能封装视频；只接受首包明确标识的音频流。
    // 页头末尾给出分段表长度，不能假设首包始终从第 28 字节开始。
    if ( data.size() >= 28 && data.starts_with("OggS") ) {
        const auto start = 27u + static_cast<unsigned char>(data[26]);
        if ( start >= data.size() ) return {};
        const auto codec = data.substr(start);
        if ( codec.starts_with("OpusHead") || codec.starts_with("vorbis") )
            return "audio/ogg";
        return {};
    }
    // 有些 MP3 从 ID3 标签开始，另一些直接以音频帧开头。
    // ADTS 和 MPEG 都用连续的置位位作同步字，需检查层号消除歧义。
    if ( data.starts_with("ID3") ) return "audio/mp3";
    if ( data.size() >= 4 && static_cast<unsigned char>(data[0]) == 255 ) {
        const auto next = static_cast<unsigned char>(data[1]);
        if ( (next & 0xf6) == 0xf0 ) return "audio/aac";
        if ( (next & 0xe6) == 0xe2 && (next & 0x18) != 8 ) return "audio/mp3";
    }
    // 这类容器的前四个字节记录 ftyp box 长度，长度之后才是 type 和主品牌。
    // 媒体作用由头部声明判定，读取固定偏移前必须确认完整的判定字段都存在。
    // M4A 与视频 MP4 都使用 ISO BMFF 的 ftyp。只在主品牌明确为 M4A 时
    // 走音频请求，避免仅按扩展名把视频误路由至音频适配器。
    // QuickTime 仍由自己的主品牌判定，其他已有 MP4 路由保持不变。
    if ( data.size() >= 12 && data.substr(4, 4) == "ftyp" ) {
        const auto brand = data.substr(8, 4);
        if ( brand == "M4A " ) return "audio/m4a";
        return brand == "qt  " ? "video/quicktime" : "video/mp4";
    }
    // WebM 只检查容器，现有入口按视频处理，不拆解内部轨道。
    // 不把 WebM 音频推测成另一种音频 MIME，直到宿主支持检查轨道。
    // 其他未知格式交给调用者报告失败，不以任意的二进制类型发往网络。
    if ( data.starts_with("\x1a\x45\xdf\xa3") ) return "video/webm";
    return {};
}
}  // namespace

/// @brief 未提交的音频永远不落盘。
/// 析构时只关闭流并丢弃数据。即使异常退出设置页面也不会自动发送语音。
VoiceInput::~VoiceInput()
{
    stop(true);
}

/// @brief 与播放引擎分别持有 SDL 音频子系统的引用，不关闭正在播放的设备。
/// @return 成功打开默认录音设备和实际开始采集后才返回 true。
/// @warning 仅显式点击录音触发设备打开，禁止在帧更新或初始化时尝试采集。
bool VoiceInput::start()
{
    if ( m_stream || !SDL_InitSubSystem(SDL_INIT_AUDIO) ) return false;
    const SDL_AudioSpec spec{ SDL_AUDIO_S16LE, 1, RATE };
    m_stream = SDL_OpenAudioDeviceStream(
        SDL_AUDIO_DEVICE_DEFAULT_RECORDING, &spec, nullptr, nullptr);
    if ( !m_stream ) {
        // 初始化已取得对应引用，设备打开失败也得配对释放。
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return false;
    }
    // SDL 创建一体化流后仍处于暂停。启动失败与普通取消共用清理路径。
    if ( !SDL_ResumeAudioStreamDevice(m_stream) ) {
        stop(true);
        return false;
    }
    m_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(SECONDS);
    return true;
}

/// @brief 到期由宿主取消，避免隐式发送隐藏期间的录音。
/// @warning 随应用帧执行时只比较单调时钟，禁止复制样本或查询输出设备。
bool VoiceInput::expired() const
{
    return m_stream && std::chrono::steady_clock::now() >= m_deadline;
}

/// @brief 一次读走已采集的 PCM，录音为空或设备失败时不提交转写。
/// @param discard 为 true 时不读取帧，直接释放采集设备。
/// @return 含 RIFF/WAVE 文件头的内存音频。没有采样、读取失败及取消均返回空。
/// @warning 用户停止、窗口关闭或退出时才销毁音频流；不在常态绘制中回收。
std::string VoiceInput::stop(bool discard)
{
    // 先从对象取走句柄，使销毁后的重复关闭可以安全返回。
    auto* stream = std::exchange(m_stream, nullptr);
    if ( !stream ) return {};
    std::string data;
    if ( !discard ) {
        // 设备采样异步进队，读取上限独立于 UI 定时检查。
        data.resize(SECONDS * RATE * 2);
        int count = SDL_GetAudioStreamData(
            stream, data.data(), static_cast<int>(data.size()));
        data.resize(count > 0 ? count : 0);
    }
    SDL_DestroyAudioStream(stream);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    if ( data.empty() ) return {};
    // 标准 PCM 头，长度按实际取回的样本计算，不把预分配尾部发给服务。
    std::string wav = "RIFF";
    little(wav, 36 + data.size(), 4);
    wav += "WAVEfmt ";
    little(wav, 16, 4);
    little(wav, 1, 2);
    little(wav, 1, 2);
    little(wav, RATE, 4);
    little(wav, RATE * 2, 4);
    little(wav, 2, 2);
    little(wav, 16, 2);
    wav += "data";
    little(wav, data.size(), 4);
    wav += data;
    return wav;
}

/// @brief 仅处理已选媒体；任一文件失败则整轮不发送。
/// @param message 当前要发出的消息，仅请求工作线程可修改。
/// @param paths 用户加入草稿的 UTF-8 本机路径，不传递到提供方。
/// @param audio 麦克风转写的内存 WAV；有语音时无需访问任何路径。
/// @return 空文本表示成功，其他文本供界面报告失败。调用方丢弃整个请求，
/// 不将已经准备好的部分附件降级发送。
/// @warning 仅工作线程调用，读取磁盘及 Base64 转换不适合渲染线程。
std::string attach(nlohmann::json&                 message,
                   const std::vector<std::string>& paths,
                   const std::string&              audio)
{
    if ( !audio.empty() )
        return encode(message, "audio/wav", audio) ? "" : "录音编码失败";
    // 先扣除原始文件预算再分配缓冲，避免个别附件消耗整轮之外的内存。
    auto remaining = MAX_MEDIA;
    for ( const auto& name : paths ) {
        const auto      file = Config::utf8ToPath(name);
        std::error_code ec;
        // 排除非常规文件以避免阻塞式设备读取；按真实读取长度再次确认。
        if ( !std::filesystem::is_regular_file(file, ec) ) return "附件不可用";
        const auto size = std::filesystem::file_size(file, ec);
        if ( ec || !size || size > remaining )
            return "附件为空或总量超过 12 MiB";
        remaining -= size;
        std::string   data(size, '\0');
        std::ifstream input(file, std::ios::binary);
        if ( !input.read(data.data(), size) ) return "附件读取失败";
        // 选择器的后缀仅用于展示过滤。实际请求类型取决于文件内容。
        const auto mime = mediaType(data);
        if ( mime.empty() || !encode(message, mime, data) )
            return "请选择支持的图片、音频或视频";
    }
    return {};
}
}  // namespace MMM::UI::Agent
