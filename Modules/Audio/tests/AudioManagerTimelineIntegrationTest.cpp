#include "audio/AudioManager.h"
#include "audio/AudioTimelineMixerNode.h"
#include "audio/StemAudition.h"
#include "audio/StemPlaybackStorage.h"
#include "config/EditorSettings.h"
#include "config/Utf8Path.h"

#include "config/AppConfig.h"
#include "config/AppPaths.h"
#include "config/StagedFile.h"
#include "log/colorful-log.h"
#include "runtime/AppThreadPool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <future>
#include <ice/config/config.hpp>
#include <ice/manage/AudioTrack.hpp>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{

using namespace std::chrono_literals;

// 本集成测试启动真实 SDL 音频后端，验证 AudioManager 复合时间线的完整链路：
//
// - 空片段时间线仍由谱面结束时间提供独立播放时钟；
// - 资源级音量、速度、音高与 EQ 在加载阶段离线处理，不泄漏成全局参数；
// - 同文件按路径只解码一次，不同资源配置各自准备 PCM；
// - 玩家与 BGM KeySound 控制按 block 生效但不重建调度；
// - 同一 Effect 的自动采样与 HitEffect 共享准备后的 PCM；
// - ScrubUpdate 不清理音效池，提交 Seek 才执行完整低频清理；
// - 旧 loadBGM 入口仍包装到复合时间线而不恢复旧 SourceNode 时钟；
// - 重复文件、负起点、静音片段、缺失资源和自然结束可共同工作；
// - unload 释放不再使用的完整解码音轨；
// - Streaming 选择到达播放与试听，而分析入口仍强制完整缓存。
//
// 后端时钟由真实回调线程推进，测试只在有界 waitUntil 中轮询公开状态。固定
// sleep 仅用于确认一段已经稳定的暂停或控制状态不会自行变化，不用于同步数据。
//
// 场景共享同一个 AudioManager 单例，因此每个函数负责恢复自己修改的全局参数，
// 临时音效池也在返回前卸载。需要观察调度接管时使用 clockSnapshot 的
// generation，
// 需要观察播放推进时使用公开秒数和状态；测试不接触管理器内部节点指针。
//
// 各场景只通过公开 API 观察以下三层状态，避免测试和内部节点布局耦合：
//
// - 加载结果描述资源发现、准备和片段调度是否完整；
// - 管理器 getter 描述业务线程可见的控制值与播放位置；
// - clockSnapshot 描述音频回调是否接管了指定代次的调度。
//
// 浮点时长断言使用与语义匹配的容差：纯状态缓存采用接近机器精度的阈值，
// 经过采样率换算的片段长度允许约二十毫秒，真实回调推进位置则只检查方向和
// 合理下界。这样既能发现参数串层，又不会把设备 block 大小当作固定协议。
//
// 共享单例要求各场景遵守以下清理约定：
//
// - 修改全局速度后恢复为 1.0；
// - 修改全局音高后恢复为零；
// - 创建主轨 EQ 后在场景末尾销毁；
// - 注册临时音效后在所有可达失败出口卸载；
// - 切换 Streaming 后恢复 Cached；
// - 最终由 main 统一 shutdown 音频后端。
//
// 加载计数的含义也按处理阶段分别断言：
//
// - requestedSourceCount 按规范化物理路径去重；
// - preparedResourceCount 按会改变 PCM 的 DSP 身份去重；
// - loadedClipCount 统计进入调度的有效事件；
// - missingClipCount 统计因资源不可用而降级的事件。
//
// volume 与 muted 属于运行时混音控制，不改变准备 PCM 身份；playbackSpeed、
// playbackPitch 和 EQ 会改变离线处理结果，必须进入资源身份。相关场景故意让
// 这些字段交叉变化，以防实现简单地按完整配置或仅按路径缓存。
//
// 测试不校验扬声器实际输出内容；这里的验收边界是图构造、公开状态、缓存身份
// 与真实回调时钟。音频内容正确性由资源处理器和 MixerNode 的独立测试覆盖。

/// @brief 在真实音频后端回调推进期间等待一个有界条件。
/// @tparam Predicate 无参数条件函数类型。
/// @param predicate 待满足条件。
/// @param timeout 最长等待时间。
/// @return 条件在超时前满足时返回 true。
template<typename Predicate>
bool waitUntil(Predicate&&               predicate,
               std::chrono::milliseconds timeout = 2000ms)
{
    // steady_clock 不受系统时间校准影响，适合作为测试超时边界。
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while ( std::chrono::steady_clock::now() < deadline ) {
        if ( predicate() ) return true;
        // 测试线程短暂让出 CPU；生产 UI 与逻辑路径不使用这种阻塞轮询。
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

/// @brief 判断加载结果是否包含指定诊断。
/// @param result 待检查加载结果。
/// @param code 目标诊断类型。
/// @return 至少包含一项时返回 true。
bool hasDiagnostic(const MMM::Audio::AudioTimelineLoadResult&  result,
                   MMM::Audio::AudioTimelineLoadDiagnosticCode code)
{
    // 只按稳定枚举匹配，诊断文本用于展示而不应成为测试协议。
    return std::any_of(
        result.diagnostics.begin(),
        result.diagnostics.end(),
        [code](const MMM::Audio::AudioTimelineLoadDiagnostic& diagnostic) {
            return diagnostic.code == code;
        });
}

/// @brief 验证无音频片段时谱面结束时间仍可独立推进。
/// @param manager 已初始化音频管理器。
/// @return 验证通过时返回 true。
///
/// 加载零事件、80 ms 谱面结束时间并指定指纹。加载结果必须区分请求资源数、
/// 已准备资源数、片段数和缺失数均为零，同时管理器仍报告已加载时间线。
/// 播放后真实后端应在约 80 ms 自然停止，证明时钟不依赖任何 PCM 片段存在。
///
/// 加载阶段还检查 fingerprint 原样保留和 getTotalTime 在两毫秒误差内。自然
/// 结束后 getCurrentTime 应至少达到 75 ms，避免后端错误地一启动就停止却仍
/// 满足状态断言。超时缩短为一秒，因为理论播放长度只有 80 ms。
bool testEmptyTimelineClock(MMM::Audio::AudioManager& manager)
{
    // 空列表不是卸载操作：它仍需创建带指纹和谱面尾端的有效调度。
    const auto result = manager.loadAudioTimeline({}, 0.08, "empty-timeline");
    if ( !result.success || result.loadedClipCount != 0U ||
         result.missingClipCount != 0U || result.requestedSourceCount != 0U ||
         result.preparedResourceCount != 0U ||
         !manager.hasLoadedAudioTimeline() ||
         manager.getLoadedAudioTimelineFingerprint() != "empty-timeline" ||
         std::abs(manager.getTotalTime() - 0.08) > 0.002 ) {
        XERROR("Empty timeline was not constructed as an independent clock");
        return false;
    }

    // 播放结束允许两毫秒计时误差，但必须由后端状态真正变为 Stopped。
    manager.play();
    if ( !waitUntil(
             [&]() {
                 // 播放命令刚提交时仍可能读到上一块的 Stopped；
                 // 必须同时观察到尾端位置，不能把尚未启动当作自然结束。
                 return manager.getStatus() ==
                            MMM::Audio::PlaybackStatus::Stopped &&
                        manager.getCurrentTime() >= 0.075;
             },
             1000ms) ) {
        XERROR("Empty timeline did not reach its chart-defined end");
        return false;
    }
    return true;
}

/// @brief 验证单片段资源 DSP 生效且不会提升为全局预览参数。
/// @param manager 已初始化音频管理器。
/// @param samplePath 可解码短音频路径。
/// @return 验证通过时返回 true。
///
/// 单资源同时配置 0.75 音量、1.5 速度、+3 半音和十段 EQ，再叠加事件音量
/// 0.5。加载后全局速度仍为一、全局音高为零、主 EQ 关闭，证明处理没有提升到
/// 预览图。总时长则必须按资源 1.5 倍速度缩短并加上 10 ms 事件起点。
///
/// 结果计数还要求 requestedSourceCount、preparedResourceCount、loadedClipCount
/// 均为一且没有缺失或诊断。诊断列表中的 message 非空检查作为接口质量兜底，
/// 即便本场景预期列表为空也保持未来新增非致命诊断时的约束。
bool testSingleClipResourceProcessing(MMM::Audio::AudioManager& manager,
                                      const std::string&        samplePath)
{
    // 同时启用所有资源级处理项，使任一路径遗漏都能由时长或全局状态暴露。
    MMM::AudioTrackConfig config;
    config.volume        = 0.75F;
    config.playbackSpeed = 1.5F;
    config.playbackPitch = 3.0F;
    config.eqEnabled     = true;
    config.eqPreset      = static_cast<int>(MMM::Audio::EQPreset::TenBand);
    config.eqBandGains.assign(10U, 3.0F);
    config.eqBandQs.assign(10U, 1.2F);

    // 资源配置只属于这一个 PreparedTimelineAudio，不应改写 manager 全局控制。
    const auto result =
        manager.loadAudioTimeline({ MMM::Audio::AudioTimelineLoadEvent{
                                      .eventId               = 11U,
                                      .resourceKey           = "main",
                                      .filePath              = samplePath,
                                      .effectiveStartSeconds = 0.01,
                                      .eventVolume           = 0.5F,
                                      .resourceConfig        = config,
                                  } },
                                  0.02,
                                  "single-timeline");

    if ( !result.success || result.requestedSourceCount != 1U ||
         result.preparedResourceCount != 1U || result.loadedClipCount != 1U ||
         result.missingClipCount != 0U || !result.diagnostics.empty() ||
         std::any_of(result.diagnostics.begin(),
                     result.diagnostics.end(),
                     [](const auto& diagnostic) {
                         return diagnostic.message.empty();
                     }) ||
         std::abs(manager.getPlaybackSpeed() - 1.0) > 1.0e-6 ||
         std::abs(manager.getPlaybackPitch()) > 1.0e-6 ||
         manager.isMainTrackEQEnabled() ) {
        XERROR(
            "Per-resource advanced settings leaked into the composite graph");
        return false;
    }

    const auto   source   = manager.getBgmAnalysisSource();
    const auto&  rawTrack = source.track;
    const double sampleRate =
        static_cast<double>(ice::ICEConfig::internal_format.samplerate);
    // getBGMTrack 保留兼容语义，返回首个解码源而非处理后的资源副本。
    if ( !rawTrack || sampleRate <= 0.0 ) return false;
    // 原始 AudioTrack 帧数除资源速度得到处理后片段长度，再叠加事件起点。
    const double expectedEnd =
        0.01 + static_cast<double>(rawTrack->num_frames()) /
                   (sampleRate * static_cast<double>(config.playbackSpeed));
    // 分析来源必须保留复合时间线时长并与原始轨道一次发布。
    if ( source.generation == 0 ||
         std::abs(source.duration - expectedEnd) > 0.02 ||
         source.duration != manager.getTotalTime() ) {
        XERROR("Per-resource playbackSpeed did not change clip duration");
        return false;
    }
    return true;
}

/// @brief 验证玩家与 BGM 逐轨静音、增益不会重建时间线调度。
/// @param manager 已初始化音频管理器。
/// @param samplePath 可解码短音频路径。
/// @return 状态可独立切换且调度代次、时长和片段数不变时返回 true。
///
/// 两个 BGM 片段分别位于轨道 0 与 2，加载后先等待 scheduleGeneration 被后端
/// 接管。随后修改玩家区、玩家轨一、BGM 轨二和 BGM 区的 mute/gain，检查相邻
/// 轨道不受影响，并确认代次、片段数和总时长完全不变。最后恢复单位控制。
///
/// 玩家控制没有直接对应本场景 BGM 片段，但仍通过 getter 验证固定控制库入口。
/// BGM 轨二与轨一交叉查询用于发现索引偏移错误。30 ms 后 generation 不变是
/// 核心约束：这些参数由 MixerNode 实时读取，不能触发资源准备或时间线替换。
bool testKeySoundTrackMutes(MMM::Audio::AudioManager& manager,
                            const std::string&        samplePath)
{
    // 使用不连续轨道索引，覆盖控制库中间空槽的默认值和索引稳定性。
    const auto result =
        manager.loadAudioTimeline({ MMM::Audio::AudioTimelineLoadEvent{
                                        .eventId               = 501U,
                                        .resourceKey           = "lane-zero",
                                        .filePath              = samplePath,
                                        .effectiveStartSeconds = 0.0,
                                        .bgmTrackIndex         = 0U,
                                    },
                                    MMM::Audio::AudioTimelineLoadEvent{
                                        .eventId               = 502U,
                                        .resourceKey           = "lane-two",
                                        .filePath              = samplePath,
                                        .effectiveStartSeconds = 0.02,
                                        .bgmTrackIndex         = 2U,
                                    } },
                                  0.08,
                                  "key-sound-track-mutes");
    if ( !result.success || result.loadedClipCount != 2U ||
         result.scheduleGeneration == 0U ) {
        return false;
    }
    if ( !waitUntil(
             [&manager, scheduleGeneration = result.scheduleGeneration]() {
                 const auto snapshot = manager.getAudioTimelineClockSnapshot();
                 return snapshot.valid &&
                        snapshot.scheduleGeneration == scheduleGeneration;
             }) ) {
        XERROR("Key sound timeline schedule was not applied by the backend");
        return false;
    }

    // 固定加载元数据基线，用于证明实时控制不走 replaceSchedule。
    const double totalTime          = manager.getTotalTime();
    const auto   scheduleGeneration = result.scheduleGeneration;
    manager.setPlayerKeySoundAreaMuted(true);
    manager.setPlayerKeySoundTrackMuted(1U, true);
    manager.setPlayerKeySoundTrackGain(1U, 1.25F);
    manager.setBgmKeySoundTrackMuted(2U, true);
    manager.setBgmKeySoundTrackGain(2U, 0.5F);
    manager.setBgmKeySoundAreaMuted(true);
    manager.setBgmKeySoundAreaGain(0.75F);
    // 给真实回调至少一个 block 读取新值；控制 API 自身不依赖该等待才返回。
    std::this_thread::sleep_for(30ms);
    if ( !manager.isPlayerKeySoundAreaMuted() ||
         !manager.isPlayerKeySoundTrackMuted(1U) ||
         manager.isPlayerKeySoundTrackMuted(2U) ||
         std::abs(manager.getPlayerKeySoundTrackGain(1U) - 1.25F) > 1.0e-4F ||
         !manager.isBgmKeySoundTrackMuted(2U) ||
         manager.isBgmKeySoundTrackMuted(1U) ||
         std::abs(manager.getBgmKeySoundTrackGain(2U) - 0.5F) > 1.0e-4F ||
         !manager.isBgmKeySoundAreaMuted() ||
         std::abs(manager.getBgmKeySoundAreaGain() - 0.75F) > 1.0e-4F ||
         manager.getLoadedAudioTimelineClipCount() != 2U ||
         std::abs(manager.getTotalTime() - totalTime) > 0.002 ||
         manager.getAudioTimelineClockSnapshot().scheduleGeneration !=
             scheduleGeneration ) {
        XERROR("Key sound runtime control changed timeline schedule");
        return false;
    }

    // 恢复所有改动值并复查，避免共享 manager 把静音传给后续播放场景。
    manager.setPlayerKeySoundAreaMuted(false);
    manager.setPlayerKeySoundTrackMuted(1U, false);
    manager.setPlayerKeySoundTrackGain(1U, 1.0F);
    manager.setBgmKeySoundTrackMuted(2U, false);
    manager.setBgmKeySoundTrackGain(2U, 1.0F);
    manager.setBgmKeySoundAreaMuted(false);
    manager.setBgmKeySoundAreaGain(1.0F);
    // 恢复检查也是后续场景的前置条件，不能只依赖 setter 无条件成功。
    return !manager.isPlayerKeySoundAreaMuted() &&
           !manager.isPlayerKeySoundTrackMuted(1U) &&
           std::abs(manager.getPlayerKeySoundTrackGain(1U) - 1.0F) < 1.0e-4F &&
           !manager.isBgmKeySoundTrackMuted(2U) &&
           std::abs(manager.getBgmKeySoundTrackGain(2U) - 1.0F) < 1.0e-4F &&
           !manager.isBgmKeySoundAreaMuted() &&
           std::abs(manager.getBgmKeySoundAreaGain() - 1.0F) < 1.0e-4F;
}

/// @brief 验证同一文件的不同资源倍率可并存且全局预览倍率不改写资源时长。
/// @param manager 已初始化音频管理器。
/// @param samplePath 同时供快慢两种资源配置使用的音频。
/// @return 解码去重、DSP 分离和全局速度隔离均正确时返回 true。
///
/// 同一路径创建 2.0 倍与 0.5 倍两个资源，预期请求源数为一、准备资源数为二、
/// 片段数为二。复合结束位置由较慢片段决定。之后把全局预览速度设为 1.75，
/// getTotalTime 仍应保持资源定义时长，全局 getter 则反映新预览倍率。
///
/// fast 与 slow 的 resourceKey 和 eventId 各自不同，但 filePath 相同，明确区分
/// 解码身份与 DSP 身份。chartEndSeconds 为零，使复合总时长完全由较慢资源决定。
/// 测试结束恢复全局速度一，确保后续共享管理器场景从中性预览倍率开始。
bool testIndependentResourceAndGlobalSpeed(MMM::Audio::AudioManager& manager,
                                           const std::string&        samplePath)
{
    // filePath 决定解码去重，resourceKey 与配置共同决定准备结果身份。
    MMM::AudioTrackConfig fastConfig;
    fastConfig.playbackSpeed = 2.0F;
    MMM::AudioTrackConfig slowConfig;
    slowConfig.playbackSpeed = 0.5F;

    manager.setPlaybackSpeed(1.0);
    const auto result = manager.loadAudioTimeline(
        {
            {
                .eventId               = 21U,
                .resourceKey           = "fast",
                .filePath              = samplePath,
                .effectiveStartSeconds = 0.0,
                .eventVolume           = 1.0F,
                .resourceConfig        = fastConfig,
            },
            {
                .eventId               = 22U,
                .resourceKey           = "slow",
                .filePath              = samplePath,
                .effectiveStartSeconds = 0.0,
                .eventVolume           = 1.0F,
                .resourceConfig        = slowConfig,
            },
        },
        0.0,
        "independent-resource-speeds");
    const auto   rawTrack = manager.getBGMTrack();
    const double sampleRate =
        static_cast<double>(ice::ICEConfig::internal_format.samplerate);
    // 这里分别核对一份解码源、两份资源准备结果和两个调度片段。
    if ( !result.success || result.requestedSourceCount != 1U ||
         result.preparedResourceCount != 2U || result.loadedClipCount != 2U ||
         !rawTrack || sampleRate <= 0.0 ) {
        XERROR("Different resource speeds did not load together");
        return false;
    }

    // 两个片段同起点，0.5 倍慢速资源拥有最长处理后 PCM。
    const double expectedEnd =
        static_cast<double>(rawTrack->num_frames()) /
        (sampleRate * static_cast<double>(slowConfig.playbackSpeed));
    const double resourceDefinedEnd = manager.getTotalTime();
    manager.setPlaybackSpeed(1.75);
    if ( std::abs(resourceDefinedEnd - expectedEnd) > 0.02 ||
         std::abs(manager.getTotalTime() - resourceDefinedEnd) > 1.0e-9 ||
         std::abs(manager.getPlaybackSpeed() - 1.75) > 1.0e-9 ) {
        XERROR("Global preview speed overwrote per-resource duration");
        return false;
    }
    manager.setPlaybackSpeed(1.0);
    return true;
}

/// @brief 验证同一 Effect 的自动采样和 Note HitEffect 共用资源 DSP PCM。
/// @param manager 已初始化音频管理器。
/// @param samplePath 可解码短音频路径。
/// @return 缓存身份、资源时长、初始静音和全局变速隔离均正确时返回 true。
///
/// 自动采样先以静音、1.6 倍、+5 半音和 EQ 的资源配置进入时间线；随后用相同
/// key/path/config 注册 HitEffect 并排队加载。音效池必须复用同一准备 PCM，
/// 时长与时间线片段完全一致，资源音量和静音仍作为池控制保留。
/// 全局预览速度不得再次改变任一准备 PCM 的固有时长。
///
/// 配置选择 muted=true 是为了确认 PCM 缓存身份不包含运行时静音，池仍可在解除
/// 静音后播放同一准备内容。queueBoundNoteSoundEffectLoad 标记该池为绑定音效，
/// waitUntil 内显式驱动 updateQueuedSoundEffectLoads 模拟应用低频更新循环。
/// 任何失败分支都卸载 EFFECT_KEY，避免共享 manager 留下注册或池状态。
bool testDualUseEffectSharesPreparedAudio(MMM::Audio::AudioManager& manager,
                                          const std::string&        samplePath)
{
    // 固定 key 同时作为时间线资源身份和音效池注册身份，触发共享查询路径。
    constexpr const char* EFFECT_KEY = "dual-use-effect";
    MMM::AudioTrackConfig config;
    config.volume        = 0.63F;
    config.muted         = true;
    config.playbackSpeed = 1.6F;
    config.playbackPitch = 5.0F;
    config.eqEnabled     = true;
    config.eqPreset      = static_cast<int>(MMM::Audio::EQPreset::TenBand);
    config.eqBandGains.assign(10U, 2.0F);
    config.eqBandQs.assign(10U, 1.1F);

    manager.setPlaybackSpeed(1.0);
    const auto result =
        manager.loadAudioTimeline({ MMM::Audio::AudioTimelineLoadEvent{
                                      .eventId               = 31U,
                                      .resourceKey           = EFFECT_KEY,
                                      .filePath              = samplePath,
                                      .effectiveStartSeconds = 0.0,
                                      .eventVolume           = 1.0F,
                                      .resourceConfig        = config,
                                  } },
                                  0.0,
                                  "dual-use-effect-timeline");
    const auto rawTrack = manager.getBGMTrack();
    const auto sampleRate =
        static_cast<double>(ice::ICEConfig::internal_format.samplerate);
    if ( !result.success || result.requestedSourceCount != 1U ||
         result.preparedResourceCount != 1U || result.loadedClipCount != 1U ||
         !rawTrack || sampleRate <= 0.0 ) {
        XERROR("Dual-use Effect timeline could not be prepared");
        return false;
    }

    // 队列更新由测试线程低频轮询，直到准备完成或有界超时。
    manager.registerSoundEffect(EFFECT_KEY, samplePath, config);
    if ( !manager.queueBoundNoteSoundEffectLoad(EFFECT_KEY) ||
         !waitUntil([&]() {
             manager.updateQueuedSoundEffectLoads();
             return manager.isSoundEffectLoaded(EFFECT_KEY);
         }) ) {
        XERROR("Dual-use Effect could not create its HitEffect pool");
        return false;
    }

    // 两个消费者应从同一 DSP 结果获得完全相等的时长，而不是各自近似处理。
    const double timelineDuration = manager.getTotalTime();
    const double sfxDuration      = manager.getSFXDuration(EFFECT_KEY);
    const double expectedDuration =
        static_cast<double>(rawTrack->num_frames()) /
        (sampleRate * static_cast<double>(config.playbackSpeed));
    if ( !manager.isSFXUsingSharedTimelineAudio(EFFECT_KEY) ||
         std::abs(timelineDuration - sfxDuration) > 1.0e-9 ||
         std::abs(sfxDuration - expectedDuration) > 0.02 ||
         std::abs(manager.getSFXPoolVolume(EFFECT_KEY) - config.volume) >
             1.0e-6F ||
         !manager.getSFXPoolMute(EFFECT_KEY) ) {
        XERROR(
            "Dual-use Effect did not share prepared DSP PCM or resource gain");
        manager.unloadSoundEffect(EFFECT_KEY);
        return false;
    }

    // 资源速度已经烘焙进共享 PCM，全局速度只作用复合图外层。
    manager.setPlaybackSpeed(1.75);
    if ( std::abs(manager.getTotalTime() - timelineDuration) > 1.0e-9 ||
         std::abs(manager.getSFXDuration(EFFECT_KEY) - sfxDuration) > 1.0e-9 ) {
        XERROR("Global preview speed was applied twice to dual-use Effect PCM");
        manager.unloadSoundEffect(EFFECT_KEY);
        return false;
    }

    // ScrubUpdate 是连续交互预览，不应遍历并停止已经排定的音效 voice。
    manager.setSFXPoolMute(EFFECT_KEY, false, false);
    manager.seek(0.0);
    manager.playSoundEffectScheduled(EFFECT_KEY, 60.0);
    if ( !manager.isSFXPlaying(EFFECT_KEY) ) {
        XERROR("Scrub seek setup did not schedule the dual-use Effect");
        manager.unloadSoundEffect(EFFECT_KEY);
        return false;
    }
    // 连续拖动更新只改时间锚点，不能为每次鼠标移动遍历所有音效池。
    manager.seek(0.01, MMM::Audio::AudioSeekMode::ScrubUpdate);
    if ( !manager.isSFXPlaying(EFFECT_KEY) ) {
        XERROR("Scrub update unexpectedly traversed and cleared SFX pools");
        manager.unloadSoundEffect(EFFECT_KEY);
        return false;
    }
    // 普通 Seek 表示提交操作，必须清除旧位置排定的 SFX。
    manager.seek(0.01);
    if ( manager.isSFXPlaying(EFFECT_KEY) ) {
        XERROR("Committed seek did not clear scheduled SFX pools");
        manager.unloadSoundEffect(EFFECT_KEY);
        return false;
    }

    manager.setPlaybackSpeed(1.0);
    manager.unloadSoundEffect(EFFECT_KEY);
    // 正常出口也显式释放池，避免单例持有共享 PCM 影响后续生命周期场景。
    return true;
}

/// @brief 验证旧单 BGM 入口只包装零秒单事件且不恢复旧 SourceNode 时钟。
/// @param manager 已初始化音频管理器。
/// @param samplePath 可解码短音频路径。
/// @return 验证通过时返回 true。
///
/// 调用前故意设置全局音高、拉伸质量和主 EQ。loadBGM 应只把旧 API 输入包装
/// 成零秒单事件复合时间线：资源速度离线处理，但全局音高、质量与 EQ 仍保持。
/// BGM 路径和片段数也必须通过新时间线状态查询正确暴露。
///
/// 资源 config 的 playbackPitch=-4 与 playbackSpeed=1.75 属于离线片段处理；
/// 调用前设置的全局 pitch=2、quality=Fast、TenBand EQ 则属于复合图外层。
/// loadBGM 后全局 speed 被新兼容入口规范为一，但其他显式预览参数必须保留。
bool testLegacyBgmWrapper(MMM::Audio::AudioManager& manager,
                          const std::string&        samplePath)
{
    // 资源配置和全局预览配置故意不同，防止测试把两层同值误判为正确隔离。
    MMM::AudioTrackConfig config;
    config.volume        = 0.7F;
    config.playbackSpeed = 1.75F;
    config.playbackPitch = -4.0F;
    manager.setPlaybackPitch(2.0);
    manager.setPlaybackQuality(MMM::Audio::AudioManager::StretchQuality::Fast);
    manager.createMainTrackEQ(MMM::Audio::EQPreset::TenBand);
    if ( !manager.loadBGM(samplePath, config) ||
         !manager.hasLoadedAudioTimeline() ||
         manager.getLoadedAudioTimelineClipCount() != 1U ||
         manager.getLoadedBGMPath() != samplePath ||
         std::abs(manager.getPlaybackSpeed() - 1.0) > 1.0e-6 ||
         std::abs(manager.getPlaybackPitch() - 2.0) > 1.0e-6 ||
         manager.getPlaybackQuality() !=
             MMM::Audio::AudioManager::StretchQuality::Fast ||
         !manager.isMainTrackEQEnabled() ) {
        XERROR("Legacy BGM wrapper bypassed the composite timeline");
        return false;
    }
    // 恢复共享管理器状态，避免后续场景继承此测试的全局预览参数。
    manager.setPlaybackPitch(0.0);
    manager.setPlaybackQuality(MMM::Audio::AudioManager::StretchQuality::Finer);
    manager.destroyMainTrackEQ();
    return true;
}

/// @brief 验证重复文件、多资源、缺失资源及暂停、Seek、停止和自然结束。
/// @param manager 已初始化音频管理器。
/// @param samplePath 可解码短音频路径。
/// @return 验证通过时返回 true。
///
/// 四个事件包含：负起点主资源、同文件不同事件音量、同文件静音资源配置、缺失
/// 文件。路径去重后请求源数为二，处理配置按静音不改变 PCM 的规则复用为一，
/// 三个有效事件进入调度，一个缺失事件产生诊断但不让整体加载失败。
/// 随后用真实后端覆盖全局变速、暂停冻结、Seek、恢复、Stop 回零和自然结束。
///
/// 三个有效事件共享同一物理文件：mainConfig 与 effectConfig 仅音量不同，而
/// mutedConfig 只改变运行时静音，因此资源 DSP 缓存可共同复用一份 PCM。
/// chartEndSeconds=0.5 明显长于短样本片段，保证总时长由谱面定义而非资源尾部。
/// MissingResource 是允许降级诊断，其余加载阶段仍须成功构造可播放时间线。
bool testCompositePlayback(MMM::Audio::AudioManager& manager,
                           const std::string&        samplePath)
{
    // 三份配置用于覆盖运行时增益、运行时静音和默认 DSP 身份归一化。
    MMM::AudioTrackConfig mainConfig;
    mainConfig.volume = 0.8F;
    MMM::AudioTrackConfig effectConfig;
    effectConfig.volume = 0.6F;
    MMM::AudioTrackConfig mutedConfig;
    mutedConfig.volume = 1.0F;
    mutedConfig.muted  = true;

    const auto missingPath = MMM::Config::pathToUtf8(
        MMM::Config::utf8ToPath(samplePath).parent_path() /
        "missing-audio-timeline-resource.wav");
    // 缺失路径位于样本同目录且使用固定不存在文件名，避免平台临时目录差异。
    const auto result = manager.loadAudioTimeline(
        {
            {
                .eventId               = 1U,
                .resourceKey           = "main-a",
                .filePath              = samplePath,
                .effectiveStartSeconds = -0.01,
                .eventVolume           = 1.0F,
                .resourceConfig        = mainConfig,
            },
            {
                .eventId               = 2U,
                .resourceKey           = "effect-a",
                .filePath              = samplePath,
                .effectiveStartSeconds = 0.01,
                .eventVolume           = 0.5F,
                .resourceConfig        = effectConfig,
            },
            {
                .eventId               = 3U,
                .resourceKey           = "main-b",
                .filePath              = samplePath,
                .effectiveStartSeconds = 0.02,
                .eventVolume           = 1.0F,
                .resourceConfig        = mutedConfig,
            },
            {
                .eventId               = 4U,
                .resourceKey           = "missing",
                .filePath              = missingPath,
                .effectiveStartSeconds = 0.0,
                .eventVolume           = 1.0F,
                .resourceConfig        = effectConfig,
            },
        },
        0.5,
        "composite-timeline");

    // 缺失资源允许局部降级，但不能进入已加载片段或准备资源统计。
    if ( !result.success || result.requestedSourceCount != 2U ||
         result.preparedResourceCount != 1U || result.loadedClipCount != 3U ||
         result.missingClipCount != 1U ||
         manager.getLoadedAudioTimelineClipCount() != 3U ||
         manager.getMissingAudioTimelineClipCount() != 1U ||
         manager.getLoadedAudioTimelineFingerprint() != "composite-timeline" ||
         !hasDiagnostic(
             result,
             MMM::Audio::AudioTimelineLoadDiagnosticCode::MissingResource) ||
         manager.getTotalTime() < 0.49 ) {
        XERROR("Composite timeline phases did not deduplicate sources and DSP");
        return false;
    }

    // 变速后同时等待位置推进与实际速度确认，证明外层 stretcher 已接管。
    manager.setPlaybackSpeed(1.5);
    manager.seek(0.0);
    manager.play();
    if ( !waitUntil([&]() {
             return manager.getCurrentTime() > 0.04 &&
                    std::abs(manager.getActualPlaybackSpeed() - 1.5) <= 0.02;
         }) ) {
        XERROR("Composite timeline did not follow global preview speed");
        return false;
    }

    // Pause 先等待公开状态确认，再比较两个时间点确保位置冻结。
    manager.pause();
    if ( !waitUntil([&]() {
             return manager.getStatus() == MMM::Audio::PlaybackStatus::Paused;
         }) ) {
        XERROR("Composite timeline did not pause");
        return false;
    }
    // 暂停后把速度恢复为一，验证参数更新本身不会偷偷推进冻结时钟。
    manager.setPlaybackSpeed(1.0);
    std::this_thread::sleep_for(30ms);
    const double pausedTime = manager.getCurrentTime();
    std::this_thread::sleep_for(40ms);
    if ( std::abs(manager.getCurrentTime() - pausedTime) > 0.002 ) {
        XERROR("Paused composite timeline continued advancing");
        return false;
    }

    // 暂停状态 Seek 应立即把时间锚点移动到 0.2 秒而不自动播放。
    manager.seek(0.2);
    if ( !waitUntil(
             [&]() { return std::abs(manager.getCurrentTime() - 0.2) < 0.01; },
             1000ms) ) {
        XERROR("Composite timeline seek did not reach target");
        return false;
    }

    // 从 Seek 位置恢复后等待超过 230 ms，证明播放确实继续而非只改状态标志。
    manager.play();
    if ( !waitUntil([&]() { return manager.getCurrentTime() > 0.23; }) ) {
        XERROR("Composite timeline did not resume after seek");
        return false;
    }

    // Stop 既改变状态又回零，两个公开条件必须在同一稳定阶段成立。
    manager.stop();
    if ( !waitUntil(
             [&]() { return std::abs(manager.getCurrentTime()) < 0.002; },
             1000ms) ||
         manager.getStatus() != MMM::Audio::PlaybackStatus::Stopped ) {
        XERROR("Composite timeline stop did not clear its position");
        return false;
    }

    // 从尾部前 20 ms 播放，缩短等待并验证自然结束发布 Stopped。
    manager.seek(manager.getTotalTime() - 0.02);
    manager.play();
    // 自然结束不同于显式 stop：由回调越过谱面尾端并发布最终状态。
    if ( !waitUntil(
             [&]() {
                 return manager.getStatus() ==
                        MMM::Audio::PlaybackStatus::Stopped;
             },
             1000ms) ) {
        XERROR("Composite timeline did not publish natural completion");
        return false;
    }
    return true;
}

/// @brief 验证同一缓存音轨切换谱面后使用新调度的起播点。
/// @details 把同源音效放在主音轨前，检测可视化误选首个音效事件的回归。
/// 第一谱面延后起播，下一谱面零偏移，再切到负起播检查符号和代次。
bool testAnalysisSourceFollowsTimeline(MMM::Audio::AudioManager& manager,
                                       const std::string&        samplePath)
{
    MMM::Audio::AudioTimelineLoadEvent effect{ .eventId     = 771U,
                                               .resourceKey = "effect",
                                               .filePath    = samplePath,
                                               .effectiveStartSeconds = .04 };
    MMM::Audio::AudioTimelineLoadEvent main{ .eventId     = 772U,
                                             .resourceKey = "main",
                                             .filePath    = samplePath,
                                             .isMainTrack = true };
    // 音效和主音轨引用相同路径。选择依据应是调度事件，
    // 不能从解码对象身份反查该路径唯一的播放位置。
    // 保留第一次的音轨句柄，后续调度应复用解码而更新属于谱面的起点。
    MMM::Audio::AudioManager::BgmAnalysisSource previous;
    for ( const double start : { .262, 0.0, -.262 } ) {
        main.effectiveStartSeconds = start;
        const auto loaded          = manager.loadAudioTimeline(
            { effect, main }, 1.0, "analysis-switch-" + std::to_string(start));
        const auto source = manager.getBgmAnalysisSource();
        // 较短测试资源在负起点可能一开始就已越过尾端，调度仍须发布有符号起点。
        const double sampleRate = ice::ICEConfig::internal_format.samplerate;
        if ( !loaded.success || !source.track ||
             (previous.track && (source.track != previous.track ||
                                 source.generation == previous.generation)) ||
             std::abs(source.startSeconds - start) > .5 / sampleRate ||
             source.duration != manager.getTotalTime() ) {
            XERROR("Analysis source did not follow timeline start {}", start);
            return false;
        }
        previous = source;
    }
    return true;
}

/// @brief 验证卸载时间线会释放音频池中已无使用者的完整解码音轨。
/// @param manager 已初始化音频管理器。
/// @param samplePath 可解码短音频路径。
/// @return 时间线卸载后原始音轨不再被缓存强引用保活时返回 true。
///
/// weak_ptr 在卸载前必须有效，证明测试确实观察到本次加载的 AudioTrack；调用
/// unloadAudioTimeline 后不再有时间线、准备 PCM 或 AudioPool 强引用，因而应
/// 立即过期。该场景不保留 getBGMTrack 返回的临时 shared_ptr。
///
/// 资源配置使用默认值，避免 DSP 生成自有 PCM 后让原始音轨生命周期与测试目标
/// 发生混淆。指纹独立设置，确保 load 调用确实替换了前一场景时间线。
bool testTimelineUnloadReleasesDecodedTrack(MMM::Audio::AudioManager& manager,
                                            const std::string& samplePath)
{
    // 不在局部变量中保留 shared_ptr，确保 weak_ptr 只观察管理器内部所有权。
    const auto result =
        manager.loadAudioTimeline({ MMM::Audio::AudioTimelineLoadEvent{
                                      .eventId               = 601U,
                                      .resourceKey           = "release-track",
                                      .filePath              = samplePath,
                                      .effectiveStartSeconds = 0.0,
                                  } },
                                  0.0,
                                  "release-decoded-track");
    // 只保存代次，用弱引用观察卸载，避免测试自己把缓存变成强引用。
    const auto generation = manager.getBgmAnalysisSource().generation;
    std::weak_ptr<ice::AudioTrack> decodedTrack = manager.getBGMTrack();
    if ( !result.success || decodedTrack.expired() ) {
        XERROR("Decoded track was unavailable before timeline unload");
        return false;
    }

    // 卸载负责断开音频图并清理池缓存，不要求等待另一个音频 block。
    manager.unloadAudioTimeline();
    const auto unloaded = manager.getBgmAnalysisSource();
    // 新一代的无轨状态不能沿用先前时间线时长，也不能保活已移除轨道。
    if ( !decodedTrack.expired() || unloaded.track ||
         unloaded.duration != 0.0 || unloaded.startSeconds != 0.0 ||
         unloaded.generation == generation ) {
        XERROR("Timeline unload left decoded track retained by AudioPool");
        return false;
    }
    return true;
}

/// @brief 流式偏好必须到达真实时间线与试听，分析仍返回完整缓存。
/// @param manager 已初始化且可重复切换解码策略的管理器。
/// @param path 同时用于 BGM、试听、复合时间线和分析的音频路径。
/// @return 播放路径为 Streaming、分析为 CACHY 且回归场景通过时返回 true。
///
/// 先切换 Streaming 并用旧 loadBGM 检查原始 AudioTrack 策略，再加载和卸载试听
/// 轨。随后在同一管理器与同一路径上运行复合播放和资源 DSP 场景，能发现缓存
/// 命中时错误沿用先前 CACHY 资源的问题。分析入口必须显式选择完整缓存，因为
/// 离线波形或 BPM 分析需要稳定随机访问。最后恢复 Cached 并复测旧包装入口。
///
/// streamedBgm 同时要求加载成功、BGMTrack 非空且 cachingStrategy 为 STREAMING。
/// audition 只检查加载接口，因为其节点在卸载后不再暴露底层 track。最终返回
/// 把播放、分析和恢复后的旧入口结果合并，任一策略泄漏都会使场景失败。
bool testStreamingSelection(MMM::Audio::AudioManager& manager,
                            const std::string&        path)
{
    // 先设置策略再触发任何加载，避免已有缓存掩盖策略选择入口的错误。
    manager.setDecodingMode(MMM::Config::AudioDecodingMode::Streaming);
    // 现有集成用例覆盖实际播放时钟、复合事件和资源级 DSP 的加载成功。
    // 在相同管理器上切换，能发现路径缓存命中时忽略新策略的问题。
    const bool streamedBgm = manager.loadBGM(path, MMM::AudioTrackConfig{}) &&
                             manager.getBGMTrack() &&
                             manager.getBGMTrack()->cachingStrategy() ==
                                 ice::CachingStrategy::STREAMING;
    // 试听只检查成功并立即卸载，避免独立 SourceNode 干扰复合播放时钟。
    const bool audition =
        manager.loadAuditionTrack(path, MMM::AudioTrackConfig{});
    manager.unloadAuditionTrack();
    const bool playback = streamedBgm && audition &&
                          testCompositePlayback(manager, path) &&
                          testSingleClipResourceProcessing(manager, path);
    // 分析职责优先稳定完整 PCM，不继承用户为播放选择的低内存流式策略。
    const auto analysis = manager.loadTrackForAnalysis(path);
    const bool cachedAnalysis =
        analysis && analysis->cachingStrategy() == ice::CachingStrategy::CACHY;
    // 释放时间线后再恢复配置，后续进程内调用不会继承本测试的流式偏好。
    manager.unloadAudioTimeline();
    manager.setDecodingMode(MMM::Config::AudioDecodingMode::Cached);
    return playback && cachedAnalysis && testLegacyBgmWrapper(manager, path);
}

/// @brief 验证编辑器节拍器的独立音量确实可超过普通音效的上限。
/// @param manager 已初始化且拥有音效图的管理器。
/// @param samplePath 可解码的短音效路径。
/// @return 预载和运行时调节均遵守各自音量范围时返回 true。
///
/// 编辑器的真实节拍 key 在业务层由 PlaybackController 预载，音频层根据
/// editor.metronome. 前缀保留 200% 上限。这里给节拍池和普通池预载同一
/// 短样本，使断言只反映池分类和控制入口。预载初值覆盖登记到附加的链路，
/// 随后分别调小、调大及越界，检查运行时更新和上限处理。退出前卸载两池，
/// 避免后续场景继承额外的 mixer 来源。
bool testEditorMetronomePoolGain(MMM::Audio::AudioManager& manager,
                                 const std::string&        samplePath)
{
    constexpr const char* METRONOME_KEY = "editor.metronome.test_beat";
    constexpr const char* ORDINARY_KEY  = "ordinary.test_beat";
    // 预载和运行时更新经过不同入口，两个入口都必须保留节拍器的补偿增益。
    const bool loaded =
        manager.preloadSoundEffect(METRONOME_KEY, samplePath, 1.5F) &&
        manager.preloadSoundEffect(ORDINARY_KEY, samplePath, 1.5F);
    bool passed =
        loaded &&
        std::abs(manager.getSFXPoolVolume(METRONOME_KEY) - 1.5F) < 1.0e-6F &&
        std::abs(manager.getSFXPoolVolume(ORDINARY_KEY) - 1.0F) < 1.0e-6F;
    // 先降到 25%，覆盖用户报告的独立滑条向下调节路径。
    manager.setSFXPoolVolume(METRONOME_KEY, 0.25F);
    passed = passed && std::abs(manager.getSFXPoolVolume(METRONOME_KEY) -
                                0.25F) < 1.0e-6F;
    manager.setSFXPoolVolume(METRONOME_KEY, 1.8F);
    passed = passed &&
             std::abs(manager.getSFXPoolVolume(METRONOME_KEY) - 1.8F) < 1.0e-6F;
    manager.setSFXPoolVolume(METRONOME_KEY, 2.5F);
    passed = passed &&
             std::abs(manager.getSFXPoolVolume(METRONOME_KEY) - 2.0F) < 1.0e-6F;
    manager.unloadSoundEffect(METRONOME_KEY);
    manager.unloadSoundEffect(ORDINARY_KEY);
    if ( !passed )
        XERROR("Editor metronome pool gain was unexpectedly clamped");
    return passed;
}

/// @brief 验证试听与主谱面共用拉伸器时，各自停止不会冻结另一来源。
/// @param manager 已初始化音频管理器。
/// @param samplePath 可解码音频与节拍资源。
/// @return 倍率共用、停止隔离及节拍固定路由均有效时返回 true。
/// 这里通过真实后端推进源帧，能发现试听错误接到暂停的拉伸后级或
/// 主时间线的停止边界截断试听。音频峰值同步另由 PCM 测试验证。
bool testSharedMainStretcher(MMM::Audio::AudioManager& manager,
                             const std::string&        samplePath)
{
    constexpr const char* EDITOR_BEAT   = "editor.metronome.route_test";
    constexpr const char* AUDITION_BEAT = "metronome.beat_low";
    // 空谱面提供独立时钟，不混入歌曲，便于观察停止和恢复边界。
    bool passed =
        manager.loadAudioTimeline({}, 10.0, "shared-stretcher-test").success;
    passed = passed &&
             manager.loadAuditionTrack(samplePath, MMM::AudioTrackConfig{});
    passed = passed && manager.preloadSoundEffect(EDITOR_BEAT, samplePath);
    passed = passed && manager.preloadSoundEffect(AUDITION_BEAT, samplePath);
    if ( passed ) {
        manager.stop();
        manager.setAuditionPlaybackSpeed(0.5);
        // 试听入口必须改变同一个主倍率；后续主入口也须反映在试听 getter。
        passed = std::abs(manager.getPlaybackSpeed() - 0.5) < 1.0e-9;
        manager.setPlaybackSpeed(0.75);
        passed = passed &&
                 std::abs(manager.getAuditionPlaybackSpeed() - 0.75) < 1.0e-9;
        manager.playAudition();
        // 变速器仍在为试听拉取输入，但停止的谱面不能接纳新的编辑器节拍。
        // 直接检查 voice 是否被创建，让回归无需碰巧卡在同一个回调边界。
        manager.playSoundEffect(EDITOR_BEAT);
        manager.playSoundEffectScheduled(EDITOR_BEAT, 0.0);
        // 音效池同步发布最近实例，因此此处无需等待设备推进播放游标。
        if ( manager.isSFXPlaying(EDITOR_BEAT) ) {
            XERROR("Stopped editor accepted a metronome beat during audition");
            passed = false;
        }
        passed = passed && waitUntil([&] {
                     return manager.getAuditionCurrentTime() > 0.01;
                 });
        // 主时钟停止仍能拉取试听，不能由空谱面的零输入区间把它截断。
        passed = passed && manager.getCurrentTime() < 1.0e-9;
        manager.pauseAudition();
        // 非 Playing 的源即使仍在总线图中也应输出静音，不能继续消费节拍。
        // 不以主时钟推进成功替代这一检查，两条来源使用不同的输入坐标。
        // 暂停状态下即刻触发一个音效，若接错到输出总线，其游标就会前进。
        // 这里不测声卡墙钟延迟，只验证可观察的 voice 消费方向。
        // 先清掉旧试听历史，保证下一段检查处于稳定暂停状态。
        manager.playSoundEffect(EDITOR_BEAT);
        manager.playSoundEffectScheduled(EDITOR_BEAT, 0.0);
        manager.updateSFXSyncSpeedRouting(false);
        std::this_thread::sleep_for(30ms);
        // 禁用打击音效同步也不能把节拍器移到主输出；主暂停时它应冻结。
        passed = passed && manager.getSFXPlaybackTime(EDITOR_BEAT) < 1.0e-9;
        manager.stopSoundEffect(EDITOR_BEAT);
        manager.play();
        passed = passed &&
                 waitUntil([&] { return manager.getCurrentTime() > 0.01; });
        manager.stopAudition();
        // stopAudition 回零会清理公共拉伸历史，但不能暂停正在播放的谱面。
        // 前后位置均取同一个主时钟，避免试听秒数造成误判。
        const double before = manager.getCurrentTime();
        passed              = passed && waitUntil([&] {
                     return manager.getCurrentTime() > before + 0.01;
                              });
        // 恢复后重新预约本拍，确认节拍仍通过绑定到主时间线的输入段推进。
        // 预约已到达的拍点也覆盖目标帧落在当前音频块之前的调度边界。
        // 断言源游标实际前进，能捕获总线接错或恢复后门控未打开。
        manager.playSoundEffectScheduled(EDITOR_BEAT, manager.getCurrentTime());
        passed = passed && waitUntil([&] {
                     return manager.getSFXPlaybackTime(EDITOR_BEAT) > 0.0;
                 });
        manager.stopSoundEffect(EDITOR_BEAT);
        // 主谱面仍在播放时，BPM 节拍只能跟随暂停的试听源，不能被主总线消费。
        manager.playSoundEffect(AUDITION_BEAT);
        manager.updateSFXSyncSpeedRouting(true);
        // 两次切换分别覆盖拉伸前和拉伸后；试听节拍均须保持唯一父图边。
        // 它的 SourceNode 已暂停，因此错误地被主输出再次消费能稳定暴露。
        std::this_thread::sleep_for(30ms);
        passed = passed && manager.getSFXPlaybackTime(AUDITION_BEAT) < 1.0e-9;
    }
    // 无论失败点在哪里都恢复共享状态，避免污染后面的复合播放场景。
    // 卸载试听不恢复旧倍率，因而测试负责显式回到中性主倍率。
    // 路由切换属于运行时操作，末尾按原用户配置恢复普通打击音效。
    // 测试没有向配置写入音量、路由或设备的临时文件。
    // 音效池可能已经排入后端，卸载先明确停止，不能遗留到后续场景。
    manager.stopSoundEffect(EDITOR_BEAT);
    manager.unloadSoundEffect(EDITOR_BEAT);
    manager.unloadSoundEffect(AUDITION_BEAT);
    manager.unloadAuditionTrack();
    manager.unloadAudioTimeline();
    manager.setPlaybackSpeed(1.0);
    manager.updateSFXSyncSpeedRouting(MMM::Config::AppConfig::instance()
                                          .getEditorSettings()
                                          .sfxConfig.hitSfxSyncSpeed);
    if ( !passed )
        XERROR("Shared main stretcher transport or metronome routing failed");
    return passed;
}

/// @brief 验证独立试听歌曲和音效分别服从 BGM 与 SFX，读回实际节点增益。
/// @param manager 已初始化的音频管理器，使用真实资源创建试听源。
/// @param samplePath 可解码的测试音频，只读不修改。
/// @return 总控增益与静音相互隔离且卸载后节点清空时返回 true。
bool testAuditionVolumeRouting(MMM::Audio::AudioManager& manager,
                               const std::string&        samplePath)
{
    // 保存调用前总控状态，场景结束必须还原，不能改变后续播放测试环境。
    const float global      = manager.getGlobalVolume();
    const float bgm         = manager.getBGMGain();
    const float sfx         = manager.getSFXGain();
    const bool  globalMuted = manager.isGlobalMuted();
    const bool  bgmMuted    = manager.isBGMGainMuted();
    const bool  sfxMuted    = manager.isSFXGainMuted();
    // 解除全局静音才能区分后续 BGM 与 SFX 的独立静音效果。
    manager.setGlobalMute(false);
    manager.setGlobalVolume(0.8F);
    manager.setBGMGain(0.25F);
    manager.setBGMGainMute(false);
    manager.setSFXGain(0.0F, false);
    // SFX 静音独立作用于节拍器和 Effect 资源，不能压低 Main 歌曲。
    manager.setSFXGainMute(true);
    MMM::AudioTrackConfig config;
    // 资源音量与总控都使用非一值，防止只应用其中一层仍通过。
    config.volume = 0.5F;
    // 节拍器音轨完全静音时，歌曲仍应保留资源、全局及 BGM 三层音量的乘积。
    bool passed = manager.loadAuditionTrack(
        samplePath, config, MMM::AudioTrackType::Main);
    passed =
        passed && std::abs(manager.getAuditionEffectiveVolume() - 0.1F) < 1e-6F;
    // 音乐应立即跟随 BGM 静音，无需重新加载资源或重建音频图。
    manager.setBGMGainMute(true);
    passed = passed && manager.getAuditionEffectiveVolume() == 0.0F;
    // 改为 Effect 后则反向隔离：BGM 静音不能使音效源静音。
    // Effect 使用独立增益，不继承歌曲之前设置的 BGM 值。
    manager.setSFXGain(0.75F, false);
    manager.setSFXGainMute(false);
    passed = manager.loadAuditionTrack(
                 samplePath, config, MMM::AudioTrackType::Effect) &&
             passed;
    passed =
        passed && std::abs(manager.getAuditionEffectiveVolume() - 0.3F) < 1e-6F;
    // SFX 静音独立作用于节拍器和 Effect 资源，不能压低 Main 歌曲。
    manager.setSFXGainMute(true);
    passed = passed && manager.getAuditionEffectiveVolume() == 0.0F;
    // 卸载后真实节点不存在，读回增益必须为零。
    manager.unloadAuditionTrack();
    // getter 读真实 SourceNode，不靠复制测试计算公式来推断后端已经应用。
    passed = passed && manager.getAuditionEffectiveVolume() == 0.0F;
    // 失败也执行同一还原路径，后续测试不继承本场景总控设置。
    manager.setGlobalVolume(global);
    manager.setGlobalMute(globalMuted);
    manager.setBGMGain(bgm);
    manager.setBGMGainMute(bgmMuted);
    manager.setSFXGain(sfx, false);
    manager.setSFXGainMute(sfxMuted);
    // 在恢复环境之后记录失败，错误诊断不得阻止清理。
    if ( !passed ) XERROR("Audition BGM/SFX volume routing failed");
    return passed;
}

/// @brief 验证已提交和未提交的音效请求可以跨关闭、重初始化安全清理。
/// @param manager 已初始化且使用测试输出后端的音频管理器。
/// @param samplePath 可解码的测试资源路径。
/// @return 旧请求不会进入新音频图，且同名资源可重新准备时返回 true。
/// @details 提交五项请求超过四项并发上限，覆盖 worker 与等待队列两种状态。
/// 零结果预算阻止泵把完成结果接入图，随后直接关闭，不依赖 worker 执行快慢。
/// 不人为阻塞线程池；关闭流程必须自行等待已提交任务并清空尚未提交的请求。
/// @warning 仅用于测试生命周期；shutdown 会等待后台任务，不可用于播放热路径。
bool testQueuedSoundEffectShutdown(MMM::Audio::AudioManager& manager,
                                   const std::string&        samplePath)
{
    // 使用同一音频、不同登记身份，避免引入额外测试资源和解码时长依赖。
    const std::array<std::string, 5> keys{ "shutdown-load-0",
                                           "shutdown-load-1",
                                           "shutdown-load-2",
                                           "shutdown-load-3",
                                           "shutdown-load-4" };
    for ( const auto& key : keys ) {
        manager.registerSoundEffect(key, samplePath, 1.0F, 0.0);
        if ( !manager.queueBoundNoteSoundEffectLoad(key) ) {
            // main 的统一关闭入口负责清理前面已登记的请求。
            XERROR("Could not queue shutdown lifecycle SFX: {}", key);
            return false;
        }
    }
    // 允许派发任务，但明确禁止接入任何结果；关闭时必须处理这些后台句柄。
    // 即使工作线程已完成，零预算仍保证结果等待关闭路径统一回收。
    manager.updateQueuedSoundEffectLoads(0U);
    manager.shutdown();
    // 线程池仍然存活；重新创建后端与 AudioPool，复用原管理器的私有状态。
    manager.init();
    for ( const auto& key : keys ) {
        // shutdown 必须清除登记和接纳令牌，旧请求不可在新生命周期继续加载。
        if ( manager.isSoundEffectLoaded(key) ||
             manager.queueBoundNoteSoundEffectLoad(key) ) {
            XERROR("Stale SFX survived shutdown: {}", key);
            return false;
        }
    }
    // 同名登记必须能够重新排队，验证 pending、活动计数与修订处理未卡住。
    manager.registerSoundEffect(keys.front(), samplePath, 1.0F, 0.0);
    const bool loaded =
        manager.queueBoundNoteSoundEffectLoad(keys.front()) && waitUntil([&]() {
            manager.updateQueuedSoundEffectLoads();
            return manager.isSoundEffectLoaded(keys.front());
        });
    // 成功和失败都撤销本测试的登记；主入口继续承担最终任务等待。
    manager.unloadSoundEffect(keys.front());
    if ( !loaded ) {
        XERROR("SFX could not reload after shutdown and reinitialization");
    }
    return loaded;
}

/// @brief 以真实离线 DSP 验证准备和提交是两个独立动作。
/// @param manager 已启动设备并拥有真实音频图的管理器。
/// @param samplePath 实际短音频文件，供工作线程完整解码并变调。
/// @return 准备、提交和停用各阶段的身份、计数均正确时返回 true。
/// @details 准备后仍保持旧 fingerprint，再由显式提交改变它。保持旧指纹
/// 的断言必须延续到 future 就绪，以免只检查后台尚未执行时的偶然状态。
bool testDeferredTimelinePreparation(MMM::Audio::AudioManager& manager,
                                     const std::string&        samplePath)
{
    // 冷准备不能改写正在使用的调度，其身份应保持到控制侧显式安装。
    if ( !manager.loadAudioTimeline({}, 2.0, "before-canvas-switch").success )
        return false;

    // 工作线程不读取控制状态；主测试线程可以在准备阶段安全观察旧图。
    // 使用独立调用者，模拟编辑器把准备委托给执行器的实际线程边界。
    auto       preparation = std::async(std::launch::async, [&] {
        MMM::Audio::AudioTimelineLoadEvent event;
        event.resourceKey                  = "cold-switch";
        event.filePath                     = samplePath;
        event.resourceConfig.playbackPitch = 3.0F;
        return manager.prepareAudioTimeline({ event });
    });
    const bool preservedWhilePreparing =
        manager.getLoadedAudioTimelineFingerprint() == "before-canvas-switch";
    auto prepared = preparation.get();
    if ( !preservedWhilePreparing || !prepared ||
         manager.getLoadedAudioTimelineFingerprint() !=
             "before-canvas-switch" ) {
        XERROR("Preparing a timeline changed the active transport");
        return false;
    }

    // 片段数独立于 fingerprint：仅设置字符串而未提交真实 PCM 也会失败。
    // 由控制侧消费结果，工作线程没有替换现有调度的能力。
    auto result =
        manager.installAudioTimeline(*prepared, 2.0, "new-canvas", {});
    if ( !result.success || result.loadedClipCount != 1U ||
         manager.getLoadedAudioTimelineFingerprint() != "new-canvas" ) {
        XERROR("Prepared timeline did not become the active transport");
        return false;
    }

    // 交互卸载应立即撤销指纹和片段数，设备接管空调度无需阻塞调用者。
    // 查询应依据控制侧已发布状态，不能等待 CTest 的虚拟设备再跑一个 block。
    // 下一场景会提交独立空调度，避免本场景遗留片段影响后续断言。
    manager.unloadAudioTimeline(false);
    return !manager.hasLoadedAudioTimeline() &&
           manager.getLoadedAudioTimelineFingerprint().empty() &&
           manager.getLoadedAudioTimelineClipCount() == 0U;
}

/// @brief 验证多轨节点在真实设备回调中遵守全局静音并可解绑。
/// @param manager 已在 SDL dummy 后端初始化的音频图。
/// @param samplePath 通过生产解码器读取的短音频。
/// @return 接入播放、静音、解除静音与解绑均可观察到时返回 true。
/// @details 使用循环持续提供音频，避免自然结束被误判为静音。
/// 每次测试都恢复全局和 BGM 配置，后续场景可以复用同一设备。
/// 使用跨回调峰值而非直接调用混音函数，因此节点没接到设备就无法得到正峰值。
/// 本场景覆盖默认试听为正常音量时的动态变更，配置预设也随结束顺序恢复。
/// BGM 轨道类别与单轨试听相同，因此这里显式清除 BGM 分类静音。
bool testStemAuditionRouting(MMM::Audio::AudioManager& manager,
                             const std::string&        samplePath)
{
    using MMM::Audio::StemAudition;
    const std::array ids{ samplePath };
    // 在测试主线程执行低频文件准备，解码调度使用应用池。
    auto* decode = MMM::Runtime::AppThreadPool::instance().get();
    if ( !decode ) return false;
    auto stems = StemAudition::loadAlignedFiles(ids, *decode);
    if ( !stems ) return false;

    // 先准备独立节点，再提交到已经有主时间线和音效来源的输出图。
    auto playback = stems->makePlayback(ids, 256);
    if ( !playback ) return false;
    auto& node = **playback;
    if ( !node.setLoop({ 0, stems->endFrame() }) ||
         !manager.attachStemAudition(*playback) ) {
        return false;
    }

    // 将输入增益钳至已知正值，避免已存用户设置让测试始终静音。
    // 配置 setter 会持久化到这个用例自己的临时配置目录。
    const auto oldVolume  = manager.getGlobalVolume();
    const auto oldGain    = manager.getBGMGain();
    const auto oldMute    = manager.isGlobalMuted();
    const auto oldBgmMute = manager.isBGMGainMuted();
    manager.setGlobalVolume(1.0F);
    manager.setBGMGain(1.0F);
    manager.setGlobalMute(false);
    manager.setBGMGainMute(false);
    node.play();

    // 音量峰值来自同一个真实音频块，因此异步增益更新可直接在输出上验证。
    const bool audible = waitUntil([&] { return node.leftLevel() > 0.0F; });
    // 静音期间循环仍然运行，因而恢复音量时不需要额外下发 Play。
    manager.setGlobalMute(true);
    const bool muted = waitUntil([&] { return node.leftLevel() == 0.0F; });
    manager.setGlobalMute(false);
    const bool restored = waitUntil([&] { return node.leftLevel() > 0.0F; });

    // 脱离主设备后恢复设置，其他声音仍由测试图各自管理。
    // 保留测试强引用直到观察完成，解绑后设备可能仍持有当前块的快照。
    manager.detachStemAudition(*playback);
    manager.setGlobalVolume(oldVolume);
    manager.setBGMGain(oldGain);
    manager.setGlobalMute(oldMute);
    manager.setBGMGainMute(oldBgmMute);
    // 三段分别记录，失败时仍尝试其余状态并执行完整清理。
    return audible && muted && restored;
}

/// @brief 验证活动谱面通过同源文件共享实时分轨，普通采样仍读原文件。
/// @warning 集成测试专用；有界等待 SDL 测试设备产生可观察的电平。
bool testSharedChartStemRouting(MMM::Audio::AudioManager& manager,
                                const std::string&        samplePath)
{
    using namespace MMM::Audio;
    auto* decode = MMM::Runtime::AppThreadPool::instance().get();
    if ( !decode ) return false;
    auto catalog =
        StemAudition::loadAlignedFiles(std::array{ samplePath }, *decode);
    if ( !catalog ) return false;

    // 用带点目录的控制器路径绑定，谱面按规范路径装载同一首歌。
    const auto path   = MMM::Config::utf8ToPath(samplePath);
    const auto source = manager.getStemPlaybackSource(
        MMM::Config::pathToUtf8(path.parent_path() / "." / path.filename()));
    StemPlaybackMix mix{
        .catalog  = std::make_shared<const StemAudition>(std::move(*catalog)),
        .gains    = { 1.0F },
        .enabled  = { true },
        .useStems = true,
    };
    // 循环消除短素材自然播完的干扰。不同谱面使用独立 ID 和起播位置。
    const double duration = static_cast<double>(mix.catalog->endFrame()) /
                            ice::ICEConfig::internal_format.samplerate;
    const auto   play = [&](const char* fingerprint, double start, bool main) {
        manager.pause();
        const auto loaded =
            manager.loadAudioTimeline({ AudioTimelineLoadEvent{
                                          .eventId               = 1,
                                          .resourceKey           = fingerprint,
                                          .filePath              = samplePath,
                                          .effectiveStartSeconds = start,
                                          .isMainTrack           = main,
                                      } },
                                      start + duration,
                                      fingerprint);
        if ( !loaded.success ||
             !manager.setAudioTimelineLoop(start, start + duration) )
            return false;
        manager.seek(start);
        manager.play();
        return waitUntil([&] {
            const auto clock = manager.getAudioTimelineClockSnapshot();
            return clock.valid &&
                   clock.scheduleGeneration == loaded.scheduleGeneration;
        });
    };
    auto audible = [&] { return manager.getMainTrackLevelL() > 0.0F; };
    auto silent  = [&] { return manager.getMainTrackLevelL() == 0.0F; };

    // 全关后必须停止发声；后续用相同文件的普通采样必须仍可播放。
    const bool first  = source->publish(mix) &&
                        play("stem-chart-one", 0.0, true) && waitUntil(audible);
    mix.enabled       = { false };
    const bool second = first && source->publish(mix) && waitUntil(silent) &&
                        play("stem-chart-two", 0.02, true) && waitUntil(silent);
    // 在第二张谱面单独恢复声部，确认其当前调度也确实接收共享状态更新。
    mix.enabled         = { true };
    const bool shared   = second && source->publish(mix) && waitUntil(audible);
    mix.enabled         = { false };
    const bool effect   = shared && source->publish(mix) && waitUntil(silent) &&
                          play("stem-effect", 0.0, false) && waitUntil(audible);
    mix.useStems        = false;
    const bool restored = source->publish(std::move(mix)) &&
                          play("stem-chart-original", 0.0, true) &&
                          waitUntil(audible);
    manager.clearAudioTimelineLoop();
    manager.unloadAudioTimeline(false);
    if ( !(first && shared && effect && restored) )
        XERROR("Shared chart stem routing failed");
    return first && shared && effect && restored;
}

/// @brief 验证磁盘恢复、设置保存、失效回退和分轨缓存清理。
/// @warning 测试隔离目录内复制短 WAV，等待真实解码与设备回调。
bool testPersistedChartStems(MMM::Audio::AudioManager& manager,
                             const std::string&        samplePath)
{
    using namespace MMM::Audio;
    if ( !MMM::Config::AppPaths::ensureConfigRootPath() ) return false;
    MMM::Config::ScopedTemporaryDirectory fixture(
        MMM::Config::AppPaths::configRootPath(), "stem-reopen-");
    if ( fixture.path().empty() ) return false;
    const auto      originalFile = fixture.path() / "original.wav";
    std::error_code error;
    if ( !std::filesystem::copy_file(
             MMM::Config::utf8ToPath(samplePath), originalFile, error) ||
         error )
        return false;
    const auto original = MMM::Config::pathToUtf8(originalFile);
    const auto identity = readStemSourceIdentity(original);
    auto*      decode   = MMM::Runtime::AppThreadPool::instance().get();
    if ( !identity || !decode ) return false;

    const std::array files{ samplePath };
    auto             catalog = StemAudition::loadAlignedFiles(files, *decode);
    if ( !catalog ) return false;
    StemPlaybackMix saved{
        .catalog  = std::make_shared<const StemAudition>(std::move(*catalog)),
        .gains    = { 0.25F },
        .enabled  = { false },
        .useStems = true,
    };
    saved.settingsPath = storeStemPlaybackResult(*identity, files, saved);
    if ( saved.settingsPath.empty() ) return false;
    // 重复分离会保留旧代次，显示的空间与删除范围必须覆盖两份。
    const auto firstCache  = readStemPlaybackCache(original);
    saved.settingsPath     = storeStemPlaybackResult(*identity, files, saved);
    const auto secondCache = readStemPlaybackCache(original);
    if ( saved.settingsPath.empty() || !firstCache || !secondCache ||
         firstCache->size() != 1 || secondCache->size() != 1 ||
         secondCache->front().bytes <= firstCache->front().bytes ||
         MMM::Config::utf8ToPath(secondCache->front().directory) !=
             saved.settingsPath.parent_path().parent_path() )
        return false;
    // 旧安装没有模型选择文件，仍必须按旧版清单恢复。
    if ( !std::filesystem::remove(
             saved.settingsPath.parent_path().parent_path() /
                 "active-model.json",
             error) ||
         error )
        return false;
    // 失败的再次分离不能覆盖先前成功发布的清单。
    if ( !storeStemPlaybackResult(
              *identity, std::array{ original + ".missing" }, saved)
              .empty() )
        return false;

    // 从未发布到内存的主轨只通过谱面加载进入管理器，模拟应用重启的空状态。
    const double duration = static_cast<double>(saved.catalog->endFrame()) /
                            ice::ICEConfig::internal_format.samplerate;
    const auto   loaded =
        manager.loadAudioTimeline({ AudioTimelineLoadEvent{
                                      .eventId     = 1,
                                      .resourceKey = "persisted-main",
                                      .filePath    = original,
                                      .isMainTrack = true,
                                  } },
                                  duration,
                                  "persisted-stem-timeline");
    const auto source   = manager.getStemPlaybackSource(original);
    const auto restored = source->mix();
    bool       ok = loaded.success && restored->catalog && restored->useStems &&
                    restored->gains == saved.gains &&
                    restored->enabled == saved.enabled;

    // 连续发布两份调音台状态，后台文件任务必须以最后一次编辑结束。
    auto change    = *restored;
    change.gains   = { 0.5F };
    change.enabled = { true };
    change.solo    = 0;
    ok             = ok && source->publish(change);
    source->queueSettingsSave();
    change.useStems = false;
    ok              = ok && source->publish(change);
    source->queueSettingsSave();
    ok = ok && waitUntil([&] {
             auto reopened = loadStoredStemPlayback(original, *decode);
             return reopened && !reopened->useStems &&
                    reopened->gains == change.gains &&
                    reopened->enabled == change.enabled &&
                    reopened->solo == change.solo;
         });

    // 缓存里的某条 WAV 丢失时整组不可用，不能只播剩下几轨。
    if ( restored->catalog ) {
        const auto missing =
            MMM::Config::utf8ToPath(restored->catalog->tracks().front().id);
        ok = std::filesystem::remove(missing, error) && !error && ok;
        ok = !loadStoredStemPlayback(original, *decode) && ok;
    }
    // 同路径更新原曲后，包括当前进程在内都不再关联旧的内存分轨。
    const auto previousTime =
        std::filesystem::last_write_time(originalFile, error);
    if ( error ) return false;
    std::filesystem::last_write_time(originalFile, previousTime + 5s, error);
    ok = !error && !manager.getStemPlaybackSource(original)->mix()->catalog &&
         !loadStoredStemPlayback(original, *decode) && ok;
    // 让删除从分轨模式开始，验证已有混音节点立即回到原版。
    change.useStems        = true;
    ok                     = source->publishSettings(change) && ok;
    const auto deleteError = source->deleteCachedPlayback(original, "");
    const auto emptyCache  = readStemPlaybackCache(original);
    ok = !deleteError && emptyCache && emptyCache->empty() &&
         !StemPlaybackSource::Read(source.get()).get() &&
         !source->mix()->catalog && !source->publishSettings(change) &&
         !loadStoredStemPlayback(original, *decode) &&
         std::filesystem::is_regular_file(originalFile, error) && !error && ok;
    // 两个模型共用原曲时仍有独立目录和混音配置，重开以选中模型为准。
    const auto currentIdentity = readStemSourceIdentity(original);
    if ( !currentIdentity ) return false;
    // 保留一次旧格式结果，验证和两个具名模型共存时删除互不影响。
    saved.settingsPath =
        storeStemPlaybackResult(*currentIdentity, files, saved);
    if ( saved.settingsPath.empty() ) return false;
    auto firstModel           = saved;
    firstModel.cacheModelKey  = "model-a";
    firstModel.cacheModelName = "模型 A";
    firstModel.settingsPath =
        storeStemPlaybackResult(*currentIdentity, files, firstModel);
    auto secondModel           = saved;
    secondModel.cacheModelKey  = "model-b";
    secondModel.cacheModelName = "模型 B";
    secondModel.gains          = { 0.75F };
    secondModel.settingsPath =
        storeStemPlaybackResult(*currentIdentity, files, secondModel);
    const auto models        = readStemPlaybackCache(original);
    const auto reopened      = loadStoredStemPlayback(original, *decode);
    const auto currentSource = manager.getStemPlaybackSource(original);
    const auto validCache    = [](const StemPlaybackCacheInfo& cache) {
        return cache.reusable && cache.bytes > 0;
    };
    ok = ok && models && models->size() == 3 &&
         std::ranges::all_of(*models, validCache) &&
         firstModel.settingsPath.parent_path().parent_path() !=
             secondModel.settingsPath.parent_path().parent_path() &&
         reopened && reopened->cacheModelKey == secondModel.cacheModelKey &&
         reopened->gains == secondModel.gains;
    const auto activate = [&](const StemPlaybackMix& model) {
        return !currentSource->activateCachedPlayback(
            original, model.cacheModelKey, *decode);
    };
    ok = activate(firstModel) &&
         currentSource->mix()->gains == firstModel.gains && ok;

    // 立即切走再返回也要恢复刚编辑的推子，不能用另一模型覆盖待保存快照。
    auto editedFirst  = *currentSource->mix();
    editedFirst.gains = { 0.4F };
    ok                = currentSource->publishSettings(editedFirst) && ok;
    currentSource->queueSettingsSave();
    ok = activate(secondModel) &&
         currentSource->mix()->gains == secondModel.gains &&
         activate(firstModel) &&
         currentSource->mix()->gains == editedFirst.gains && ok;
    const auto reopenedAfterSwitch = loadStoredStemPlayback(original, *decode);
    // 删除非活动缓存保持当前播放；删除活动缓存才退回原版。
    ok = reopenedAfterSwitch &&
         reopenedAfterSwitch->cacheModelKey == firstModel.cacheModelKey &&
         !currentSource->deleteCachedPlayback(original,
                                              secondModel.cacheModelKey) &&
         currentSource->mix()->useStems && ok;
    ok = !currentSource->deleteCachedPlayback(original,
                                              firstModel.cacheModelKey) &&
         !currentSource->mix()->catalog &&
         !loadStoredStemPlayback(original, *decode) && ok;
    const auto remaining = readStemPlaybackCache(original);
    ok = remaining && remaining->size() == 1 &&
         remaining->front().modelKey.empty() &&
         !currentSource->deleteCachedPlayback(original, "") && ok;
    manager.unloadAudioTimeline(false);
    if ( !ok ) XERROR("Persisted chart stem restoration failed");
    return ok;
}

}  // namespace

/// @brief 运行 AudioManager 自动采样时间线集成测试。
/// @param argc 参数数量。
/// @param argv 第一个参数为可解码短音频路径。
/// @return 全部验证通过时返回零。
///
/// 主函数把后端固定为 SDL 并清空设备名，让测试使用可用默认输出设备。应用线程
/// 池必须先于 AudioManager 初始化，资源解码和队列加载依赖其生命周期。全局
/// 速度、音高和 EQ 在场景开始前恢复中性状态，测试结束按相反顺序关闭管理器和
/// 线程池，避免后台任务访问已析构单例。
///
/// 执行顺序从最小空时钟逐步增加资源处理、控制、共享缓存和综合播放复杂度，
/// 最后才切换 Streaming。这样失败现场通常仍保留在职责最接近的首个场景中。
/// samplePath 由 CTest 传入项目短音频资产，所有场景只读该资源及构造缺失路径。
int main(int argc, char** argv)
{
    // 样本路径必须由调用者明确提供，测试不猜测工作目录或安装资源位置。
    if ( argc < 2 ) {
        XERROR("Usage: AudioManagerTimelineIntegrationTest <sample_path>");
        return 1;
    }

    // 日志在后端初始化前启动，设备或资源失败会保留完整诊断。
    XLogger::init("AudioManagerTimelineIntegrationTest");
    auto& settings = MMM::Config::AppConfig::instance().getEditorSettings();
    settings.audioPlaybackBackend = MMM::Config::AudioPlaybackBackend::SDL;
    settings.sdlAudioOutputDeviceName.clear();

    // 管理器 init 会创建真实音频图和后端回调，线程池必须已经可用。
    MMM::Runtime::AppThreadPool::instance().init();
    auto& manager = MMM::Audio::AudioManager::instance();
    manager.init();
    manager.setPlaybackSpeed(1.0);
    manager.setPlaybackPitch(0.0);
    manager.destroyMainTrackEQ();

    const std::string samplePath = argv[1];
    // 每个场景在前一个成功后运行，保证失败日志指向首个破坏契约的职责层。
    // 场景短路执行，避免前一集成失败留下的音频图状态造成大量次生错误。
    const bool passed =
        testDeferredTimelinePreparation(manager, samplePath) &&
        testEmptyTimelineClock(manager) &&
        testEditorMetronomePoolGain(manager, samplePath) &&
        testSingleClipResourceProcessing(manager, samplePath) &&
        testKeySoundTrackMutes(manager, samplePath) &&
        testIndependentResourceAndGlobalSpeed(manager, samplePath) &&
        testDualUseEffectSharesPreparedAudio(manager, samplePath) &&
        testLegacyBgmWrapper(manager, samplePath) &&
        testCompositePlayback(manager, samplePath) &&
        testAnalysisSourceFollowsTimeline(manager, samplePath) &&
        testTimelineUnloadReleasesDecodedTrack(manager, samplePath) &&
        testStreamingSelection(manager, samplePath) &&
        testSharedMainStretcher(manager, samplePath) &&
        testAuditionVolumeRouting(manager, samplePath) &&
        testStemAuditionRouting(manager, samplePath) &&
        testSharedChartStemRouting(manager, samplePath) &&
        testPersistedChartStems(manager, samplePath) &&
        testQueuedSoundEffectShutdown(manager, samplePath);

    // 先停止音频后端和释放图，再关闭资源线程池。
    manager.shutdown();
    MMM::Runtime::AppThreadPool::instance().shutdown();
    return passed ? 0 : 1;
}
