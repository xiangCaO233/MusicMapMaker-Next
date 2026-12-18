#include "../src/ui/imgui/manager/GalleryChartMetadata.h"
#include "../src/ui/imgui/manager/GalleryTransferProgress.h"

#include "config/Utf8Path.h"
#include "graphic/imguivk/EmojiText.h"
#include "network/GalleryClient.h"

#include <imgui.h>

#include <filesystem>
#include <utility>

namespace
{
using MMM::UI::GalleryChartMetadata;
using MMM::UI::GalleryTransferProgress;
using MMM::UI::GalleryTransferStage;
using MMM::UI::GalleryTransferView;

/// @brief 通过真实组件测量封面与介绍之间的布局，不依赖显示器或网络。
/// @param summary 已从文件提取的快照，布局阶段不能再次读取谱面。
/// @param width 模拟用户拖动停靠区后的窗口宽度。
/// @return 当前摘要实际消耗的纵向空间。
float height(const GalleryChartMetadata& summary, float width)
{
    // 使用同一窗口连续变宽和缩窄，覆盖停靠区变化时表格列数的切换。
    ImGui::NewFrame();
    // 每帧显式设置宽度，避免同名窗口沿用首帧尺寸而使两次测量等价。
    ImGui::SetNextWindowSize({ width, 600 });
    ImGui::Begin("Gallery");
    // 文字和分隔线都计入高度，字段全部为空时连标题也不能保留。
    const float start = ImGui::GetCursorPosY();
    MMM::UI::drawGalleryChartMetadata(summary, false);
    // 只测量组件对光标的推进量，排除窗口标题和主题边距的干扰。
    const float result = ImGui::GetCursorPosY() - start;
    ImGui::End();
    ImGui::EndFrame();
    return result;
}

/// @brief 不提供任何帖子元数据，通过已有的 MC 文件检查四个字段的真实来源。
/// @details 生产中下载与缓存还原共用一个入口，此处用相同文件分别模拟
/// 公开帖与匿名帖，排除源文件差异对匿名断言的影响。
/// @param chart 与展览下载完成后相同的只读入口，不修改测试资源。
/// @return 非零值区分解析、匿名处理、快照交付和布局失败。
int checkMetadata(const std::filesystem::path& chart)
{
    // 使用固定样本独立断言，而不是从帖名、账户或同一解析代码构造期望值。
    // 样本创作者和难度名称都包含空格，直接比较完整值能发现误拆分。
    // 曲师和创作者不同，也能防止两种署名在映射时互换。
    auto fields = GalleryChartMetadata::load(chart, false);
    if ( !fields || fields->m_values[0] != "Kobaryo" ||
         fields->m_values[1] != "Future Downloader" ||
         fields->m_values[2] != "Bassor feat. him" ||
         fields->m_values[3] != "TeaCharm 4K Hard Lv.14" )
        return 1;
    // 即使文件仍包含真实作者，匿名路径交给 UI 的摘要也不能带有该文本。
    auto anonymous = GalleryChartMetadata::load(chart, true);
    if ( !anonymous || !anonymous->m_values[2].empty() ) return 2;
    // 匿名只隐藏创作者，不能连带抹去曲师或移动版本标签的索引。
    auto expected = fields->m_values;
    expected[2].clear();
    if ( anonymous->m_values != expected ) return 3;

    // 读谱成功时音频尚未开始传输。立即读取应拿到第一份摘要和已完成文件数。
    GalleryTransferProgress transfer(GalleryTransferStage::PreparingDownload);
    // 旧清单可能缺失总字节数。摘要就绪依据是谱面校验完成，
    // 即使没有可用的字节百分比也应正常交付。
    transfer.start(GalleryTransferStage::Downloading, 2, 0);
    transfer.beginFile("chart.mc", 0);
    if ( !transfer.advanceTo(GalleryTransferStage::VerifyingChart) ) return 4;
    // 转交后不再从文件线程的局部变量读取，测试只观察渲染端的副本。
    transfer.finishFile(std::move(fields));
    GalleryTransferView  view;
    GalleryChartMetadata shown;
    transfer.read(view, shown);
    if ( view.m_completedFiles != 1 || shown.m_values[2].empty() ) return 5;
    // 分片更新只改变进度，不得把显示中的四项文本清空。
    transfer.beginFile("audio.ogg", 10);
    // 只上报一次中间分片，避免最终完成通知掩盖传输中的显示问题。
    transfer.report(
        2, 10, MMM::Network::GalleryAssetTransferStage::Transferring);
    transfer.read(view, shown);
    if ( view.m_fileBytes != 2 || shown.m_values[1] != "Future Downloader" )
        return 6;

    // 第二批模拟所有文件命中缓存，两个文件均完成后才首次绘制。
    // 先前展开的公开文本必须被完整替换，不能只更新匿名摘要里的非空项。
    GalleryTransferProgress cached(GalleryTransferStage::PreparingDownload);
    cached.start(GalleryTransferStage::Downloading, 2, 0);
    cached.beginFile("chart.mc", 10);
    cached.report(10, 10, MMM::Network::GalleryAssetTransferStage::Cached);
    if ( !cached.advanceTo(GalleryTransferStage::VerifyingChart) ) return 7;
    // 模拟未发生 UI 轮询的完整批次。第二次文件完成没有附带摘要，
    // 不能覆盖尚未被取出的首份结果。
    cached.finishFile(std::move(anonymous));
    cached.beginFile("audio.ogg", 10);
    cached.report(10, 10, MMM::Network::GalleryAssetTransferStage::Cached);
    cached.finishFile();
    // 进度版本只在同一任务内有效，生产入口为每次传输清空该快照。
    view = {};
    cached.read(view, shown);
    // 确认解析阶段结束后仍保留缓存计数，避免把缓存误计为网络传输。
    if ( view.m_cachedFiles != 2 || shown.m_values != expected ) return 8;

    // 窄栏每行一个字段，宽栏每行两个字段，缺少作者不应留下空行。
    // 不断言固定像素值，避免不同平台的字体度量差异导致误报。
    // 使用尚未回填作者的三项快照，宽栏最后一行只有一个单元格。
    const float narrow = height(shown, 260);
    const float wide   = height(shown, 760);
    if ( wide <= 0 || narrow <= wide || height({}, 260) != 0 ) return 9;
    // 对比三行与四行，防止漏掉空字段的跳过逻辑却仍然能通过宽窄对比。
    shown.m_values[2] = "Mapper";
    if ( height(shown, 260) <= narrow ) return 10;
    return 0;
}
}  // namespace

/// @brief 独立建立 ImGui 上下文，不读写用户的停靠配置。
/// @param argc 入口文件由 CTest 作为单一参数提供，路径包含空格。
/// @param argv 只消费 UTF-8 路径，不依赖测试运行目录。
/// @return 保留内部断言编号，便于区分数据错误与布局错误。
int main(int argc, char** argv)
{
    if ( argc != 2 ) return 11;
    // 套件可能已有活动上下文，后续清理不应影响其他用例。
    auto* previous = ImGui::GetCurrentContext();
    auto* context  = ImGui::CreateContext();
    ImGui::SetCurrentContext(context);
    auto& io       = ImGui::GetIO();
    io.IniFilename = nullptr;
    // 虚拟屏幕需要容纳较宽的测试窗口，以免裁剪导致测量区域不完整。
    io.DisplaySize = { 1100, 800 };
    // 不初始化 Vulkan，提前建立测量所需的字体数据。
    io.Fonts->Build();
    const auto result = checkMetadata(MMM::Config::utf8ToPath(argv[1]));
    // 图集缓存中的矩形只属于当前上下文，销毁前统一释放。
    MMM::Graphic::resetEmojiTextAtlas();
    ImGui::DestroyContext(context);
    ImGui::SetCurrentContext(previous);
    return result;
}
