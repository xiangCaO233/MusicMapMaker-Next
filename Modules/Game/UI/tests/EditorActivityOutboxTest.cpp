/// @file EditorActivityOutboxTest.cpp
/// @brief 用实际文件操作验证离线创作时间的生命周期。
/// @details 测试不使用网络或真实用户配置，时间上限由函数参数模拟。
/// 创建两个账号分区，检验未确认文件可以重放且不泄漏给另一身份。
/// 通过析构模拟正常退出和重启，避免以手工写文件替代生产保存入口。
/// 只有已完成的磁盘任务可以导出待补传批次，测试推进帧直到收到结果。
/// 最终凭实际批次文件是否存在区分已确认与未确认的数据。
#include "../src/ui/imgui/manager/EditorActivityOutbox.h"

#include "config/StagedFile.h"
#include "log/colorful-log.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

namespace
{
using MMM::UI::EditorActivityOutbox;
using namespace std::chrono_literals;

/// @brief 推进真实后台磁盘任务直到批次可用，使用可控 UI 时间压缩等待。
/// @param box 运行生产文件发布与读取的出站箱。
/// @param latest 允许上传的最晚远端 UTC 秒。
/// @return 在合理时间内完成读取时返回出站箱借出的批次。
/// @warning 只在回归夹具中等待磁盘结果，产品热路径不等待。
const EditorActivityOutbox::Batch* awaitBatch(EditorActivityOutbox& box,
                                              std::int64_t          latest)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    // 测试不是 UI 实时时钟，不需要等满五秒的读取退避。
    // 循环推进单调 UI 时间，不改变被恢复时段的 UTC 端点。
    // 有界等待只能用于夹具，应用帧循环只零时限探测完成状态。
    double now = 100.0;
    do {
        box.tick(now++, latest);
        if ( const auto* batch = box.pending() ) return batch;
        std::this_thread::sleep_for(1ms);
    } while ( std::chrono::steady_clock::now() < deadline );
    return nullptr;
}

/// @brief 验证离线重启、归属隔离与收到确认前后的落盘生命周期。
bool verifyOutbox(const std::filesystem::path& root)
{
    // 账号摘要既包含名字也包含服务器，所有任务路径来自真正的稳定键。
    const auto alice =
        EditorActivityOutbox::ownerKey("localhost", 5000, true, "alice");
    const auto bob =
        EditorActivityOutbox::ownerKey("localhost", 5000, true, "bob");
    // 同名不同账户服务也不能共享待传目录。
    if ( alice.size() != 64 || alice == bob ||
         alice ==
             EditorActivityOutbox::ownerKey("localhost", 5001, true, "alice") )
        return false;

    {
        // 不联网也不调用 tick，正常析构应把授权和剩余草稿一起落盘。
        EditorActivityOutbox offline(root, "Linux");
        // 模拟用户同意后断网记录。这里没有运行过任何保存线程，
        // 可直接检验正常退出保留最后未封存的两个连续区间。
        offline.setTracking(true);
        offline.record({ 100, 110 });
        offline.record({ 110, 120 });
    }
    {
        // 新实例只恢复本机许可，未授权的读取不能把匿名文件开放给传输层。
        EditorActivityOutbox restored(root, "Linux");
        if ( !restored.tracking() ) return false;
        // 负的远端时钟表示尚未建立统计基线，不能交出可发送的载荷。
        restored.tick(100.0, -1);
        if ( restored.pending() ) return false;
        // 首次取到可信账号后才认领此前的匿名记录。
        restored.bind(alice);
        // 验证合并的实际时间端点与采集平台，确保恢复后不会按新设备改写。
        const auto* batch = awaitBatch(restored, 130);
        if ( !batch || batch->m_platform != "Linux" ||
             batch->m_intervals.size() != 1 ||
             batch->m_intervals.front().m_start != 100 ||
             batch->m_intervals.front().m_end != 120 )
            return false;
        // 模拟断线后退出。未得到服务端确认，已被读取的批次仍应留在磁盘。
        // 清空当前身份只改变下一次采样的归属，未应答文件仍由 A 拥有。
        restored.bind({});
    }
    {
        EditorActivityOutbox another(root, "Linux");
        another.bind(bob);
        // 创建同账号 B 的新批次。若 A 的历史被串入，此处不会只返回这批。
        // B 必须能同步自己的活动；使用空队列检查无法发现串入的情况。
        another.record({ 200, 220 });
        const auto* batch = awaitBatch(another, 230);
        if ( !batch || batch->m_intervals.size() != 1 ||
             batch->m_intervals.front().m_start != 200 )
            return false;
        // 模拟收到事务确认，正常退出时应回收精确的文件。
        another.acknowledge();
        // 撤销之后的新采集许可，也不能丢弃另一账号等待确认的历史。
        another.setTracking(false);
    }
    {
        EditorActivityOutbox restored(root, "Linux");
        if ( restored.tracking() ) return false;
        // 关掉新采集不会删除旧记录，A 重连依然可正常补传。
        restored.bind(alice);
        // 重新登录 A 后应该继续看到很早以前已经读取过、但没有确认的批次。
        if ( !awaitBatch(restored, 230) ) return false;
        restored.acknowledge();
    }

    std::error_code error;
    // 两个账号收到确认的文件都应回收，整个过程中只由实际 ACK 删除。
    // 检查两个账号目录都存在且已清空；不允许误删整个队列根来满足断言。
    return std::filesystem::is_empty(root / alice, error) && !error &&
           std::filesystem::is_empty(root / bob, error) && !error;
}
}  // namespace

/// @brief 在 CTest 指定的输出路径创建独占夹具，不访问用户配置目录。
int main(int argc, char** argv)
{
    // 必须显式传测试输出目录，防止回归创建数据到仓库资源或用户配置。
    if ( argc != 2 ) return 1;
    // 父目录由构建测试目录派生，不从 HOME 或配置根推断。
    const std::filesystem::path parent(argv[1]);
    std::error_code             error;
    std::filesystem::create_directories(parent, error);
    if ( error ) return 1;
    // 并发运行的夹具各有目录，不能相互影响本机记录开关或认领操作。
    MMM::Config::ScopedTemporaryDirectory test(parent, "activity-outbox-");
    if ( test.path().empty() || !verifyOutbox(test.path()) ) {
        XERROR("创作时间离线队列未保留时段、确认或账号归属");
        return 1;
    }
    return 0;
}
