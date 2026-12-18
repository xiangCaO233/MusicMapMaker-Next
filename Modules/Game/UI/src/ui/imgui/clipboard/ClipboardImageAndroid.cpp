#include "ui/imgui/ClipboardImage.h"

#include <SDL3/SDL.h>
#include <jni.h>
#include <unistd.h>

#include <array>
#include <cerrno>

/// @file ClipboardImageAndroid.cpp
/// @brief Android 剪贴板在前台识别内容，在后台打开原始流。
/// @details 系统可能在两次调用之间切换剪贴板所有者或撤销临时授权。
// 读取失败只取消本次附件，不重新查询剪贴板，否则可能误发后一张图片。
// Java 接口只传 UTF-8 编码的 content URI，不能把提供者路径视作本地文件。
namespace MMM::UI
{
namespace
{
/// @brief JNI 局部引用限于一次访问，前台和后台分别通过 SDL 获取当前环境。
/// @details 剪贴板快照不持有 Activity。后台读取过程中已被取消的系统授权
/// 仅使本次附件无效，不能留下 Java 异常影响后续 SDL 调用。
struct ActivityScope {
    // SDL 管理线程附着。JNIEnv 不得缓存到后台任务或静态变量。
    JNIEnv* env =
        static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());  ///< 当前线程独占。
    jobject    activity = env ? static_cast<jobject>(SDL_GetAndroidActivity())
                              : nullptr;  ///< 本轮外壳。
    jclass     type     = activity ? env->GetObjectClass(activity)
                                   : nullptr;  ///< 取实际 Activity 类型。
    jbyteArray uri      = nullptr;  ///< 跨线程只传递副本，不传 JNI 引用。

    /// @brief 所有退出分支成对释放引用。
    ~ActivityScope()
    {
        if ( !env ) return;
        // Java 查找与分配可能留下待处理异常。先清理，再按逆序释放局部引用。
        // SDL 已经持有 Activity 的长期引用，这里仅归还当前调用的副本。
        if ( env->ExceptionCheck() ) env->ExceptionClear();
        if ( uri ) env->DeleteLocalRef(uri);
        if ( type ) env->DeleteLocalRef(type);
        if ( activity ) env->DeleteLocalRef(activity);
    }
};

/// @brief 将前台授权的图片流读到有界缓冲，兼容管道与未知总长度。
/// @warning 仅在文件线程执行，不能在 UI 绘制期间打开内容提供者。
/// @param encoded 前台截取的单个图片标识，长度在投递时已限制。
/// @return 内容提供者的完整原始字节，许可失效、短读错误或超限时为空。
std::vector<unsigned char> loadContent(std::vector<unsigned char> encoded)
{
    if ( encoded.empty() ) return {};
    ActivityScope call;
    // 应用切到后台或外壳退出时可能失去 Activity，不能跨线程复用旧引用。
    if ( !call.type ) return {};
    auto*      env = call.env;
    const auto method =
        // 使用字节数组而非 JNI 的修改版 UTF-8，避免带非基本平面字符的 URI
        // 被重写。
        env->GetMethodID(call.type, "openClipboardImage", "([B)I");
    if ( !method ) return {};
    // URI 上限低于有符号 jsize 上限，此处无需按不可信的文件体积申请内存。
    const auto length = static_cast<jsize>(encoded.size());
    call.uri          = env->NewByteArray(length);
    if ( !call.uri ) return {};
    env->SetByteArrayRegion(
        call.uri, 0, length, reinterpret_cast<const jbyte*>(encoded.data()));
    if ( env->ExceptionCheck() ) return {};
    // 成功返回后描述符所有权转移至该函数，不能再让 Java 对同一描述符执行关闭。
    const int fd = env->CallIntMethod(call.activity, method, call.uri);
    if ( env->ExceptionCheck() || fd < 0 ) return {};
    // 描述符由 Java 显式移交；超限与短读错误都走同一个关闭点。
    std::vector<unsigned char>       data;
    std::array<unsigned char, 16384> block;
    for ( ;; ) {
        // 云端图片可能以管道形式提供，不能依赖 seek、文件大小或单次 read。
        // 短块不是文件结束，必须等到实际 EOF 才能向上层返回完整内容。
        const auto n = ::read(fd, block.data(), block.size());
        if ( !n ) break;
        // 被信号中断时本轮没有数据，其他读错误必须丢弃此前读到的前缀。
        if ( n < 0 && errno == EINTR ) continue;
        if ( n < 0 || static_cast<std::size_t>(n) >
                          CLIPBOARD_IMAGE_LIMIT - data.size() ) {
            // 达到上限后仍允许读取 EOF；只要再多一个字节便拒绝整张图。
            data.clear();
            break;
        }
        data.insert(data.end(), block.begin(), block.begin() + n);
    }
    // 所有已取得描述符的分支在此汇合，包含超限和读取失败。
    ::close(fd);
    return data;
}
}  // namespace

/// @brief 只读取系统提供的单张图片 URI，耗时的原始内容读取延迟到预检线程。
/// @return 普通文字交还系统文本回调，已识别但无效的图像返回失败快照。
/// @warning 只在用户请求粘贴时调用，禁止循环查询前台剪贴板。
std::optional<ClipboardImage> readPlatformClipboardImage()
{
    ActivityScope call;
    if ( !call.type ) return std::nullopt;
    auto*      env = call.env;
    const auto method =
        // 查询与打开分为两个 JNI 入口，避免系统内容提供者拖慢绘制。
        env->GetMethodID(call.type, "clipboardImageUri", "()[B");
    if ( !method ) return std::nullopt;
    // 返回空表示当前条目没有可用的图片表示，保留普通文本和表情粘贴。
    call.uri =
        static_cast<jbyteArray>(env->CallObjectMethod(call.activity, method));
    if ( env->ExceptionCheck() || !call.uri ) return std::nullopt;
    const auto length = env->GetArrayLength(call.uri);
    // 这是 URI 长度限制，不按图片体积为描述信息分配大缓冲。
    if ( length <= 0 || length > 65536 ) return ClipboardImage{};
    ClipboardImage result;
    // 在局部引用失效前复制 URI，不将指向 Java 数组的借用指针带出本帧。
    result.m_bytes.resize(length);
    env->GetByteArrayRegion(
        call.uri, 0, length, reinterpret_cast<jbyte*>(result.m_bytes.data()));
    if ( env->ExceptionCheck() ) return ClipboardImage{};
    // 只有平台确认的 URI 才挂接读取函数。正文中的 content 链接不能触发它。
    // 公共层会对流内容进行格式识别和各消息类型的二次限额检查。
    result.m_convert = loadContent;
    return result;
}
}  // namespace MMM::UI
