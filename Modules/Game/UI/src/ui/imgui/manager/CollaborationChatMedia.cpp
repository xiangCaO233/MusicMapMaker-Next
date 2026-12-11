#include "CollaborationChatMedia.h"

#include "GalleryImages.h"
#include "config/AppConfig.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "graphic/imguivk/VKTexture.h"
#include "network/collaboration/CollaborationRoom.h"
#include "network/collaboration/CollaborationTypes.h"
#include "runtime/AppThreadPool.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ImGuiFileDialog.h>
#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nfd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <string>
#include <utility>
#include <vector>

/// @file CollaborationChatMedia.cpp
/// @brief 管理协作侧栏中附件从选择到首次可见的生命周期。
///
/// @details 本地草稿只以文件路径交给文件线程，对端附件只以原始字节交给解码器。
/// 两者在界面线程独立轮询，文件线程不访问 ImGui 或当前房间。
/// 聊天协议与聊天历史保留压缩图片，侧栏拥有的像素只在纹理上传前暂存。
/// GPU 对象只在统一资源准备阶段替换或释放，清理不在按钮回调或网络更新中执行。
/// 当前房间变化时先隔离旧状态，再异步清理缓存，消息编号可以安全重用。
namespace MMM::UI
{
namespace
{
/// @brief 内置聊天媒体选择器的固定窗口 ID。
constexpr const char* CHAT_IMAGE_FILE_DIALOG_ID =
    "CollaborationChatImagePicker";
/// @brief 聊天纹理的 GPU 缓存预算，可覆盖窄栏中并排滚动的数张图片。
/// @details 内存预算以解码后图集的 RGBA 字节计量。GIF 原始体积不足以
/// 预测帧全部驻留时占用的显存，不能以网络压缩大小估算。
constexpr std::size_t CHAT_IMAGE_TEXTURE_BUDGET = 32U * 1024U * 1024U;
}  // namespace

/// @brief 打开支持 PNG、JPEG 和 GIF 的聊天附件选择器。
/// @details 选择器沿用当前工作区的文件选择方式和最近目录。
/// 当前会话的附件草稿与房卡封面互不影响，两者使用不同的对话框 ID。
/// 只有确认所选文件才开启读取任务；取消不修改原有草稿。
/// @pre 协作房间仍处于活动状态，发件人已获得本地 PeerId。
/// @warning 用户操作路径：原生桌面对话框可同步等待，但文件读取在文件池进行。
void CollaborationView::openChatImagePicker()
{
    auto& chat = *m_chatImages;
    // 等待已有选择或预检完成，避免在移动端覆盖原生选择的回调，
    // 也避免同次发送的附件内容随两个异步请求完成的先后顺序变化。
    if ( chat.m_pickerPending || chat.m_draftJob.valid() ) return;

    const auto& settings = Config::AppConfig::instance().getEditorSettings();
    const auto& path     = settings.lastFilePickerPath;
    if ( NativeFileDialog::requiresSystemPicker() ||
         settings.filePickerStyle == Config::FilePickerStyle::Native ) {
        // 过滤器和初始目录只约束浏览界面。后台依据字节和尺寸判断格式，
        // 因此改后缀不会启用其他格式的解码器。
        const nfdu8filteritem_t filter{ "Images", "png,jpg,jpeg,gif" };
        chat.m_pickerPending = true;
        PlayPopupOpenFeedback();
        NativeFileDialog::openFileAsync(
            &filter,
            1,
            path.empty() ? nullptr : path.c_str(),
            [this,
             generation = chat.m_roomGeneration,
             lifetime   = std::weak_ptr<const bool>(m_roomCoverPickerLifetime)](
                nfdresult_t result, const std::string& selectedPath) {
                // 结果只能回到打开选择器的房间，不能把上一间的附件带入新会话。
                if ( lifetime.expired() || !m_room->isActive() ||
                     generation != m_room->chatGeneration() )
                    return;
                // 存活检查在读取房间前完成；回调与视图销毁都在 UI 线程。
                // generation 通过后才允许写当前选择标志或草稿。
                m_chatImages->m_pickerPending = false;
                if ( result == NFD_ERROR ) m_chatImages->m_draftFailed = true;
                if ( result == NFD_OKAY && !selectedPath.empty() )
                    loadChatImage(Config::utf8ToPath(selectedPath));
            });
        return;
    }
    if ( ImGuiFileDialog::Instance()->IsOpened(CHAT_IMAGE_FILE_DIALOG_ID) )
        return;
    // 内置浏览器只负责选路径，确定格式和文件体积仍由后台预检处理。
    IGFD::FileDialogConfig config;
    config.path = path.empty() ? "." : path;
    // 协作消息每次接受一张图，选择器本身也限制为单选。
    config.countSelectionMax = 1;
    config.flags             = ImGuiFileDialogFlags_Modal |
                               ImGuiFileDialogFlags_HideColumnType |
                               ImGuiFileDialogFlags_ReadOnlyFileNameField;
    ImGuiFileDialog::Instance()->OpenDialog(
        CHAT_IMAGE_FILE_DIALOG_ID,
        TR("ui.collaboration.chat.image_select").data(),
        ".png,.jpg,.jpeg,.gif",
        config);
    PlayPopupOpenFeedback();
}

/// @brief 关闭内置媒体对话框时把选中文件移交给预检状态机。
/// @details 内置选择器的 Display 返回本轮完成状态，确认和取消均需关闭。
/// 原生选择器由系统回调处理，不占用 ImGuiFileDialog 状态。
/// @warning 有对话框时每帧驱动；不会同步读文件或等待解码。
void CollaborationView::renderChatImagePicker()
{
    // 共享对话框实例还服务于封面、导入等操作。只推进自己打开的 ID，
    // 会话切换也不会关闭其他模块当前持有的对话框。
    auto* dialog = ImGuiFileDialog::Instance();
    if ( !dialog->IsOpened(CHAT_IMAGE_FILE_DIALOG_ID) ) return;
    if ( !m_room->isActive() ) {
        // 在确认前房间断开时，选择器不再能选出跨房间附件。
        dialog->Close();
        return;
    }
    if ( dialog->Display(
             CHAT_IMAGE_FILE_DIALOG_ID,
             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings,
             { 600.0F, 400.0F }) ) {
        // 文件选择器拥有路径字符串；调用方在关闭窗口前转换并按值复制。
        if ( dialog->IsOk() ) {
            loadChatImage(Config::utf8ToPath(dialog->GetFilePathName()));
        }
        dialog->Close();
    }
}

/// @brief 后台预检压缩大小及解码预算，保留 GIF 的原始多个画格。
/// @param path 由本机文件选择器返回的原始文件。
/// @details 检查压缩体积后才读取完整内容，再检查源分辨率和 GIF 的展开上限。
/// 预检仅生成小图集用于确认可解码，网络发送仍保留源图的帧序与播放内容。
/// @warning 由用户确认文件后执行一次，仅排队，不同步访问磁盘。
void CollaborationView::loadChatImage(const std::filesystem::path& path)
{
    auto& chat = *m_chatImages;
    auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
    // 新选择替换旧草稿时先禁用发送，以免用户误发先前已准备的附件。
    // 文件名用于本地预览提示，从未加入协议消息。
    chat.m_draftImage.clear();
    chat.m_draftName   = Config::pathToUtf8(path.filename());
    chat.m_draftFailed = !pool;
    if ( !pool ) return;
    // 任务不捕获视图；关闭房间后不能重新写入任何 UI 或网络状态。
    // 两种文件选择器最终都传实际文件路径。线程只读取预先批准的文件，
    // 不从远程聊天消息中解释本机路径、文件名或链接。
    chat.m_draftJob = pool->enqueue([path] {
        // 压缩字节预算应与传输层一致，避免进入已选状态却永远无法发送。
        auto image = readGalleryImageFile(
            path, Network::Collaboration::MAX_COLLABORATION_CHAT_IMAGE_BYTES);
        // 静态图和 GIF 使用同一受限解码入口。附件通过校验后仍按字节转发，
        // 接收者可在自己的视图中独立开始动画。
        if ( decodeInlineMedia(image, 128U).pixels.empty() ) image.clear();
        return image;
    });
}

/// @brief 从已完成的文件任务收取字节或图集，并按房间代次隔离结果。
/// @details 先切换当前历史，再消费尚可交付的任务。任务不持有房间句柄，
/// 被丢弃的 future 即使随后完成，也不能触发上传或带入新草稿。
/// @warning 每帧最多检查两个 future，使用零等待，旧任务不回调视图。
void CollaborationView::pollChatImages()
{
    auto& chat = *m_chatImages;
    // 房间 ID 可能不变，例如退出后重新加入原房间。用本机历史代次
    // 判断草稿是否有效，不能使用显示名、路由槽位或消息编号代替。
    const auto generation = m_room->chatGeneration();
    if ( chat.m_roomGeneration != generation ) {
        chat.m_roomGeneration = generation;
        // AppThreadPool 的普通 future 析构不等待文件池。释放自己的接收端后，
        // 线程仍可独立结束已排队的解码，结果随共享状态一并销毁。
        chat.m_draftJob  = {};
        chat.m_decodeJob = {};
        chat.m_pendingPixels.reset();
        chat.m_pickerPending = false;
        chat.m_draftImage.clear();
        chat.m_draftName.clear();
        chat.m_draftFailed   = false;
        chat.m_resetTextures = true;
        m_chatInput.fill('\0');
        m_chatSendFailed           = false;
        m_lastRenderedChatSequence = 0;
        // 同一消息编号可能在新房间重用，旧纹理在统一 GPU 阶段释放。
        if ( ImGuiFileDialog::Instance()->IsOpened(CHAT_IMAGE_FILE_DIALOG_ID) )
            ImGuiFileDialog::Instance()->Close();
    }
    // 房间只从历史头部淘汰消息，因此读取一个序号即可推进 GPU 清理水位。
    // 不需要每帧遍历所有媒体或构造活动消息序号集合。
    const auto& messages = m_room->chatMessages();
    chat.m_firstSequence = messages.empty() ? 0U : messages.front().sequence;
    if ( chat.m_draftJob.valid() &&
         chat.m_draftJob.wait_for(std::chrono::seconds{ 0 }) ==
             std::future_status::ready ) {
        // 校验结果移动到草稿，界面随后才会把已选附件加入下一次发送。
        chat.m_draftImage  = chat.m_draftJob.get();
        chat.m_draftFailed = chat.m_draftImage.empty();
    }
    if ( chat.m_decodeJob.valid() &&
         chat.m_decodeJob.wait_for(std::chrono::seconds{ 0 }) ==
             std::future_status::ready ) {
        // 已完成图集暂存到资源准备阶段，绘制阶段不能临时上传纹理。
        chat.m_pendingPixels = chat.m_decodeJob.get();
    }
}

/// @brief 在固定的聊天图片区域排版已缓存图像或尚未准备好的占位。
/// @param sequence 当前房间分配的稳定消息编号。
/// @param image 由 UI 网络循环拥有的编码字节，排队时按值复制。
/// @warning 每帧只读纹理索引；进入可见区域时才开始一次后台解码。
/// @details 以固定高度占位保证图片准备完毕时不改变消息滚动位置。
/// 截断范围只影响绘制和解码，仍将占位加入聊天历史的总内容高度。
void CollaborationView::drawChatImage(std::uint64_t                    sequence,
                                      const std::vector<std::uint8_t>& image)
{
    auto& chat = *m_chatImages;
    // 聊天历史窗按文本行定义高度，附件区域也随 UI 缩放自动调整。
    // 目标宽度绑定当前窗口内容，避免出现图片专有的水平滚动条。
    const ImVec2 box{ std::max(1.0F, ImGui::GetContentRegionAvail().x),
                      ImGui::GetTextLineHeightWithSpacing() * 5.5F };
    const auto   position = ImGui::GetCursorScreenPos();
    // 尚未在 GPU 阶段清理旧代次时即使序号命中也不能显示旧房间的图片。
    if ( ImGui::IsRectVisible(box) && !chat.m_resetTextures ) {
        const auto ready = chat.m_textures.find(sequence);
        if ( ready != chat.m_textures.end() && ready->second.m_texture ) {
            auto& cached = ready->second;
            // 只在可见时刷新最近使用。历史继续往下增长不会使屏幕外
            // 的图片在显存不足时挤掉当前正在阅读的条目。
            cached.m_lastDrawn = ImGui::GetFrameCount();
            // 同一图集随播放时间更换 UV。加载后尺寸不变，讨论滚动不会跳动。
            const auto frame =
                inlineMediaFrame(cached.m_metadata,
                                 cached.m_texture->getImTextureID(),
                                 ImGui::GetTime() - cached.m_startedAt);
            // 纹理图集可以比单帧大得多，缩放只能使用帧的尺寸。
            // 绘制矩形保留源图比例，由窄栏宽度和占位高度共同约束。
            const float scale =
                std::min(box.x / frame.size.x, box.y / frame.size.y);
            const ImVec2 maximum{ position.x + frame.size.x * scale,
                                  position.y + frame.size.y * scale };
            ImGui::GetWindowDrawList()->AddImage(
                frame.texture, position, maximum, frame.uv0, frame.uv1);
        } else {
            // 有缓存键而没有纹理意味着已尝试且失败，继续显示稳定占位。
            // 尚未尝试的附件仅在单槽空闲时启动解码，防止滚动瞬间集中分配。
            const bool failed = ready != chat.m_textures.end();
            if ( !failed && !chat.m_decodeJob.valid() &&
                 !chat.m_pendingPixels ) {
                auto* pool =
                    Runtime::AppThreadPool::instance().getFileThreadPool();
                if ( pool ) {
                    // 复制有界编码后任务可跨帧使用，不借用历史记录的内存，
                    // 因此房主在后续轮次删除旧消息时不会导致悬垂引用。
                    chat.m_decodeSequence = sequence;
                    chat.m_decodeJob      = pool->enqueue([source = image] {
                        return decodeInlineMedia(source, 192U);
                    });
                }
            }
            // 占位文字没有独立的 ImGui 布局尺寸，使用与实际图像相同的绘制矩形。
            // 这样从等待切换到失败时也不会令消息列表重新滚动。
            ImGui::GetWindowDrawList()->AddText(
                position,
                ImGui::GetColorU32(ImGuiCol_TextDisabled),
                TR(failed ? "ui.collaboration.chat.image_unavailable"
                          : "ui.collaboration.chat.image_loading")
                    .data());
        }
    }
    // 保留固定布局占位，离屏图片无需访问解码线程或 GPU。
    ImGui::Dummy(box);
}

/// @brief 将已解码图集接入共享 Vulkan 纹理阶段。
/// @param physical 当前 UI 所用物理设备，用于匹配显存类型。
/// @param device 当前逻辑设备，拥有纹理及对应描述符资源。
/// @param commands GPU 资源上传的临时命令池。
/// @param queue 提交上传的图形队列。
/// @details 缓存占用和历史淘汰统一在这里处理；上传失败也保留同序号状态，
/// 因此 UI 只需观察有纹理、等待结果及校验失败三种状态。
/// @warning 只在新附件准备好或历史淘汰时工作，走统一 GPU 生命周期。
void CollaborationView::reloadChatImages(vk::PhysicalDevice& physical,
                                         vk::Device&         device,
                                         vk::CommandPool&    commands,
                                         vk::Queue&          queue)
{
    auto& chat = *m_chatImages;
    // 即使当前没有待上传图集也要先清空旧代次，确保已关闭房间
    // 不继续驻留显存或受新房间同编号消息的缓存命中影响。
    if ( chat.m_resetTextures ) {
        chat.m_textures.clear();
        chat.m_resetTextures = false;
    }
    // 已经离开历史的条目无法再次被访问，无论是否解码成功都归还缓存槽。
    chat.m_textures.erase(chat.m_textures.begin(),
                          chat.m_textures.lower_bound(chat.m_firstSequence));
    if ( !chat.m_pendingPixels ) return;

    auto pixels = std::move(*chat.m_pendingPixels);
    chat.m_pendingPixels.reset();
    // 文件线程工作期间压缩历史仍可能淘汰该条。如果水位已过去，
    // 直接丢弃图集，避免为没有对应消息的像素分配显存。
    if ( chat.m_decodeSequence < chat.m_firstSequence ) return;
    // 单张图便超过预算时不能靠淘汰其他纹理来满足，本条保留失败占位。
    // shared decoder 的源帧预算还会在这之前限制 CPU 侧的临时分配。
    const auto               imageBytes = pixels.pixels.size();
    ChatImages::ImageTexture prepared;
    if ( imageBytes != 0 && imageBytes <= CHAT_IMAGE_TEXTURE_BUDGET ) {
        // 逐出最久没有实际可见的纹理，滚动回来时可以重新从压缩历史解码。
        // 低频上传阶段才合计显存；失败占位只保留状态不计入预算，
        // 淘汰占位不会减少显存，因此它们在比较器中排在有效纹理后。
        std::size_t bytes = imageBytes;
        for ( const auto& [_, image] : chat.m_textures ) bytes += image.m_bytes;
        while ( bytes > CHAT_IMAGE_TEXTURE_BUDGET ) {
            const auto oldest = std::min_element(
                chat.m_textures.begin(),
                chat.m_textures.end(),
                [](const auto& left, const auto& right) {
                    if ( (left.second.m_bytes == 0) !=
                         (right.second.m_bytes == 0) )
                        return left.second.m_bytes != 0;
                    return left.second.m_lastDrawn < right.second.m_lastDrawn;
                });
            bytes -= oldest->second.m_bytes;
            chat.m_textures.erase(oldest);
        }
        // 预留空间后再上传，避免旧图集与新图集的总像素跨越预算。
        // 使用同一队列和命令池，遵循常规 UI 纹理准备的同步边界。
        prepared.m_texture = std::make_unique<Graphic::VKTexture>(
            pixels.pixels.data(),
            static_cast<int>(pixels.width),
            static_cast<int>(pixels.height),
            physical,
            device,
            commands,
            queue);
        if ( prepared.m_texture->isValid() ) {
            // 首次纹理引用可能需要分配描述符，提前完成以保持聊天绘制轻量。
            static_cast<void>(prepared.m_texture->getImTextureID());
            prepared.m_bytes = imageBytes;
            // 本机开始显示时重新计时，消息发送时间和远端系统时区不影响帧率。
            prepared.m_startedAt = ImGui::GetTime();
            prepared.m_lastDrawn = ImGui::GetFrameCount();
            // 图集上 GPU 后只保留每一帧的布局与计时数据。
            std::vector<unsigned char>{}.swap(pixels.pixels);
            prepared.m_metadata = std::move(pixels);
        } else {
            // Vulkan 创建失败与解码失败统一进入占位状态，避免反复分配。
            prepared.m_texture.reset();
        }
    }
    // 空纹理记为本条失败，防止畸形数据在可见时触发每帧重试。
    chat.m_textures.insert_or_assign(chat.m_decodeSequence,
                                     std::move(prepared));
}
}  // namespace MMM::UI
