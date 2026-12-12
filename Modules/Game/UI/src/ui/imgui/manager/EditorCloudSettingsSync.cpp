#include "EditorCloudSettingsSync.h"

#include "EditorAccountForm.h"
#include "audio/AudioManager.h"
#include "common/LogicCommands.h"
#include "config/AppConfig.h"
#include "config/EditorConfig.h"
#include "config/EditorSettings.h"
#include "config/skin/SkinConfig.h"
#include "config/skin/translation/Translation.h"
#include "event/logic/LogicCommandEvent.h"
#include "graphic/imguivk/VKContext.h"
#include "network/EditorActivityClient.h"
#include "runtime/AppThreadPool.h"
#include "ui/Icons.h"
#include "ui/interaction/EditorInteraction.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <string>
#include <utility>

namespace MMM::UI
{
namespace
{
/// @brief 跨设备同步使用明确字段表，新增本地字段不会被无意上传。
/// @details 编辑操作、外观和按键可迁移。设备选项、认证、项目路径和布局状态
/// 没有跨设备意义，也不应进入云备份或被另一个平台的设置覆盖。
// 键名跟随 EditorSettings 的 JSON 表示，不是翻译后的设置标签。
// 新增键时须核对服务端允许的值类型，并确认所有设备都能独立解释。
// 尤其不能在切换皮肤时顺带把本机资源路径写入账号。
constexpr const char* SYNC_FIELDS[] = {
    "theme",
    "language",
    "aesthetics",
    // 常用分拍和重叠判定一起迁移，维持编辑时的吸附手感。
    // 同步的是编辑偏好，不会改动谱面本身的时间点。
    "beatDivisor",
    "commonBeatDivisorMask",
    "overlapTimeWindowMs",
    "reverseScroll",
    "scrollSnap",
    "objectPlacementSnap",
    "objectPlacementSnapMode",
    "scrollSpeedMultiplier",
    // 选区样式随编辑工具走，窗口的停靠位置仍由各设备保存。
    "selectionMode",
    "marqueeThickness",
    "marqueeRounding",
    // 格式和导出偏好不包含实际文件名、项目目录或最近打开记录。
    "saveFormatPreference",
    "autoSave",
    "timingInterpolation",
    "autoAddStoreModeExtForMalodyExport",
    "timeFormatPreference",
    // 在绘制和拖动中使用的开关与输入设备无关。
    // 设备特有的触摸参数不应从桌面端覆盖。
    "disableScrollAccelerationWhileDrawing",
    "disableVerticalObjectDrag",
    "removeObjectsOnPolylinePath",
    "enablePolylineEditing",
    "enableBmsEditing",
    // 粘贴只迁移定位规则，剪贴板内容与当前选区均留在本地。
    "selectPastedObjects",
    "copyPasteTimeBasis",
    "pastePosition",
    "timelineSelectionIncludesBpm",
    "stopPlaybackOnScroll",
    "snapFloor",
    "professionalMode",
    "hideTimelineFormatWarning",
    // 这里仅控制展示和发送手势，不上传批注草稿。
    "showAnnotationDetails",
    "annotationSubmitWithShiftEnter",
    "showToolLabels",
    "showManagerLabels",
    // 音效和快捷键按配置块同步，内部兼容性由各自反序列化器处理。
    "sfxConfig",
    "shortcutConfig"
};

/// @brief 冻结本次允许上传的设置，不访问磁盘配置或会话文件。
/// @warning 仅在用户最后一次确认后序列化当前设置。
/// @return 仅含当前客户端允许跨设备携带的字段，不含认证信息。
nlohmann::json portableSettings()
{
    // 使用设置页当前生效的值，避免以旧的磁盘副本覆盖本次修改。
    // 序列化结果仅作为查找源，不能直接作为网络正文。
    const nlohmann::json current =
        Config::AppConfig::instance().getEditorSettings();
    // 从空对象构造能让新字段默认留在本机。
    // 若某平台没有写出相应键，不主动写入 null 清空云端值。
    auto result = nlohmann::json::object();
    for ( const auto* key : SYNC_FIELDS ) {
        const auto value = current.find(key);
        if ( value != current.end() ) result[key] = *value;
    }
    return result;
}

/// @brief 合并云端认可字段，复用本机配置的校验、落盘和运行态输入路径。
/// @warning 只在用户确认且版本匹配的下载完成时调用。保存失败会恢复原配置。
/// @param incoming 服务器确认版本后返回的设置子对象。
/// @return 至少存在一个匹配字段且整份本地设置已保存。
bool applySettings(const nlohmann::json& incoming)
{
    // 读取失败和不支持的文档都不能当成空白初始配置。
    if ( !incoming.is_object() ) return false;
    auto& app      = Config::AppConfig::instance();
    auto& settings = app.getEditorSettings();
    // 先在副本上合并。运行中的编辑器和音频路由在确认前保持一致。
    // 本地序列化结果同时给出当前平台支持的字段和预期类型。
    nlohmann::json merged  = settings;
    bool           matched = false;
    // 未知键可能来自更高版本客户端。保留本机其余字段并忽略未知键。
    for ( const auto* key : SYNC_FIELDS ) {
        const auto source = incoming.find(key);
        const auto local  = merged.find(key);
        // JSON 正整数在网络传输后可能变为无符号类型。
        // 允许数值表示变化，但字符串、布尔值不按数字解释。
        if ( source != incoming.end() && local != merged.end() &&
             (source->type() == local->type() ||
              (source->is_number() && local->is_number())) ) {
            *local  = *source;
            matched = true;
        }
    }
    // 没有交集说明当前设备无法消费该文档，不能向用户显示同步成功。
    if ( !matched ) return false;
    // 传统读取函数按每个字段验证类型和范围，同时保留仅驻留在本机的设置。
    auto updated = settings;
    from_json(merged, updated);
    // 翻译资源随客户端分发。未知语言不应把界面切换到缺少字典的状态。
    if ( updated.language != "zh_cn" && updated.language != "en_us" )
        updated.language = settings.language;
    // 交换前比较运行时副作用。外观配置可能在主题名不变时单独变化，
    // 只比较主题名会让保存的参数与当前渲染颜色不一致。
    const bool languageChanged = updated.language != settings.language;
    const bool themeChanged =
        updated.theme != settings.theme || incoming.contains("aesthetics");
    // 速度联动决定音效路由，不能只修改下次启动读取的设置值。
    const bool routingChanged =
        updated.sfxConfig.hitSfxSyncSpeed != settings.sfxConfig.hitSfxSyncSpeed;
    // 全局保存使用已有原子替换。提交失败时逻辑线程和其它渲染组件仍使用旧设置。
    std::swap(settings, updated);
    // 交换后 updated 保存旧值，回退无需重新读取文件或网络。
    if ( !app.save() ) {
        std::swap(settings, updated);
        return false;
    }
    // 持久化成功才广播变化，翻译和主题都从已提交的配置中取值。
    // 图形上下文不可用时保留持久化结果，后续初始化仍能读到它。
    if ( languageChanged )
        Config::SkinManager::instance().getTranslator().switchLang(
            settings.language);
    if ( themeChanged ) {
        if ( auto graphic = Graphic::VKContext::get() )
            graphic->get().applyTheme();
    }
    if ( routingChanged )
        Audio::AudioManager::instance().updateSFXSyncSpeedRouting(
            settings.sfxConfig.hitSfxSyncSpeed);
    // 渲染与逻辑使用和常规设置页相同的整份配置更新，避免只在重启后恢复。
    Interaction::dispatchCommand(Event::LogicCommandEvent(
        Logic::CmdUpdateEditorConfig{ app.getEditorConfig() }));
    return true;
}

/// @brief 两个时间都以观看设备所在时区显示，避免跨设备比较时误用服务时区。
/// @param time 转换前的 UTC 秒数。无有效云副本时调用者自行显示占位文本。
/// @return 固定长度的本地时间文本，越界或时区转换失败时返回空串。
std::array<char, 24> formatTime(std::int64_t time)
{
    // 移动端与桌面的 time_t 宽度未必相同。
    // 先检查目标类型范围，避免损坏的数据回绕成看似有效的日期。
    if ( !std::in_range<std::time_t>(time) ) return {};
    const auto seconds = static_cast<std::time_t>(time);
    std::tm    local{};
// 两个平台均写入调用方缓冲区，避免共享 localtime 的静态对象。
// 安全接口的参数顺序与成功条件不同。
#ifdef _WIN32
    if ( localtime_s(&local, &seconds) != 0 ) return {};
#else
    if ( !localtime_r(&seconds, &local) ) return {};
#endif
    // 两列使用相同的年月日顺序和秒级精度，方便比较。
    // 数组末尾保留终止符，供布局测量和文字绘制共同借用。
    std::array<char, 24> text{};
    std::strftime(text.data(), text.size(), "%Y-%m-%d %H:%M:%S", &local);
    return text;
}

/// @brief 读取服务器整数元数据，对非整数或越界值按无有效元数据处理。
/// @param response 版本查询或同步操作返回的对象。
/// @param key 协议中的版本号或最后修改时间。
std::int64_t number(const nlohmann::json& response, const char* key)
{
    // 大于有符号上限的修订号不能截断，否则确认时会引用错误版本。
    // 零在协议中表示没有已保存的版本。
    const auto value = response.find(key);
    if ( value == response.end() || !value->is_number_integer() ||
         (value->is_number_unsigned() &&
          value->get<std::uint64_t>() > INT64_MAX) )
        return 0;
    return value->get<std::int64_t>();
}
}  // namespace

/// @brief 将凭据和请求交给独立线程池，进入相应的等待阶段。
/// @param server 与登录令牌绑定的通讯入口。
/// @param token 仅在构造请求期间借用的当前账号凭据。
/// @param payload 元数据查询或带修订号的读写请求。
/// @param stage 决定完成后进入比较页还是应用结果。
/// @warning 仅在用户点击后派发，不能在绘制路径同步建立连接。
void EditorCloudSettingsSync::request(
    const Config::CollaborationServerSettings& server, std::string_view token,
    nlohmann::json payload, Stage stage)
{
    auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
    // 调用方只在登录后展示入口。派发时再次检查后台和凭据，
    // 失败必须回到可选择方向的状态，避免卡片一直停在连接中。
    if ( !pool || token.empty() ) {
        m_stage  = Stage::Idle;
        m_status = "ui.creator.settings.failed";
        return;
    }
    // token 是界面借用的视图，随请求复制进独立的对象。
    // 账号退出会释放界面状态，工作线程不能持有 this 或表单缓冲区。
    payload["token"] = token;
    // 进入等待态后隐藏方向按钮，同一实例只允许一个请求在途。
    // 上次完成的提示也要撤销，避免与本次进度同时显示。
    m_stage  = stage;
    m_status = nullptr;
    // 地址、端口和 TLS 标志随凭据一同冻结。
    // 连接建立前切换服务器不能改变已提交操作的目的地。
    m_job = pool->enqueue([server, payload = std::move(payload)]() mutable {
        return Network::requestEditorActivity(server.address,
                                              server.signalingPort,
                                              server.useTls,
                                              std::move(payload));
    });
}

/// @brief 只吸收匹配当前阶段的回执；并发修改要求从比较时间重新开始。
/// @warning 每帧零时限检查，未就绪时不阻塞 UI。
void EditorCloudSettingsSync::poll()
{
    // 设置页可能已经切到其他分类。回执由账号更新循环消费，
    // 不依赖同步卡片可见，也不需要让绘制代码持有响应。
    if ( !m_job.valid() ||
         m_job.wait_for(std::chrono::seconds(0)) != std::future_status::ready )
        return;
    // get 会消费任务关联状态。之后的帧通过 valid 短路，
    // 不能在 draw 中再读取同一个结果。
    const auto reply = m_job.get();
    // 先退回空闲态。只有取得可比较的元数据后才重新进入确认流程，
    // 错误或最终提交成功都不复用上一轮的版本。
    const auto previous = std::exchange(m_stage, Stage::Idle);
    // 未知服务端错误沿用本地翻译，不将原始响应作为格式字符串。
    const auto error = reply.find("error");
    // 比较和提交要求同一组元数据。版本冲突意味着此前确认已过期，
    // 交由用户重新查看两端时间，不对覆盖操作自动重试。
    if ( error != reply.end() || !reply.contains("revision") ||
         !reply.contains("updatedAt") ) {
        m_status = error != reply.end() && *error == "settings_changed"
                       ? "ui.creator.settings.changed"
                       : "ui.creator.settings.failed";
        return;
    }
    // 修订号决定覆盖能否生效，时间仅用于展示。
    // 云端时间在一个确认流程内不变化，只需要转换一次。
    m_version   = number(reply, "revision");
    m_cloudTime = number(reply, "updatedAt");
    m_cloudTimeText =
        m_cloudTime > 0 ? formatTime(m_cloudTime) : std::array<char, 24>{};
    if ( previous == Stage::Loading ) {
        // 首次上传允许创建版本。下载则必须有可供读取的副本，
        // 不能用空对象覆盖当前设备的编辑偏好。
        if ( m_upload || m_version > 0 ) {
            m_stage = Stage::Compare;
            // 仅元数据首次到达时请求定位。
            // 继续确认不再展开新的内容，不应打断用户手工滚动。
            m_revealFrames = 2;
        } else
            m_status = "ui.creator.settings.empty";
        return;
    }
    // 上传确认不需要回传完整设置。下载必须取得正文并成功保存，
    // 只收到版本更新不能判定为下载成功。
    const auto data = reply.find("settings");
    if ( m_upload || (data != reply.end() && applySettings(*data)) )
        m_status = "ui.creator.settings.done";
    else
        m_status = "ui.creator.settings.apply_failed";
}

/// @brief 两次独立确认共享云端版本号，菜单导航本身不执行同步。
/// @warning 只在登录设置页绘制，秒级变化来自本机时钟。
/// @param server 确认期间由账号面板维护的服务配置。
/// @param token 当前会话的凭据，不进入卡片文字或 ImGui 标识。
void EditorCloudSettingsSync::draw(
    const Config::CollaborationServerSettings& server, std::string_view token)
{
    {
        // 与上方资料共用卡片外框和内缩量。正文可以随确认阶段增高，
        // 卡片本身不接管滚轮，较矮的窗口仍只滚动设置页。
        // 将样式和子窗口生命周期限定在本块内。
        // 即使父级裁剪了整张卡片，析构仍负责配对结束子窗口。
        const CreatorSettingsCard card("CreatorSettingsSync");
        // 不可见时不消耗定位次数，后台任务仍由账号面板轮询。
        // 重新进入可见区时继续展示已经取得的比较结果。
        if ( !card.visible() ) return;
        // 宽度取自卡片内侧，已经排除外层滚动条和圆角边距。
        // 每帧读取当前样式，切换皮肤或移动分隔条后不保留旧尺寸。
        const auto& style = ImGui::GetStyle();
        const auto  width = ImGui::GetContentRegionAvail().x;
        const auto  gap   = style.ItemSpacing.x;
        const auto  em    = ImGui::GetFontSize();
        // 本帧借用翻译缓存，避免保存语言切换后失效的文字地址。
        const char* title       = TR_CACHE("ui.creator.settings.title").data();
        const char* uploadLabel = TR_CACHE("ui.creator.settings.upload").data();
        const char* downloadLabel =
            TR_CACHE("ui.creator.settings.download").data();
        const bool zh =
            Config::AppConfig::instance().getEditorSettings().language ==
            "zh_cn";
        const char* hint =
            zh ? "编辑偏好、外观与快捷键" : "Editing, appearance and shortcuts";

        // 同一对操作等宽。语言、皮肤和缩放均可改变文字宽度，不能只按像素断点切换。
        const auto buttonWidth =
            std::max(ImGui::CalcTextSize(uploadLabel).x,
                     ImGui::CalcTextSize(downloadLabel).x) +
            2.0F * style.FramePadding.x + em;
        // 并排时两颗按钮之间只收一次间距。标题与说明分行，
        // 以较宽一行作为左列下限，为图标和文案之间保留同样的间距。
        const auto pairWidth = buttonWidth * 2.0F + gap;
        const auto iconWidth = ImGui::CalcTextSize(ICON_MMM_EXCHANGE).x + gap;
        const auto headingWidth =
            std::max(iconWidth + ImGui::CalcTextSize(title).x,
                     ImGui::CalcTextSize(hint).x);
        const bool inlineActions =
            width >= headingWidth + pairWidth + 2.0F * gap;
        // 记录卡片局部原点，避免右对齐时把左侧设置导航宽度也算进去。
        // SameLine 的显式偏移以当前子窗口为基准，
        // 宽度已扣除右边距，无需再减一次 WindowPadding。
        const auto origin = ImGui::GetCursorPosX();
        // 将左列作为一个布局项，右列对齐标题顶部而非说明行。
        ImGui::BeginGroup();
        // 图标仅标识两个方向共用的设置组，不参与焦点导航。
        // 借用主题的强调色，按钮仍保留各自的反馈动画。
        ImGui::TextColored(
            style.Colors[ImGuiCol_TextLink], "%s", ICON_MMM_EXCHANGE);
        ImGui::SameLine();
        ImGui::TextWrapped("%s", title);
        // 确认阶段直接展示当前方向的覆盖范围，避免与摘要重复。
        if ( m_stage == Stage::Idle ) {
            // 摘要只降低视觉层级，仍参与自动换行和卡片高度测量。
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  style.Colors[ImGuiCol_TextDisabled]);
            ImGui::TextWrapped("%s", hint);
            ImGui::PopStyleColor();
        }
        ImGui::EndGroup();
        if ( m_stage == Stage::Idle ) {
            // 宽栏的按钮与两行文案等高。中等宽度下移成等分的一行，
            // 更窄时改为上下两行，让英文下载按钮同样能显示完整。
            if ( inlineActions ) ImGui::SameLine(origin + width - pairWidth);
            // 宽度不足时放弃固定按钮宽度，先扣除间距再分配剩余空间。
            const bool   stacked = width < pairWidth;
            const ImVec2 size{ inlineActions ? buttonWidth
                               : stacked     ? width
                                             : (width - gap) * 0.5F,
                               inlineActions
                                   ? 2.0F * em + style.ItemSpacing.y
                                   : ImGui::GetFrameHeight() * 1.25F };
            const bool   upload = FeedbackButton(uploadLabel, size);
            if ( !stacked ) ImGui::SameLine();
            const bool download = FeedbackButton(downloadLabel, size);
            // 点击方向只读取元数据，尚未读取云端正文或上传本机配置。
            // 选择保留到最终确认，窗口缩放不会切换操作方向。
            if ( upload || download ) {
                m_upload = upload;
                request(server,
                        token,
                        { { "type", "creator_settings_meta" } },
                        Stage::Loading);
            }
        } else if ( m_stage == Stage::Loading || m_stage == Stage::Sending ) {
            ImGui::TextDisabled("%s",
                                TR_CACHE("ui.creator.settings.working").data());
        } else {
            const auto now = ImGui::GetTime();
            // 时钟只用于提示，并不充当云端记录的版本。
            // 按秒更新本地字符串，避免逐帧查询时区并格式化日期。
            if ( now >= m_nextTimeUpdate ) {
                m_localTimeText  = formatTime(std::time(nullptr));
                m_nextTimeUpdate = now + 1.0;
            }
            // 新账号首次上传没有可显示的云端日期。
            // 用明确的空副本提示参与排版，不能显示 Unix 纪元。
            const auto* cloud =
                m_cloudTime > 0 ? m_cloudTimeText.data()
                                : TR_CACHE("ui.creator.settings.empty").data();
            // 本机时间是当前读数，云端时间是最后写入时间，标签不能互换。
            // 每组的时间单独占一行，窄栏把云端整组移到下方，避免时间戳被截断。
            // 两个时间都使用查看端的本地时区，便于直接比较。
            const auto* localLabel =
                TR_CACHE("ui.creator.settings.local").data();
            const auto* cloudLabel =
                TR_CACHE("ui.creator.settings.cloud").data();
            // 两列均分剩余空间。云端可能显示本地化的空副本说明，
            // 测量时要把这段文字和两侧标签也纳入下限。
            const auto column = (width - gap) * 0.5F;
            const auto timeWidth =
                std::max({ ImGui::CalcTextSize(m_localTimeText.data()).x,
                           ImGui::CalcTextSize(cloud).x,
                           ImGui::CalcTextSize(localLabel).x,
                           ImGui::CalcTextSize(cloudLabel).x });
            // 一对标签和值作为同一个布局项提交。
            // 后续的覆盖提示从两组中较高一组的底部开始。
            const auto timestamp = [](const char* label, const char* value) {
                ImGui::BeginGroup();
                ImGui::TextDisabled("%s", label);
                ImGui::TextWrapped("%s", value);
                ImGui::EndGroup();
            };
            timestamp(localLabel, m_localTimeText.data());
            // 保留相同的阅读顺序，折行后仍是本机在前、云端在后。
            if ( column >= timeWidth ) ImGui::SameLine(origin + column + gap);
            timestamp(cloudLabel, cloud);
            ImGui::TextWrapped(
                "%s",
                m_upload
                    ? TR_CACHE("ui.creator.settings.overwrite_cloud").data()
                    : TR_CACHE("ui.creator.settings.overwrite_local").data());
            // 两次确认显示同一份覆盖范围。分支互斥，第一次点击
            // 只改变阶段，不能在同一帧穿透到真正的写操作。
            if ( m_stage == Stage::Compare ) {
                if ( FeedbackButton(
                         TR_CACHE("ui.creator.settings.continue").data()) )
                    m_stage = Stage::Confirm;
            } else if ( FeedbackButton(
                            TR_CACHE("ui.creator.settings.confirm").data()) ) {
                // 版本号来自确认页，服务端写前和读前分别核对。
                nlohmann::json payload{ { "type",
                                          m_upload ? "creator_settings_put"
                                                   : "creator_settings_get" },
                                        { "revision", m_version } };
                // 选择上传后到最终确认前编辑偏好仍可改变，因此在这里取快照。
                if ( m_upload ) payload["settings"] = portableSettings();
                request(server, token, std::move(payload), Stage::Sending);
            }
            // 取消和主操作共用当前卡片，不把取消挤到父窗口裁剪区外。
            // 主操作从继续切到确认时，按钮宽度也可能变化。
            // 使用本帧已提交项的宽度，避免依赖前一个阶段的文字。
            const auto* cancel = TR_CACHE("ui.creator.settings.cancel").data();
            if ( ImGui::GetItemRectSize().x + gap +
                     ImGui::CalcTextSize(cancel).x + 2 * style.FramePadding.x <=
                 width )
                ImGui::SameLine();
            // 取消会清掉上次比较结果，下一次操作必须重新获取修订号。
            if ( FeedbackButton(cancel) ) reset();
        }
        // 状态文本跟随卡片宽度换行，不能覆盖右侧操作区。
        // 保存翻译键而非上次绘制的字符串，下载语言偏好后立即切换。
        if ( m_status ) ImGui::TextWrapped("%s", TR(m_status).data());
    }
    // EndChild 后最后一个布局项才是完整的同步卡片。
    // 将滚动请求交给设置正文，避免在无滚动条的卡片内滚动。
    // 自动高度在首帧仍沿用加载行的尺寸，下一帧才包含时间和确认按钮。
    // 第二次定位使用新的父级滚动范围，此后用户可以自由滚回资料区。
    if ( m_revealFrames > 0 ) {
        --m_revealFrames;
        ImGui::SetScrollHereY(1.0F);
    }
}

/// @brief 只丢弃本机回执和确认状态。正在发送的任务持有自己冻结的旧会话。
/// @details 切换账号时必须同时撤掉旧账号的时间、版本和确认意图。
void EditorCloudSettingsSync::reset()
{
    *this = EditorCloudSettingsSync{};
}
}  // namespace MMM::UI
