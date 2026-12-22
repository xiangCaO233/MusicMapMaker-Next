#include "ui/ai/AgentViewControls.h"

#include "AgentChatWidgets.h"
#include "config/Utf8Path.h"
#include "config/skin/translation/Translation.h"
#include "event/core/EventBus.h"
#include "event/ui/UISettingsTabEvent.h"
#include "event/ui/menu/OpenProjectEvent.h"
#include "runtime/AppThreadPool.h"
#include "ui/Icons.h"
#include "ui/UIManager.h"
#include "ui/ai/EditorAgent.h"
#include "ui/imgui/ClipboardImage.h"
#include "ui/imgui/menu/MainMenuTypes.h"
#include "ui/imgui/menu/actions/MainMenuViewActions.h"
#include "ui/utils/NativeFileDialog.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <future>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// @file AgentChatView.cpp
/// @brief 从「查看」菜单打开智能体聊天和模型设置。
/// @details 视图仅管理草稿、滚动位置和本地文件选择；请求在关闭窗口后仍可推进。
/// 模型可调用的谱面工具、远程请求的执行和对话索引都在智能体服务内。
/// 具体模型是否接受附件、提供搜索或返回推理摘要由服务走提供方协议获取。
/// 界面上的选项表达发送前的意愿，必须等模型服务确认，不将能力声明当成功。
/// 搜索结果与模型正文使用同一 Markdown 文本展示，不在图形线程等待网页。
/// 对话在本地历史里能独立删除。发送前仍可改变来源，打开旧对话或切换模型
/// 只改变高亮选择，当前会话内容直到下一次点击发送才进入网络请求。
/// 视图在 UI 线程读取公开状态，只在发送或确认按钮的边沿转交用户意图。
/// 渲染逻辑不能假定流式消息或预览一定属于当前焦点谱面，是否允许提交由
/// 服务按原来的目标会话和版本检查。
///
/// 窗口使用稳定 ImGui ID 记住停靠状态，菜单勾选值跟随窗口关闭按钮。
/// 在途请求由应用帧更新。关闭窗口时丢弃未转写的录音。
/// 隐藏窗口不会销毁服务或停止已发送请求的状态合并，
/// 重新打开后仍可查看结果或通过同一窗口中止。
namespace MMM::UI
{
namespace
{
/// @brief 每次加载的消息数，避免长期对话在每帧产生无界的文本布局。
/// 新开和切换对话均回到最近一页，查看更早的消息仅扩大当前视图的范围，
/// 不发起网络请求，也不改变模型实际收到的历史。
constexpr std::size_t PAGE_SIZE = 32;

/// @brief 用户选择保留在草稿的附件数量。提供方另外验证格式和请求大小。
/// 本机文件选择器只提供扩展名过滤，接受某个条目不代表模型可以解码该文件。
/// 请求前仍必须由服务确认附件存在、大小和媒体类型。
constexpr std::size_t MAX_FILES = 8;

/// @brief 媒体输入格式取决于当前来源和模型。
/// 较老的 OpenAI 文本模型仍可提供语音转写能力，不因此开放音频附件。
/// 识别 Astra 的正式 ID 及其版本快照，让版本固定的配置也能直接送入视频。
/// 文件选择规则不影响使用同一来源时切换思考强度或取消联网搜索。
enum class MediaSupport {
    None,        ///< 没有可用来源。
    Images,      ///< 可附图片。
    Codex,       ///< 由订阅账户返回的模态能力决定音频是否可用。
    Gemini,      ///< 原生图片、音频及视频输入。
    OpenAiAstra  ///< OpenAI Responses API 的 Astra 音视频格式。
};

/// @brief 按适配器屏蔽完全不支持的入口，服务仍会复核模型及文件内容。
struct Capabilities {
    MediaSupport m_media{ MediaSupport::None };  ///< 文件选择器的格式策略。
    bool         m_voice{};                      ///< 可通过该提供方录音转写。
};

/// @brief 根据所选来源和已知模型能力显示可用操作。
/// @param agent 借用当前来源选择、模型 ID 和已设置的来源。
/// @return 没有来源或不认识该来源时全部关闭。
/// @warning 每帧读取本机列表，不查询远程接口。
/// @note 这份能力表只决定 UI 能否触发功能。服务必须独立验证已装配的
/// 适配器、模型和请求状态，调用方无法通过修改 UI 开关扩展能力。
Capabilities capabilities(const EditorAgent& agent)
{
    // 模型名不能单独标识接入方式，同一模型可能来自 API 或本机订阅。
    // 使用当前连接类型判断可选媒体，避免把 API 的转写能力套给 CLI。
    const auto source = std::ranges::find(
        agent.m_sources, agent.m_sourceId, &AgentSource::m_id);
    if ( source == agent.m_sources.end() ) return {};
    const auto& provider = source->m_provider;
    if ( provider == "google" ) return { MediaSupport::Gemini, true };
    if ( provider == "openai" ) {
        // OpenAI 的 Responses 音视频读取要求 Astra。语音转写调用专门模型，
        // 因此此处音频附件限制不影响麦克风按钮。
        const bool astra = agent.m_model == "gpt-6.3-astra" ||
                           agent.m_model.starts_with("gpt-6.3-astra-");
        return { astra ? MediaSupport::OpenAiAstra : MediaSupport::Images,
                 true };
    }
    if ( provider == "anthropic" ) return { MediaSupport::Images, false };
    // 订阅模型的输入模态随账户而变，选择器允许挑选音频。
    // 后台仍需核实所选模型明确声明音频能力，然后才允许传输。
    // 此处不把订阅音频附件与独立的麦克风转写能力绑定。
    if ( provider == "codex" ) return { MediaSupport::Codex };
    if ( provider == "claude" ) return { MediaSupport::Images };
    return {};
}

/// @brief 在下一控件放得下时保持同行，否则沿用 ImGui 默认换行。
/// @param next 第二个按钮的本地化可见标签。
/// @details 边界使用屏幕坐标，计算包括帧内边距和两个控件间距。可用宽度取
/// 现有内容列，停靠窄窗、字体放大或切换语言会自然移动到下一行。
/// @warning
/// 窗口可见时每帧用于一行内的少量按钮，仅读取上一控件和当前内容区几何。
void sameLineIfFits(const char* next)
{
    // 上一按钮的矩形使用屏幕坐标；剩余区域则相对于当前列。
    // 将两者转换到相同坐标系，窗口移动后才能继续正确换行。
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const float  right  = cursor.x + ImGui::GetContentRegionAvail().x;
    const auto&  style  = ImGui::GetStyle();
    const float  width =
        ImGui::CalcTextSize(next).x + style.FramePadding.x * 2.0F;
    if ( ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right )
        ImGui::SameLine();
}

/// @brief 只显示末级文件名，不在聊天中暴露本地目录。
/// @param path 仍由草稿拥有的 UTF-8 路径。
/// @return 借用文件名，依赖原路径字符串继续存活。
/// 同时处理两种分隔符，避免以平台默认路径构造器重新转码。
/// @warning 每帧可调用，不访问文件系统；输入由桌面选择器返回 UTF-8。
std::string_view baseName(std::string_view path)
{
    const auto separator = path.find_last_of("/\\");
    return separator == std::string_view::npos ? path
                                               : path.substr(separator + 1);
}

namespace Chat = Agent::Chat;
/// @brief 图片缩略图仅归输入草稿持有，历史不持有文件，也不存储压缩图片。
/// @details
/// 路径仍是发送入口的唯一依据。缩略图可能经过降采样，不能用作模型输入。
struct Thumbnail {
    std::string                m_key;    ///< 按内容摘要在已有的附件图集里查找。
    std::vector<unsigned char> m_bytes;  ///< 图集被驱逐时可再次提交。
};

/// @brief 只为用户挑选的静态图与动图排队，音视频用文件卡片展示。
/// @param path 选择器提供的本地路径，不接受对话中的 URL。
/// @return 不支持的格式、没有可用线程池时返回无效任务，附件仍可发送。
/// @warning 低频操作，任务按值持有路径，关闭聊天不必与文件线程同步。
std::future<Thumbnail> queuePreview(const std::string& path)
{
    auto*      pool = Runtime::AppThreadPool::instance().get();
    const auto dot  = path.find_last_of('.');
    if ( !pool || dot == std::string::npos ) return {};
    // 这里仅筛选可预览的后缀，不把它当作文件类型验证。
    // 后缀是 ASCII 标识，无需根据当前语言转换完整的 UTF-8 路径。
    auto ext = path.substr(dot + 1);
    for ( auto& c : ext )
        if ( c >= 'A' && c <= 'Z' ) c += 'a' - 'A';
    // 使用已有 PNG、JPEG、GIF 的图片预算。其他模型支持的附件只列名称，
    // 避免把视频交给静态图片解码器或在渲染线程探测文件。
    if ( ext != "png" && ext != "jpg" && ext != "jpeg" && ext != "gif" )
        return {};
    // 附件列表可能随时因切换会话而销毁。
    // 工作线程只持有路径副本，通过返回值交付内容，不捕获视图或 GPU 对象。
    return pool->enqueue([path] {
        ClipboardImage image;
        image.m_file = Config::utf8ToPath(path);
        // 八张预览合计最多持有 12 MiB。超限截图仅在显示副本上缩小。
        // 发送层会再次读取原文件、检查签名和整轮预算。
        auto bytes = std::move(image).read(1536U * 1024U);
        // 用内容标识而非路径作为预览键，同一文件名被覆盖后不会复用旧图。
        // 空结果仅影响本地显示，发送时另行检查原件大小和格式。
        if ( bytes.empty() ) return Thumbnail{};
        return Thumbnail{ clipboardPreviewKey(bytes), std::move(bytes) };
    });
}

/// @brief
/// 与输入框同步增删的草稿附件。异步结果始终跟随其文件，不能按旧下标回填。
struct Attachment {
    std::string m_path;  ///< 本机完整路径只在用户选择发送后交给请求层。
    std::future<Thumbnail> m_pending;  ///< 文件线程任务，移除附件不会阻塞等待。
    Thumbnail              m_image;    ///< 为空时保留带文件名的可移除卡片。
};

/// @brief 在绘制历史前一次性算出底部的真实高度。
/// @details 按同一组尺寸绘制输入子窗，避免错误、录音、长回复改变发送键的位置。
struct ComposerLayout {
    float m_width;  ///< 与阅读列相同，超宽停靠窗两侧留白。
    float m_pad;    ///< 控件与输入底板之间的安全距离。
    float m_input;  ///< 多行框独占的正文高度。
    float m_files;  ///< 有附件才为缩略图和横向滚动条预留高度。
    bool  m_split;  ///< 窄停靠栏将模型选择提前一行。
    /// @brief 组件间距包含在独立行内，向上取整后不挤出外层滚动条。
    /// @warning 排版与绘制必须使用同一帧的样式尺寸。
    float height() const
    {
        // 工具栏通过绝对位置放置，行间没有额外的主题间距。
        // 此高度同时用于扣减历史区和创建输入区，二者必须使用同一次测量。
        return 2 * m_pad + m_files + m_input +
               Chat::buttonSize() * (m_split ? 2 : 1);
    }
};

/// @brief 浮层宽度独立于狭窄的模型按钮，避免长来源名把弹窗撑出视口。
/// @warning 只在请求打开浮层时应用到下一窗口。
void popupWidth()
{
    // 菜单内部需要容纳筛选框和双列控件，不应依赖第一条结果的长度。
    // 限制最大高度，长模型目录和长会话列表都能在菜单内部滚动。
    const float w = std::min(ImGui::GetFontSize() * 20.F,
                             ImGui::GetMainViewport()->WorkSize.x * .92F);
    ImGui::SetNextWindowSizeConstraints(
        { w, 0 }, { w, ImGui::GetMainViewport()->WorkSize.y * .72F });
}

/// @brief 输入栏展示本次对话生效的授权档位，不能使用模型文字构造菜单项。
/// @return 当前按钮实际宽度，模型标题据此扣除左边的固定区域。
/// @warning 每帧只绘制本地枚举，权限不写入持久设置或模型上下文。
float drawAccess(EditorAgent& agent, float available)
{
    /// @brief 模式、标题和说明成组维护，避免界面文案指向错误的权限。
    struct Choice {
        AgentAccess mode;         ///< 仅在用户选中操作时生效。
        const char* label;        ///< 与提示使用同一帧的语言。
        const char* description;  ///< 解释哪些行为会跳过批准。
    };
    // 文案指针只在本帧使用。语言切换后需重新取得缓存的当前版本。
    // 顺序由低到高，首次打开弹层时最先看到的是逐次批准。
    const std::array options{ Choice{ AgentAccess::Ask,
                                      TR_CACHE("ui.agent.ask").data(),
                                      TR_CACHE("ui.agent.ask_hint").data() },
                              Choice{ AgentAccess::Auto,
                                      TR_CACHE("ui.agent.auto").data(),
                                      TR_CACHE("ui.agent.auto_hint").data() },
                              Choice{ AgentAccess::Full,
                                      TR_CACHE("ui.agent.full").data(),
                                      TR_CACHE("ui.agent.full_hint").data() } };
    const auto       selected =
        std::ranges::find(options, agent.m_access, &Choice::mode);
    // 最高档常驻警示色，即使菜单已收起也能辨认当前状态。
    const bool full = agent.m_access == AgentAccess::Full;
    if ( full )
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{ 1.F, .52F, .14F, 1.F });
    if ( Chat::dropdown("##AgentPermissions", selected->label, available) )
        ImGui::OpenPopup("##AgentPermissionsPopup");
    if ( full ) ImGui::PopStyleColor();
    // 必须在弹层提交新项目之前读取按钮几何；否则模型选择器的位置
    // 会随最后一段权限说明的行宽变化，导致弹层打开时工具栏跳动。
    const auto width = ImGui::GetItemRectSize().x;
    popupWidth();
    if ( ImGui::BeginPopup("##AgentPermissionsPopup") ) {
        ImGui::TextDisabled("%s", TR_CACHE("ui.agent.access").data());
        for ( const auto& choice : options ) {
            // 长说明自动折行，避免权限后果只在悬停提示中出现。
            ImGui::Separator();
            if ( choice.mode == AgentAccess::Full )
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImVec4{ 1.F, .52F, .14F, 1.F });
            if ( ImGui::Selectable(choice.label,
                                   choice.mode == agent.m_access) )
                agent.m_access = choice.mode;
            if ( choice.mode == AgentAccess::Full ) ImGui::PopStyleColor();
            ImGui::TextWrapped("%s", choice.description);
        }
        ImGui::EndPopup();
    }
    return width;
}

/// @brief 操作详情只按纯文本绘制，模型无法插入用于确认的链接或按钮。
/// @details 请求在聊天工作线程等待。隐藏窗口不等同批准，重新打开可继续处理。
/// 新项目由应用自己的写入回执标识，打开时复用普通项目打开事件和未保存检查。
/// @warning 仅点击审核入口时构造文件路径，绘制阶段不探测磁盘。
void drawFileActivity(EditorAgent& agent)
{
    if ( !agent.m_approval.empty() ) {
        // 此处不复用聊天消息的富文本解析。命令中的标记应保留原样，
        // 不允许输入内容创建超链接、图片或可交互的额外授权入口。
        ImGui::SeparatorText(TR_CACHE("ui.agent.waiting").data());
        // 代码和文件可能有很多行，滚动正文保留底部的拒绝和确认按钮。
        if ( ImGui::BeginChild("AgentPermissionDetail",
                               { 0, 7 * ImGui::GetTextLineHeightWithSpacing() },
                               ImGuiChildFlags_Borders) )
            ImGui::TextWrapped("%s", agent.m_approval.c_str());
        ImGui::EndChild();
        const auto* yes = TR_CACHE("ui.agent.allow").data();
        // 先绘制拒绝按钮，键盘聚焦到第一个动作不能意外授予文件权限。
        if ( FeedbackButton(TR_CACHE("ui.agent.deny").data()) )
            agent.respond(false);
        sameLineIfFits(yes);
        if ( FeedbackButton(yes) ) agent.respond(true);
    }
    if ( !agent.m_createdProject.empty() ) {
        ImGui::Separator();
        ImGui::TextWrapped("%s", agent.m_createdProject.c_str());
        // 只有原生写入器成功才会填入路径，回复文本不能构造审核按钮。
        // 创建本身不切换工作区，用户仍可继续在当前谱面上工作。
        // 通过项目控制器处理工作区切换，不在聊天 UI 直接加载谱面。
        if ( FeedbackButton(TR_CACHE("ui.agent.review").data(), { -1, 0 }) ) {
            Event::OpenProjectEvent event;
            event.m_projectPath = Config::utf8ToPath(agent.m_createdProject);
            Event::EventBus::instance().publish(event);
        }
    }
}

/// @brief 菜单勾选和窗口关闭共用 m_open；服务由应用帧驱动。
/// 菜单项独占这个对象。它构造时不触发文件读取、认证或订阅任务，也不要求
/// 已打开工程，以便先进行模型设置或发送只包含文字的独立对话。
class AgentWindowToggleAction final : public IMainMenuToggleItemActionHandler
{
public:
    /// @brief 和本地化标题无关的动作标识。
    /// @warning 每帧可查询，只返回静态文本。
    std::string_view operationId() const override
    {
        return "AgentWindowToggleAction";
    }

    /// @brief 返回由菜单及窗口关闭按钮共同写入的布尔值。
    /// @return 菜单管理器持有的动作成员地址，整个动作生命周期内稳定。
    /// @warning 每帧只返回稳定地址，不创建智能体服务。
    bool* value(MainMenuContext&) override { return &m_open; }

    /// @brief 从查看菜单打开时请求焦点，切换不改变谱面。
    /// @details 通用 ToggleItem 已完成值翻转，此处只保存激活的瞬时状态。
    void execute(MainMenuContext&, const MainMenuItemActivation&) override
    {
        m_focus = m_open;
        // 从菜单隐藏正在录音的窗口时立即关闭设备并丢弃未转写音频。
        // 已经发出的聊天和转写任务不依赖窗口可见性。
        if ( !m_open && editorAgent().m_recording ) editorAgent().cancel();
    }

    /// @brief 在主菜单弹窗之外提交可停靠窗口和其内部对话菜单。
    /// @warning 每帧入口，隐藏时直接返回；只有选文件会打开系统选择器。
    void renderDeferred(MainMenuContext& context) override;

private:
    /// @brief 切换时复位草稿及分页，旧附件不能随下一对话发出。
    /// @param agent 当前帧持有的聊天与转写状态。
    void syncDraft(EditorAgent& agent);
    /// @brief 打开、创建及管理本机历史。
    /// @param agent 拥有稳定会话 ID 及历史排序的服务。
    /// @warning 仅对话下拉菜单展开时遍历历史列表。
    void drawChats(EditorAgent& agent);
    /// @brief 绘制正文区，跟随流式输出但保留向上翻阅位置。
    /// @param agent 已合并流式增量的本帧状态。
    /// @warning 可见时每帧排版；文本回放不会执行其中的链接。
    void drawHistory(EditorAgent& agent, const ComposerLayout& layout,
                     UIManager* manager);
    /// @brief 只显示待确认的变更，由用户点击后才提交。
    /// @param agent 当前预览的持有者。
    /// @warning 每帧仅观察已经生成的预览，不重新执行谱面查询。
    void drawPreview(EditorAgent& agent);
    /// @brief 选择媒体文件，原始内容在点击发送后才读取。
    /// @param media 当前来源的音频和视频能力，决定选择器的扩展名。
    /// 文件选择只添加草稿附件。麦克风仍单独采集，录音数据不混进附件。
    /// @warning 低频用户操作，桌面文件对话框会同步阻塞调用。
    void pickAttachments(MediaSupport media);
    /// @brief 按实际宽度安排模型弹层、上行通道和停止操作。
    /// @warning 可见帧调用，展开前不遍历服务目录。
    void drawToolbar(EditorAgent& agent, UIManager* manager,
                     const ComposerLayout& layout);
    /// @brief 模型和思考强度共用一个入口。
    /// @warning 标题只读，配置变动依赖显式选择。
    void drawModels(EditorAgent& agent, UIManager* manager, float width);
    /// @brief 添加本机附件并一次性申请缩略图，不处理模型返回的文件路径。
    void addFile(std::string path);
    /// @brief 绘制独立于文本的媒体托盘。
    /// @warning 每帧仅接收完成的预览，不阻塞等待线程。
    void drawFiles(UIManager* manager, const ComposerLayout& layout);
    /// @brief 在同一底板上组织草稿、附件与发送控件。
    /// @warning 只在明确点击后访问设备或提出请求。
    void drawComposer(EditorAgent& agent, UIManager* manager,
                      const ComposerLayout& layout);

    bool m_wasBusy{};  ///< 接收末帧的正文后仍需跟随滚动。
    bool m_waiting{};  ///< 只在新批准到达时定位一次，允许读长脚本时自由滚动。
    bool m_hadPreview{};    ///< 预览首次出现时跟随到底，之后允许手动回看。
    bool m_open{};          ///< 关闭窗口保留当前运行任务。
    bool m_focus{};         ///< 打开时请求一次键盘焦点。
    bool m_follow{ true };  ///< 手动向上翻阅时暂停自动滚动。
    bool m_forceEnd{};      ///< 新提交时回到最新消息，随后恢复普通滚动策略。
    std::size_t             m_limit{ PAGE_SIZE };  ///< 逐页展开旧消息。
    std::string             m_chatId;              ///< 草稿所属的历史会话身份。
    std::string             m_draft;               ///< 未发送的文字和转写。
    std::vector<Attachment> m_files;    ///< UTF-8 本机路径，仅随本轮提交。
    std::array<char, 160>   m_title{};  ///< 重命名输入只保留当前会话草稿。
};

/// @brief 对话身份发生变化时不把附件或转写带到另一段历史。
/// 同一对话只隐藏窗口时保持草稿。切换或删除对话后再使用之前的片段容易把
/// 用户正在整理的输入送往错误上下文，因此只保留当前活跃对话的草稿。
/// @param agent 当前帧的活动会话，切换成功后再以它的 ID 为准。
/// @warning 每帧仅核对会话标识，不从磁盘重新加载历史。
void AgentWindowToggleAction::syncDraft(EditorAgent& agent)
{
    // 比较服务 ID 而非标题，重命名不应该清空附件或重设滚动位置。
    if ( m_chatId == agent.m_chatId ) return;
    m_chatId = agent.m_chatId;
    m_draft.clear();
    // 清除附件会放弃旧会话未完成的预览结果。
    // 不能按下标把稍后返回的图片合并到新会话的附件列表。
    m_files.clear();
    m_title.fill('\0');
    // 历史窗口复用固定的停靠 ID，换会话不会自动重置其滚动值。
    // 重置分页上限与跟随状态，首帧布局完成后再定位末尾。
    m_limit    = PAGE_SIZE;
    m_follow   = true;
    m_forceEnd = true;
}

/// @brief 最新对话可从下拉菜单切换，编辑标题和删除只影响选定会话。
/// 显式切换与打开设置相互独立。切换后仍可以用同一模型继续写谱，启用的
/// 记忆也不会因为进入另一段历史而意外禁用。
/// @warning 仅弹出列表时遍历历史，不从磁盘重新读取。
/// @param agent 菜单只读当前会话列表，选择或确认后才提交动作。
/// @post 菜单收起时仍保留未提交的重命名文本，切换会话则清空。
void AgentWindowToggleAction::drawChats(EditorAgent& agent)
{
    const auto current =
        std::ranges::find(agent.m_chats, agent.m_chatId, &AgentEntry::m_id);
    const char* caption =
        current == agent.m_chats.end() || current->m_title.empty()
            ? TR_CACHE("ui.agent.new_chat").data()
            : current->m_title.c_str();
    // 会话标题保留实际长度，右侧两个快捷入口始终有独立的点击空间。
    // 标题是弹出菜单的命中区域，两个常驻图标有固定位置。
    // 从内容区左边界计算偏移，保留停靠窗口自己的内边距。
    const float left = ImGui::GetCursorPosX();
    const float space =
        ImGui::GetContentRegionAvail().x - 2 * Chat::buttonSize();
    if ( Chat::dropdown("##AgentConversation", caption, space) )
        ImGui::OpenPopup("##AgentHistoryPicker");
    ImGui::SameLine(left + space);
    if ( Chat::icon("##NewChat",
                    ICON_MMM_PEN,
                    TR_CACHE("ui.agent.new_chat").data()) ) {
        // 新建可能改变会话容器和标题字符串的地址。
        // 立即同步草稿并结束标题栏绘制，不再解引用旧迭代器。
        agent.newChat();
        syncDraft(agent);
        return;
    }
    popupWidth();
    if ( !ImGui::BeginPopup("##AgentHistoryPicker") ) return;
    std::string next;
    // 同名会话可以并存，用户改名也不应改变其菜单焦点。
    // 可选项的内部标签只在单个会话作用域内需要唯一。
    for ( const auto& chat : agent.m_chats ) {
        ImGui::PushID(chat.m_id.c_str());
        // 使用 ID 栈里的唯一键，允许多个对话同名。
        const auto title =
            (chat.m_title.empty()
                 ? std::string(TR_CACHE("ui.agent.untitled").data())
                 : chat.m_title) +
            "###Conversation";
        if ( ImGui::Selectable(title.c_str(), chat.m_id == agent.m_chatId) )
            next = chat.m_id;
        ImGui::PopID();
    }

    // 这些动作的目标固定为当前会话 ID；在下拉列表内选择另一条会先离开。
    bool remove = false;
    bool rename = false;
    // 首轮发送前可能还没有历史记录。
    // 只有当前条目已存在时才提供重命名和删除，避免操作空 ID。
    if ( current != agent.m_chats.end() ) {
        ImGui::Separator();
        ImGui::SetNextItemWidth(-1.0F);
        ImGui::InputTextWithHint("##ChatRename",
                                 TR_CACHE("ui.agent.conversation_title").data(),
                                 m_title.data(),
                                 m_title.size());
        ImGui::BeginDisabled(m_title.front() == '\0');
        rename = FeedbackButton(TR_CACHE("ui.agent.rename").data());
        ImGui::EndDisabled();
        const auto deletion = TR_CACHE("ui.agent.delete_chat").data();
        sameLineIfFits(deletion);
        // 删除本地历史不可撤销，由当前会话的第二个按钮明确确认。
        // 确认框随列表销毁；重新打开时不会把上一次删除确认留给其它对话。
        if ( FeedbackButton(deletion) )
            ImGui::OpenPopup("##AgentDeleteConversation");
        // 确认层和会话选择层各自管理关闭事件。
        // 取消只收起确认层，允许继续选择或重命名其他会话。
        if ( ImGui::BeginPopup("##AgentDeleteConversation") ) {
            ImGui::TextUnformatted(
                TR_CACHE("ui.agent.delete_chat_question").data());
            remove = FeedbackButton(TR_CACHE("ui.agent.delete").data());
            ImGui::SameLine();
            if ( FeedbackButton(TR_CACHE("ui.agent.cancel").data()) || remove )
                ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
    }
    if ( remove || rename ) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();

    // 选项已全部绘制，调用后可安全替换历史列表。
    if ( !next.empty() && next != agent.m_chatId )
        agent.openChat(std::move(next));
    else if ( remove )
        agent.deleteChat(agent.m_chatId);
    else if ( rename ) {
        agent.renameChat(agent.m_chatId, m_title.data());
        m_title.fill('\0');
    }
    syncDraft(agent);
}

/// @brief 历史区独立滚动，底部的草稿不会被摘要、预览或错误提示顶走。
/// @warning 每帧只排版已展开的页，不为不可见历史打开媒体。
/// @param agent UI 线程已经合并流式增量的消息视图。
/// @param layout 本帧输入区的最终尺寸，历史不能侵占下方的发送按钮。
/// @param manager 无来源时用于跳转设置，允许在无工作区的测试中为空。
void AgentWindowToggleAction::drawHistory(EditorAgent&          agent,
                                          const ComposerLayout& layout,
                                          UIManager*            manager)
{
    const float lines = ImGui::GetTextLineHeightWithSpacing();
    const float height =
        std::max(2.F * lines,
                 ImGui::GetContentRegionAvail().y - layout.height() -
                     ImGui::GetStyle().ItemSpacing.y);
    // 绘制列和输入区等宽。背景透出窗口主题，避免给正文另套面板。
    // 背景和滚动条仍横跨停靠区，额外留白只作用于阅读列。
    // 长文本的换行边界与输入卡片对齐，缩窄窗口时不保留固定侧边距。
    const float inset = std::max(
        0.F, (ImGui::GetContentRegionAvail().x - layout.m_width) * .5F);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        { inset + layout.m_pad, layout.m_pad });
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4{});
    const bool visible = ImGui::BeginChild(
        "AgentHistory", { 0, height }, ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if ( visible ) {
        // 沿用上一帧的滚动上限判断用户是否在读历史；只有主动发送才强制回底。
        m_follow = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - lines;
        const auto count = agent.m_messages.size();
        // 从末尾向前截取，空历史和不足一页时不能让无符号计数下溢。
        // 点击加载后从下一帧扩大范围，不在当前遍历过程中改变起点。
        const auto first = count > m_limit ? count - m_limit : 0;
        if ( first && FeedbackButton(TR_CACHE("ui.agent.older").data()) ) {
            m_limit += PAGE_SIZE;
            m_follow = false;
        }
        // 索引始终相对于完整会话，不从当前分页起点重新编号。
        // 展开更早消息后，现有回复的摘要折叠状态仍属于原来的行。
        for ( std::size_t i = first; i < count; ++i ) {
            ImGui::PushID(static_cast<int>(i));
            Chat::message(agent.m_messages[i]);
            ImGui::PopID();
        }
        // 已有错误时直接呈现诊断，不让空会话引导占据首屏。
        // 错误和连接进度优先占据阅读区，防止首轮失败时提示被空态推到屏外。
        // 只有尚未绑定连接时，引导页才需要触发工作区导航。
        if ( !count && agent.m_error.empty() && agent.m_status.empty() &&
             Chat::welcome(agent.m_sources.empty()) && manager )
            manager->openSettingsWindow(Event::SettingsTab::AgentModels);
        if ( agent.m_recording )
            ImGui::TextDisabled("%s", TR_CACHE("ui.agent.recording").data());
        else if ( !agent.m_status.empty() )
            ImGui::TextDisabled("%s", agent.m_status.c_str());
        const bool preview = !agent.m_preview.empty();
        drawPreview(agent);
        // 权限等待不会产生新的文本增量。回看历史时也要让首次请求进入视口，
        // 否则后台已在等用户确认，界面却一直停在旧消息。
        // 点击响应会同步清空卡片，下一条请求即使紧接到达也要重新定位。
        if ( !m_waiting && !agent.m_approval.empty() ) m_forceEnd = true;
        drawFileActivity(agent);
        m_waiting = !agent.m_approval.empty();
        if ( !agent.m_error.empty() )
            ImGui::TextWrapped("%s", agent.m_error.c_str());
        // 最后一个增量和预览可能在 busy 变回 false 的同一帧抵达。
        // 最后一个增量可能与任务完成信号在同帧到达。
        // 保留上一帧的运行标记，让最终正文和确认区也能进入视口。
        // 用户正在回看历史时，仅主动提交、切换会话和新审批改变阅读位置。
        if ( m_forceEnd || (m_follow && (agent.m_busy || m_wasBusy ||
                                         preview != m_hadPreview)) )
            ImGui::SetScrollHereY(1.F);
        m_wasBusy    = agent.m_busy;
        m_hadPreview = preview;
        m_forceEnd   = false;
    }
    ImGui::EndChild();
}
/// @brief 待提交计划提供可独立滚动的文本预览，长结果不压住聊天输入。
/// 预览内容可能含有多个对象的时间和轨道变更，保留原生换行让用户逐项检查。
/// 模型的新文本增量不会直接执行谱面动作。服务在预览存在时阻止同一窗口的
/// 新请求重新竞争目标，用户先读取描述并选择应用或丢弃。
/// 只展示已经发布的冻结计划。选择「丢弃修改」仍保留模型生成的正文，
/// 界面不从说明性的 Markdown 文本里重新推断任何编辑操作。
/// @warning 展示已冻结预览；点击动作是唯一提交路径。
void AgentWindowToggleAction::drawPreview(EditorAgent& agent)
{
    // 没有待处理计划时不分配正文附近的可滚动区域。
    if ( agent.m_preview.empty() ) return;
    ImGui::SeparatorText(TR_CACHE("ui.agent.preview").data());
    // 候选编辑可以包含大量物件，预览内部滚动以保持决策按钮可达。
    // 预览文本按纯文本展示，谱面名称中的标记不能生成额外的交互控件。
    if ( ImGui::BeginChild(
             "AgentEditPreview",
             ImVec2(0.0F, 4 * ImGui::GetTextLineHeightWithSpacing()),
             ImGuiChildFlags_Borders) )
        ImGui::TextWrapped("%s", agent.m_preview.c_str());
    ImGui::EndChild();
    // 两个按钮并列时保持各自文字可见，窄窗把丢弃按钮放在下一行。
    const auto decline = TR_CACHE("ui.agent.decline").data();
    // 应用前服务还会检查焦点、原会话代次和修订，预览只是说明当前候选变更。
    if ( FeedbackButton(TR_CACHE("ui.agent.apply").data()) ) agent.decide(true);
    sameLineIfFits(decline);
    if ( FeedbackButton(decline) ) agent.decide(false);
}

/// @brief 仅把选择器返回的路径复制到草稿，重复文件保持单份。
/// 取消文件选择不会动已经附加的文件。顺序沿用选取批次，重选已有路径
/// 不追加重复条目。构造请求时服务才读取路径指向的内容。
/// @warning 只能由附件按钮触发，避免在后台或窗口打开时访问系统选择器。
/// @param media 由本轮选择的连接计算，限制系统对话框展示的格式。
/// @pre 已配置来源，当前没有进行中的发送、录音或待确认修改。
void AgentWindowToggleAction::pickAttachments(MediaSupport media)
{
    // 第一组展示当前适配器可直接提交的全部格式，第二组便于只选择音频。
    // WebM 作为视频处理，需要由原生支持 WebM 视频的来源接收。
    constexpr const char* images = "png,jpg,jpeg,webp";
    const bool            gemini = media == MediaSupport::Gemini;
    const bool            astra  = media == MediaSupport::OpenAiAstra;
    const bool            codex  = media == MediaSupport::Codex;
    const char*           all =
        gemini  ? "png,jpg,jpeg,webp,gif,mp4,mov,webm,wav,mp3,m4a,ogg,flac,aac"
        : astra ? "png,jpg,jpeg,webp,mp4,wav,mp3,m4a,ogg"
        : codex ? "png,jpg,jpeg,webp,wav,mp3,ogg,m4a"
                : images;
    // 筛选器仅在系统对话框打开期间借用翻译和扩展名。
    // 纯图片来源只传第一项，避免显示一个实际上无法发送的音频分类。
    const std::array<nfdu8filteritem_t, 2> filters{
        nfdu8filteritem_t{ TR_CACHE("ui.agent.attach").data(), all },
        nfdu8filteritem_t{ TR_CACHE("ui.agent.attach_audio").data(),
                           gemini ? "wav,mp3,m4a,ogg,flac,aac"
                                  : "wav,mp3,m4a,ogg" }
    };
    std::vector<std::string> picked;
    if ( NativeFileDialog::openFiles(picked,
                                     filters.data(),
                                     gemini || astra || codex ? 2 : 1,
                                     nullptr) != NFD_OKAY )
        return;
    // 路径统一作为 UTF-8 保存，使文件列表与上传层使用一致的输入。
    for ( auto& path : picked ) addFile(std::move(path));
}

/// @brief 只在选择或请求失败恢复时登记一次预览，绘制帧不解析本地文件。
/// @param path 当前草稿将要发送的原件。
void AgentWindowToggleAction::addFile(std::string path)
{
    // 先检查总数和路径再提交任务，一次多选也不能突破本轮附件预算。
    // 保留不同目录下的同名文件，展示时才去掉目录前缀。
    if ( m_files.size() >= MAX_FILES ||
         std::ranges::find(m_files, path, &Attachment::m_path) !=
             m_files.end() )
        return;
    auto preview = queuePreview(path);
    m_files.push_back({ std::move(path), std::move(preview), {} });
}

/// @brief 横向滚动的附件托盘，移除按钮始终跟随对应卡片。
/// @warning 零等待接收文件线程的结果，不等待解码或纹理上传。
/// @param manager 仅用于把已准备好的图片提交给共享预览组件。
/// @param layout 预先给横向滚动条留位，使增删附件时工具栏高度稳定。
/// @details 展示顺序与发送顺序相同，预览完成顺序不影响附件位置。
void AgentWindowToggleAction::drawFiles(UIManager*            manager,
                                        const ComposerLayout& layout)
{
    if ( layout.m_files == 0 ) return;
    const float em = ImGui::GetFontSize();
    // 即使当前只有一张图也预留滚动条的高度。
    // 后续再添加附件时无需缩小已经显示的缩略图。
    const float side =
        layout.m_files - ImGui::GetStyle().ScrollbarSize - layout.m_pad;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4{});
    if ( ImGui::BeginChild("AgentAttachments",
                           { 0, layout.m_files },
                           ImGuiChildFlags_None,
                           ImGuiWindowFlags_HorizontalScrollbar) ) {
        // 先完成遍历再删除，确保同一帧只对点击时指向的附件生效。
        std::size_t remove = m_files.size();
        for ( std::size_t i = 0; i < m_files.size(); ++i ) {
            if ( i ) ImGui::SameLine();
            auto& item = m_files[i];
            // 无效任务表示不可预览或结果已经取走。零时长查询只探测完成状态，
            // 只有确认就绪后才取值，不能为了赶在这一帧显示而等待文件线程。
            if ( item.m_pending.valid() &&
                 item.m_pending.wait_for(std::chrono::seconds(0)) ==
                     std::future_status::ready )
                item.m_image = item.m_pending.get();
            const auto name = baseName(item.m_path);
            ImGui::PushID(static_cast<int>(i));
            // 图片缓存按摘要索引。图集首次可见才排队，不把路径当成远程链接。
            // 媒体预览复用编辑器的纹理管理，文件卡片只绘制标题。
            // 绘制阶段没有权限重新从原始路径加载附件。
            if ( !item.m_image.m_key.empty() )
                drawClipboardPreview(manager,
                                     item.m_image.m_key,
                                     item.m_image.m_bytes,
                                     side,
                                     side);
            else {
                const auto p = ImGui::GetCursorScreenPos();
                ImGui::Dummy({ side * 1.72F, side });
                auto*      draw = ImGui::GetWindowDrawList();
                const auto end  = ImGui::GetItemRectMax();
                draw->AddRectFilled(
                    p, end, ImGui::GetColorU32(Chat::surface(.17F)), .55F * em);
                // 文件名可能包含 ## 或极长的 Unicode 字符串。裁剪只作用于绘制，
                // 不从被截断的展示名称反推待删除文件。
                draw->PushClipRect(p, { end.x - .3F * em, end.y }, true);
                draw->AddText({ p.x + em * .45F, p.y + em * .48F },
                              ImGui::GetColorU32(ImGuiCol_Text),
                              ICON_MMM_FILE);
                draw->AddText({ p.x + em * .45F, end.y - em * 1.45F },
                              ImGui::GetColorU32(ImGuiCol_Text),
                              name.data());
                draw->PopClipRect();
            }
            if ( ImGui::IsItemHovered() ) ImGui::SetTooltip("%s", name.data());
            ImGui::SameLine(0, 1.F);
            if ( Chat::icon("##RemoveFile",
                            ICON_MMM_CLOSE,
                            TR_CACHE("ui.agent.remove_attachment").data()) )
                remove = i;
            ImGui::PopID();
        }
        // 先结束所有借用附件的绘制操作再删除。
        // 空列表的布局调整留到下一帧，保证本帧输入框仍使用相同高度预算。
        if ( remove < m_files.size() )
            m_files.erase(m_files.begin() +
                          static_cast<std::ptrdiff_t>(remove));
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

/// @brief 模型弹层与设置页共享选择逻辑，切换时不会立即发出请求。
/// @warning 闭合状态只显示所选模型和非默认强度，不展开来源目录。
/// @param agent 当前选项与最近一次实际用量。
/// @param manager 用于从快捷选择导航到完整的连接管理页。
/// @param width 工具栏已为固定操作预留空间后的剩余宽度。
void AgentWindowToggleAction::drawModels(EditorAgent& agent, UIManager* manager,
                                         float width)
{
    const auto* title = agent.m_model.empty()
                            ? TR_CACHE("ui.agent.pick_model").data()
                            : agent.m_model.c_str();
    // 常用强度显示在模型右侧；默认值无需额外占据狭窄的工具栏。
    const auto* effort =
        agent.m_effort == "high"     ? TR_CACHE("ui.agent.effort_high").data()
        : agent.m_effort == "medium" ? TR_CACHE("ui.agent.effort_medium").data()
        : agent.m_effort == "low"    ? TR_CACHE("ui.agent.effort_low").data()
                                     : nullptr;
    // 只在需要拼接强度时创建临时显示文本。
    // 该字符串需覆盖下拉按钮和悬停提示的绘制周期，不保存到模型 ID。
    std::string label;
    if ( effort && !agent.m_model.empty() ) {
        label = std::string(title) + "  " + effort;
        title = label.c_str();
    }
    // 圆环属于模型用量。把它紧靠实际标签放置，宽屏不会与标签分居两端。
    // 提供方可能只返回计数，没有上下文上限。
    // 这种情况仍保留可悬停的用量提示，尚未收到任何数据时则让出空间。
    const bool  usage = agent.m_contextLimit > 0 || agent.m_inputTokens > 0 ||
                        agent.m_outputTokens > 0;
    const float ring  = usage ? Chat::buttonSize() : 0.F;
    const float size  = std::max(
        1.F,
        std::min(width - ring,
                 ImGui::CalcTextSize(title).x + 2.F * ImGui::GetFontSize()));
    // 先扣掉整组宽度再右对齐，避免圆环出现时按钮右边界跳动。
    // 圆环与标题之间的空白已含在各自的点击框里。
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + width - size - ring);
    if ( usage ) {
        Chat::usage(agent);
        ImGui::SameLine(0, 0);
    }
    // 用量提示在生成期间仍可查看，禁用范围只覆盖改变模型的操作。
    ImGui::BeginDisabled(agent.m_busy || agent.m_recording ||
                         !agent.m_preview.empty());
    if ( Chat::dropdown("##AgentModels", title, size) ) {
        // 没有配置来源时不展示空列表，直接跳到可绑定连接的设置页。
        if ( agent.m_sources.empty() && manager )
            manager->openSettingsWindow(Event::SettingsTab::AgentModels);
        else
            ImGui::OpenPopup("##AgentModelPicker");
    }
    popupWidth();
    // 模型和思考强度与设置页读取同一份选择。
    // 共享谱面和搜索偏好仅在设置中管理，不随弹层开关重置。
    if ( ImGui::BeginPopup("##AgentModelPicker") ) {
        drawAgentModelControls();
        ImGui::Separator();
        if ( FeedbackButton(TR_CACHE("ui.agent.settings").data(), { -1, 0 }) &&
             manager ) {
            manager->openSettingsWindow(Event::SettingsTab::AgentModels);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::EndDisabled();
}

/// @brief 底部工具栏的首尾固定，中间空间留给用量与可变长度模型名。
/// @warning 每帧根据实际列宽布局。只有明确的点击动作才触发文件选择或录音。
/// @param agent 当前帧的任务状态，按钮激活后可能立即改变。
/// @param manager 从模型入口跳转到编辑器的设置标签。
/// @param layout 决定模型是否单占一行，不在绘制中临时切换行数。
void AgentWindowToggleAction::drawToolbar(EditorAgent&          agent,
                                          UIManager*            manager,
                                          const ComposerLayout& layout)
{
    const auto  caps   = capabilities(agent);
    const float button = Chat::buttonSize();
    const auto  start  = ImGui::GetCursorScreenPos();
    const float width  = ImGui::GetContentRegionAvail().x;
    const bool  wait   = agent.m_busy || !agent.m_preview.empty();
    const bool  locked = wait || agent.m_recording;
    // 窄窗模型单独一行；用量圆环跟随模型，其余操作仍在末行。
    const float y     = start.y + (layout.m_split ? button : 0.F);
    const auto  place = [&](float x, float top) {
        ImGui::SetCursorScreenPos({ start.x + x, top });
    };
    // 录音期间不能选择新附件，但仍需保留确认转写和停止入口。
    // 输入锁只覆盖修改草稿的操作，不包住整条工具栏。
    ImGui::BeginDisabled(locked);
    place(0, y);
    ImGui::BeginDisabled(caps.m_media == MediaSupport::None ||
                         m_files.size() >= MAX_FILES);
    const auto attach = caps.m_media == MediaSupport::Images
                            ? TR_CACHE("ui.agent.attach_image").data()
                            : TR_CACHE("ui.agent.attach").data();
    if ( Chat::icon("##AgentAttach", ICON_MMM_PLUS, nullptr) )
        pickAttachments(caps.m_media);
    if ( ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) )
        ImGui::SetTooltip(
            "%s\n%s", attach, TR_CACHE("ui.agent.attach_limit").data());
    ImGui::EndDisabled();
    // 仅将按钮右侧的空间交给模型名，超长模型名不会把麦克风挤到窗口外。
    // 加号和右侧的语音、发送按钮始终预留固定位置。
    // 窄窗口把模型选择移到单独一行，权限入口留在加号旁边。
    // 两行布局的模型标题不再重复扣除权限按钮宽度。
    place(button, y);
    const auto  access = drawAccess(agent, std::max(1.F, width - 3 * button));
    const float available =
        layout.m_split ? width : width - 3 * button - access;
    ImGui::EndDisabled();
    place(layout.m_split ? 0.F : button + access, start.y);
    drawModels(agent, manager, available);

    // 开始、完成转写和丢弃录音相互独立。录音时保留右侧停止按钮以便取消。
    place(width - 2 * button, y);
    ImGui::BeginDisabled(wait || (!caps.m_voice && !agent.m_recording));
    const auto voice = agent.m_recording
                           ? TR_CACHE("ui.agent.transcribe").data()
                           : TR_CACHE("ui.agent.record").data();
    if ( Chat::icon("##AgentMicrophone",
                    agent.m_recording ? ICON_MMM_CHECK : nullptr,
                    nullptr) )
        agent.record();
    if ( ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) )
        ImGui::SetTooltip("%s\n%s",
                          voice,
                          caps.m_voice
                              ? TR_CACHE("ui.agent.record_limit").data()
                              : TR_CACHE("ui.agent.voice_unavailable").data());
    ImGui::EndDisabled();
    // 在处理完麦克风动作后重新检查任务状态。
    // 录音刚开始或刚转入识别时，右侧同一个位置应立即切换成取消。
    place(width - button, y);
    if ( agent.m_busy || agent.m_recording ) {
        if ( Chat::icon("##AgentStop",
                        nullptr,
                        TR_CACHE("ui.agent.stop").data(),
                        true) )
            agent.cancel();
        return;
    }
    // 显式点击发送避免输入法确认和多行编辑误投。发送失败时保留原件与草稿。
    ImGui::BeginDisabled(wait || (m_draft.empty() && m_files.empty()) ||
                         agent.m_sourceId.empty() || agent.m_model.empty());
    if ( Chat::icon(
             "##AgentSend", nullptr, TR_CACHE("ui.agent.send").data(), true) ) {
        // 路径按用户指定的顺序传给后台，不能用有损预览替代。
        // 提交被同步拒绝时继续保留可编辑草稿，异步失败则由服务返还原件路径。
        std::vector<std::string> paths;
        for ( const auto& item : m_files ) paths.push_back(item.m_path);
        if ( agent.send(m_draft, std::move(paths)) ) {
            m_draft.clear();
            m_files.clear();
            m_forceEnd = true;
        }
    }
    ImGui::EndDisabled();
}

/// @brief 输入卡片将媒体、文本和工具栏放在同一圆角底板内。
/// @warning 不改变全局控件样式；子窗口的大小与历史预留量严格一致。
/// @param agent 决定草稿是否可写，录音结束后由外层合入转写。
/// @param manager 附件区与底部模型入口共用的工作区。
/// @param layout 包含附件、输入、工具条的分段高度，单位均为像素。
void AgentWindowToggleAction::drawComposer(EditorAgent&          agent,
                                           UIManager*            manager,
                                           const ComposerLayout& layout)
{
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() +
                         (ImGui::GetContentRegionAvail().x - layout.m_width) *
                             .5F);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,
                        ImGui::GetFontSize() * 1.22F);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        { layout.m_pad, layout.m_pad });
    ImGui::PushStyleColor(ImGuiCol_ChildBg, Chat::surface(.095F));
    const bool visible = ImGui::BeginChild(
        "AgentComposer",
        { layout.m_width, layout.height() },
        ImGuiChildFlags_AlwaysUseWindowPadding,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if ( visible ) {
        // 子窗口和多行输入都有自己的滚动行为。明确各段的起点以免不同主题的
        // ItemSpacing 叠加到高度预算之外，导致按钮被裁掉。
        auto pos = ImGui::GetCursorScreenPos();
        drawFiles(manager, layout);
        pos.y += layout.m_files;
        ImGui::SetCursorScreenPos(pos);
        // 多行编辑器保留自身的选择、输入法和滚动行为。
        // 仅隐藏底色和描边，让它与附件区共用外层卡片的视觉边界。
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4{});
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.F);
        ImGui::BeginDisabled(agent.m_busy || !agent.m_preview.empty() ||
                             agent.m_recording);
        dynamicInputTextMultiline("##AgentPrompt",
                                  m_draft,
                                  { -1, layout.m_input },
                                  ImGuiInputTextFlags_WordWrap);
        const bool focused = ImGui::IsItemActive();
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        // 占位文案不写入草稿，聚焦后不覆盖输入法候选或插入光标。
        if ( !focused && m_draft.empty() && !agent.m_recording ) {
            auto pad = ImGui::GetStyle().FramePadding;
            ImGui::GetWindowDrawList()->AddText(
                { pos.x + pad.x, pos.y + pad.y },
                ImGui::GetColorU32(ImGuiCol_Text, .52F),
                TR_CACHE("ui.agent.prompt").data());
        }
        ImGui::SetCursorScreenPos({ pos.x, pos.y + layout.m_input });
        drawToolbar(agent, manager, layout);
    }
    ImGui::EndChild();
}
/// @brief 在停靠布局内运行窗口；模型设置跳转只打开设置标签。
/// @param context 延迟菜单阶段用于访问工作区和 UI 缩放。
/// @details 第一次以浮窗尺寸出现，用户可拖进已有停靠区或关闭。把模型设置
/// 放在顶部方便切换来源，正文和输入文字仍可在后台接收和保留。
/// @warning 每帧调用；没有可见内容时不构建浮动窗口和表单。
void AgentWindowToggleAction::renderDeferred(MainMenuContext& context)
{
    if ( !m_open ) return;
    auto& agent = editorAgent();
    syncDraft(agent);

    // 菜单打开是一项一次性请求，不能在每帧重抢键盘焦点。
    // 首次尺寸只用于没有保存过布局的窗口，恢复停靠后由工作区接管。
    if ( std::exchange(m_focus, false) ) ImGui::SetNextWindowFocus();
    ImGui::SetNextWindowSize(
        ImVec2(465.0F * context.dpiScale, 680.0F * context.dpiScale),
        ImGuiCond_FirstUseEver);
    // ImGui 停靠保存以固定后缀为标识，切换语言不重建窗口。
    const std::string label =
        std::string(TR_CACHE("ui.agent.title").data()) + "###EditorAgentChat";
    if ( ImGui::Begin(label.c_str(), &m_open, ImGuiWindowFlags_NoCollapse) ) {
        // 恢复失败草稿和转写先于高度计算，避免恢复图片的首帧遮挡工具栏。
        if ( !agent.m_retryText.empty() || !agent.m_retryFiles.empty() ) {
            m_draft = std::exchange(agent.m_retryText, {});
            m_files.clear();
            for ( auto& path : agent.m_retryFiles ) addFile(std::move(path));
            agent.m_retryFiles.clear();
        }
        // 转写结果一次性追加到当前草稿，允许继续修改再发送。
        // 不直接触发提交，避免识别错误或意外录音进入对话。
        if ( !agent.m_transcript.empty() ) {
            if ( !m_draft.empty() ) m_draft.push_back(' ');
            m_draft.append(agent.m_transcript);
            agent.m_transcript.clear();
        }
        // 顶栏仅保留会话标题、创建和设置。等待时仍允许查看来源与记忆。
        const float right =
            ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        ImGui::BeginDisabled(agent.m_busy || agent.m_recording ||
                             !agent.m_preview.empty());
        drawChats(agent);
        ImGui::EndDisabled();
        ImGui::SameLine(right - Chat::buttonSize());
        if ( Chat::icon("##AgentSettings",
                        ICON_MMM_COG,
                        TR_CACHE("ui.agent.settings").data()) &&
             context.sourceManager )
            context.sourceManager->openSettingsWindow(
                Event::SettingsTab::AgentModels);
        // 宽屏限制阅读行长，窄屏使用全部可用空间。高度使用整数像素；
        // 多行输入自行滚动，不会因粘贴长提示词挤掉阅读区。
        const float em    = ImGui::GetFontSize();
        const float width = std::min(46 * em, ImGui::GetContentRegionAvail().x);
        const float pad   = std::ceil(.58F * em);
        const float input =
            std::ceil(3 * em + 2 * ImGui::GetStyle().FramePadding.y);
        const float files =
            m_files.empty()
                ? 0.F
                : std::ceil(em * 4.5F + ImGui::GetStyle().ScrollbarSize + pad);
        // 窄窗需要同时留出附件、语音、发送三个入口和可点击的模型标题。
        // 分行阈值以实际按钮尺寸表示，随字体缩放和皮肤行高同步变化。
        const ComposerLayout layout{
            width, pad, input, files, width - 2 * pad < 11 * Chat::buttonSize()
        };
        drawHistory(agent, layout, context.sourceManager);
        drawComposer(agent, context.sourceManager, layout);
    }
    // Begin 的返回值仅决定内容绘制。折叠窗口也要归还 ImGui 窗口栈。
    ImGui::End();
    // 同样处理标题栏关闭按钮。不会从可见性事件启动语音转写或发送数据。
    if ( !m_open && agent.m_recording ) agent.cancel();
}
}  // namespace

/// @brief 让查看菜单独占一个聊天视图，服务继续由 UIManager 维护。
/// @return 行为与计时线等窗口开关一样的通用菜单动作。
/// 构造阶段无需假定 ImGui 已运行，停靠窗口随首次可见帧创建。
std::unique_ptr<IMainMenuToggleItemActionHandler>
createAgentWindowToggleAction()
{
    return std::make_unique<AgentWindowToggleAction>();
}
}  // namespace MMM::UI
