#include "ui/ai/AgentViewControls.h"

#include "../imgui/manager/EditorAccountForm.h"
#include "config/skin/translation/Translation.h"
#include "ui/ai/EditorAgent.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

/// @file AgentSettingsView.cpp
/// @brief 桌面智能体的模型来源、下一轮发送偏好与记忆管理。
/// @details 视图仅持有表单草稿，后台的模型目录与持久化状态由服务维护。
/// 来源 ID 是可配置实例的身份，模型 ID 只在该来源下有效。相同平台的两个
/// 账户可以拥有不同的模型权限，因此合并显示时仍然按来源实例分组。
/// 对话内容、谱面授权及附件保留在会话层，刷新模型目录只替换发现结果。
///
/// 三种数据寿命分别管理：未提交的证书字段留在输入表单，来源设置由服务
/// 管理，历史后的记忆内容通过显式保存或开关进入后续请求。设置页无权读回
/// 已保存的明文密钥，这里只接收各来源别名、连接方式和模型目录。
namespace MMM::UI
{
namespace
{
/// @brief 显示名称与服务标识分开， UI 不拼接第三方请求参数。
struct ProviderOption {
    const char* m_id;     ///< 服务识别的稳定值。
    const char* m_label;  ///< 提供方的品牌名称。
};

/// @brief 服务来源可以有多个实例，同一家 API 可填写不同凭据和别名。
/// 新的导入方式应同时检查设置页凭据字段、模型列表行为和聊天媒体能力；
/// 目录仅列受支持的官方连接方式，不允许用户填写任意 API 请求地址。
constexpr std::array PROVIDERS{ ProviderOption{ "openai", "OpenAI API" },
                                ProviderOption{ "anthropic", "Anthropic API" },
                                ProviderOption{ "google", "Google Gemini API" },
                                ProviderOption{ "codex",
                                                "ChatGPT · Codex CLI" },
                                ProviderOption{ "claude", "Claude Code" } };

/// @brief 思考强度由提供方适配器解释，默认值交给模型决定。
/// 可用枚举与请求层契约一致。某些模型没有可调思考强度，界面保持同一
/// 选择入口，把不支持或需要新模型的反馈留给适配器。
constexpr std::array EFFORTS{ "default", "low", "medium", "high" };

/// @brief 返回当前强度的翻译文本，服务的标识不受语言影响。
/// @param value 由会话恢复或模型选项传来的稳定文本。
/// @return 当前语言的常驻标签，未识别的强度只回退显示。
/// @warning 可见设置页每帧调用，仅选择翻译键。
/// @note 切源时沿用同一偏好，但不主动发起请求。只有提供方能决定某个
/// 模型是否接受该级别。若需要忽略模型限制，用户可把偏好切回默认。
const char* effortLabel(std::string_view value)
{
    if ( value == "low" ) return TR_CACHE("ui.agent.effort_low").data();
    if ( value == "medium" ) return TR_CACHE("ui.agent.effort_medium").data();
    if ( value == "high" ) return TR_CACHE("ui.agent.effort_high").data();
    return TR_CACHE("ui.agent.effort_default").data();
}

/// @brief 当前来源失效时保留空状态，让用户显式选择另一个模型。
/// @param agent 仅可借用当前帧已经发布的状态。
/// @return 来源表内的观察指针；提交会修改来源表的操作后不得继续使用该指针。
/// @warning 每帧仅扫描本机已配置的连接，禁止刷新远程目录。
/// 同一帧可从设置页和聊天窗读取，但每次都以最近一次成功选择为准。
/// @note 连接被移除时返回空值，不改选其他有效来源，避免未经选择更换发送目标。
const AgentSource* activeSource(const EditorAgent& agent)
{
    // 来源 ID 是持久化键，使用名称查找会在两个相同别名之间串联。
    const auto source = std::ranges::find(
        agent.m_sources, agent.m_sourceId, &AgentSource::m_id);
    return source == agent.m_sources.end() ? nullptr : &*source;
}

/// @brief 以设置页通用的边框、内缩和控件高度绘制单个字段。
/// @param id 与本地化文案无关的子窗口标识。
/// @param label 左侧说明，标签列按可用宽度在同一组内对齐。
/// @param widget 绘制右列，允许内容按实际宽度向下增长。
/// @warning 每帧只调用一次绘制回调，不用预排版探测带副作用的按钮。
template<class F> void settingRow(const char* id, const char* label, F widget)
{
    // 复用卡片提供的皮肤颜色；行内仅收紧纵向边距。
    // 高度交给自动测量，避免大字号或翻译增长时截断第二行。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 8, 5 });
    // 子窗口只负责排版，滚动事件继续交给外层设置内容区。
    // 子项通过窗口名区分，同一字段在不同来源重复时需由外层压入来源 ID。
    if ( ImGui::BeginChild(
             id,
             { 0, 0 },
             ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
             ImGuiWindowFlags_NoScrollbar |
                 ImGuiWindowFlags_NoScrollWithMouse) ) {
        const float width  = ImGui::GetContentRegionAvail().x;
        const float em     = ImGui::GetFontSize();
        const float column = std::min(width * .42F, em * 11.F);
        // 英文长标签和极窄停靠页允许上下排列，不能把控件推到窗口外。
        const bool  row = width - column >= 8.F * em &&
                          ImGui::CalcTextSize(label).x + 8.F <= column;
        const float x   = ImGui::GetCursorPosX();
        if ( row ) ImGui::AlignTextToFramePadding();
        ImGui::TextWrapped("%s", label);
        if ( row ) ImGui::SameLine(x + column);
        // 控件可由组合框切换为多行提示，不让该组影响下一行的起点。
        ImGui::BeginGroup();
        widget();
        ImGui::EndGroup();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
}

/// @brief 两个并列动作等宽。空间不足时改用两行，防止右侧操作被裁掉。
/// @warning 只计算短按钮文字，不遍历来源或记忆。
/// @param left 主操作的本地化文字。
/// @param right 次操作的本地化文字。
/// @param first 左侧激活后的处理，不能销毁右侧还要读取的对象。
/// @param second 右侧激活后的处理，列表删除由调用者延后执行。
void actions(const char* left, const char* right, auto first, auto second)
{
    const auto& style = ImGui::GetStyle();
    const float width =
        (ImGui::GetContentRegionAvail().x - style.ItemSpacing.x) * .5F;
    const auto needed =
        std::max(ImGui::CalcTextSize(left).x, ImGui::CalcTextSize(right).x) +
        2 * style.FramePadding.x;
    // 同时考虑两个翻译的长度，避免语言变化导致第二个按钮单独越界。
    if ( FeedbackButton(left, { width >= needed ? width : -1.F, 0 }) ) first();
    if ( width >= needed ) ImGui::SameLine();
    if ( FeedbackButton(right, { -1, 0 }) ) second();
}

/// @brief 添加来源表单草稿，提交后立即清除 API Key 缓冲区。
/// @details 草稿与已有来源无关联，编辑来源列表不能回填敏感字符串。
/// 表单数组是 C 字符串缓冲区，选择另一家提供方及提交按钮激活后主动擦除。
/// 此处仅与 UI 线程交互，连接服务必须按值接收提交，异步任务不可借用数组。
/// 重复打开设置可以继续填写同一个未提交的连接，不影响当前聊天设置。
/// ImGui 的密码遮罩不改变提交数据，持久化须由单独开关显式选择。
struct SourceForm {
    std::size_t            m_provider{};  ///< 当前表单所选提供方。
    std::array<char, 128>  m_label{};     ///< 空白时用提供商品牌名。
    std::array<char, 1024> m_key{};       ///< 掩码输入，只有提交时才转给服务。
    bool                   m_persist{};   ///< 用户显式要求将 Key 保存至本机。
};

/// @brief 绘制来源表单，凭据按当前提供方提交。
/// @param agent 接受新增来源的单个编辑器服务。
/// @details CLI 来源只保存可重建的绑定，其登录状态由官方客户端管理。
/// API 来源在无凭据时禁用添加，错误由服务经状态栏反馈。留空别名时由
/// 服务使用提供方默认名，具体模型也可在下一次刷新后再选。
/// @warning 设置可见时每帧调用；仅点击添加会改写配置。
void drawSourceForm(EditorAgent& agent)
{
    // 这个页面只在桌面端打开。关闭再打开可以继续填写非敏感字段，在提交
    // 或切换提供方时统一抹掉敏感缓冲，避免混用相邻的 API 账号。
    static SourceForm form;
    static bool       adding = false;
    // 默认只显示绑定列表。展开期间保留草稿，取消时包括密钥一起清空。
    if ( !adding ) {
        if ( FeedbackButton(TR_CACHE("ui.agent.add_source").data(), { -1, 0 }) )
            adding = true;
        return;
    }
    ImGui::Separator();
    settingRow("Provider", TR_CACHE("ui.agent.provider").data(), [&] {
        ImGui::SetNextItemWidth(-1.0F);
        if ( ImGui::BeginCombo("##AgentProvider",
                               PROVIDERS[form.m_provider].m_label) ) {
            for ( std::size_t i = 0; i < PROVIDERS.size(); ++i ) {
                if ( ImGui::Selectable(PROVIDERS[i].m_label,
                                       i == form.m_provider) ) {
                    // 切换提供方时避免把之前填写的密钥提交给另一家。
                    form.m_provider = i;
                    form.m_key.fill('\0');
                }
            }
            ImGui::EndCombo();
        }
    });
    // 别名只用于界面。允许为空，以免用户被迫为默认连接额外命名。
    ImGui::SetNextItemWidth(-1.0F);
    ImGui::InputTextWithHint("##AgentSourceLabel",
                             TR_CACHE("ui.agent.source_alias").data(),
                             form.m_label.data(),
                             form.m_label.size());

    // 官方客户端保持其原有授权流程，绑定仅声明依赖哪个客户端。
    // 提交给服务的空字符串表示没有输入密钥，绝不从该客户端导入凭据。
    const auto&            provider = PROVIDERS[form.m_provider];
    const std::string_view providerId{ provider.m_id };
    // 订阅来源复用官方客户端的本地登录。表单提示各自的安装和登录要求，
    // 不要求复制授权令牌到本编辑器。
    const bool cli = providerId == "codex" || providerId == "claude";
    if ( cli ) {
        ImGui::TextWrapped("%s",
                           providerId == "codex"
                               ? TR_CACHE("ui.agent.codex_login").data()
                               : TR_CACHE("ui.agent.claude_login").data());
    } else {
        ImGui::SetNextItemWidth(-1.0F);
        // 禁止撤销缓存持有旧 Key，避免移除来源后从输入框恢复密钥。
        ImGui::InputTextWithHint(
            "##AgentSourceKey",
            "API Key",
            form.m_key.data(),
            form.m_key.size(),
            ImGuiInputTextFlags_Password | ImGuiInputTextFlags_NoUndoRedo);
        settingRow("Persist", TR_CACHE("ui.agent.persist_key").data(), [&] {
            ImGui::Checkbox("##PersistKey", &form.m_persist);
        });
    }

    // 保存开关只作用于显式提交。勾选时尚未对磁盘进行任何操作。
    // CLI 连接的持久化仅保存元数据。通过已登录的官方客户端完成实际请求。
    // 连接的唯一 ID 由智能体服务分配，表单不尝试以显示名称做去重。
    ImGui::BeginDisabled(!cli && form.m_key[0] == '\0');
    if ( FeedbackButton(TR_CACHE("ui.agent.add_source").data(), { -1, 0 }) ) {
        const auto before = agent.m_sources.size();
        agent.addSource(provider.m_id,
                        form.m_label.data(),
                        cli ? std::string{} : std::string{ form.m_key.data() },
                        cli || form.m_persist);
        // 按值移交给服务以后清空输入缓冲，避免下次添加误用旧账号信息。
        if ( agent.m_sources.size() > before ) {
            adding = false;
            form.m_label.fill('\0');
        }
        form.m_key.fill('\0');
    }
    ImGui::EndDisabled();
    // 取消在禁用区之外，没有填写密钥的表单同样可以收回。
    if ( FeedbackButton(TR_CACHE("ui.agent.cancel").data(), { -1, 0 }) ) {
        form   = {};
        adding = false;
    }
}

/// @brief 名称、目录刷新和移除动作按连接 ID 关联，刷新不改变默认来源。
/// @param agent 保存连接实例和已发现的模型目录。
/// @pre 可变操作的禁用边界由调用者设置，进行中的请求不能替换当前认证。
/// @note 该列表只包含本机已设置的连接，不展示关联账号邮箱或登录令牌。
/// @details 列表状态用模型数量表达目录结果。空结果仍允许手工选中来源，
/// 例如通过登录绑定的客户端本身未公开模型发现接口。
/// 执行移除只解除本机连接；第三方客户端的订阅登录与账单由用户原来的入口管理。
/// @warning 每帧只遍历可见连接；移除由遍历结束后处理，避免引用失效。
void drawSources(EditorAgent& agent)
{
    // 服务负责为每个连接分配身份，使用该值给刷新和移除按钮隔离 ID。
    // 文案相同或不同语言下也可正确命中同一个连接。
    std::string remove;
    for ( const auto& source : agent.m_sources ) {
        ImGui::PushID(source.m_id.c_str());
        // 同名来源也按稳定连接标识独立刷新。长别名可换行，不影响按钮宽度。
        settingRow(
            "Connection", agentProviderLabel(source.m_provider.c_str()), [&] {
                ImGui::TextWrapped("%s · %zu %s",
                                   source.m_label.c_str(),
                                   source.m_models.size(),
                                   TR_CACHE("ui.agent.model_count").data());
            });
        actions(
            TR_CACHE("ui.agent.refresh_models").data(),
            TR_CACHE("ui.agent.remove_source").data(),
            [&] { agent.refreshModels(source.m_id); },
            [&] { remove = source.m_id; });
        ImGui::PopID();
    }
    // 移除可能清除当前选择或移动列表中的项，留到循环结束后执行。
    if ( !remove.empty() ) agent.removeSource(std::move(remove));
}

/// @brief 状态只记录正在编辑的记忆，保证列表刷新不覆盖草稿。
/// @details 同一结构也用于携带遍历时捕获的独立开关操作，此时文案沿用已有
/// 记忆，而编辑表单中的未保存文字不参与传输。
struct MemoryForm {
    std::string m_id;               ///< 空 ID 由服务新建记忆。
    std::string m_text;             ///< 仅在保存操作中进入长期存储。
    bool        m_enabled{ true };  ///< 启用后随新请求发送。
};

/// @brief 可以开关、修改或删除单条记忆。
/// @param agent 唯一的记忆持有者，负责持久化和构造对话请求。
/// 列表和表单分开，条目可保持禁用状态并继续修改文案。历史对话在这页不会
/// 发生变化，记忆中的内容只可能随之后实际提交的请求发送。
/// @warning 仅设置可见时执行。变更在循环结束后提交，服务可替换整个列表。
void drawMemories(EditorAgent& agent)
{
    static MemoryForm form;
    // 记忆的作用域是下一次发送，不与历史记录绑定，也不改变已有图谱。
    static bool editing = false;
    ImGui::TextWrapped("%s", TR_CACHE("ui.agent.memory_hint").data());

    // 保留单次界面事件的值副本。服务更新列表后，元素地址可能变化。
    std::string remove;
    MemoryForm  toggle;
    // 每行独立控制下次请求是否携带该条记忆。
    // 这里以服务已接收的内容为准，输入框里的临时修改只有保存后才生效。
    for ( const auto& entry : agent.m_memories ) {
        // 排序变化不改变控件身份，同文案的条目仍可独立开关或删除。
        ImGui::PushID(entry.m_id.c_str());
        bool enabled = entry.m_enabled;
        settingRow("Memory", TR_CACHE("ui.agent.memory_enabled").data(), [&] {
            if ( ImGui::Checkbox("##Enabled", &enabled) )
                toggle = { entry.m_id, entry.m_text, enabled };
        });
        ImGui::TextWrapped("%s", entry.m_text.c_str());
        // 保留原启用状态，内容编辑不会使禁用记忆重新进入提示词。
        actions(
            TR_CACHE("ui.agent.edit").data(),
            TR_CACHE("ui.agent.delete").data(),
            [&] {
                form    = { entry.m_id, entry.m_text, entry.m_enabled };
                editing = true;
            },
            [&] { remove = entry.m_id; });
        ImGui::PopID();
    }
    // 被删除的条目若仍在表单编辑，清除该草稿，避免保存时以旧 ID 重建记忆。
    if ( !remove.empty() ) {
        // 移除正在编辑的对象时还要关闭编辑区。
        // 否则下一次保存会引用一个已经失效的 ID。
        if ( form.m_id == remove ) {
            form    = {};
            editing = false;
        }
        agent.deleteMemory(std::move(remove));
    } else if ( !toggle.m_id.empty() ) {
        // 同时刷新表单里的状态。保存文本不能恢复刚才关闭的开关。
        if ( form.m_id == toggle.m_id ) form.m_enabled = toggle.m_enabled;
        agent.saveMemory(
            std::move(toggle.m_id), std::move(toggle.m_text), toggle.m_enabled);
    }

    // 不为每个设置页常驻一块空白编辑区。只有明确开始新增或编辑才展开。
    // 空闲状态不创建多行输入窗口，避免它挤占列表滚动范围。
    // 新建和编辑共用表单，退出时必须同时重置 ID 和启用标记。
    if ( !editing ) {
        if ( FeedbackButton(TR_CACHE("ui.agent.new_memory").data(), { -1, 0 }) )
            editing = true;
        return;
    }
    // 空 ID 表示新增，已有 ID 只更新对应条目，顺序不影响序列化。
    // 始终用同一个输入框展示新增或已选择条目的草稿，避免关闭单独弹窗
    // 后留下未发布的状态。状态开关与该条文字共同保存。
    ImGui::TextUnformatted(form.m_id.empty()
                               ? TR_CACHE("ui.agent.new_memory").data()
                               : TR_CACHE("ui.agent.edit_memory").data());
    dynamicInputTextMultiline(
        "##AgentMemoryText",
        form.m_text,
        ImVec2(-1.0F, ImGui::GetTextLineHeightWithSpacing() * 4),
        ImGuiInputTextFlags_None);
    // 空草稿不能新增；需要清除一条旧记忆时使用删除操作。
    // 修改与删除是独立入口，取消编辑只复位表单，不把空字符串保存到记忆。
    // 保存失败时保留超长文字，允许删减后再试。取消不提交空记忆。
    ImGui::BeginDisabled(form.m_text.empty() || form.m_text.size() > 4096 ||
                         (form.m_id.empty() && agent.m_memories.size() >= 64));
    if ( FeedbackButton(TR_CACHE("ui.agent.save").data(), { -1, 0 }) ) {
        agent.saveMemory(form.m_id, form.m_text, form.m_enabled);
        form    = {};
        editing = false;
    }
    ImGui::EndDisabled();
    if ( FeedbackButton(TR_CACHE("ui.agent.cancel").data(), { -1, 0 }) ) {
        form    = {};
        editing = false;
    }
}
}  // namespace

/// @brief 兼容未登记的来源显示，界面不重新解释服务 ID。
/// @param provider 当前来源记录中的非空标识指针。
/// @return 已知标识的静态标签，回退时借用当前记录的标识。
const char* agentProviderLabel(const char* provider)
{
    const auto match =
        std::ranges::find_if(PROVIDERS, [provider](const auto& option) {
            return std::strcmp(option.m_id, provider) == 0;
        });
    return match == PROVIDERS.end() ? provider : match->m_label;
}

/// @brief 所有已添加来源共享一个模型选择下拉列表。
/// @details 下拉预览引用当前 ID，让本机手填的模型也具备可见的当前状态。
/// 下拉菜单打开才扫描完整目录。布局提供同一处强度控制，用户在聊天中选择
/// 的下一轮配置也能在模型设置页核对。模型列表来自服务器的真实发现结果。
/// @warning 可见页每帧绘制，只有用户选择时提交来源和模型。
void drawAgentModelControls()
{
    auto&       agent  = editorAgent();
    const auto* active = activeSource(agent);
    settingRow("Model", TR_CACHE("ui.agent.pick_model").data(), [&] {
        // 聊天弹层保留模型 ID 作为可辨认的当前状态，来源名称用单独一行显示。
        ImGui::SetNextItemWidth(-1.0F);
        // 两个字符串只在确实选择后分配。使用值而非引用是为了让 select 可以
        // 刷新目录而不使控件继续读取失效条目。
        std::string chosenSource;
        std::string chosenModel;
        // 在 BeginCombo 作用域内只记录选择，服务更新后可能替换目录和来源 ID。
        if ( ImGui::BeginCombo("##AgentModel",
                               agent.m_model.empty()
                                   ? TR_CACHE("ui.agent.pick_model").data()
                                   : agent.m_model.c_str()) ) {
            // 过滤与选中身份独立。按来源名称匹配可以直接定位该连接下的全部模型；
            // 按模型名称匹配时仍保留分组标题，以便区分同名条目。
            // 过滤是显示状态，不随选中模型上传，也不影响手填的自定义 ID。
            // 保留本次搜索可以在比较不同来源时反复打开下拉列表。
            static ImGuiTextFilter filter;
            ImGui::TextUnformatted(TR_CACHE("ui.agent.filter_models").data());
            filter.Draw("##AgentModelFilter", -1.0F);
            // 过滤器同时接受连接别名和平台标识。
            // 命中来源时保留其下完整目录，用户无需知道具体的模型拼写。
            for ( const auto& source : agent.m_sources ) {
                const bool sourceMatches =
                    filter.PassFilter(source.m_label.c_str()) ||
                    filter.PassFilter(source.m_provider.c_str());
                // 只命中模型时先检查组内是否有结果，以免留下孤立的分组标题。
                // 这一步只在展开列表期间访问已发布的目录，不刷新网络数据。
                if ( !sourceMatches &&
                     std::ranges::none_of(
                         source.m_models, [](const auto& model) {
                             return filter.PassFilter(model.m_id.c_str());
                         }) )
                    continue;
                ImGui::PushID(source.m_id.c_str());
                ImGui::SeparatorText(source.m_label.c_str());
                for ( const auto& model : source.m_models ) {
                    if ( !sourceMatches &&
                         !filter.PassFilter(model.m_id.c_str()) )
                        continue;
                    // 同名模型可跨来源并存，选中态必须匹配来源和模型两项。
                    const bool selected = agent.m_sourceId == source.m_id &&
                                          agent.m_model == model.m_id;
                    if ( ImGui::Selectable(model.m_id.c_str(), selected) ) {
                        chosenSource = source.m_id;
                        chosenModel  = model.m_id;
                    }
                    // 键盘用户打开长列表时应对应当前条目，切换名称不会改变焦点归属。
                    if ( selected ) ImGui::SetItemDefaultFocus();
                }
                // 自填模型 ID 挂靠已选择来源，无需伪装目录查询成功。
                // 部分订阅连接允许手填模型名但无法提供目录。
                // 保留选择连接的入口，空模型由聊天发送条件拦截。
                if ( source.m_models.empty() &&
                     ImGui::Selectable(TR_CACHE("ui.agent.use_source").data(),
                                       source.m_id == agent.m_sourceId) )
                    chosenSource = source.m_id;
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        if ( active ) {
            // 在折叠状态仍可核对请求去向，来源名不会被模型 ID 截断后隐藏。
            ImGui::PushStyleColor(
                ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", active->m_label.c_str());
            ImGui::PopStyleColor();
        }
        // 完成绘制后再提交，选择产生的源状态不会改变本帧其余菜单项。
        if ( !chosenSource.empty() ) {
            // 搜索和谱面共享是独立的偏好，临时切换来源不改写它们。
            agent.select(std::move(chosenSource),
                         std::move(chosenModel),
                         agent.m_effort);
            // 切换来源会替换当前模型，下一帧再绘制其强度状态。
            return;
        }
    });
    // 控件使用固定内部 ID，改变语言仅替换标题和说明，不影响实际选项。
    // 思考强度是跨来源的偏好，手填和目录选择共用。
    // 同一帧刚选中另一来源时从服务重新读取当前 ID，避免还原旧选择。
    settingRow("Effort", TR_CACHE("ui.agent.effort").data(), [&] {
        ImGui::SetNextItemWidth(-1.0F);
        // 只改变所选模型的强度，保留独立的共享和联网偏好。
        if ( ImGui::BeginCombo("##AgentEffort", effortLabel(agent.m_effort)) ) {
            for ( const auto* effort : EFFORTS ) {
                if ( ImGui::Selectable(effortLabel(effort),
                                       agent.m_effort == effort) )
                    agent.select(agent.m_sourceId, agent.m_model, effort);
            }
            ImGui::EndCombo();
        }
    });
}

/// @brief 从设置内容区绘制模型管理、提供方状态和可编辑记忆。
/// @details 设置页可从聊天窗口直接打开，也可由常规侧栏导航进入。表单布局
/// 取决于主窗口宽度，下拉列表占满当前列，来源操作放不下时换行。
/// 网络错误与进度由服务发布，在模型设置和聊天窗口中均可查询。
/// @warning 模型请求执行期间保留可读状态，禁用会改变在途来源的操作。
void drawAgentSettings()
{
    auto& agent = editorAgent();
    // 使用独立 ID 栈，设置与聊天同时可见时模型控件互不夺取焦点。
    ImGui::PushID("AgentSettings");
    ImGui::BeginDisabled(agent.m_busy || agent.m_recording ||
                         !agent.m_preview.empty());
    // 与创作者设置复用同一张卡片，背景、边框、内外间距都由皮肤决定。
    // 使用完整宽度的折叠标题，内容是否展开不改变当前来源或输入草稿。
    {
        const CreatorSettingsCard card("AgentPreferences");
        if ( card.visible() ) {
            if ( FeedbackCollapsingHeader(TR_CACHE("ui.agent.settings").data(),
                                          ImGuiTreeNodeFlags_DefaultOpen) ) {
                drawAgentModelControls();
                // 偏好属于整个智能体，首次配置前也能修改。
                // 提示随当前选项显示，暂时不支持的来源不改写全局偏好。
                settingRow(
                    "Share", TR_CACHE("ui.agent.chart_context").data(), [&] {
                        // 勾选仅指定发送下一轮时的默认行为，切换本身不采集谱面。
                        // 不在这里缓存焦点，避免编辑器切换标签后仍附带旧谱面。
                        bool share = agent.m_shareChart;
                        if ( ImGui::Checkbox("##ShareChart", &share) )
                            agent.setShareChart(share);
                        if ( ImGui::IsItemHovered() )
                            ImGui::SetTooltip(
                                "%s", TR_CACHE("ui.agent.context_hint").data());
                    });
                settingRow("Search", TR_CACHE("ui.agent.search").data(), [&] {
                    bool search = agent.m_search;
                    if ( ImGui::Checkbox("##Search", &search) )
                        agent.setSearch(search);
                    // 开关表示跨来源偏好，问号提示说明当前适配器能否执行。
                    // 不能用暂不支持搜索的连接覆盖用户给其他连接设置的选择。
                    if ( const auto* active = activeSource(agent);
                         active && !active->supportsSearch() ) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("(?)");
                        if ( ImGui::IsItemHovered() )
                            ImGui::SetTooltip(
                                "%s",
                                TR_CACHE("ui.agent.search_unavailable").data());
                    }
                });
                // 只有选定来源时才展示手填入口；自定义 ID
                // 不混入服务器返回的目录。
                static std::array<char, 160> modelId{};
                static std::string           source;
                if ( const auto* active = activeSource(agent) ) {
                    // 自定义标识只对目标连接有意义。
                    // 即使两家供应商提供同名模型，也不能跨连接沿用未提交的草稿。
                    if ( source != active->m_id ) {
                        source = active->m_id;
                        modelId.fill('\0');
                    }
                    if ( ImGui::TreeNode(
                             TR_CACHE("ui.agent.custom_model").data()) ) {
                        ImGui::SetNextItemWidth(-1);
                        ImGui::InputTextWithHint("##AgentCustomModel",
                                                 "Model ID",
                                                 modelId.data(),
                                                 modelId.size());
                        ImGui::BeginDisabled(modelId.front() == '\0');
                        if ( FeedbackButton(
                                 TR_CACHE("ui.agent.use_model").data(),
                                 { -1, 0 }) ) {
                            agent.select(
                                active->m_id, modelId.data(), agent.m_effort);
                            modelId.fill('\0');
                        }
                        ImGui::EndDisabled();
                        ImGui::TreePop();
                    }
                }
            }
            // 请求状态紧邻连接表单，添加、列出模型或移除失败时能看到对应反馈。
            // 模型 ID 和记忆长文本使用独立控件，
            // 刷新目录不会替换此处的待提交输入。
            // 无来源配置时也可以先新增记忆，实际发送须从聊天窗口选择模型。

            if ( !agent.m_error.empty() )
                ImGui::TextWrapped("%s", agent.m_error.c_str());
            else if ( !agent.m_status.empty() )
                ImGui::TextWrapped("%s", agent.m_status.c_str());
            if ( FeedbackCollapsingHeader(TR_CACHE("ui.agent.sources").data(),
                                          ImGuiTreeNodeFlags_DefaultOpen) ) {
                // 已有来源优先于添加表单，刷新模型无需滚过整个凭据输入区。
                // 先结束已有来源的遍历，再允许表单新增实例。
                // 新增后引发的容器扩容不能使前面行回调中的引用失效。
                drawSources(agent);
                drawSourceForm(agent);
            }
            if ( FeedbackCollapsingHeader(TR_CACHE("ui.agent.memory").data(),
                                          ImGuiTreeNodeFlags_DefaultOpen) )
                drawMemories(agent);
        }
    }
    // 只恢复这一页的禁用作用域，页面切换不会影响其他设置控件。
    ImGui::EndDisabled();
    ImGui::PopID();
}
}  // namespace MMM::UI
