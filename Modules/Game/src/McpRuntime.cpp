#include "McpRuntime.h"

#include "log/colorful-log.h"
#include "logic/ChartEditService.h"
#include "logic/ChartNoteService.h"
#include "logic/ChartReadService.h"
#include "logic/ProjectMediaService.h"
#include "ui/ChartCreationAutomation.h"
#include "ui/StemAutomation.h"
#include "ui/export/ChartLongImage.h"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

/// @file McpRuntime.cpp
/// @brief 将独立于谱面的客户端配置映射到桌面回环服务生命周期。
/// @details 启停任务持有传输实例的专有访问权，主线程只接收完成状态。
/// 分离配置意愿和实际连接，使关闭时仍可回收在途调用，不让设置页阻塞。
namespace MMM::Game
{
/// @brief 复用现有工具入口，传输启停不改变编辑器或 Lua 的领域接口。
/// @details 桌面和自动化运行时共享原有谱面、资源与声部服务。
/// 构造阶段建立工具表，套接字随首个有效启用边沿创建。
McpRuntime::McpRuntime()
    : m_server(Logic::readChartQuery, Logic::readProjectCharts,
               Logic::readProjectTimeline,
               { Logic::readProjectResources,
                 Logic::readChartSettings,
                 Logic::readAudioStems,
                 Logic::readAudioSlice,
                 // 图片导出由应用层目录键和活动谱面规则共同校验。
                 UI::exportChartLongImage },
               { UI::readStemModels,
                 UI::startStemAutomation,
                 UI::readStemAutomation,
                 Logic::readAudioStemCaches,
                 Logic::selectAudioStemCache },
               // 编辑适配器只接收可测试的服务函数，权限由会话消费点执行。
               // 批量提交依赖同一打开会话；启停 TCP 不重置已排队的计划。
               { Logic::resolveChartBeat,
                 Logic::submitChartNote,
                 Logic::readChartNoteStatus,
                 Logic::previewChartEdit,
                 Logic::commitChartEdit,
                 Logic::readChartEditResult },
               // 复用 Lua 的无窗口创建入口，BPM 检测不访问编辑器播放节点。
               UI::createChartFromTools)
{
}

/// @brief 软件设置启用后，允许原启动器指定固定回环端口。
/// @return 实际可用端点；失败只保留状态。
/// @warning 短时后台任务，网络初始化和绑定在此线程完成。
UI::McpConnectionInfo McpRuntime::start()
{
    // 没有固定端口时让内核分配，可同时启用多个编辑器实例。
    std::uint16_t port = 0;
    if ( const auto* configured = std::getenv("MMM_MCP_PORT") ) {
        const std::string_view value(configured);
        const auto             end = value.data() + value.size();
        const auto parsed          = std::from_chars(value.data(), end, port);
        // 显式端口配置错误不悄悄切到随机端口，否则客户端可能连错实例。
        if ( parsed.ec != std::errc{} || parsed.ptr != end )
            return { .phase = UI::McpConnectionPhase::Failed };
    }
    // 传输层固定使用回环，启用开关是唯一接入条件。
    const auto bound = m_server.start(port);
    if ( bound == 0 ) return { .phase = UI::McpConnectionPhase::Failed };
    // 记录实际连接地址，供启动器发现系统动态分配的端口。
    XINFO("MCP endpoint http://127.0.0.1:{}/mcp", bound);
    // 直接使用绑定成功的端口，避免将日志和设置页的地址拼成不同选项。
    return { UI::McpConnectionPhase::Ready,
             // 主机由监听器固定为回环，显示层只格式化实际绑定的端口。
             "http://127.0.0.1:" + std::to_string(bound) + "/mcp" };
}

/// @brief 一次只允许一个转换，转换中按最新开关合并下一次启停。
/// @param enabled 当帧客户端设置读取的期望状态。
/// @warning 主循环每帧调用。只有开关变化会创建后台任务。
/// @details 一边转换结束后才比较当前意愿，连点开关不会交错修改监听句柄。
void McpRuntime::update(bool enabled)
{
    using Phase = UI::McpConnectionPhase;
    if ( m_transition.valid() ) {
        // 已在途的工具可能需要较长时间完成，窗口线程不阻塞等待。
        if ( m_transition.wait_for(std::chrono::seconds(0)) !=
             std::future_status::ready )
            return;
        // 转换完成后才取回状态，下一次异步操作不会改写上一轮的监听资源。
        auto info = m_transition.get();
        // 开关在启动中被关闭时，不短暂发布过期的 URL。
        if ( enabled == m_requested ) UI::publishMcpConnection(std::move(info));
    }
    // 按意愿的边沿启动一次；连续失败不在每帧重建监听。
    if ( enabled == m_requested ) return;
    // 主线程统一更新可见阶段，关闭时立即移除上一轮的连接信息。
    m_requested = enabled;
    UI::publishMcpConnection(
        { .phase = enabled ? Phase::Starting : Phase::Stopping });
    // 独立启停线程不占用编辑器文件池或解码池，避免需要等待这些池的工具调用发生自等。
    // GameLoop 退出前会回收这个任务，使捕获的 this 始终有效。
    m_transition = std::async(std::launch::async, [this, enabled] {
        // 关闭分支回收旧工作者和监听句柄。再次启用由主线程提交新的转换任务。
        if ( enabled ) return start();
        m_server.stop();
        return UI::McpConnectionInfo{};
    });
}

/// @brief 退出时等在途转换回收，再停止监听，避免请求访问已经析构的编辑器。
/// @warning 使用退出看门狗约束不可中断的等待，只能由应用退出路径调用。
void McpRuntime::stop()
{
    // 若退出时仍在创建监听，等操作结束再关闭同一实例，避免与启停线程竞争指针。
    if ( m_transition.valid() ) m_transition.wait();
    m_server.stop();
    // 设置页即将销毁，主线程主动清除最后一个可复制地址。
    UI::publishMcpConnection({});
}
}  // namespace MMM::Game
