/// @file ChartLongImage.cpp
/// @brief 从项目只读数据到内存 PNG 的后台出口。
/// @details 时间使用编辑器秒域，与 chart_query 结果直接对应。
/// 图片保持正式玩家轨道的皮肤布局，可按相同秒数与音频片段对照。
/// 网络适配器只需对最终压缩结果做 Base64，Lua 可直接获取原始字节。
#include "ui/export/ChartLongImage.h"

#include "config/skin/SkinConfig.h"
#include "config/skin/SkinPublication.h"
#include "logic/ChartImageSource.h"
#include "logic/GalleryAccess.h"
#include "mmm/editor/ProjectMediaRead.h"
#include "ui/export/BeatmapLongScreenshot.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

namespace MMM::UI
{
namespace
{
/// @brief 限制单次扫描和压缩的工作量，避免极长区间独占媒体线程。
/// @note 压缩纵向间距不会减少分拍线数，需单独约束时长。
constexpr double MAX_SECONDS = 600.0;
/// @brief 限制图元合成成本，与桌面文件导出的更高预算分开。
/// @note 即使轨道为空，扫描行也会生成整张底板，不能仅以物件数估算。
constexpr std::int64_t MAX_PIXELS = 32'000'000;
/// @brief 二进制上限在 Base64 膨胀前执行，Lua 与 MCP 共用。
/// @note 高纹理复杂度时压缩率不可预测，因此还要在写入时检查字节数。
constexpr std::size_t MAX_PNG_BYTES = 8 * 1024 * 1024;

/// @brief 媒体工具错误不附带任何图片、路径或部分读取到的谱面。
/// @param message 可以直接返回给外部调用方的固定错误说明。
/// @return 保留统一的媒体错误形状，适配器据此设置工具错误位。
Editor::ProjectMediaResult failure(const char* message)
{
    return { { { "error", message } }, {}, {} };
}

/// @brief 只接受有限数字，不接受布尔值、字符串或显式 null。
/// @details 缺省值只用于可选项，必填端点由调用者检查。
/// @param args 已确认类型的参数对象。
/// @param key 只读取此字段，不按字段顺序推断布局。
/// @param value 调用方预置默认值，字段存在时写入秒数或比例。
/// @return 是否能继续执行范围校验，失败后不使用输出值。
bool readNumber(const nlohmann::json& args, const char* key, double& value)
{
    const auto it = args.find(key);
    if ( it == args.end() ) return true;
    if ( !it->is_number() ) return false;
    // JSON 整数与 Lua 浮点数经同一精度检查，避免先转换为 int 再检查溢出。
    value = it->get<double>();
    return std::isfinite(value);
}
}  // namespace

/// @brief 先校验参数，再捕获独立值并生成普通画布的多列长图。
/// @details 工具不改变视图缩放、选中谱面、播放时间和用户的上次导出选项。
/// @param args 仅可提供工程目录键、闭区间与三项布局选项。
/// @return 成功时返回原始图片与几何描述，失败时不产生外部文件。
/// @note 所有校验均由两个入口共享。工具发现信息中的默认值只用于提示，
/// 客户端可以跳过发现直接调用，因此服务自身仍须验证参数类型和组合。
/// @warning 仅由工作线程调用。皮肤发布锁与用于取快照的会话锁不嵌套。
Editor::ProjectMediaResult exportChartLongImage(const nlohmann::json& args)
{
    // 只接受公开的布局选项，不能通过此只读工具指定本机文件或打开水印。
    if ( !args.is_object() || !args.contains("startSeconds") ||
         !args.contains("endSeconds") )
        return failure("Both startSeconds and endSeconds are required.");
    // 拒绝未识别字段，避免拼错缩放参数后静默用默认值生成另一张大图。
    for ( const auto& [key, value] : args.items() ) {
        if ( key != "startSeconds" && key != "endSeconds" &&
             key != "timelineZoomPercent" && key != "columnSeconds" &&
             key != "drawBeatLines" && key != "projectKey" )
            return failure("Unknown long image option.");
    }

    // 负偏移物件允许使用负秒数。与原长截图一样，终点处的瞬时物件仍可见。
    // 不继承菜单上一次选择的导出设置，避免账号头像或署名意外出现在返回值。
    // 时间绝对值与文件长图估算器一致，在尝试打开目录谱面前剔除非法区间。
    BeatmapScreenshot chart;
    if ( !readNumber(args, "startSeconds", chart.m_begin) ||
         !readNumber(args, "endSeconds", chart.m_end) ||
         std::abs(chart.m_begin) > 1e8 || std::abs(chart.m_end) > 1e8 ||
         chart.m_begin >= chart.m_end ||
         chart.m_end - chart.m_begin > MAX_SECONDS )
        return failure("Use an increasing time range of at most 600 seconds.");
    // 百分比只影响线性时间尺。上限同时避免极短区间配合异常大的像素斜率。
    // 小数倍率有意义，不能按轨宽取整或折算成屏幕 DPI。
    if ( !readNumber(
             args, "timelineZoomPercent", chart.m_timelineZoomPercent) ||
         chart.m_timelineZoomPercent < 1 || chart.m_timelineZoomPercent > 1000 )
        return failure("timelineZoomPercent must be between 1 and 1000.");

    // Lua 的数字统一传成 double，先确认没有小数再窄化到导出器的整数列长。
    double column = chart.m_columnSeconds;
    if ( !readNumber(args, "columnSeconds", column) || column < 1 ||
         column > MAX_SECONDS || std::trunc(column) != column )
        return failure("columnSeconds must be an integer from 1 to 600.");
    chart.m_columnSeconds = static_cast<int>(column);
    // 关闭分拍线仍需 BPM，物件乘色和分拍识别也依赖原有的时间线。
    if ( const auto it = args.find("drawBeatLines"); it != args.end() ) {
        if ( !it->is_boolean() )
            return failure("drawBeatLines must be boolean.");
        chart.m_drawBeatLines = it->get<bool>();
    }

    // 显式传入的空键不能退回焦点。键只用于目录查找，不参与路径拼接。
    std::string key;
    if ( const auto it = args.find("projectKey"); it != args.end() ) {
        if ( !it->is_string() || it->get_ref<const std::string&>().empty() )
            return failure("Expected a non-empty key from project_charts.");
        key = it->get<std::string>();
    }
    // 工程权限先提供明确的失败原因。会话角色和协作离线状态仍由源读取器核对，
    // 不能仅使用活动标签的状态推断调用方按键指定的后台谱面可导出。
    if ( !Logic::currentGalleryAccess().canPersist() )
        return failure("Gallery projects cannot export chart images.");
    // 限制并发占用，每个任务都要独占一份图集与画布批次。争用时允许重试。
    // 单实例同时可能有多个插件与本机连接，按进程限制并发而非按工具对象限制。
    // 此锁不参与编辑器更新，任务结束时自动释放，失败也不会留下忙碌标记。
    static std::mutex      exportSlot;
    const std::unique_lock task(exportSlot, std::try_to_lock);
    if ( !task )
        return failure("Another chart image is being exported. Retry later.");
    // 目录读取与会话读取二选一。已打开会话不可用时不重试文件读取，
    // 否则模型可能把磁盘上较旧的排列当作用户正在编辑的版本。
    auto source = Logic::readChartImageSource(key);
    if ( !source )
        return failure("Chart unavailable, busy or export restricted.");

    // 先估算布局，超限不缩放或截断，调用方可以自行缩短区间或降低倍率。
    // 轨数取自同一份快照，不能由请求附带的显示偏好改变。
    // 末列也要计入完整背景宽度，沿用生产估算器计算标题与留白。
    chart.m_lanes   = source->m_lanes;
    const auto size = estimateBeatmapScreenshot(chart.m_lanes,
                                                chart.m_begin,
                                                chart.m_end,
                                                chart.m_columnSeconds,
                                                chart.m_timelineZoomPercent,
                                                0);
    // 先扩展到 64 位再相乘，保持输出预算判断与平台 int 宽度无关。
    if ( !size || std::int64_t{ size->m_width } * size->m_height > MAX_PIXELS )
        return failure(
            "Image exceeds 32 MP or has invalid dimensions. Reduce the range "
            "or zoom.");
    // 根物件在区间外也可能有可见的长条尾端或折线子段，
    // 将完整组件移交给画布自己的区间裁剪，避免按起点过滤。
    // 同理，起点之前的最后一个 BPM 仍决定选区内的节拍。
    chart.m_defaultBpm = source->m_defaultBpm;
    chart.m_notes      = std::move(source->m_notes);
    chart.m_tempos     = std::move(source->m_tempos);

    // 固定字体、纹理、颜色和尺寸的代际。生成批次后完全脱离全局皮肤。
    // 换肤时宁可由调用者稍后重试，也不能混用两代图集的 UV 和贴图。
    // 这里已经不持有会话锁，读图和绘制不会延长编辑器快照的临界区。
    std::unique_lock skin(Config::skinPublicationMutex(), std::try_to_lock);
    if ( !skin ) return failure("Skin is being changed. Retry later.");
    chart.m_asciiFont = Config::SkinManager::instance().getFontPath("ascii");
    const auto image  = prepareBeatmapScreenshot(chart, source->m_config);
    // 字体路径按值保存，图集由批次拥有。耗时更长的扫描行合成不阻塞换肤。
    skin.unlock();
    if ( !image )
        return failure(
            "Could not prepare the chart image with the current skin.");

    // 编码在所有编辑器资源锁之外进行。仅返回实际采用的参数，不暴露账户信息。
    auto png = encodeBeatmapScreenshotPng(*image, MAX_PNG_BYTES);
    if ( png.empty() )
        return failure(
            "PNG encoding failed or exceeded 8 MiB. Check the skin or reduce "
            "the range.");
    // 返回值中的宽高包含边距和时间栏。最后一列不足整列时仍按相同纵距绘制，
    // 因此客户端应使用秒数定位，不应简单地把总时长均分给每一列。
    // 方向描述让不显示标尺的缩略图也能提供正确的阅读顺序。
    nlohmann::json data{ { "source", source->m_source },
                         { "startSeconds", chart.m_begin },
                         { "endSeconds", chart.m_end },
                         { "timelineZoomPercent", chart.m_timelineZoomPercent },
                         { "columnSeconds", chart.m_columnSeconds },
                         { "drawBeatLines", chart.m_drawBeatLines },
                         { "width", size->m_width },
                         { "height", size->m_height },
                         { "columns", size->m_columns },
                         { "playerLaneCount", chart.m_lanes },
                         { "mimeType", "image/png" },
                         { "byteLength", png.size() },
                         { "columnOrder", "leftToRight" },
                         { "timeDirection", "bottomToTop" } };
    // 仅返回来源已经解析出的身份，省略目录键时不为焦点猜测路径。
    // 对应文件的 chartId 沿用 chart_query 的目录键语义，不能充当会话写入授权。
    if ( !source->m_chartId.empty() ) data["chartId"] = source->m_chartId;
    if ( !key.empty() ) data["projectKey"] = key;
    return { std::move(data), {}, std::move(png) };
}
}  // namespace MMM::UI
