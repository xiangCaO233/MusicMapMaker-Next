#include "logic/session/MobilePlaySession.h"

#include "audio/AudioManager.h"
#include "common/LogicCommands.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/session/PlaybackController.h"
#include "logic/session/context/SessionContext.h"

#include <algorithm>
#include <cmath>

namespace MMM::Logic
{
namespace
{
/// @brief 按谱面秒比较命中误差，成功窗优先包含 80ms 边界。
constexpr double HIT_WINDOW = .080;
/// @brief 超过 150ms 的触摸只反馈轨道输入，不会抢判远处的 Note。
constexpr double MISS_WINDOW = .150;
/// @brief 消除秒数减法在边界上的浮点舍入误差。
constexpr double TIMING_EPSILON = 1e-9;

/// @brief 头点有效时按误差分类，边界采用对称的闭区间。
/// @param error 触摸时刻减物件时刻，单位秒；负值表示早按。
/// @warning 按下的固定计算，不依赖平台或画面刷新频率。
constexpr bool isSuccessfulPress(double error)
{
    return error >= -HIT_WINDOW - TIMING_EPSILON &&
           error <= HIT_WINDOW + TIMING_EPSILON;
}
static_assert(isSuccessfulPress(-.080) && isSuccessfulPress(0.0) &&
              isSuccessfulPress(.080));
static_assert(!isSuccessfulPress(-.08001) && !isSuccessfulPress(.08001));
static_assert(!isSuccessfulPress(-.150) && !isSuccessfulPress(.150));

}  // namespace

/// @brief 开局只索引玩家区根 Note 和 Hold，编辑位置之前的头点不计分。
/// @param ctx 逻辑线程独占的谱面会话，与音频控制器属于同一活动目标。
/// @param playback 音频传输与定位使用编辑器既有的共享时钟。
/// @param time 起始位置，单位为音频秒。
/// @details 此处只建立内存索引和临时组件，不改变谱面数据或撤销历史。
/// @warning 低频的开局或重开操作，可以遍历并排序本局的候选点。
void MobilePlaySession::start(SessionContext& ctx, PlaybackController& playback,
                              double time)
{
    // 时间与触点为不同所有者：清除旧的预约音后，再由本局按真实触点播放。
    // 先停传输再定位，避免连续重开时从旧音轨位置继承首批预约。
    playback.handleCommand(CmdSetPlayState{ false });
    ctx.previewEdgeScrollVelocity = 0.0;
    m_startTime                   = time;
    playback.handleCommand(CmdSeek{ time });
    Audio::AudioManager::instance().clearAllScheduledSoundEffects();

    // 重新进入或重开清除专用渲染组件，避免污染编辑器或下一局。
    ctx.noteRegistry.clear<MobilePlayNote>();
    m_contacts = {};
    m_lanes.clear();
    m_lanes.resize(static_cast<std::size_t>(std::max(ctx.trackCount, 0)));
    m_status = { MobilePlayPhase::Playing };
    // 游玩只消费正式轨道根物件。子物件的父链接与专业模式草稿无需写进判定索引。
    // 各轨单独排序，密集同屏时查询只遍历本指对应的轨道时间窗。
    auto notes = ctx.noteRegistry.view<const NoteComponent>();
    for ( const auto entity : notes ) {
        const auto& note = notes.get<const NoteComponent>(entity);
        if ( note.m_isDraft || note.m_isSubNote || note.m_trackIndex < 0 ||
             note.m_trackIndex >= ctx.trackCount ||
             !std::isfinite(note.m_timestamp) ||
             note.m_timestamp + TIMING_EPSILON < time )
            continue;
        const bool hold = note.m_type == NoteType::HOLD;
        if ( !hold && note.m_type != NoteType::NOTE ) continue;
        // 将尾点随同头点记录，释放时不重新访问或枚举谱面。
        const double end =
            hold && std::isfinite(note.m_duration)
                ? note.m_timestamp + std::max(note.m_duration, 0.0)
                : note.m_timestamp;
        m_lanes[note.m_trackIndex].m_points.push_back(
            { entity, note.m_timestamp, end, false, hold });
    }
    for ( auto& lane : m_lanes )
        std::stable_sort(lane.m_points.begin(),
                         lane.m_points.end(),
                         [](const Point& left, const Point& right) {
                             return left.m_start < right.m_start;
                         });

    playback.handleCommand(CmdSetPlayState{ true });
    ctx.hitFXSystem.clearActiveEffects();
    // 打不开主音轨时保留菜单入口，允许重试或返回编辑。
    if ( !ctx.isPlaying && !ctx.m_playWhenCanvasAudioReady )
        m_status.m_phase = MobilePlayPhase::Paused;
}

/// @brief 用同轨最近的未消费点结算头部；按下始终播放一次音效。
/// @param ctx 提供本局实体状态和已加载的皮肤音效池。
/// @param cmd 由 UI 投递的带时间戳的触点边沿，时间经过音画同步转换。
/// @pre 调用方已经核对触点槽号及播放阶段。
/// @details 时间窗之外的触摸可反馈，但不能提前消费后续物件。
/// @warning 触摸热路径：二分时间窗，不等待音频或全表搜索。
void MobilePlaySession::press(SessionContext& ctx, const CmdMobilePlay& cmd)
{
    if ( cmd.m_lane < 0 ||
         static_cast<std::size_t>(cmd.m_lane) >= m_lanes.size() )
        return;
    auto& lane    = m_lanes[cmd.m_lane];
    auto& contact = m_contacts[cmd.m_contact];
    if ( contact.m_hold != entt::null ) finishHold(ctx, contact, false);
    const double time  = cmd.m_time;
    auto         first = std::lower_bound(
        lane.m_points.begin() + lane.m_next,
        lane.m_points.end(),
        time - MISS_WINDOW - TIMING_EPSILON,
        [](const Point& pt, double t) { return pt.m_start < t; });
    Point* best      = nullptr;
    double bestError = MISS_WINDOW + TIMING_EPSILON;
    // 双侧候选相撞时使用绝对误差排序。完全等距沿用时间索引的先后顺序。
    // 已消耗点保留于原索引位置直到超时游标越过，避免移动某轨后破坏下标。
    for ( auto it = first; it != lane.m_points.end() &&
                           it->m_start <= time + MISS_WINDOW + TIMING_EPSILON;
          ++it ) {
        const double error = std::abs(it->m_start - time);
        if ( !it->m_done && ctx.noteRegistry.valid(it->m_entity) &&
             error <= bestError && (!best || error < bestError) ) {
            best      = &*it;
            bestError = error;
        }
    }

    // 未打到物件时仍播放普通 Note 音；有绑定时沿用物件原采样及音量。
    using HitEvent = System::HitFXSystem::HitEvent;
    HitEvent effect{ .timestamp     = time,
                     .type          = NoteType::NOTE,
                     .role          = HitEvent::Role::None,
                     .trackSpan     = 1,
                     .trackIndex    = cmd.m_lane,
                     .duration      = 0.0,
                     .isSubNote     = false,
                     .sampleBinding = std::nullopt };
    if ( best ) {
        best->m_done    = true;
        const bool  hit = isSuccessfulPress(bestError);
        const auto& note =
            ctx.noteRegistry.get<const NoteComponent>(best->m_entity);
        effect.type = note.m_type;
        effect.role =
            best->m_hold ? HitEvent::Role::Head : HitEvent::Role::None;
        effect.sampleBinding = note.m_sampleBinding;
        if ( hit )
            ++m_status.m_hits;
        else
            ++m_status.m_misses;

        // 头部 Miss 不建立持有关系，尾部自然无法再参加判定。
        if ( best->m_hold ) {
            ctx.noteRegistry.emplace_or_replace<MobilePlayNote>(
                best->m_entity,
                hit ? MobilePlayNote::HoldActive : MobilePlayNote::HoldMissed);
            if ( hit ) contact = { best->m_entity, best->m_end };
        } else if ( hit ) {
            ctx.noteRegistry.emplace_or_replace<MobilePlayNote>(
                best->m_entity, MobilePlayNote::Hit);
        }
    }
    // 特效和音频共用这次触摸得到的皮肤类型，但续按期间只循环画面。
    // 音频一次提交给池，另一次按下可以占用自己的声音实例。
    ctx.hitFXSystem.beginTouchEffect(cmd.m_contact, effect, ctx.lastConfig);
    ctx.hitFXSystem.triggerAudio(
        effect, ctx.trackCount, ctx.draftTrackCount, ctx.lastConfig, true);
}

/// @brief 长条尾点只由成功按下头部的同一触点结算。
/// @param contact 当前手指对 Hold 的独占关系；成功或失败后都释放。
/// @param hit 到达尾点仍按住，或松手点位于有效窗口内。
/// @details 移动到别轨等同于离开原轨，因此不能从其他轨道继续完成旧长条。
/// @warning 触摸与游玩轮热路径，只修改一个临时组件。
void MobilePlaySession::finishHold(SessionContext& ctx, Contact& contact,
                                   bool hit)
{
    if ( contact.m_hold == entt::null ) return;
    // 远端协作仍可能删除实体。迟到的抬手不能写入一个已销毁的物件。
    if ( ctx.noteRegistry.valid(contact.m_hold) ) {
        ctx.noteRegistry.emplace_or_replace<MobilePlayNote>(
            contact.m_hold,
            hit ? MobilePlayNote::HoldComplete : MobilePlayNote::HoldMissed);
        if ( hit )
            ++m_status.m_hits;
        else
            ++m_status.m_misses;
    }
    contact = {};
}

/// @brief 停止触摸反馈；系统取消不会模拟新的触摸或命中。
/// @param countMiss 是否在继续显示本局时将断开的尾点记为 Miss。
/// @details 退出会重置全局计数，只有运行中取消需要保留失去的尾点结果。
/// @warning 最多处理十项，不重新遍历谱面。
void MobilePlaySession::cancelContacts(SessionContext& ctx, bool countMiss)
{
    for ( auto& contact : m_contacts ) {
        if ( countMiss )
            finishHold(ctx, contact, false);
        else
            contact = {};
    }
    ctx.hitFXSystem.clearActiveEffects();
}

/// @brief 消费模式切换与触点输入，编辑起点跨暂停及重开保持不变。
/// @details 已暂停的会话保留计分与错过的 Hold 颜色；重开重新建立全部判定。
/// @pre 编辑器的活动会话身份由有序命令队列消费前更新。
/// @note 同一帧里按下后抬起也按原顺序处理，长按尾点不会重复结算。
/// @warning 只有开局进行排序；其余分支不扫描谱面。
void MobilePlaySession::handle(SessionContext&      ctx,
                               PlaybackController&  playback,
                               const CmdMobilePlay& cmd)
{
    using Action = CmdMobilePlay::Action;
    // 失去活动目标后先清理本地游玩。此分支不能暂停已经切换到其他谱面的音频。
    if ( !ctx.isActiveSession ) {
        if ( active() ) {
            cancelContacts(ctx, false);
            ctx.noteRegistry.clear<MobilePlayNote>();
            m_status = {};
        }
        return;
    }
    if ( cmd.m_action == Action::Start ) {
        if ( !active() && ctx.currentBeatmap &&
             ctx.composeLessonInputMode == ComposeLessonInputMode::Off ) {
            // 暂停后取实际冻结位置，避免从一个逻辑轮之前的编辑播放头开始。
            playback.handleCommand(CmdSetPlayState{ false });
            m_editorTime = ctx.currentTime;
            start(ctx, playback, m_editorTime);
        }
        return;
    }
    if ( !active() ) return;
    switch ( cmd.m_action ) {
    case Action::Edit:
        // 先结束游玩触点，再定位到进入游玩前的位置。退出不会保存一份成绩谱面。
        cancelContacts(ctx, false);
        ctx.noteRegistry.clear<MobilePlayNote>();
        playback.handleCommand(CmdSetPlayState{ false });
        playback.handleCommand(CmdSeek{ m_editorTime });
        m_status = {};
        break;
    case Action::Pause:
        if ( m_status.m_phase == MobilePlayPhase::Playing ) {
            cancelContacts(ctx, true);
            playback.handleCommand(CmdSetPlayState{ false });
            m_status.m_phase = MobilePlayPhase::Paused;
        }
        break;
    case Action::Resume:
        if ( m_status.m_phase == MobilePlayPhase::Paused ) {
            playback.handleCommand(CmdSetPlayState{ true });
            ctx.hitFXSystem.clearActiveEffects();
            if ( ctx.isPlaying || ctx.m_playWhenCanvasAudioReady )
                m_status.m_phase = MobilePlayPhase::Playing;
        }
        break;
    // 三种重开入口只在起点上不同。落点、计分表和触摸反馈都重新初始化。
    case Action::Restart: start(ctx, playback, m_startTime); break;
    case Action::RestartEditor: start(ctx, playback, m_editorTime); break;
    case Action::RestartBeginning: start(ctx, playback, 0.0); break;
    case Action::CancelAll: cancelContacts(ctx, true); break;
    case Action::Press:
    case Action::Release:
        if ( m_status.m_phase == MobilePlayPhase::Playing && ctx.isPlaying &&
             std::isfinite(cmd.m_time) && cmd.m_contact >= 0 &&
             static_cast<std::size_t>(cmd.m_contact) < m_contacts.size() ) {
            if ( cmd.m_action == Action::Press ) {
                press(ctx, cmd);
            } else {
                auto& contact = m_contacts[cmd.m_contact];
                finishHold(
                    ctx,
                    contact,
                    cmd.m_time + HIT_WINDOW + TIMING_EPSILON >= contact.m_end);
                ctx.hitFXSystem.endTouchEffect(cmd.m_contact);
            }
        }
        break;
    case Action::Start: break;
    }
}

/// @brief 逐轨推进过期游标；持续按住的尾点到达时直接结算。
/// @param time 当前画布时钟位置，包含同一条音频路径的视觉偏移。
/// @param finished 只有音频传输报告自然播完才显示结算。
/// @details 播放暂停或短暂无有效音频观测不应伪造自然结束。
/// @note 成功追踪过的尾点只在注册表仍有对应实体时计分。
/// @warning 每逻辑轮只移动单调游标，稳定帧不会重排或访问全部物件。
void MobilePlaySession::update(SessionContext& ctx, double time, bool finished)
{
    if ( m_status.m_phase != MobilePlayPhase::Playing ) return;
    // 先结算已按住的尾点。随后才清理未消费的头点，保证尾点不会变为第二个候选。
    for ( auto& contact : m_contacts ) {
        if ( time >= contact.m_end ) finishHold(ctx, contact, true);
    }
    for ( auto& lane : m_lanes ) {
        while ( lane.m_next < lane.m_points.size() ) {
            auto& pt = lane.m_points[lane.m_next];
            // 曲终结算范围内尚未命中的头点；音轨结束之后的物件不参加统计。
            if ( !pt.m_done &&
                 pt.m_start >= time - MISS_WINDOW - TIMING_EPSILON &&
                 (!finished || pt.m_start > time) )
                break;
            if ( !pt.m_done && ctx.noteRegistry.valid(pt.m_entity) ) {
                ++m_status.m_misses;
                if ( pt.m_hold )
                    ctx.noteRegistry.emplace_or_replace<MobilePlayNote>(
                        pt.m_entity, MobilePlayNote::HoldMissed);
            }
            pt.m_done = true;
            ++lane.m_next;
        }
    }
    // 曲终时结束仍在等待的尾点，停止所有循环特效，冻结分数供结果菜单读取。
    if ( finished ) {
        cancelContacts(ctx, true);
        m_status.m_phase = MobilePlayPhase::Results;
    } else if ( !ctx.isPlaying ) {
        cancelContacts(ctx, true);
        m_status.m_phase = MobilePlayPhase::Paused;
    }
}
}  // namespace MMM::Logic
