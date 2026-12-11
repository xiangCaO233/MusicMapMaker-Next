#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace MMM::Font
{

/// @brief 适合合成到 RGBA 图集的表情像素，不借用 FreeType 字形槽。
struct EmojiBitmap {
    /// @brief 输出像素的宽度；零表示无法栅格化。
    int m_width{};
    /// @brief 输出像素的高度。
    int m_height{};
    /// @brief 紧密排列的非预乘 RGBA8 行，供 ImGui 图集上传使用。
    std::vector<unsigned char> m_pixels;
};

/// @brief 一份供串行文件池任务使用的 Emoji 字体，缓存打开后的内存 Face。
/// @details 构造仅创建空状态，首次实际提交才查找系统文件。
/// 栅格化只负责单 Unicode 标量，排版和纹理更新由图形后端处理。
class EmojiRasterizer final
{
public:
    /// @brief 创建尚未打开字体的栅格化会话。
    EmojiRasterizer();
    /// @brief 释放字体对象及其所有系统资源。
    ~EmojiRasterizer();

    /// @brief 使用系统表情字体栅格化单个 Unicode 标量。
    /// @return 成功时返回有界颜色位图；缺字体或缺字时返回空位图。
    /// @warning 后台文件任务调用，同一个对象不能有多个并发调用。
    [[nodiscard]] EmojiBitmap rasterize(std::uint32_t codepoint);

private:
    /// @brief FreeType 人脸状态与借用的内存字体。
    struct Impl;
    /// @brief 只由有序的后台栅格化任务填充。
    std::unique_ptr<Impl> m_impl;
};

}  // namespace MMM::Font
