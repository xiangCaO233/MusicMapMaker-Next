#include "EditorCloudSettingsSync.h"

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
#include "ui/interaction/EditorInteraction.h"
#include "ui/utils/UIWidgetUtils.h"

#include <ice/thread/ThreadPool.hpp>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <chrono>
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
constexpr const char* SYNC_FIELDS[] = { "theme",
                                        "language",
                                        "aesthetics",
                                        "beatDivisor",
                                        "commonBeatDivisorMask",
                                        "overlapTimeWindowMs",
                                        "reverseScroll",
                                        "scrollSnap",
                                        "objectPlacementSnap",
                                        "objectPlacementSnapMode",
                                        "scrollSpeedMultiplier",
                                        "selectionMode",
                                        "marqueeThickness",
                                        "marqueeRounding",
                                        "saveFormatPreference",
                                        "autoSave",
                                        "timingInterpolation",
                                        "autoAddStoreModeExtForMalodyExport",
                                        "timeFormatPreference",
                                        "disableScrollAccelerationWhileDrawing",
                                        "disableVerticalObjectDrag",
                                        "removeObjectsOnPolylinePath",
                                        "enablePolylineEditing",
                                        "enableBmsEditing",
                                        "selectPastedObjects",
                                        "copyPasteTimeBasis",
                                        "pastePosition",
                                        "timelineSelectionIncludesBpm",
                                        "stopPlaybackOnScroll",
                                        "snapFloor",
                                        "professionalMode",
                                        "hideTimelineFormatWarning",
                                        "showAnnotationDetails",
                                        "annotationSubmitWithShiftEnter",
                                        "showToolLabels",
                                        "showManagerLabels",
                                        "sfxConfig",
                                        "shortcutConfig" };

/// @brief 冻结本次允许上传的设置，不访问磁盘配置或会话文件。
/// @warning 仅在用户最后一次确认后序列化当前设置。
nlohmann::json portableSettings()
{
    const nlohmann::json current =
        Config::AppConfig::instance().getEditorSettings();
    auto result = nlohmann::json::object();
    for ( const auto* key : SYNC_FIELDS ) {
        const auto value = current.find(key);
        if ( value != current.end() ) result[key] = *value;
    }
    return result;
}

/// @brief 合并云端认可字段，复用本机配置的校验、落盘和运行态输入路径。
/// @warning 只在用户确认且版本匹配的下载完成时调用。保存失败会恢复原配置。
bool applySettings(const nlohmann::json& incoming)
{
    if ( !incoming.is_object() ) return false;
    auto&          app      = Config::AppConfig::instance();
    auto&          settings = app.getEditorSettings();
    nlohmann::json merged   = settings;
    bool           matched  = false;
    // 未知键可能来自更高版本客户端。保留本机其余字段并忽略未知键。
    for ( const auto* key : SYNC_FIELDS ) {
        const auto source = incoming.find(key);
        const auto local  = merged.find(key);
        if ( source != incoming.end() && local != merged.end() &&
             (source->type() == local->type() ||
              (source->is_number() && local->is_number())) ) {
            *local  = *source;
            matched = true;
        }
    }
    if ( !matched ) return false;
    // 传统读取函数按每个字段验证类型和范围，同时保留仅驻留在本机的设置。
    auto updated = settings;
    from_json(merged, updated);
    if ( updated.language != "zh_cn" && updated.language != "en_us" )
        updated.language = settings.language;
    const bool languageChanged = updated.language != settings.language;
    const bool themeChanged =
        updated.theme != settings.theme || incoming.contains("aesthetics");
    const bool routingChanged =
        updated.sfxConfig.hitSfxSyncSpeed != settings.sfxConfig.hitSfxSyncSpeed;
    // 全局保存使用已有原子替换。提交失败时逻辑线程和其它渲染组件仍使用旧设置。
    std::swap(settings, updated);
    if ( !app.save() ) {
        std::swap(settings, updated);
        return false;
    }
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
std::array<char, 24> formatTime(std::int64_t time)
{
    if ( !std::in_range<std::time_t>(time) ) return {};
    const auto seconds = static_cast<std::time_t>(time);
    std::tm    local{};
#ifdef _WIN32
    if ( localtime_s(&local, &seconds) != 0 ) return {};
#else
    if ( !localtime_r(&seconds, &local) ) return {};
#endif
    std::array<char, 24> text{};
    std::strftime(text.data(), text.size(), "%Y-%m-%d %H:%M:%S", &local);
    return text;
}

/// @brief 读取服务器整数元数据，对非整数或越界值按无有效元数据处理。
std::int64_t number(const nlohmann::json& response, const char* key)
{
    const auto value = response.find(key);
    if ( value == response.end() || !value->is_number_integer() ||
         (value->is_number_unsigned() &&
          value->get<std::uint64_t>() > INT64_MAX) )
        return 0;
    return value->get<std::int64_t>();
}
}  // namespace

/// @brief 将凭据和请求交给独立线程池，进入相应的等待阶段。
void EditorCloudSettingsSync::request(
    const Config::CollaborationServerSettings& server, std::string_view token,
    nlohmann::json payload, Stage stage)
{
    auto* pool = Runtime::AppThreadPool::instance().getFileThreadPool();
    if ( !pool || token.empty() ) {
        m_stage  = Stage::Idle;
        m_status = "ui.creator.settings.failed";
        return;
    }
    payload["token"] = token;
    m_stage          = stage;
    m_status         = nullptr;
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
    if ( !m_job.valid() ||
         m_job.wait_for(std::chrono::seconds(0)) != std::future_status::ready )
        return;
    const auto reply    = m_job.get();
    const auto previous = std::exchange(m_stage, Stage::Idle);
    const auto error    = reply.find("error");
    if ( error != reply.end() || !reply.contains("revision") ||
         !reply.contains("updatedAt") ) {
        m_status = error != reply.end() && *error == "settings_changed"
                       ? "ui.creator.settings.changed"
                       : "ui.creator.settings.failed";
        return;
    }
    m_version   = number(reply, "revision");
    m_cloudTime = number(reply, "updatedAt");
    m_cloudTimeText =
        m_cloudTime > 0 ? formatTime(m_cloudTime) : std::array<char, 24>{};
    if ( previous == Stage::Loading ) {
        if ( m_upload || m_version > 0 ) {
            m_stage              = Stage::Compare;
            m_revealConfirmation = true;
        } else
            m_status = "ui.creator.settings.empty";
        return;
    }
    const auto data = reply.find("settings");
    if ( m_upload || (data != reply.end() && applySettings(*data)) )
        m_status = "ui.creator.settings.done";
    else
        m_status = "ui.creator.settings.apply_failed";
}

/// @brief 两次独立确认共享云端版本号，菜单导航本身不执行同步。
/// @warning 只在登录设置页绘制，秒级变化来自本机时钟。
void EditorCloudSettingsSync::draw(
    const Config::CollaborationServerSettings& server, std::string_view token)
{
    ImGui::SeparatorText(TR_CACHE("ui.creator.settings.title").data());
    if ( m_stage == Stage::Idle ) {
        const bool upload =
            FeedbackButton(TR_CACHE("ui.creator.settings.upload").data());
        ImGui::SameLine();
        const bool download =
            FeedbackButton(TR_CACHE("ui.creator.settings.download").data());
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
        if ( now >= m_nextTimeUpdate ) {
            m_localTimeText  = formatTime(std::time(nullptr));
            m_nextTimeUpdate = now + 1.0;
        }
        const auto* cloud = m_cloudTime > 0
                                ? m_cloudTimeText.data()
                                : TR_CACHE("ui.creator.settings.empty").data();
        ImGui::Text("%s  %s",
                    TR_CACHE("ui.creator.settings.local").data(),
                    m_localTimeText.data());
        ImGui::Text(
            "%s  %s", TR_CACHE("ui.creator.settings.cloud").data(), cloud);
        ImGui::TextWrapped(
            "%s",
            m_upload ? TR_CACHE("ui.creator.settings.overwrite_cloud").data()
                     : TR_CACHE("ui.creator.settings.overwrite_local").data());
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
            if ( m_upload ) payload["settings"] = portableSettings();
            request(server, token, std::move(payload), Stage::Sending);
        }
        ImGui::SameLine();
        if ( FeedbackButton(TR_CACHE("ui.creator.settings.cancel").data()) )
            reset();
        // 较矮的设置页原本停在两颗同步按钮处。区域展开后只自动滚动一次。
        if ( std::exchange(m_revealConfirmation, false) )
            ImGui::SetScrollHereY(1.0F);
    }
    if ( m_status ) ImGui::TextWrapped("%s", TR(m_status).data());
}

/// @brief 只丢弃本机回执和确认状态。正在发送的任务持有自己冻结的旧会话。
void EditorCloudSettingsSync::reset()
{
    *this = EditorCloudSettingsSync{};
}
}  // namespace MMM::UI
