#include "canvas/Basic2DCanvas.h"

#include "Basic2DCanvas_Private.h"
#include "canvas/CanvasSnapshotPrepare.h"
#include "canvas/PlanarObservationCamera.h"
#include "canvas/PlanarObservationInput.h"
#include "common/EditorPlaybackState.h"
#include "common/LogicCommands.h"
#include "common/render/RenderSnapshot.h"
#include "config/AppConfig.h"
#include "graphic/mobile/MobileTouchInput.h"
#include "logic/EditorEngine.h"
#include "ui/utils/MobilePlayText.h"
#include "ui/utils/UIWidgetUtils.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>

namespace MMM::Canvas
{
namespace
{
/// @brief 暂停时以五乘五二项式权重近似高斯模糊，保持菜单独立清晰。
/// @warning 只在菜单覆盖期间提交固定数量的图像采样，不创建纹理或读回 GPU。
void drawPausedCanvas(ImDrawList& draw, ImTextureID texture, ImVec2 pos,
                      ImVec2 size)
{
    constexpr std::array weights{ 1, 4, 6, 4, 1 };
    constexpr float      step = 4.0f;
    const ImVec2         end{ pos.x + size.x, pos.y + size.y };
    int                  accumulated = 0;
    for ( int y = -2; y <= 2; ++y ) {
        for ( int x = -2; x <= 2; ++x ) {
            const int weight = weights[x + 2] * weights[y + 2];
            accumulated += weight;
            // 普通 Alpha 混合将已有平均值与最新样本合成新的加权平均值。
            const int    alpha = (255 * weight + accumulated / 2) / accumulated;
            const ImVec2 offset{ x * step / size.x, y * step / size.y };
            draw.AddImage(texture,
                          pos,
                          end,
                          offset,
                          { 1.0f + offset.x, 1.0f + offset.y },
                          IM_COL32(255, 255, 255, alpha));
        }
    }
    draw.AddRectFilled(pos, end, IM_COL32(11, 17, 27, 145));
}

/// @brief 用同一格式呈现 HUD 分数及结算面板的三项统计。
void drawStat(const char* label, std::uint64_t value)
{
    ImGui::Text("%s  %llu", label, static_cast<unsigned long long>(value));
}
}  // namespace

/// @brief 由工作台固定当前画布，清除触发按钮时尚未结束的手势。
bool Basic2DCanvas::beginMobilePlay()
{
    auto&      engine = Logic::EditorEngine::instance();
    const auto target = engine.activePlaybackState();
    if ( !m_currentSnapshot || !m_currentSnapshot->hasBeatmap ||
         !m_currentSnapshot->canStartMobilePlay || m_comparisonIndex ||
         target.playerTracks <= 0 )
        return false;
    m_mobilePlayGeneration = target.generation;
    m_mobilePlaySeen       = false;
    m_pendingMobilePhase   = Logic::MobilePlayPhase::Playing;
    m_mobileContacts       = {};
    m_mobileTouchCursor    = Graphic::mobileTouchHistory().m_next;
    sendMobilePlay({ Logic::CmdMobilePlay::Action::Start });
    return true;
}

/// @brief 菜单及触摸共用带代次校验的传输队列。
/// @warning 单个触摸边沿才投递，稳定按住不重复入队。
void Basic2DCanvas::sendMobilePlay(Logic::CmdMobilePlay command)
{
    Logic::EditorEngine::instance().pushCommand(Logic::LogicCommand{ command },
                                                m_mobilePlayGeneration);
}

/// @brief 看实际绘制的平面与判定线解释触点，离开轨道时结束独立反馈。
/// @warning 只消费固定容量流水；无事件时不建立逆矩阵或访问逻辑对象。
void Basic2DCanvas::consumeMobilePlayTouches(ImVec2 size)
{
    using Action        = Logic::CmdMobilePlay::Action;
    using Phase         = Graphic::TouchPhase;
    const auto& history = Graphic::mobileTouchHistory();
    if ( m_mobileTouchCursor == history.m_next ) return;
    if ( history.m_next - m_mobileTouchCursor >
         Graphic::MobileTouchHistory::CAPACITY ) {
        sendMobilePlay({ Action::CancelAll });
        m_mobileContacts    = {};
        m_mobileTouchCursor = history.m_next;
        return;
    }
    const auto& snapshot = *m_currentSnapshot;
    const auto& visual   = canvasVisualConfig();
    const bool  perspective =
        visual.canvasCameraPoseEnabled ||
        planarObservationEnabled(visual.debugCanvasCameraAngleDegrees,
                                 visual.debugCanvasCameraYawDegrees,
                                 visual.debugCanvasCameraDistance);
    const auto projection = makePlanarObservationInputProjection(
        getCanvasProjectionMatrix(), size.x, size.y, perspective);
    const auto now = std::chrono::duration<double>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    // 手指在判定线附近或以下才归属游玩。上方的大部分画布不误触发音符。
    const float top = snapshot.playJudgmentY - std::min(size.y * .04f, 24.0f);
    const float bottom =
        std::max(snapshot.playBottom, snapshot.playJudgmentY + 12.0f);
    for ( ; m_mobileTouchCursor < history.m_next; ++m_mobileTouchCursor ) {
        const auto& event =
            history.m_events[m_mobileTouchCursor %
                             Graphic::MobileTouchHistory::CAPACITY];
        if ( event.m_phase == Phase::Cancel ) {
            sendMobilePlay({ Action::CancelAll });
            m_mobileContacts = {};
            continue;
        }

        const auto& finger = event.m_contact;
        auto        it     = std::find_if(m_mobileContacts.begin(),
                                          m_mobileContacts.end(),
                                          [&](const PlayerTouch& touch) {
                                   return touch.m_active &&
                                          touch.m_device == finger.m_device &&
                                          touch.m_finger == finger.m_finger;
                                          });
        if ( event.m_phase == Phase::Down && it == m_mobileContacts.end() ) {
            it = std::find_if(
                m_mobileContacts.begin(),
                m_mobileContacts.end(),
                [](const PlayerTouch& touch) { return !touch.m_active; });
            if ( it != m_mobileContacts.end() )
                *it = { finger.m_device, finger.m_finger, -1, true };
        }
        if ( it == m_mobileContacts.end() ) continue;
        const int contact = static_cast<int>(it - m_mobileContacts.begin());
        // 事件可能早于最新逻辑快照，保留实际误差，避免聚合成同一帧的判定时刻。
        const double eventTime =
            event.m_steadySeconds > 0.0 ? event.m_steadySeconds : now;
        const double judgeTime =
            snapshot.resolveCurrentTimeAt(now) -
            (now - std::min(now, eventTime)) * snapshot.playbackSpeed;
        int        lane = -1;
        const auto pos  = planarObservationUnproject(
            projection, { finger.m_x * size.x, finger.m_y * size.y });
        if ( event.m_phase != Phase::Up && pos &&
             snapshot.playTrackWidth > 0.0f && pos->y >= top &&
             pos->y <= bottom ) {
            const float ratio =
                (pos->x - snapshot.playLeft) / snapshot.playTrackWidth;
            if ( ratio >= 0.0f &&
                 ratio < static_cast<float>(snapshot.trackCount) )
                lane = static_cast<int>(ratio);
        }
        if ( lane != it->m_lane ) {
            if ( it->m_lane >= 0 )
                sendMobilePlay(
                    { Action::Release, judgeTime, contact, it->m_lane });
            if ( lane >= 0 )
                sendMobilePlay({ Action::Press, judgeTime, contact, lane });
            it->m_lane = lane;
        }
        if ( event.m_phase == Phase::Up ) *it = {};
    }
}

/// @brief 复用编辑器离屏纹理与视频背景，全屏菜单覆盖下不提交任何编辑操作。
/// @warning 游玩帧只更新一份画布；背景路径变化才进入资源重载。
bool Basic2DCanvas::drawMobilePlay()
{
    using Action = Logic::CmdMobilePlay::Action;
    using UI::mobilePlayText;
    using Phase  = Logic::MobilePlayPhase;
    auto& engine = Logic::EditorEngine::instance();
    if ( engine.activePlaybackState().generation != m_mobilePlayGeneration )
        return false;
    m_isCanvasVisible = true;
    engine.setSessionCanvasVisible(m_cameraId, true);
    m_preparedSnapshot = prepareCanvasSnapshot(
        m_syncBuffer.get(), m_lastOffsetSnapshot, m_lastAppliedYOffset, false);
    m_hasPreparedSnapshot = true;
    swapPreparedUiFrameData();
    if ( !m_currentSnapshot || !m_currentSnapshot->hasBeatmap ) return false;
    const auto status = m_currentSnapshot->mobilePlay;
    if ( status.m_phase == Phase::Editor && m_mobilePlaySeen ) return false;
    m_mobilePlaySeen |= status.m_phase != Phase::Editor;

    const BackgroundPresentation::UploadContext upload{
        m_physicalDevice, m_logicalDevice, m_cmdPool, m_queue
    };
    if ( !m_background->matches(*m_currentSnapshot) )
        m_background->updateBackgroundTexture(*m_currentSnapshot, upload);
    if ( m_currentSnapshot->backgroundIsVideo )
        m_background->updateBackgroundVideoFrame(*m_currentSnapshot, upload);

    const auto*  viewport = ImGui::GetMainViewport();
    const ImVec2 size     = viewport->Size;
    const ImVec2 pos      = viewport->Pos;
    if ( size.x < 1 || size.y < 1 ) return true;
    const auto fb = ImGui::GetIO().DisplayFramebufferScale;
    setTargetSize(static_cast<uint32_t>(size.x),
                  static_cast<uint32_t>(size.y),
                  fb.x,
                  fb.y);

    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowViewport(viewport->ID);
    const auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                       ImGuiWindowFlags_NoSavedSettings |
                       ImGuiWindowFlags_NoDocking |
                       ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2{});
    ImGui::Begin("###MobilePlayCanvas", nullptr, flags);
    ImGui::PopStyleVar();

    const bool results = status.m_phase == Phase::Results;
    const bool menu    = results || status.m_phase == Phase::Paused ||
                         m_pendingMobilePhase == Phase::Paused;
    auto&      draw    = *ImGui::GetWindowDrawList();
    if ( const auto texture = getDescriptorSet(); texture ) {
        const auto id = (ImTextureID)(VkDescriptorSet)texture;
        if ( menu )
            drawPausedCanvas(draw, id, pos, size);
        else
            draw.AddImage(id, pos, { pos.x + size.x, pos.y + size.y });
    }
    const float scale =
        std::max(1.0f, Config::AppConfig::instance().getWindowContentScale());
    const float inset = 26.0f * scale;
    Action action     = Action::Start;  // 哨兵：工作台的 Start 只在窗口外发出。
    if ( !menu ) {
        ImGui::SetCursorScreenPos({ pos.x + inset, pos.y + 12.0f * scale });
        // 计分区域用固定的高对比底色，字号按现有移动 UI 比例缩放。
        const char* label =
            mobilePlayText("ui.mobile.play.score", "总分数", "Score");
        const auto  textStart = ImGui::GetCursorScreenPos();
        const float width     = ImGui::CalcTextSize(label).x + 94.0f * scale;
        draw.AddRectFilled(
            { textStart.x - 8.0f * scale, textStart.y - 4.0f * scale },
            { textStart.x + width,
              textStart.y + ImGui::GetTextLineHeight() + 4.0f * scale },
            IM_COL32(11, 17, 27, 205),
            8.0f * scale);
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32_WHITE);
        drawStat(label, status.m_hits * 200);
        ImGui::PopStyleColor();
        const float  button = 56.0f * scale;
        const ImVec2 p{ pos.x + size.x - inset - button, pos.y + 8.0f * scale };
        ImGui::SetCursorScreenPos(p);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, button * .5f);
        if ( UI::FeedbackButton("##PlayPause", { button, button }) ||
             ImGui::IsKeyPressed(ImGuiKey_Escape, false) )
            action = Action::Pause;
        ImGui::PopStyleVar();
        // 暂停图形用两个圆角竖条，避免皮肤图标字体未载入时出现空白。
        for ( const float x : { .35f, .53f } ) {
            draw.AddRectFilled(
                { p.x + x * button, p.y + .30f * button },
                { p.x + (x + .12f) * button, p.y + .70f * button },
                ImGui::GetColorU32(ImGuiCol_Text),
                2.0f * scale);
        }
        if ( ImGui::IsItemHovered() )
            ImGui::SetTooltip(
                "%s", mobilePlayText("ui.mobile.play.pause", "暂停", "Pause"));
    } else {
        const float width = std::min(size.x - 2 * inset, 400.0f * scale);
        const float height =
            std::min(size.y - 16.0f, (results ? 290.0f : 280.0f) * scale);
        ImGui::SetCursorScreenPos({ pos.x + (size.x - width) * .5f,
                                    pos.y + (size.y - height) * .5f });
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f * scale);
        const bool visible = ImGui::BeginChild(
            "PlayMenu",
            { width, height },
            ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::PopStyleVar();
        if ( visible ) {
            ImGui::TextUnformatted(
                results
                    ? mobilePlayText(
                          "ui.mobile.play.results", "游玩统计", "Results")
                    : mobilePlayText("ui.mobile.play.pause", "暂停", "Pause"));
            ImGui::Separator();
            /// @brief 全宽菜单项保留指尖尺寸，命令在窗口结束后统一提交。
            const auto item = [&](const char* label, Action choice) {
                if ( UI::FeedbackButton(label, { -1.0f, 44.0f * scale }) )
                    action = choice;
            };
            if ( results ) {
                drawStat(
                    mobilePlayText("ui.mobile.play.score", "总分数", "Score"),
                    status.m_hits * 200);
                drawStat(
                    mobilePlayText(
                        "ui.mobile.play.hits", "判定成功数", "Successful hits"),
                    status.m_hits);
                drawStat(mobilePlayText(
                             "ui.mobile.play.misses", "Miss 数", "Misses"),
                         status.m_misses);
                ImGui::Spacing();
                item(mobilePlayText(
                         "ui.mobile.play.restart", "重新开始", "Restart"),
                     Action::Restart);
                item(mobilePlayText(
                         "ui.mobile.play.edit", "回到编辑器", "Back to editor"),
                     Action::Edit);
            } else {
                item(mobilePlayText(
                         "ui.mobile.play.continue", "继续", "Continue"),
                     Action::Resume);
                item(mobilePlayText(
                         "ui.mobile.play.return", "返回编辑", "Back to editor"),
                     Action::Edit);
                item(mobilePlayText("ui.mobile.play.from_editor",
                                    "从编辑处开始",
                                    "Start from editor position"),
                     Action::RestartEditor);
                item(mobilePlayText("ui.mobile.play.from_beginning",
                                    "从头开始",
                                    "Start from beginning"),
                     Action::RestartBeginning);
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();
    if ( action != Action::Start ) {
        sendMobilePlay({ action });
        m_pendingMobilePhase =
            action == Action::Pause ? Phase::Paused : Phase::Playing;
    }
    if ( action == Action::Start && !menu && status.m_phase == Phase::Playing &&
         size.x == static_cast<float>(m_logicalWidth) &&
         size.y == static_cast<float>(m_logicalHeight) ) {
        consumeMobilePlayTouches(size);
    } else {
        // 关闭菜单所用的手指不参与判定，必须从下一条真实 Down 建立身份。
        m_mobileContacts    = {};
        m_mobileTouchCursor = Graphic::mobileTouchHistory().m_next;
    }
    return true;
}
}  // namespace MMM::Canvas
