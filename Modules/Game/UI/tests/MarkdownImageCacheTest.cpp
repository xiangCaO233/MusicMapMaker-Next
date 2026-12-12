#include "ui/imgui/markdown/MarkdownImageCache.h"

#include "log/colorful-log.h"
#include "ui/imgui/markdown/AnnotationImageCache.h"

#include <vulkan/vulkan.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

/// @file MarkdownImageCacheTest.cpp
/// @brief 更新图片 URL 策略、内存解码和可选网络探针回归测试。
/// @details 默认测试完全离线；仅调用方显式追加 URL 时才执行远程下载。
/// 静态模式用于依赖尚不支持动画时单独验证 URL 和非法输入边界。
/// 内联 GIF 避免测试依赖源码目录或外部资源文件。
/// 真实 CanonRock GIF 则单独验证分发资源的帧处理兼容性；资源只读。
/// 原始高清动画应进入有界内存路径，不依赖 FFmpeg 的 GIF 模块。

/// @brief 验证附件从原始帧延时到上传后取样的完整映射。
/// @param gif 两帧的黑白像素夹具，图像块各自带有图形控制扩展。
/// @return 非零值区分布局、图集内容、切帧时刻和超出容量的回退错误。
/// @details 用姿态交替和非均匀延时同时检测重复写槽与播放端平均分配时间。
/// 只检查首尾不同不足以发现中间短帧被跳过的情况。
static int checkGifTiming(const unsigned char (&gif)[66])
{
    using namespace MMM::UI;
    // 复现展览中一轮 390 ms 的附件。六帧交替呈现黑白两种姿态，
    // 若按固定 65 ms 采样，结果为第 1、1、3、3、4、5 帧，三次动作只剩一次。
    // 只复制内联夹具的全局调色板和独立图像块，不依赖用户的附件文件。
    constexpr std::array<unsigned char, 6> DELAYS{ 7, 6, 7, 7, 6, 6 };
    // 前缀包含文件签名、逻辑画布和两项颜色表。每个帧块单独携带
    // 控制扩展、图像描述符及完整的压缩子块，不复用前一帧的延时。
    // 末尾的文件结束标记不属于帧块，必须在全部帧拼好后单独追加。
    constexpr unsigned HEADER = 19U, BLOCK = 23U;
    static_assert(sizeof(gif) == HEADER + BLOCK * 2U + 1U);
    std::vector<unsigned char> animation(gif, gif + HEADER);
    for ( unsigned i = 0; i < DELAYS.size(); ++i ) {
        const auto* frame = gif + HEADER + (i % 2U) * BLOCK;
        // 图形控制扩展中的延时以百分之一秒为单位，本例只需修改低字节。
        const auto offset = animation.size();
        animation.insert(animation.end(), frame, frame + BLOCK);
        animation[offset + 4U] = DELAYS[i];
    }
    animation.push_back(0x3b);
    // 两条入口共享解码，但正文和更新预览可使用不同的图集尺寸。
    // 先逐帧检查像素，防止重复帧恰巧分配到不同纹理坐标而误通过。
    for ( const bool inlineImage : { true, false } ) {
        auto sequence = inlineImage ? decodeInlineMedia(animation)
                                    : decodeUpdateImage(animation);
        if ( sequence.frames != DELAYS.size() || sequence.duration != 0.39 ||
             sequence.pixels.size() != 4U * DELAYS.size() )
            return 15;
        for ( unsigned i = 0; i < DELAYS.size(); ++i ) {
            if ( sequence.pixels[i * 4U] != (i % 2U) * 255U ) return 16;
        }
        // 与真实上传一致，播放时仅剩布局。验证每个切换边界两侧，
        // 包括完整循环后同一边界在浮点秒数下的舍入。
        sequence.pixels.clear();
        // 以持续递增的绝对时刻查询，避免测试自己取模掩盖播放端的周期错误。
        // 每帧的末毫秒仍应落在当前槽，下一毫秒恰好属于下一个槽。
        unsigned begin = 0;
        for ( unsigned cycle = 0; cycle < 3U; ++cycle ) {
            for ( unsigned i = 0; i < DELAYS.size(); ++i ) {
                const unsigned endMs = begin + DELAYS[i] * 10U;
                for ( unsigned ms : { begin, endMs - 1U } ) {
                    const auto sample =
                        inlineMediaFrame(sequence, 1, ms / 1000.0);
                    // 每帧仅一像素，半像素内缩后的左边界正好是该槽中心。
                    if ( sample.uv0.x != (i + 0.5F) / sequence.width )
                        return 17;
                }
                begin = endMs;
            }
        }
    }

    // 将初始两帧都设为零延时。解码约定每帧至少保持 10 ms，
    // 即使整个周期短于过去的一个采样间隔，也必须播放第二帧。
    animation.resize(HEADER + BLOCK * 2U);
    animation[HEADER + 4U] = animation[HEADER + BLOCK + 4U] = 0;
    animation.push_back(0x3b);
    const auto fast = decodeInlineMedia(animation);
    if ( fast.frames != 2U || fast.duration != 0.02 ||
         inlineMediaFrame(fast, 1, 0.01).uv0.x != 0.75F )
        return 18;

    // 超过 96 帧时，单页附件只能保留一部分采样点。
    // 用 100 个 100 ms 的图像块检查总时长没有跟着图集一起被截短。
    // 这类布局不得留下源时间表，否则接近末尾时会选到不存在的槽。
    // 重新使用原始夹具中的帧块，不沿用上一次测试写入的零延时。
    animation.resize(HEADER);
    for ( unsigned pair = 0; pair < 50U; ++pair )
        animation.insert(animation.end(), gif + HEADER, gif + sizeof(gif) - 1U);
    animation.push_back(0x3b);
    const auto bounded = decodeInlineMedia(animation);
    if ( bounded.frames != 96U || bounded.duration != 10.0 ||
         !bounded.frameEndsMs.empty() )
        return 19;
    // 本例一行可容纳全部槽，末端的横坐标必须回到最后一个有效像素中心。
    if ( inlineMediaFrame(bounded, 1, 9.999).uv0.x != 95.5F / 96.0F ) return 20;
    return 0;
}

/// @brief 验证地址策略和两帧 GIF 的解码、时间变化及非法资源回退。
/// @param argc 可选模式或远程图片 URL 数量。
/// @param argv 可包含 --static-only 及远程 HTTP(S) URL。
/// @return 0 表示全部通过，非零值标识 URL、GIF、非法数据或网络场景失败。
int main(int argc, char** argv)
{
    using namespace MMM::UI;
    // 换肤的强制资源刷新会调用尚未登记任何批注的缓存。
    // 这条路径没有解码任务，也没有可供上传的图集。
    // 使用空句柄确认未产生 GPU 操作，无需初始化图形设备。
    AnnotationImageCache annotations;
    vk::PhysicalDevice   physical;
    vk::Device           device;
    vk::CommandPool      pool;
    vk::Queue            queue;
    annotations.reloadTextures(physical, device, pool, queue);
    // 同一缓存可以连续接到强制刷新，空缓存不会启动后台任务。
    annotations.reloadTextures(physical, device, pool, queue);
    if ( annotations.needReload() ) return 14;

    // 旧预编译库尚未重建时，可单独验证静态图链路；默认仍要求 GIF 测试通过。
    const bool staticOnly = argc > 1 && std::string(argv[1]) == "--static-only";
    // 根相对地址绑定官方站点，本地和脚本 scheme 必须拒绝，普通相对地址
    // 绑定更新检查目录。
    if ( resolveUpdateImageUrl("/download/a.gif") !=
             "https://mmm.xiang233.top/download/a.gif" ||
         resolveUpdateImageUrl("file:///etc/passwd") != "" ||
         resolveUpdateImageUrl("javascript:alert(1)") != "" ||
         resolveUpdateImageUrl("a.png") !=
             "https://mmm.xiang233.top/download/check/a.png" )
        return 1;
    // 两帧分别为黑、白像素；每帧 100 ms，资源由测试源码内联生成。
    constexpr unsigned char GIF[] = {
        'G', 'I', 'F',  '8', '9',  'a',  1, 0, 1,  0,    0x80, 0, 0,    0,    0,
        0,   255, 255,  255, 0x21, 0xf9, 4, 0, 10, 0,    0,    0, 0x2c, 0,    0,
        0,   0,   1,    0,   1,    0,    0, 2, 2,  0x44, 1,    0, 0x21, 0xf9, 4,
        0,   10,  0,    0,   0,    0x2c, 0, 0, 0,  0,    1,    0, 1,    0,    0,
        2,   2,   0x4c, 1,   0,    0x3b
    };
    if ( !staticOnly ) {
        // GIF 解码应产生至少两帧、正时长，并保留黑白帧差异。
        auto image = decodeUpdateImage(GIF);
        if ( image.pixels.empty() || image.frames < 2U ||
             image.duration <= 0.0 ||
             image.pixels.front() == image.pixels[(image.frames - 1U) * 4U] )
            return 2;
        // 用户附件进入更严格的内存路径。保留时间差和两个颜色帧，
        // 并以已上传的非零纹理代号检查 UI 会切换 UV 而非只绘制首帧。
        // 复用上面的两帧夹具，专门走协作、展览和批注共用的附件入口。
        auto attachment = decodeInlineMedia(GIF);
        if ( attachment.frames < 2U || attachment.duration <= 0.0 ||
             attachment.pixels.empty() )
            return 12;
        // 伪句柄只验证坐标计算；回归不依赖有可用的 Vulkan 设备。
        const auto start = inlineMediaFrame(attachment, 1, 0.0);
        const auto end =
            inlineMediaFrame(attachment, 1, attachment.duration * 0.9);
        // Vulkan 上传阶段释放像素后仍保留完整的逐帧排版元数据。
        attachment.pixels.clear();
        // 完整周期的整数倍应重新选择首帧，像素已不在 CPU 内存中。
        const auto loop =
            inlineMediaFrame(attachment, 1, attachment.duration * 2.0);
        if ( !start.texture || start.uv0.x == end.uv0.x ||
             start.uv0.x != loop.uv0.x || start.uv1.y != loop.uv1.y )
            return 13;

        if ( const int failure = checkGifTiming(GIF) ) return failure;
    }
    // 无有效图片头的短字节序列必须返回空像素结果。
    constexpr std::array<unsigned char, 4> INVALID{ 0, 1, 2, 3 };
    // 入口间保持失败语义一致，不让附件选择器接管未识别的格式。
    if ( !decodeUpdateImage(INVALID).pixels.empty() ||
         !decodeInlineMedia(INVALID).pixels.empty() )
        return 3;
    // 本地教程 scheme 只接受打包目录内的单文件名；目录穿越在排队前
    // 就必须进入失败状态，不能由网络 URL 解析意外接管。
    MarkdownImageCache cache;
    cache.prepareImage("walkthrough-gif:place-tap.gif");
    cache.prepareImage("walkthrough-gif:../secret.gif");
    if ( cache.findImage("walkthrough-gif:place-tap.gif").failed ||
         !cache.findImage("walkthrough-gif:../secret.gif").failed )
        return 10;
    // 全部打包原图在 macOS 无 GIF FFmpeg 解码器时也必须走有界内存解码。
    // 逐张验收分辨率与帧 disposal，防止素材再次被预压缩或运行时缩小。
    if ( !staticOnly ) {
        std::error_code error;
        // 不跟随项目列表加载配置根；直接检查构建时打包的源码资产。
        const auto directory =
            std::filesystem::path(MMM_WALKTHROUGH_GIF_DIRECTORY);
        std::size_t count = 0;
        // 顺序无关：每个文件独立解码且在本轮迭代后释放图集内存。
        for ( std::filesystem::directory_iterator iterator(directory, error),
              end;
              !error && iterator != end;
              iterator.increment(error) ) {
            // 目录中的其他说明文件不属于动画；只验收 GIF。
            if ( iterator->path().extension() != ".gif" ) continue;
            std::ifstream source(iterator->path(), std::ios::binary);
            if ( !source ) return 6;
            // 读取原始 GIF 字节，确保测试经过与运行时相同的解码器。
            const std::vector<unsigned char> bytes{
                std::istreambuf_iterator<char>{ source },
                std::istreambuf_iterator<char>{}
            };
            const auto image =
                decodeUpdateImage(bytes, 1280U, 512U * 1024U * 1024U);
            // 打包源最窄仍有 948 像素；显示帧须保留 900 像素以上。
            // 每段图集限制在 128 MiB，切步时由缓存回收前一段纹理。
            if ( image.pixels.empty() || image.frames < 2U ||
                 image.frameWidth < 900U || image.frameHeight > 1280U ||
                 image.pixels.size() > 128U * 1024U * 1024U )
                return 7;
            ++count;
        }
        // 文件缺失和迭代失败都应显式失败，避免空目录得到假通过。
        // 数量断言与批注目录一致，新增段落时需要同步增加动画。
        // 这里不依赖文件遍历顺序，便于不同文件系统得到同一结果。
        if ( error || count != 14U ) return 8;
    }
    // 显式传入 URL 时才进行网络探针，常规测试完全离线。
    for ( int index = staticOnly ? 2 : 1; index < argc; ++index ) {
        // 远程探针仍验证解码结果非空且图集不超过实现尺寸边界。
        const auto remote = loadUpdateImage(argv[index]);
        if ( remote.pixels.empty() || remote.width > 4096U ||
             remote.height > 4096U )
            return 4;
        if ( std::string(argv[index]).ends_with(".gif") && remote.frames < 2U )
            // 显式 GIF URL 必须保留动画而非退化为单帧。
            return 5;
        // 网络探针同时请求与放大弹窗相同的高清解码路径，防止只验证缩略图。
        // 远程 GIF 可能走 FFmpeg 逐帧路径，不能以可信本地源的较高预算代替。
        const auto preview = loadUpdateImage(argv[index], 1280U);
        // 宽高分别检查，竖向图片不能只凭最长边判断是否退回了正文尺寸。
        // 单图字节上限也覆盖最后一行空槽，避免高清修复无意突破图集预算。
        if ( preview.pixels.empty() || preview.frameWidth < remote.frameWidth ||
             preview.frameHeight < remote.frameHeight ||
             preview.pixels.size() > 128U * 1024U * 1024U )
            return 11;
        // 记录两档的实际分辨率与容量，复查网络原图和客户端是否一致。
        // 此日志只由显式探针触发，正常离线 CTest 不访问站点。
        XINFO("更新图片探针: 缩略图 {}x{} / {} 字节，高清 {}x{} / {} 字节",
              remote.frameWidth,
              remote.frameHeight,
              remote.pixels.size(),
              preview.frameWidth,
              preview.frameHeight,
              preview.pixels.size());
    }
    return 0;
}
