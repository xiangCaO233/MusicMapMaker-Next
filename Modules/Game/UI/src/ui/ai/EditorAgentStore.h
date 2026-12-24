#pragma once

#include "ui/ai/EditorAgent.h"

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace MMM::UI::Agent
{
/// @brief 私有连接数据不暴露给视图，临时密钥不进入持久化快照。
struct Credential {
    /// @brief 仅供本机固定供应商的适配器使用。
    std::string m_key;
    /// @brief 未勾选时，重启后不保留此连接。
    bool m_persist{};
};
/// @details 该类型只由主线程读写，工作线程持有请求数据的独立副本。
/// 持久化开关按来源保存，不改变用户在官方客户端中的登录状态。
/// @brief 工作区之外的对话归档，当前对话使用 UI 实例的活动列表。
struct Archive {
    /// @brief 连接 ID 到鉴权的映射，不依赖用户可改的标签。
    std::map<std::string, Credential> m_keys;
    /// @brief 未选中对话的消息历史。
    std::map<std::string, std::vector<AgentMessage>> m_history;
    /// @brief 下一次创建时分配新身份，不复用已删对话的草稿。
    unsigned long long m_next{ 1 };
    /// @brief 生成进程内稳定标识。
    std::string id();
    /// @param ui 接收已验证的连接、消息和记忆，不发起网络连接。
    /// @param directory 此应用专有的存档目录。
    /// @return 无法完整读取时返回 false，调用者必须保留旧文件并停用覆盖。
    /// @brief 仅首次加载。拒绝符号链接与超长记录。
    bool load(EditorAgent& ui, const std::filesystem::path& directory);
    /// @brief 显式操作或任务结束时保存，增量文本到达时不触发。
    bool save(const AgentState&            ui,
              const std::filesystem::path& directory) const;
};
/// @brief 只允许适配器支持的提供商。地址与鉴权方式不从磁盘读取。
bool knownSource(std::string_view provider);
}  // namespace MMM::UI::Agent
