#include "ui/imgui/ClipboardImage.h"

#include <gtk/gtk.h>

#include <algorithm>
#include <memory>
#include <string>

#if defined(MMM_CLIPBOARD_X11)
#    define GLFW_EXPOSE_NATIVE_X11
#    include <GLFW/glfw3.h>
#    include <GLFW/glfw3native.h>
#    include <X11/Xlib-xcb.h>
#    include <xcb/xcb.h>
#endif

/// @file ClipboardImageGtk.cpp
/// @brief Linux 桌面二进制粘贴的系统边界。
/// @details GLFW 的文本接口无法表达任意字节，GTK 负责请求二进制目标，
/// 不启动 shell 进程，也不将图片内容中转到磁盘。系统可能同时声明多种
/// 表示形式；在第一次可用的图像命中后即停止，不拼接重复附件。
/// 对未声明图像的选择区始终返回空可选值，调用方可继续处理文本或表情。
/// 已取得但超过上限的图像则必须显示错误，不能把它的文字替代表示粘入正文。
namespace MMM::UI
{
namespace
{
/// @brief 同进程 GLFW 的 X11 文本剪贴板要交还 GLFW 自己读取。
/// @details 当前线程正处理 ImGui，不能在 GTK 的嵌套事件循环中等待
/// GLFW 在下一次轮询才会提供的文本。GTK 和 GLFW 各有独立的显示连接。
bool ownsTextSelection()
{
#if defined(MMM_CLIPBOARD_X11)
    // Wayland 没有 X11 选择区所有者，不能在该后端查询 GLFW 的 X Display。
    // 这个判定也涵盖纯粹用来输入文本的隐藏辅助窗口。
    if ( glfwGetPlatform() != GLFW_PLATFORM_X11 ) return false;
    auto* display = glfwGetX11Display();
    if ( !display ) return false;
    const auto owner =
        XGetSelectionOwner(display, XInternAtom(display, "CLIPBOARD", False));
    // 没有拥有者时立即走原有回调，让平台处理空剪贴板。
    // 选择区 ID 只在这次粘贴内有效，不缓存跨帧的归属。
    if ( !owner ) return true;
    // X11 用资源编号的高位区分客户端，低位由本连接在分配时填写。
    // 只借用连接的只读握手数据；事件队列仍由 Xlib 和 GLFW 独占。
    // 不能对别的应用刚刚销毁的 owner 再发 GetWindowAttributes，
    // 否则切换剪贴板时可能因 BadWindow 触发进程级 X11 错误处理器。
    auto* connection = XGetXCBConnection(display);
    if ( !connection ) return false;
    const auto* setup = xcb_get_setup(connection);
    return setup &&
           (owner & ~setup->resource_id_mask) == setup->resource_id_base;
#else
    return false;
#endif
}

/// @brief 文件管理器复制的单张本机图片。文本或远程链接不触发文件读取。
/// @details 不从 HTML 解析地址，也不下载网页；多选时让系统走原有文本语义。
std::optional<ClipboardImage> copiedFile(GtkClipboard* clipboard)
{
    // GTK 返回字符串数组和每一项的所有权，必须成组释放。
    // 不自行拆分换行或解码百分号，防止同一路径被解码两次。
    std::unique_ptr<gchar*, decltype(&g_strfreev)> uris(
        gtk_clipboard_wait_for_uris(clipboard), g_strfreev);
    if ( !uris || !uris.get()[0] || uris.get()[1] ) return std::nullopt;
    gchar*                                    host = nullptr;
    std::unique_ptr<gchar, decltype(&g_free)> path(
        g_filename_from_uri(uris.get()[0], &host, nullptr), g_free);
    // 非空主机名可能指向网络共享。显式 localhost 和省略主机名
    // 才属于本机文件，远端 URI 不落入 std::filesystem 的读取路径。
    const bool local =
        !host || !*host || g_ascii_strcasecmp(host, "localhost") == 0;
    g_free(host);
    if ( !local || !path ) return std::nullopt;
    // 这里只看文件名，后台按实际图像签名和大小重新检查。
    // 保留原生文件系统字节而非界面显示名。扩展名比较仅用于区分
    // 图片与一般文件，不能替代后台的签名检查与解码预算。
    ClipboardImage result;
    result.m_file = path.get();
    auto ext      = result.m_file.extension().string();
    if ( g_ascii_strcasecmp(ext.c_str(), ".gif") &&
         g_ascii_strcasecmp(ext.c_str(), ".png") &&
         g_ascii_strcasecmp(ext.c_str(), ".jpg") &&
         g_ascii_strcasecmp(ext.c_str(), ".jpeg") &&
         g_ascii_strcasecmp(ext.c_str(), ".bmp") )
        return std::nullopt;
    return result;
}
}  // namespace

/// @brief 从 GTK 的系统剪贴板读取精确 MIME 表示，覆盖 X11 和 Wayland。
/// @warning 仅由前台输入控件的显式粘贴动作调用。系统可能与剪贴板拥有者通信，
/// 不能逐帧探测，不能预先把图像转成 GdkPixbuf，否则动图只剩第一帧。
std::optional<ClipboardImage> readPlatformClipboardImage()
{
    if ( ownsTextSelection() || !gtk_init_check(nullptr, nullptr) )
        return std::nullopt;
    // GTK 的剪贴板是显示设备上的借用对象，不能在这里释放或清空。
    // 按本次粘贴重新读取目标集合，避免剪贴板管理器切换后的旧缓存。
    auto*    clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    GdkAtom* atoms     = nullptr;
    gint     count     = 0;
    if ( !clipboard ||
         !gtk_clipboard_wait_for_targets(clipboard, &atoms, &count) )
        return std::nullopt;
    // 列表的存储归调用方，原子本身则由 GDK 持有。
    // 先确认非空正长度，后续查找才能合法构造尾后指针。
    std::unique_ptr<GdkAtom, decltype(&g_free)> storage(atoms, g_free);
    if ( !atoms || count <= 0 ) return std::nullopt;
    // 文件管理器可能同时提供缩略图和原始文件，优先使用原始 GIF/文件。
    // 仅请求声明支持的数据，不为普通文字分别请求所有图像格式。
    for ( const auto* mime : { "image/gif",
                               "text/uri-list",
                               "image/png",
                               "image/jpeg",
                               "image/bmp" } ) {
        // 静态原子只借用字符串字面量，不能改为借用临时配置文本。
        // PNG 通常保留截图透明通道，在 GIF 和原始文件之后优先于 JPEG。
        const auto atom = gdk_atom_intern_static_string(mime);
        if ( std::find(atoms, atoms + count, atom) == atoms + count ) continue;
        if ( std::string_view(mime) == "text/uri-list" ) {
            if ( auto file = copiedFile(clipboard) ) return file;
            continue;
        }
        // 按原始编码取得数据，避免 GTK 自动选择返回静态首帧。
        // 选择区可能在列举后变更，目标已经不可用时仍尝试其他候选。
        std::unique_ptr<GtkSelectionData, decltype(&gtk_selection_data_free)>
            data(gtk_clipboard_wait_for_contents(clipboard, atom),
                 gtk_selection_data_free);
        if ( !data ) continue;
        gint        length = 0;
        const auto* bytes =
            gtk_selection_data_get_data_with_length(data.get(), &length);
        // 系统所有权止于本次调用，先检查长度再移交快照。
        if ( !bytes || length <= 0 ) continue;
        if ( static_cast<std::size_t>(length) > CLIPBOARD_IMAGE_LIMIT )
            return ClipboardImage{};
        // 选区数据可能含有嵌入的零字节，绝不能使用 strlen。
        // 结果由任务独占，销毁 GtkSelectionData 后无需任何 GTK 资源。
        ClipboardImage image;
        image.m_bytes.assign(bytes, bytes + length);
        return image;
    }
    return std::nullopt;
}
}  // namespace MMM::UI
