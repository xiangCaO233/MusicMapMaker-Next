#pragma once

#include "mcp/Protocol.h"
#include "mmm/editor/ChartNoteTools.h"
#include "mmm/editor/ProjectMediaRead.h"

#include <cstdint>
#include <memory>

namespace MMM::Editor
{
struct ProjectMediaReaders;
struct ProjectStemActions;
}  // namespace MMM::Editor

namespace MMM::Mcp
{
/// @brief 一个编辑器内的本机 MCP 服务实例。
/// @details 拥有回环监听端口、工具目录和工作线程；析构前停止接入。
class LoopbackServer
{
public:
    /// @brief 绑定该实例的谱面读取器及允许的声部任务。
    LoopbackServer(ChartReader reader, ProjectChartsReader projectCharts,
                   ChartTimelineReader         timeline,
                   Editor::ProjectMediaReaders media,
                   /// 声部任务集合由宿主选择是否提供。
                   Editor::ProjectStemActions stems,
                   /// 拍号和写入能力由宿主注入，可供只读实例省略。
                   Editor::ChartNoteTools     notes  = {},
                   Editor::ProjectMediaReader create = {});

    /// @brief 停止接受连接并收回工作线程。
    ~LoopbackServer();

    /// @brief 启动绑定到 127.0.0.1 的 TCP 服务。
    /// @details 成功后本机原生客户端可以直接连接此端口。
    /// @param port 零让系统分配空闲端口。
    /// @return 实际端口，失败时为零。
    std::uint16_t start(std::uint16_t port);

    /// @brief 关闭接入并等待正在处理的有界请求退出，可重复调用。
    void stop();

private:
    /// @brief 将平台 socket 定义和服务状态留在实现文件。
    struct Impl;
    /// @brief 服务与工作线程共享的稳定实现地址。
    std::unique_ptr<Impl> m_impl;
};
}  // namespace MMM::Mcp
