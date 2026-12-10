/// @file EditorActivityClockTest.cpp
/// @brief 用确定性模拟时钟验证有效操作与上传区间的边界。
/// @details 输入使用生产帧标记和命令分发，时刻由测试直接构造。
/// 真实系统时钟与网络延迟不会影响断言。
/// 首次操作无区间，之后检查半开区间的两个端点与累计长度。
/// 只比较记录是否存在会漏掉客户端数值里的额外一秒。
#include "../src/ui/imgui/manager/EditorActivityClock.h"

#include "common/LogicCommands.h"
#include "event/logic/LogicCommandEvent.h"
#include "log/colorful-log.h"
#include "ui/interaction/EditorActivityInput.h"
#include "ui/interaction/EditorInteraction.h"

#include <chrono>

namespace
{
using MMM::UI::EditorActivityClock;
using namespace std::chrono_literals;

/// @brief 验证阈值从相邻真实操作计算，开区间不平白增加端点秒。
/// @return 含恰好 45 秒和空闲后恢复的全部区间符合预期。
bool checkOperationBoundaries()
{
    EditorActivityClock                          clock;
    const EditorActivityClock::Clock::time_point start{};
    // 单次操作不产生记录。第一个可结算区间正好是 45 秒。
    if ( clock.observe(start, 100) ) return false;
    // 从单调零点测量，确保空锚点不会占用任何有效时刻。
    // 当前操作是排除端点，因此第一段不能生成 46 秒。
    const auto first = clock.observe(start + 45s, 145);
    if ( !first || first->m_start != 100 || first->m_end != 145 ) return false;

    // 46 秒后只更新锚点，整段空闲时间都未计入。
    if ( clock.observe(start + 91s, 191) ) return false;
    // 新段必须从空闲后的第二次操作开始；空闲前的锚点已弃用。
    // 若误提前结算了前 45 秒，上面无区间的断言会直接检测到。
    const auto resumed = clock.observe(start + 94s, 194);
    if ( !resumed || resumed->m_start != 191 || resumed->m_end != 194 )
        return false;

    // 即使两个墙钟秒的差值为 45，单调时间超过阈值就必须断开。
    if ( clock.observe(start + 139001ms, 239) ) return false;
    // 模拟停止统计，重新授权后上一时段不能自动延续。
    clock.reset();
    // 授权重新打开时，两次时刻即使紧邻也不得跨会话连接。
    return !clock.observe(start + 140s, 240);
}

/// @brief 验证拖动的子秒操作不断刷新续段资格，空闲帧不会产生时间。
/// @return 连续 46 秒的有效间隔保留，空闲帧与未授权帧均无记录。
bool checkContinuousDragFrames()
{
    namespace Input = MMM::UI::EditorActivity;
    EditorActivityClock                          clock;
    const EditorActivityClock::Clock::time_point start{};
    // 模拟 60 FPS 拖动，每一帧经过真实采集入口；没有凑满一秒的帧也更新锚点。
    // 模拟拖动总长超过阈值，但每两个操作之间只有约 16 毫秒。
    // 区间只有跨 UTC 秒才入队；未跨秒的操作仍参与连续性判定。
    constexpr auto frames  = 46 * 60;
    std::int64_t   counted = 0;
    for ( int index = 0; index <= frames; ++index ) {
        const auto elapsed = index * 1000ms / 60;
        // 一次拖动可能经命令和手势同时报告，必须只结算同一帧一次。
        Input::beginFrame(true);
        Input::record();
        Input::record();
        // 一帧内经过多个编辑入口只结算一次；帧结束后的回调也不能补记。
        if ( !Input::finishFrame() || Input::finishFrame() ) return false;
        if ( const auto interval =
                 clock.observe(start + elapsed, 100 + index / 60) )
            counted += interval->m_end - interval->m_start;
    }
    // 没有交互的播放帧以及停用采集的帧都应保持未操作。
    Input::beginFrame(true);
    if ( Input::finishFrame() ) return false;
    // 停用采集后的操作仍可走原业务入口，跟踪器不能建立时间锚点。
    Input::beginFrame(false);
    Input::record();
    return !Input::finishFrame() && counted == 46;
}
/// @brief 验证真实 UI 命令出口只接受本机主动定位与编辑。
/// @return 手动定位被计入，协作跟随和单纯播放保持无活动。
bool checkCommandOrigins()
{
    using namespace MMM;
    namespace Input       = UI::EditorActivity;
    namespace Interaction = UI::Interaction;

    // 两条定位命令到达相同的业务出口，只有用户手动跳转成为统计操作。
    Input::beginFrame(true);
    // 被动跟随可以产生真实 Seek，只根据命令类型会将它计入时长。
    // 播放状态切换也不在统计白名单内，播放中手动跳转仍有效。
    Interaction::dispatchCommand(
        Event::LogicCommandEvent(Logic::CmdSeek{ 1.0 }),
        Interaction::CommandOrigin::Synchronization);
    Interaction::dispatchCommand(
        Event::LogicCommandEvent(Logic::CmdSetPlayState{ true }));
    if ( Input::finishFrame() ) return false;
    Input::beginFrame(true);
    Interaction::dispatchCommand(
        Event::LogicCommandEvent(Logic::CmdSeek{ 1.0 }));
    // 手动 Seek 与同步 Seek 进入同一分发函数，排除规则不会阻断业务命令。
    return Input::finishFrame();
}
}  // namespace

/// @brief 运行时长边界与连续输入回归，无需服务器和系统睡眠。
int main()
{
    if ( !checkOperationBoundaries() || !checkContinuousDragFrames() ||
         !checkCommandOrigins() ) {
        XERROR("创作时间区间或拖动续段与预期不符");
        return 1;
    }
    return 0;
}
