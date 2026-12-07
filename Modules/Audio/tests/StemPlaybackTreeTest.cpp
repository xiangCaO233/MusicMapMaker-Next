#include "audio/AudioTimelineMixerNode.h"
#include "audio/StemAudition.h"
#include "audio/StemPlaybackStorage.h"
#include "log/colorful-log.h"

#include <ice/config/config.hpp>
#include <ice/manage/AudioBuffer.hpp>

#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <thread>
#include <utility>
#include <vector>

/// @file StemPlaybackTreeTest.cpp
/// @brief 验证分离树的实时路径和缓存选择边界。
/// @details 测试直接驱动固定帧的回调，再以两个来源模拟同名缓存切换。
/// 不依赖模型安装、外网以及实际的扬声器设备。
namespace
{
using namespace MMM::Audio;

/// @brief 以项目内部声道数复制固定数值，构造不依赖音频设备或文件的 PCM。
/// @param frames 通过二进制分数表达精确样本，便于直接比较叠加值。
/// @return 与实际准备音频相同的不可变引用，生命周期与混音计划一致。
std::shared_ptr<const PreparedTimelineAudio> track(
    const std::vector<float>& frames)
{
    // 所有声道使用同一输入，保证错误的声道遍历也能在测试断言中发现。
    return PreparedTimelineAudio::fromOwnedChannels(
        std::vector<std::vector<float>>(
            ice::ICEConfig::internal_format.channels, frames));
}

/// @brief 对实际输出逐帧逐声道比较，并验证路径没有改变请求的长度。
bool matches(ice::AudioBuffer& output, std::span<const float> expected)
{
    // 先检查块长，再直接读取 PCM 平面；整个测试不启动播放器设备。
    if ( output.num_frames() != expected.size() ) return false;
    // 输入值及增益为 2 的幂分数，不需要用误差容忍来掩盖额外的信号叠加。
    // 每个声道都检验同一帧坐标。遗漏或额外叠加一个样本都会直接使测试失败。
    for ( std::size_t channel = 0; channel < output.num_channels();
          ++channel ) {
        for ( std::size_t i = 0; i < expected.size(); ++i ) {
            if ( output.raw_ptrs()[channel][i] != expected[i] ) {
                // 记录第一个失配的精确帧，区分父增益错误、时间偏移或意外回退。
                XERROR("声部树样本不匹配，声道={} 帧={} 实际={} 预期={}",
                       channel,
                       i,
                       output.raw_ptrs()[channel][i],
                       expected[i]);
                return false;
            }
        }
    }
    return true;
}

/// @brief 验证父时移和推子传递到子级，且原父 PCM 不被重复混入。
/// @return 支路替换、越界裁剪和回退在真实回调中均正确时返回真。
bool verifyNestedPlayback()
{
    const auto child  = std::make_shared<StemPlaybackSource>();
    const auto master = std::make_shared<StemPlaybackSource>();
    // 子输出偏移一帧，最后一帧超出父 WAV 的实际长度。
    // 父 group 从根帧 1 开始，子声部的偏移要在父局部坐标解释。
    // 兄弟声部独立从根帧 0 开始，可以检测误将子增益乘到全组的情况。
    auto leaves = StemAudition::create(
        4, { { "kick", 1, track({ 0.5F, 0.75F, 1.0F }) } });
    // 让父 WAV 与子混合的样本在多个帧不同，以便检测误将两份信号同时叠加。
    auto parents = StemAudition::create(
        5,
        { { "other", 1, track({ 0.125F, 0.25F, 0.375F }) },
          { "voice",
            0,
            track({ 0.0625F, 0.0625F, 0.0625F, 0.0625F, 0.0625F }) } });
    // 所有小夹具仍通过生产目录的踪迹与长度校验，测试不向回调传无效对象。
    if ( !leaves || !parents ) return false;
    // 发布对象和调度保持分开，测试期间切换只更新设备实际使用的实时快照。
    StemPlaybackMix childMix{ .catalog = std::make_shared<const StemAudition>(
                                  std::move(*leaves)),
                              .gains    = { 0.5F },
                              .enabled  = { true },
                              .useStems = true };
    // 同一个父组既有可替换的第一个节点，也有独立兄弟声部。
    // 调整父推子应影响对应后代，兄弟一直保持原本电平。
    StemPlaybackMix parentMix{ .catalog = std::make_shared<const StemAudition>(
                                   std::move(*parents)),
                               .branches = { { "branch", {}, child }, {} },
                               .gains    = { 0.5F, 1.0F },
                               .enabled  = { true, true },
                               .useStems = true };
    // 根快照只是引用子来源。子状态后续更新应在无需替换根目录时生效。
    if ( !child->publish(childMix) || !master->publish(parentMix) )
        return false;

    // 整个原曲也有自身起点，按原来的 transport 行为读取有效请求范围。
    AudioTimelineMixerNode node({ { .eventId    = 1,
                                    .startFrame = 1,
                                    .audio = track(std::vector<float>(5, 1.0F)),
                                    .stemSource = master } },
                                6,
                                5);
    // 输出覆盖父和子偏移前的帧、有效重叠、父结束后的静音三个区间。
    ice::AudioBuffer output(ice::ICEConfig::internal_format, 5);
    // 输出从主轨零点开始，两个层级的偏移叠加，兄弟声部分贝不受子推子影响。
    // seek 使用谱面坐标；对照表从主轨开始，不计片段开始之前的帧。
    node.seek(1);
    node.play();
    node.process(output);
    // 第 2 帧的贡献为子推子乘以父推子后加上兄弟电平。
    // 最后一帧虽然子轨有模型输出，父 WAV 已结束，所以它只能包含兄弟。
    if ( !matches(output,
                  std::array{ 0.0625F, 0.0625F, 0.1875F, 0.25F, 0.0625F }) )
        return false;

    // 子层回退成自己的父 WAV，保持根播放模式与父层推子。
    // 不更新父级发布或调度，让断言覆盖实时读取的子引用，而非重新组装父层节点。
    childMix.useStems = false;
    // 原始父 WAV 的第 1 帧重新被听见，从而检测错误地继续监听旧的子混合。
    if ( !child->publishSettings(std::move(childMix)) ) return false;
    // 在同一节点重复相同区间，输出只应反映新选源，不能残留上一层的样本。
    node.seek(1);
    // 首段已经读到原曲末尾，重新播放本段才能检测父原声而不是终点静音。
    node.play();
    node.process(output);
    return matches(output,
                   std::array{ 0.0625F, 0.125F, 0.1875F, 0.25F, 0.0625F });
}
/// @brief 缓存切换不能在目标解析与提交之间让任务落到另一份同名声部。
bool verifyAncestorLock()
{
    // 两个结果共享可见名称，但使用不同的实际来源对象。
    // 这样只有按代次与对象匹配的检查能拒绝旧请求。
    const auto parent = std::make_shared<StemPlaybackSource>();
    const auto first  = std::make_shared<StemPlaybackSource>();
    const auto second = std::make_shared<StemPlaybackSource>();
    auto catalog = StemAudition::create(1, { { "same", 0, track({ 0.25F }) } });
    if ( !catalog ) return false;
    StemPlaybackMix mix{ .catalog = std::make_shared<const StemAudition>(
                             std::move(*catalog)),
                         .branches = { { "old", {}, first } },
                         .gains    = { 1.0F },
                         .enabled  = { true } };
    if ( !parent->publish(mix) ) return false;

    // 模拟先取得目标键，再在另一工作线程准备切换缓存。
    // 测试组装的是解析函数的正常结果形状，文件名对祖先归属不构成依据。
    const StemPlaybackTarget target{ {}, first, { parent } };
    {
        const auto guards = tryLockStemPlaybackAncestors(target);
        // 作业锁祖先成功时，其父不能替换或删除已经提交的缓存。
        if ( !guards ) return false;
        bool competed = false;
        // 使用独立线程争抢标准非递归互斥，避免同线程重复取得锁。
        // 此处切换线程只验证能否取得锁，实际元数据替换在下一阶段模拟。
        // join 完成后才读取 competed，测试不需要在非实时路径额外持锁。
        std::jthread cacheSwitch(
            [&] { competed = parent->tryLockCache().owns_lock(); });
        // 等争用完成后才释放祖先锁，确保测试覆盖实际持锁的时间窗口。
        cacheSwitch.join();
        if ( competed ) return false;
    }

    // 重新发布同名但另一代 WAV。旧目标持有对象仍存活，路径检查也必须拒绝它。
    // 祖先冻结已经结束，新的活动分支可以发布并成为下一次目录读取的来源。
    mix.branches[0] = { "new", {}, second };
    if ( !parent->publish(std::move(mix)) ) return false;
    // 阻止旧键重新进入可写路径；仍持有旧来源的读请求可自然结束。
    return !tryLockStemPlaybackAncestors(target);
}
}  // namespace

/// @brief 通过真实混音节点验证嵌套替换和父级回退，不创建系统输出设备。
int main()
{
    // 测试分派器按退出码报告，只有两个独立阶段的断言均满足时才视为通过。
    // 分开报告音频行为和缓存身份，便于在不同平台定位配置或回调回归。
    // 输出检测包含真实父/子时移、推子和父 WAV 回退，锁测试不再重做 PCM 解码。
    if ( !verifyNestedPlayback() ) return 1;
    return verifyAncestorLock() ? 0 : 2;
}
