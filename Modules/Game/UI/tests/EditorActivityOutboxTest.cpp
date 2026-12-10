/// @file EditorActivityOutboxTest.cpp
/// @brief 用实际文件操作验证离线创作时间的生命周期。
/// @details 测试不使用网络或真实用户配置，时间上限由函数参数模拟。
/// 创建两个账号分区，检验未确认文件可以重放且不泄漏给另一身份。
/// 通过析构模拟正常退出和重启；只用手工文件复现旧版本的匿名目录。
/// 只有已完成的磁盘任务可以导出待补传批次，测试推进帧直到收到结果。
/// 最终凭实际批次文件是否存在区分已确认与未确认的数据。
/// 配置根初始为空，先确认默认开启再验证关闭偏好跨重启生效。
/// 两次直接注入无账号记录覆盖首次登录前和已绑定账号主动退出后。
#include "../src/ui/imgui/manager/EditorActivityOutbox.h"

#include "config/StagedFile.h"
#include "log/colorful-log.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

namespace
{
using MMM::UI::EditorActivityOutbox;
using namespace std::chrono_literals;

/// @brief 推进真实后台磁盘任务直到批次可用，使用可控 UI 时间压缩等待。
/// @param box 运行生产文件发布与读取的出站箱。
/// @param latest 允许上传的最晚远端 UTC 秒。
/// @param flush 模拟退出时重新扫描当前账号的待传数据。
/// @return 在合理时间内完成读取时返回出站箱借出的批次。
/// @warning 只在回归夹具中等待磁盘结果，产品热路径不等待。
const EditorActivityOutbox::Batch* awaitBatch(EditorActivityOutbox& box,
                                              std::int64_t          latest,
                                              bool flush = false)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    // 测试不是 UI 实时时钟，不需要等满五秒的读取退避。
    // 循环推进单调 UI 时间，不改变被恢复时段的 UTC 端点。
    // 有界等待只能用于夹具，应用帧循环只零时限探测完成状态。
    double now = 100.0;
    do {
        box.tick(now++, latest, flush);
        if ( const auto* batch = box.pending() ) return batch;
        std::this_thread::sleep_for(1ms);
    } while ( std::chrono::steady_clock::now() < deadline );
    return nullptr;
}

/// @brief 验证默认开关、登录边界、账号隔离和上传确认的落盘生命周期。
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
        EditorActivityOutbox offline(root, "Linux");
        if ( !offline.tracking() ) return false;
        // 默认开启只表示已登录时能采集。直接提交未登录操作也不得生成时段。
        offline.record({ 80, 90 });
        // 绑定账号不应追认上一次直接注入的无账号操作。
        offline.bind(alice);
        // 不推进网络或磁盘任务，验证退出时仍为采集时的账号封存草稿。
        offline.record({ 100, 110 });
        offline.record({ 110, 120 });
        offline.bind({});
        offline.record({ 120, 125 });
    }
    std::error_code error;
    const auto      unassigned = root / "unassigned";
    if ( std::filesystem::exists(unassigned, error) || error ) return false;
    // 旧版待传文件可能来自这台设备的其他使用者，任何账号都不能自动认领。
    const auto legacy = unassigned / "legacy-batch";
    std::filesystem::create_directories(legacy, error);
    if ( error ) return false;
    {
        // 复用旧格式的有效区间；若发生迁移，它足够早，会参与同一批读取。
        std::ofstream file(legacy / "intervals.json");
        file << R"({"platform":"Linux","intervals":[[10,20]]})";
        file.close();
        if ( !file ) return false;
    }
    {
        // 新实例恢复本机偏好，只有取得账号和服务端时间基线才可返回待同步时段。
        EditorActivityOutbox restored(root, "Linux");
        if ( !restored.tracking() ) return false;
        // 负的远端时钟表示尚未建立统计基线，不能交出可发送的载荷。
        restored.tick(100.0, -1);
        if ( restored.pending() ) return false;
        // 只恢复之前已为同一账号写盘的区间。
        restored.bind(alice);
        // 验证合并的实际时间端点与采集平台，确保恢复后不会按新设备改写。
        const auto* batch = awaitBatch(restored, 130);
        if ( !batch || batch->m_platform != "Linux" ||
             batch->m_intervals.size() != 1 ||
             batch->m_intervals.front().m_start != 100 ||
             batch->m_intervals.front().m_end != 120 )
            return false;
        // 模拟断线后退出。未得到服务端确认，已被读取的批次仍应留在磁盘。
        // 清空当前身份后停止采集，未应答文件仍由 A 拥有。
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
        // 即使当前还有有效账号，关闭偏好后也不能写入这段。
        another.record({ 230, 240 });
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

    // 两个账号收到确认的文件都应回收，整个过程中只由实际 ACK 删除。
    // 检查两个账号目录都存在且已清空；不允许误删整个队列根来满足断言。
    // 归属不明的旧数据仍应保存原路径，有效文件也不能因登录或确认被移走。
    return std::filesystem::is_empty(root / alice, error) && !error &&
           std::filesystem::is_empty(root / bob, error) && !error &&
           std::filesystem::exists(legacy / "intervals.json", error) && !error;
}
/// @brief 推进尚未发送或已确认的退出队列直到磁盘确认无有效批次。
/// @param box 当前账号的出站箱，起始时已请求重新扫描。
/// @param latest 允许发送的 UTC 边界，负值用于没有网络基线的空队列。
bool awaitFlush(EditorActivityOutbox& box, std::int64_t latest)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    double     now      = 1000.0;
    do {
        // 收到服务端确认后，仍需等待本机清理并重新读盘才宣布完成。
        box.tick(now++, latest, true);
        if ( box.flushed() ) return true;
        std::this_thread::sleep_for(1ms);
    } while ( std::chrono::steady_clock::now() < deadline );
    return false;
}

/// @brief 验证退出立即封存最终时段，并等当前账号的全部确认。
/// @details 远端时间尚未发布时也要区分真正没有时段和仍待同步。
/// 使用实际磁盘和固定 UTC 端点，整个测试不发送请求也不改本机时钟。
bool verifyLogoutFlush(const std::filesystem::path& root)
{
    EditorActivityOutbox box(root, "Linux");
    box.bind(EditorActivityOutbox::ownerKey("localhost", 5000, true, "flush"));
    // 空账号无需联网查询周报，真实扫描完成才放行。
    // 另一账号的历史不会阻塞本次退出；根目录内的数据必须按账号分区。
    box.prepareFlush();
    if ( box.flushed() || !awaitFlush(box, -1) ) return false;

    // 刚落在下一次定期保存之前的短编辑时段必须随本次退出立即封存。
    box.record({ 240, 248 });
    box.prepareFlush();
    const auto* batch = awaitBatch(box, -1, true);
    // 准备退出只冻结时间，未知远端时钟不能丢弃区间，也不代表已确认。
    if ( !batch || box.flushed() || batch->m_intervals.front().m_end != 248 )
        return false;
    // 新取得的真实时钟上限比文件端点早时丢掉借用视图。
    // 等独立的低上限扫描完成，验证这种暂不可发送的批次不会被当作空目录。
    for ( double now = 200.0; now < 240.0; ++now ) {
        box.tick(now, 243, true);
        if ( box.pending() || box.flushed() ) return false;
        std::this_thread::sleep_for(1ms);
    }
    // 时间恢复后再次取得原批次，模拟服务端确认后才允许注销。
    // 提高测试时钟只推进同步调度，检查期内已经封存的区间端点保持原值。
    box.prepareFlush();
    if ( !awaitBatch(box, 260, true) ) return false;
    // ACK 是唯一清除文件的入口；正在删除时也不能提前报告退出完成。
    box.acknowledge();
    return !box.flushed() && awaitFlush(box, 260);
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
    // 并发运行的夹具各有目录，不能相互影响本机记录开关或账号队列。
    MMM::Config::ScopedTemporaryDirectory test(parent, "activity-outbox-");
    if ( test.path().empty() || !verifyOutbox(test.path()) ||
         !verifyLogoutFlush(test.path() / "logout") ) {
        XERROR("创作时间离线队列的账号归属、写盘或退出确认不符合预期");
        return 1;
    }
    return 0;
}
