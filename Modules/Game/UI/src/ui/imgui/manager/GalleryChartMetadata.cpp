#include "GalleryChartMetadata.h"

#include "graphic/imguivk/EmojiText.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/metadata/BaseMapMeta.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace MMM::UI
{
namespace
{
/// @brief 标签在摘要中按单行排版，舍弃纯空白字段，保留可见文本内部的间隔。
/// @details 展览资产可能含有异常长的标签，限制预览长度以免每帧排版整个文件。
/// @param text 谱面导入器已解码的原始字段，转换不影响编辑器内的谱面数据。
/// @return 独立于临时谱面生命周期的 UTF-8 文本。
std::string displayField(std::string_view text)
{
    // 上限以字节计，与资产大小无关；界面只需要展示标签前缀。
    // 不直接截断导入器的字段，避免影响后续按原谱打开项目。
    constexpr std::size_t LIMIT = 1024;
    // 从边界之后的第一个字节回退，避免切断多字节文字或表情。
    if ( text.size() > LIMIT ) {
        auto end = LIMIT;
        while ( end && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80 )
            --end;
        text = text.substr(0, end);
    }
    // 只处理 ASCII 控制字符。中文和表情的延续字节必须原样保留。
    std::string value(text);
    std::ranges::replace_if(
        value, [](unsigned char c) { return c < 32 || c == 127; }, ' ');
    // 先判断全空白再求尾部位置，避免对 npos 做加法。
    // 内部的空格可能用于区分多位作者，不能按单词拆分或合并。
    const auto first = value.find_first_not_of(' ');
    if ( first == std::string::npos ) return {};
    value.erase(value.find_last_not_of(' ') + 1);
    value.erase(0, first);
    return value;
}

/// @brief 标准曲名或艺术家为空时读取同一文件中的 Unicode 备用字段。
/// @note 不用帖名或发布账号补齐，转发他人谱面时两者可能完全不同。
/// @param primary 对应格式的常规标签，部分导出器会写入纯空白占位。
/// @param alternate 同一标签的本地化拼写，不与常规标签拼接。
/// @return 两种拼写都缺失时保留空值，由布局跳过。
std::string songField(std::string_view primary, std::string_view alternate)
{
    auto value = displayField(primary);
    // 先清理再判空，让只有换行符的主标签也能使用备用拼写。
    if ( value.empty() ) return displayField(alternate);
    return value;
}
}  // namespace

/// @brief 沿用原有的展览入口校验，并在释放解析结果前复制四项展示值。
/// @param chart 下载或缓存还原后使用原相对文件名的入口，IMD 依赖其名称。
/// @param anonymous 匿名投影可能把作者改为占位词，这里直接省略整项。
/// @return 解析失败与成功但缺少全部标签必须区分，后者仍可进入展览。
/// @warning 读谱会访问文件系统；不得在 UI 刷新或持有进度锁时调用。
std::optional<GalleryChartMetadata> GalleryChartMetadata::load(
    const std::filesystem::path& chart, bool anonymous)
{
    // 入口文件名保留格式后缀，复用编辑器对各谱面格式的识别与编码转换。
    // 此时配套音频可能尚未下载，不能从音频标签猜测缺失的曲名或曲师。
    const auto  map  = BeatMap::loadFromFile(chart);
    const auto& meta = map.m_baseMapMetadata;
    // 沿用原加载条件。空谱可以有轨道，没有任何可识别结构才拒绝移交项目。
    if ( meta.track_count <= 0 && map.m_allNotes.empty() ) return {};
    // 在后台截断匿名作者的数据流，界面和进度槽都不保存隐藏值。
    // 这里只做入口检查；项目控制器仍在配套文件齐全后按正常流程加载资源。
    // version 是谱面难度名称，和格式版本、展览发布时间无关。
    // 只复制待显示的短字符串，避免将整份物件列表的生命周期延长到渲染线程。
    return GalleryChartMetadata{ { songField(meta.artist, meta.artist_unicode),
                                   songField(meta.title, meta.title_unicode),
                                   anonymous ? std::string{}
                                             : displayField(meta.author),
                                   displayField(meta.version) } };
}

/// @brief 宽栏每行两项，单列布局为窄栏的长曲名保留完整换行宽度。
/// @param metadata 当前加载任务交付的只读摘要；空项不产生占位文本。
/// @param zh 与展览页的中英文标签保持一致，不影响实际谱面内容。
/// @warning 每帧只遍历四项，表情绘制与帖子正文共用字体缓存。
void drawGalleryChartMetadata(const GalleryChartMetadata& metadata, bool zh)
{
    // 标签索引与摘要的原始顺序一致；仅列位置随非空项的数量变化。
    constexpr std::array<const char*, 4> ZH{
        "曲师", "曲名", "创作者", "谱面版本"
    };
    constexpr std::array<const char*, 4> EN{
        "Artist", "Title", "Creator", "Version"
    };
    const auto& labels = zh ? ZH : EN;
    // 用实际可用宽度和字体决定列数，窗口缩放后不沿用旧的像素阈值。
    const int count =
        ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 32 ? 2 : 1;
    bool started = false;
    for ( std::size_t i = 0; i < metadata.m_values.size(); ++i ) {
        // 缺失的标签不消耗单元格，匿名时版本自然接续在上一项之后。
        if ( metadata.m_values[i].empty() ) continue;
        if ( !started ) {
            // 在第一项出现时再建表，等待谱面或没有任何信息时不留空标题。
            ImGui::SeparatorText(zh ? "谱面信息" : "Chart information");
            if ( !ImGui::BeginTable("##GalleryChartMetadata",
                                    count,
                                    ImGuiTableFlags_SizingStretchSame |
                                        ImGuiTableFlags_PadOuterX) )
                return;
            started = true;
        }
        // 由表格在列用尽时换行，长标题撑高的上一行不会与后续文本重叠。
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", labels[i]);
        // 标题中的井号、百分号和表情都作为正文，不参与控件 ID 或格式化。
        Graphic::drawEmojiText(metadata.m_values[i]);
        ImGui::Spacing();
    }
    if ( started ) ImGui::EndTable();
}
}  // namespace MMM::UI
