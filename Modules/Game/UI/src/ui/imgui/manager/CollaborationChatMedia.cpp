#include "CollaborationChatMedia.h"

#include "config/skin/translation/Translation.h"
#include "graphic/imguivk/VKTexture.h"
#include "network/collaboration/CollaborationRoom.h"
#include "network/collaboration/CollaborationTypes.h"
#include "runtime/AppThreadPool.h"
#include "ui/imgui/ClipboardImage.h"
#include "ui/imgui/MessageInputFrame.h"
#include "ui/imgui/markdown/MarkdownImageCache.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

/// @file CollaborationChatMedia.cpp
/// @brief 管理协作侧栏图片的粘贴、预览和历史缓存。
///
/// @details 文件线程取得独立的剪贴板快照或消息字节，解码后把图集交回 UI。
/// 两者在界面线程独立轮询，文件线程不访问 ImGui 或当前房间。
/// 聊天协议与聊天历史保留压缩图片，侧栏拥有的像素只在纹理上传前暂存。
/// GPU 对象只在统一资源准备阶段替换或释放，清理不在按钮回调或网络更新中执行。
/// 当前房间变化时先隔离旧状态，再异步清理缓存，消息编号可以安全重用。
namespace MMM::UI
{
namespace
{
/// @brief 聊天纹理的 GPU 缓存预算，可覆盖窄栏中并排滚动的数张图片。
/// @details 内存预算以解码后图集的 RGBA 字节计量。GIF 原始体积不足以
/// 预测帧全部驻留时占用的显存，不能以网络压缩大小估算。
constexpr std::size_t CHAT_IMAGE_TEXTURE_BUDGET = 32U * 1024U * 1024U;
}  // namespace

/// @brief 用刚粘贴的剪贴板图像替换当前草稿。
/// @param image 由当前输入框消费的系统剪贴板快照。
/// @details 保留原始编码以便发送；同一次受限解码也生成预览，避免重复展开 GIF。
/// 清除旧附件立即生效。直到最新快照通过校验前，发送按钮都保持禁用。
/// 若最新快照较大或损坏，显示错误并允许继续发送正文，旧附件不会加入消息。
/// @warning 仅在粘贴和切换待处理快照时调用，剪贴板文件读取与解码在文件池执行。
void CollaborationView::pasteChatImage(ClipboardImage image)
{
    auto& chat = *m_chatImages;
    clearChatImageDraft();
    if ( chat.m_draftJob.valid() ) {
        // 替换等待项时不取消正在执行的读取，也不交付它的旧结果。
        // 因此连续粘贴只保留一份最新快照，文件池不会积压解码任务。
        chat.m_queuedPaste  = std::move(image);
        chat.m_draftLoading = true;
        return;
    }

    auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
    if ( pool ) {
        // 任务只拥有快照。视图关闭后即使解码完成，也没有回调能触及已销毁的 UI。
        chat.m_draftJob = pool->enqueue([source = std::move(image)]() mutable {
            // 先限制编码体积，避免为协议必然拒收的内容解码预览。
            auto bytes = std::move(source).read(
                Network::Collaboration::MAX_COLLABORATION_CHAT_IMAGE_BYTES);
            // 草稿只需缩略图，网络负载仍保留原始动画帧和间隔。
            auto pixels = decodeInlineMedia(bytes, 128U);
            // 解码失败时不可向网络提交未通过预检的编码。
            if ( pixels.pixels.empty() ) return ChatImages::DraftImage{};
            return ChatImages::DraftImage{ std::move(bytes),
                                           std::move(pixels) };
        });
    }
    // 停止的线程池也可能拒绝入队，必须退出加载状态以保持聊天正文可发送。
    chat.m_draftLoading = chat.m_draftJob.valid();
    chat.m_draftFailed  = !chat.m_draftLoading;
}

/// @brief 移除草稿、等待的粘贴和未上传图集，不触碰聊天正文。
/// @details 已运行的任务可独立结束。保留 future 以限制同一时刻的草稿解码数量，
/// 并由 m_draftLoading 阻止取消后的任务结果重新进入草稿。
/// 提交成功和房间切换也调用此入口，确保所有清理路径释放同样的资源。
void CollaborationView::clearChatImageDraft()
{
    auto& chat = *m_chatImages;
    chat.m_queuedPaste.reset();
    chat.m_draftImage.clear();
    // 草稿已失效，下一轮资源准备不能再上传这一份待处理图集。
    chat.m_pendingDraftPixels.reset();
    chat.m_draftLoading = false;
    chat.m_draftFailed  = false;
    // 已记录的绘制命令仍可能引用旧纹理，统一资源准备阶段才释放它。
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
        clearChatImageDraft();
        chat.m_resetTextures = true;
        // 焦点和发送反馈都来自旧房间，重置时与正文草稿一起清除。
        m_chatInput.fill('\0');
        m_chatSendFailed           = false;
        m_shouldFocusChatInput     = false;
        m_lastRenderedChatSequence = 0;
    }
    // 房间只从历史头部淘汰消息，因此读取一个序号即可推进 GPU 清理水位。
    // 不需要每帧遍历所有媒体或构造活动消息序号集合。
    const auto& messages = m_room->chatMessages();
    chat.m_firstSequence = messages.empty() ? 0U : messages.front().sequence;
    if ( chat.m_draftJob.valid() &&
         chat.m_draftJob.wait_for(std::chrono::seconds{ 0 }) ==
             std::future_status::ready ) {
        auto draft = chat.m_draftJob.get();
        if ( auto queued = std::exchange(chat.m_queuedPaste, std::nullopt) ) {
            // 更晚的粘贴覆盖这次结果，解码顺序不会改变当前附件。
            pasteChatImage(std::move(*queued));
        } else if ( chat.m_draftLoading ) {
            // 只有仍在加载的任务可交付。取消后的完成事件不能重新创建草稿。
            chat.m_draftLoading = false;
            chat.m_draftFailed  = draft.m_bytes.empty();
            if ( !chat.m_draftFailed ) {
                // 编码和图集来自同一次校验，发送与预览始终对应同一粘贴。
                chat.m_draftImage         = std::move(draft.m_bytes);
                chat.m_pendingDraftPixels = std::move(draft.m_pixels);
            }
        }
    }
    if ( chat.m_decodeJob.valid() &&
         chat.m_decodeJob.wait_for(std::chrono::seconds{ 0 }) ==
             std::future_status::ready ) {
        // 已完成图集暂存到资源准备阶段，绘制阶段不能临时上传纹理。
        chat.m_pendingPixels = chat.m_decodeJob.get();
    }
}

/// @brief 按图集帧的尺寸等比绘制，不使用图集整页的宽高计算比例。
/// @param box 当前聊天列允许的图片范围。
/// @return 实际绘制的宽高，草稿缩略图角落的移除按钮依此定位。
/// @pre 图集纹理和描述符已准备，解码器已验证每帧宽高为正数。
/// @details 调用方负责可见性和布局占位。只有实际提交图像才更新最近可见帧。
/// @warning 每个可见图集每帧调用，只访问已上传的纹理和动画布局。
ImVec2 CollaborationView::ChatImages::ImageTexture::draw(const ImVec2& box)
{
    m_lastDrawn = ImGui::GetFrameCount();
    // 草稿和消息历史使用相同的计时与图集 UV，动画无需逐帧上传纹理。
    const auto frame = inlineMediaFrame(m_metadata,
                                        m_texture->getImTextureID(),
                                        ImGui::GetTime() - m_startedAt);
    // 纵横比按单帧计算；图集可能铺有多列，不参与缩略图宽度估算。
    const float  scale = std::min(box.x / frame.size.x, box.y / frame.size.y);
    const auto   position = ImGui::GetCursorScreenPos();
    const ImVec2 size{ frame.size.x * scale, frame.size.y * scale };
    const ImVec2 maximum{ position.x + size.x, position.y + size.y };
    ImGui::GetWindowDrawList()->AddImage(
        frame.texture, position, maximum, frame.uv0, frame.uv1);
    return size;
}

/// @brief 绘制输入框左上角的草稿预览和移除按钮。
/// @param height 为草稿预留的行高，与正文共享一块输入框背景。
/// @details 读取中和上传失败时沿用缩略图的布局，等待结果时也能移除附件。
/// 预览贴左并限制最大宽度，下一行的正文仍占完整的可用空间。
/// @warning UI 热路径；不等待解码，不创建或销毁 Vulkan 对象。
void CollaborationView::drawChatImageDraft(float height)
{
    auto&       chat   = *m_chatImages;
    const auto& style  = ImGui::GetStyle();
    const auto  origin = ImGui::GetCursorPos();
    // 与正文的内边距对齐。侧栏在停靠过渡中可能暂时没有可用宽度，不能向左偏移。
    const float width   = std::max(0.0F, ImGui::GetContentRegionAvail().x);
    const float padding = std::min(style.FramePadding.x, width * 0.25F);
    ImGui::SetCursorPos(
        { origin.x + padding, origin.y + style.FramePadding.y });
    const auto previewOrigin = ImGui::GetCursorPos();
    // 宽图至多占据左侧缩略图槽，纵向保留空间使正文不会随图像比例上下移动。
    const ImVec2 box{
        std::min(height * 1.75F, std::max(1.0F, width - padding * 2.0F)), height
    };
    ImVec2 itemSize = box;
    if ( ImGui::IsRectVisible(box) ) {
        // 读取或上传期间可能仍驻留前一张的图集，不能拿它预览新的附件。
        if ( !chat.m_draftLoading && !chat.m_pendingDraftPixels &&
             chat.m_draftTexture.m_texture ) {
            itemSize = chat.m_draftTexture.draw(box);
            // 很细的图像仍给移除按钮保留一个可点击范围。
            const float buttonSide = std::min(box.x, ImGui::GetFrameHeight());
            itemSize.x             = std::max(itemSize.x, buttonSide);
            itemSize.y             = std::max(itemSize.y, buttonSide);
        } else {
            // 文本留出右上角小叉的位置，避免长译文盖到移除按钮下方。
            const auto position = ImGui::GetCursorScreenPos();
            auto*      draw     = ImGui::GetWindowDrawList();
            draw->PushClipRect(
                position,
                { position.x + std::max(0.0F, box.x - ImGui::GetFrameHeight()),
                  position.y + box.y },
                true);
            draw->AddText(position,
                          ImGui::GetColorU32(ImGuiCol_TextDisabled),
                          TR(chat.m_draftLoading || chat.m_pendingDraftPixels
                                 ? "ui.collaboration.chat.image_loading"
                                 : "ui.collaboration.chat.image_unavailable")
                              .data());
            draw->PopClipRect();
        }
    }
    // 移除入口依赖最后一项的矩形，图集绘制本身不会提交 ImGui 控件。
    // 给按钮分配独立 ID，避免与侧栏其他使用同一关闭图标的控件冲突。
    ImGui::PushID("CollaborationChatImageDraft");
    ImGui::Dummy(itemSize);
    if ( removePreviewButton(TR("ui.annotation.image.remove").data()) ) {
        clearChatImageDraft();
        // 移除按钮位于正文之前，正文在本帧后续绘制时恢复编辑焦点。
        m_shouldFocusChatInput = true;
    }
    ImGui::PopID();
    // 按固定预览区高度恢复正文位置，不让不同纵横比改变输入行。
    // 状态栏和有效缩略图都从这里进入同一行正文，切换时无需重建输入控件。
    // 预览占位的高度已含上方内边距，此处只再为下方输入行留出项间距。
    ImGui::SetCursorPos(
        { origin.x, previewOrigin.y + height + style.ItemSpacing.y });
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
    // 尚未在 GPU 阶段清理旧代次时即使序号命中也不能显示旧房间的图片。
    if ( ImGui::IsRectVisible(box) && !chat.m_resetTextures ) {
        const auto ready = chat.m_textures.find(sequence);
        if ( ready != chat.m_textures.end() && ready->second.m_texture ) {
            // 只在可见时刷新最近使用，避免离屏历史挤掉当前正在阅读的图片。
            ready->second.draw(box);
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
                ImGui::GetCursorScreenPos(),
                ImGui::GetColorU32(ImGuiCol_TextDisabled),
                TR(failed ? "ui.collaboration.chat.image_unavailable"
                          : "ui.collaboration.chat.image_loading")
                    .data());
        }
    }
    // 保留固定布局占位，离屏图片无需访问解码线程或 GPU。
    ImGui::Dummy(box);
}

/// @brief 检查草稿图集是否有待上传或回收的资源。
/// @return 新解码像素已到，或清空草稿后 GPU 仍持有先前图集时返回 true。
/// @details 后台读取中的草稿不会触发 Vulkan 资源准备，直到结果可用。
/// @warning UI 热路径；不访问 Vulkan 设备或后台任务。
bool CollaborationView::ChatImages::needsDraftTextureReload() const
{
    return m_pendingDraftPixels.has_value() ||
           (m_draftImage.empty() && m_draftTexture.m_texture);
}

/// @brief 上传一个图集，并从聊天历史回收最久未使用的纹理以腾出预算。
/// @param pixels 已解码图集及其帧布局，函数取得像素缓冲所有权。
/// @param physical 用于选择显存类型的物理设备。
/// @param device UI 渲染器当前使用的设备。
/// @param commands 供纹理传输录制的命令池。
/// @param queue 执行图集上传的图形队列。
/// @return 带纹理和动画时钟的缓存项，失败时返回不占用显存的占位。
/// @details 草稿持续显示到发送或移除，因此历史图片不能淘汰它。
/// @warning 仅在资源准备阶段调用；纹理构造可触发 Vulkan 上传同步。
CollaborationView::ChatImages::ImageTexture
CollaborationView::ChatImages::uploadTexture(MarkdownImagePixels pixels,
                                             vk::PhysicalDevice& physical,
                                             vk::Device&         device,
                                             vk::CommandPool&    commands,
                                             vk::Queue&          queue)
{
    const auto   imageBytes = pixels.pixels.size();
    ImageTexture prepared;
    // 当前草稿与历史共享同一预算。单张图超限时无法通过淘汰历史腾出空间。
    std::size_t bytes = imageBytes + m_draftTexture.m_bytes;
    if ( imageBytes == 0 || bytes > CHAT_IMAGE_TEXTURE_BUDGET ) return prepared;

    // 仅有新图集可用时计算总量，空占位不计入预算也不能腾出空间。
    for ( const auto& [_, image] : m_textures ) bytes += image.m_bytes;
    while ( bytes > CHAT_IMAGE_TEXTURE_BUDGET ) {
        // 新图集与草稿已通过单项预算检查。若仍然超额，必有历史图片可供回收。
        // 保留无纹理的失败记录，避免滚回该行后重新解码同一份坏数据。
        const auto oldest = std::min_element(
            m_textures.begin(),
            m_textures.end(),
            [](const auto& left, const auto& right) {
                if ( (left.second.m_bytes == 0) != (right.second.m_bytes == 0) )
                    return left.second.m_bytes != 0;
                return left.second.m_lastDrawn < right.second.m_lastDrawn;
            });
        bytes -= oldest->second.m_bytes;
        m_textures.erase(oldest);
    }

    // 逐出后再上传，避免同一时刻让旧缓存和新图集跨越预算上限。
    prepared.m_texture =
        std::make_unique<Graphic::VKTexture>(pixels.pixels.data(),
                                             static_cast<int>(pixels.width),
                                             static_cast<int>(pixels.height),
                                             physical,
                                             device,
                                             commands,
                                             queue);
    if ( !prepared.m_texture->isValid() ) {
        // 上传失败保留不可用状态，绘制阶段不会重复创建纹理。
        prepared.m_texture.reset();
        return prepared;
    }

    // 预取描述符并记录本机播放起点，显示不依赖发送时间或远端时钟。
    static_cast<void>(prepared.m_texture->getImTextureID());
    prepared.m_bytes     = imageBytes;
    prepared.m_startedAt = ImGui::GetTime();
    prepared.m_lastDrawn = ImGui::GetFrameCount();
    // 图集上 GPU 后只保留每一帧的布局与计时数据。
    std::vector<unsigned char>{}.swap(pixels.pixels);
    prepared.m_metadata = std::move(pixels);
    return prepared;
}

/// @brief 在资源准备阶段上传草稿和历史图集，回收失效的 Vulkan 纹理。
/// @param physical 当前物理设备，用于匹配显存类型。
/// @param device 拥有纹理和描述符资源的逻辑设备。
/// @param commands GPU 资源上传的临时命令池。
/// @param queue 提交上传的图形队列。
/// @details 先回收失效图集，再优先为当前输入的附件预留空间。
/// 历史没有待上传结果时也可能要回收旧草稿，不能跳过整个资源阶段。
/// @warning 仅在图集准备好、草稿移除或历史淘汰时调用。
void CollaborationView::reloadChatImages(vk::PhysicalDevice& physical,
                                         vk::Device&         device,
                                         vk::CommandPool&    commands,
                                         vk::Queue&          queue)
{
    auto& chat = *m_chatImages;
    // 旧历史即使与新房间共享序号也必须清空，不能命中前一代次的纹理。
    if ( chat.m_resetTextures ) {
        chat.m_textures.clear();
        chat.m_resetTextures = false;
    }
    // 历史只从头部移除消息；按区间回收，无需构造当前序号集合。
    chat.m_textures.erase(chat.m_textures.begin(),
                          chat.m_textures.lower_bound(chat.m_firstSequence));

    // 先释放旧草稿再上传新图，保证两份草稿不会同时占用图集预算。
    if ( chat.needsDraftTextureReload() ) {
        chat.m_draftTexture = {};
        if ( chat.m_pendingDraftPixels ) {
            // 草稿被移除时不会有待上传图集。上传失败也要消费像素，避免每帧重试。
            chat.m_draftTexture =
                chat.uploadTexture(std::move(*chat.m_pendingDraftPixels),
                                   physical,
                                   device,
                                   commands,
                                   queue);
            chat.m_pendingDraftPixels.reset();
        }
    }
    if ( !chat.m_pendingPixels ) return;

    auto pixels = std::move(*chat.m_pendingPixels);
    chat.m_pendingPixels.reset();
    // 解码期间历史头可能已经滚出保留范围，丢弃该图集无需分配显存。
    if ( chat.m_decodeSequence < chat.m_firstSequence ) return;
    // 即使上传失败也记录本条状态，避免畸形负载在可见时反复解码。
    chat.m_textures.insert_or_assign(
        chat.m_decodeSequence,
        chat.uploadTexture(
            std::move(pixels), physical, device, commands, queue));
}
}  // namespace MMM::UI
