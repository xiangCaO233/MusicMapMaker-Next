#include "EditorAgentStore.h"

#include "config/StagedFile.h"

#include <nlohmann/json.hpp>
#if defined(_WIN32)
// DPAPI 声明需要 Windows 基础类型，必须先引入系统主头。
#    include <windows.h>

// 单独的包含块防止格式化工具按字母序将依赖倒置。
#    include <dpapi.h>
#endif

#include <algorithm>
#include <fstream>
#include <memory>
#include <string_view>
#include <system_error>
#include <utility>

namespace MMM::UI::Agent
{
namespace
{
using Json   = nlohmann::json;
namespace Fs = std::filesystem;
/// @brief 存档只包含文本、连接配置与附件名。过大的输入拒绝加载及覆盖。
constexpr std::size_t MAX_BYTES = 32 * 1024 * 1024;
/// @brief 读取缺失或损坏字段时返回空文本，避免外部 JSON 导致类型错误。
/// @param doc 当前记录，损坏的子记录不参与类型转换。
/// @param name 固定的可选字符串字段名。
/// @return 字符串副本；缺失、null 或类型错误时为空。
/// 空值供调用者做来源和身份校验，不能表示一个有效凭据。
std::string field(const Json& doc, const char* name)
{
    auto it = doc.find(name);
    return it != doc.end() && it->is_string() ? it->get<std::string>()
                                              : std::string{};
}
/// @brief 只接受数组，跳过未知的扩展字段。
/// @param doc 当前层级的记录。
/// @param name 来源、对话、消息或记忆数组的字段名。
/// @return 借用文档数组或只读空数组，不创建临时悬空引用。
/// 静态空数组只作为缺失字段的回退，不会被调用方修改。
const Json& items(const Json& doc, const char* name)
{
    static const Json empty = Json::array();
    const auto        it    = doc.find(name);
    return it != doc.end() && it->is_array() ? *it : empty;
}
/// @brief Windows 存档绑定当前系统用户，其他平台依赖私有目录。
/// @details 解封装失败不降级，拒绝把旧密文当成 JSON 解析。
/// @param bytes 完整存档数据；成功时替换为封装或解封装结果。
/// @param save 保存时封装，读取时解封装。
/// @return 平台保护失败、空结果或超限时返回 false。
/// Windows 使用当前系统用户的 DPAPI，不生成跨用户共享密钥。
/// 非 Windows 平台的可见存储边界由私有目录权限保证。
/// 不把解封装失败降级成明文，避免错误接受损坏或他人密文。
/// 封装操作仅发生在低频存档路径，不在流式增量回调中执行。
bool protect(std::string& bytes, bool save)
{
#ifdef _WIN32
    DATA_BLOB input{ static_cast<DWORD>(bytes.size()),
                     reinterpret_cast<BYTE*>(bytes.data()) },
        output{};
    constexpr DWORD flags = CRYPTPROTECT_UI_FORBIDDEN;
    const bool      ok =
        save ? CryptProtectData(&input,
                                L"MMM Agent",
                                nullptr,
                                nullptr,
                                nullptr,
                                flags,
                                &output)
             : CryptUnprotectData(
                   &input, nullptr, nullptr, nullptr, nullptr, flags, &output);
    // Windows 返回的缓冲必须用 LocalFree 释放，不能交给普通 delete。
    // 即使保护调用失败，所有权对象也会覆盖系统已分配的输出。
    const std::unique_ptr<BYTE, decltype(&LocalFree)> owner(output.pbData,
                                                            &LocalFree);
    if ( !ok || !output.cbData || output.cbData > MAX_BYTES ) return false;
    bytes.assign(reinterpret_cast<const char*>(owner.get()), output.cbData);
#else
    static_cast<void>(bytes);
    static_cast<void>(save);
#endif
    return true;
}

/// @brief 禁止写到链接目标或非普通文件，缺少目录时只允许保存调用创建。
/// @param dir 应用专用目录，最终 state 必须是普通文件。
/// @param write 允许创建目录并限制权限，读取时只检查现有状态。
/// @return 目录、文件类型或权限检查不满足时返回 false。
/// 使用 symlink_status 检查最终目录和文件，拒绝链接本身。
/// 文件不存在属于首次保存的合法情况，其它状态错误不能忽略。
/// POSIX 读取时同时检查目录和文件，防止开放权限的旧存档被接受。
/// 写入时先收窄目录权限，再创建暂存文件，避免默认 umask 泄漏。
/// 每次操作都复核，不把首次启动的检查结果缓存成永久授权。
bool accessible(const Fs::path& dir, bool write)
{
    std::error_code ec;
    if ( write ) Fs::create_directories(dir, ec);
    if ( ec || !Fs::is_directory(Fs::symlink_status(dir, ec)) ) return false;
    const auto path   = dir / "state";
    const auto status = Fs::symlink_status(path, ec);
    if ( ec && ec != std::errc::no_such_file_or_directory ) return false;
    if ( Fs::exists(status) && !Fs::is_regular_file(status) ) return false;
#ifndef _WIN32
    // 在创建任何暂存文件前限制整个目录，避免受进程 umask 默认值影响。
    if ( write )
        Fs::permissions(dir, Fs::perms::owner_all, ec);
    else {
        const auto permissions =
            Fs::status(dir, ec).permissions() | status.permissions();
        if ( (permissions & (Fs::perms::group_all | Fs::perms::others_all)) !=
             Fs::perms::none )
            return false;
    }
    if ( ec ) return false;
#endif
    return true;
}
}  // namespace

/// @brief 订阅身份由官方客户端管理，归档只保存绑定关系。
/// @param p 存档或界面选择的固定来源标识。
/// @return 仅项目内置 API 适配器和官方 CLI 适配器可被恢复。
/// 此白名单不允许存档携带自定义端点、命令或执行参数。
bool knownSource(std::string_view p)
{
    return p == "openai" || p == "anthropic" || p == "google" || p == "codex" ||
           p == "claude";
}

/// @brief ID 与用户输入无关，不用于构造路径。
/// @return 独立于可改标签和会话标题的十进制身份。
/// 身份只用于内存映射和归档关联，不对应任何可访问路径。
std::string Archive::id()
{
    return std::to_string(m_next++);
}

/// @brief 从独立存档恢复。无法安全加载时上层停用覆盖，保留原文件。
/// @param ui 在主线程上接收恢复结果的智能体状态。
/// @param directory 固定的本机数据目录。
/// @return 首次没有存档可正常继续；存在但损坏时返回 false。
/// 文件大小先于分配验证，拒绝零长度和超过预算的数据。
/// JSON 使用无异常解析，版本和下一身份字段必须符合契约。
/// 来源类型先经白名单过滤，再恢复其模型与鉴权配置。
/// 重复连接和对话身份按首次记录处理，避免覆盖已有所有者。
/// 附件只恢复显示名，不恢复文件路径、原始媒体或上传授权。
/// 活动对话从归档移到 UI，其他对话继续保留在 m_history。
/// 恢复不调用供应商，不执行工具，不重新提交以前的预览。
bool Archive::load(EditorAgent& ui, const Fs::path& directory)
{
    const auto      path = directory / "state";
    std::error_code ec;
    if ( !Fs::exists(path, ec) ) return !ec;
    if ( !accessible(directory, false) ) return false;
    // 读取先校验实际文件长度，禁止从损坏长度分配任意内存。
    // 完整 read 成功后才解析，短读不会被当作部分合法记录接受。
    const auto size = Fs::file_size(path, ec);
    if ( ec || size == 0 || size > MAX_BYTES ) return false;
    std::string   bytes(size, '\0');
    std::ifstream in(path, std::ios::binary);
    if ( !in.read(bytes.data(), size) || !protect(bytes, false) ) return false;
    // 平台解封装先于 JSON 解析，不能误把密文的局部字符当作记录。
    // 不支持的版本交给上层保留原文件，避免旧程序覆盖新格式。
    auto doc = Json::parse(bytes, nullptr, false);
    if ( !doc.is_object() || doc["version"] != 1 ||
         !doc["next"].is_number_unsigned() )
        return false;
    // ID 计数只从已验证的无符号字段读取，不把标签当成身份。
    // 后续新建仍由主线程串行分配，工作线程不访问此计数。
    m_next = doc["next"].get<unsigned long long>();
    // 只恢复固定源类型，不允许本地文件注入任意 URL 或命令。
    for ( const auto& src : items(doc, "sources") ) {
        AgentSource s{
            field(src, "id"), field(src, "provider"), field(src, "label"), {}
        };
        if ( s.m_id.empty() || !knownSource(s.m_provider) ||
             m_keys.contains(s.m_id) )
            continue;
        // 鉴权值禁止换行和 NUL，不能从本机记录注入 HTTP 头边界。
        // 订阅绑定允许空 key，由未修改的官方客户端负责认证。
        auto key = field(src, "key");
        if ( key.find_first_of("\r\n") != std::string::npos ||
             key.contains('\0') )
            continue;
        // 上下文上限只接受有界整数，损坏条目不会污染选择器。
        // 不从模型名称推测能力，也不在恢复时进行网络发现。
        for ( const auto& model : items(src, "models") ) {
            auto limit = model.find("limit");
            if ( limit != model.end() && limit->is_number_unsigned() &&
                 *limit <= 100000000 )
                s.m_models.push_back({ field(model, "id"), limit->get<int>() });
        }
        // 只有已经通过类型与鉴权边界的来源才进入状态。
        // 持久化恢复的来源沿用原身份，不重新生成可能串线的 ID。
        m_keys.emplace(s.m_id, Credential{ std::move(key), true });
        ui.m_sources.push_back(std::move(s));
    }
    // 提示词只会读取启用的记忆。原始附件、预览与转写草稿不进入存档。
    for ( const auto& entry : items(doc, "memories") ) {
        if ( !entry.is_object() ) continue;
        ui.m_memories.push_back(
            { field(entry, "id"),
              {},
              field(entry, "text"),
              entry.contains("enabled") && entry["enabled"] == true });
    }
    // 消息角色限制为用户与助手，不能从磁盘注入系统指令角色。
    // 记录顺序沿用原数组，避免字符串 ID 的字典序改变对话顺序。
    for ( const auto& chat : items(doc, "chats") ) {
        auto id = field(chat, "id");
        if ( id.empty() || m_history.contains(id) ) continue;
        ui.m_chats.push_back({ id, field(chat, "title"), {}, false });
        auto& history = m_history[id];
        for ( const auto& msg : items(chat, "messages") ) {
            auto role = field(msg, "role");
            if ( role != "user" && role != "assistant" ) continue;
            AgentMessage message{
                role, field(msg, "text"), field(msg, "summary"), {}
            };
            for ( const auto& name : items(msg, "files") )
                if ( name.is_string() )
                    message.m_attachments.push_back(name.get<std::string>());
            history.push_back(std::move(message));
        }
    }
    // 活动消息移动到界面，切换对话时才再交还归档。
    auto current = field(doc, "active");
    if ( !m_history.contains(current) && !ui.m_chats.empty() )
        current = ui.m_chats.front().m_id;
    if ( m_history.contains(current) ) {
        ui.m_chatId   = current;
        ui.m_messages = std::move(m_history[current]);
    }
    // 已删或不可恢复来源不会被自动重新选中，避免模型选择失去鉴权归属。
    // 来源和模型绑定恢复时一起发布，不跨供应商复用同名模型。
    auto source = field(doc, "source");
    if ( m_keys.contains(source) ) {
        ui.m_sourceId = source;
        ui.m_model    = field(doc, "model");
        ui.m_effort   = field(doc, "effort");
    }
    // 旧存档缺字段时沿用首次启动的默认值；显式关闭必须跨重启保留。
    // 损坏字段不扩大授权，只有合法布尔值 true 能覆盖为开启。
    if ( doc.contains("search") ) ui.m_search = doc["search"] == true;
    if ( doc.contains("shareChart") )
        ui.m_shareChart = doc["shareChart"] == true;
    return true;
}

/// @brief 同卷发布完整快照。保存失败保留上一个完整版本。
/// @param ui 当前完整可展示状态，工作线程的未交付增量不在其中。
/// @param directory 归档的固定目标目录。
/// @return 发布或权限设置失败时返回 false，由调用者显示保存错误。
/// 临时连接必须在序列化前排除，避免未授权凭据进入磁盘。
/// 当前对话从 UI 读取，其余对话从归档读取，防止旧副本覆盖新消息。
/// 不把任务对象、预览句柄、原始录音和媒体 base64 写进记录。
/// 文档先在内存完成序列化，超限或平台保护失败时不替换旧文件。
/// StagedOutputFile 在同卷暂存完整内容并提交，避免半写存档。
/// POSIX 文件最终权限仍独立收窄，目录权限不会代替文件权限。
/// 此方法只在明确操作或任务收尾调用，不在每个流式 token 到达时调用。
bool Archive::save(const AgentState& ui, const Fs::path& directory) const
{
    if ( !accessible(directory, true) ) return false;
    Json doc = { { "version", 1 },
                 { "next", m_next },
                 { "active", ui.m_chatId },
                 { "search", ui.m_search },
                 { "shareChart", ui.m_shareChart },
                 { "effort", ui.m_effort } };
    // 选择临时密钥时，源和所选模型都不进入设备存档。
    for ( const auto& s : ui.m_sources ) {
        auto it = m_keys.find(s.m_id);
        // 显式勾选持久化才写入，临时来源连模型选择也一并排除。
        // 此处不修改云端密钥或官方 CLI 的登录文件。
        if ( it == m_keys.end() || !it->second.m_persist ) continue;
        Json src = { { "id", s.m_id },
                     { "provider", s.m_provider },
                     { "label", s.m_label },
                     { "key", it->second.m_key } };
        for ( const auto& model : s.m_models )
            src["models"].push_back(
                { { "id", model.m_id }, { "limit", model.m_context } });
        doc["sources"].push_back(std::move(src));
        if ( s.m_id == ui.m_sourceId ) {
            doc["source"] = s.m_id;
            doc["model"]  = ui.m_model;
        }
    }
    // 记忆的启用状态随文本一起保存，禁用内容不会进入后续提示词。
    // 不保存仅用于本次编辑的临时输入草稿。
    for ( const auto& entry : ui.m_memories )
        doc["memories"].push_back({ { "id", entry.m_id },
                                    { "text", entry.m_text },
                                    { "enabled", entry.m_enabled } });
    // 使用显示顺序保存，避免按数字字符串排序打乱会话顺序。
    for ( const auto& chat : ui.m_chats ) {
        Json stored = { { "id", chat.m_id }, { "title", chat.m_title } };
        auto it     = m_history.find(chat.m_id);
        // 非活动会话缺少归档说明状态不完整，此时拒绝覆盖旧快照。
        // 当前活动会话直接取界面数据，不能取换入前留下的旧记录。
        if ( chat.m_id != ui.m_chatId && it == m_history.end() ) return false;
        const auto& messages =
            chat.m_id == ui.m_chatId ? ui.m_messages : it->second;
        // 只序列化消息的值数据，错误信息与后台任务资源不属于消息历史。
        // 附件字段只有文件名，用于恢复展示，不能形成自动上传路径。
        for ( const auto& msg : messages )
            stored["messages"].push_back({ { "role", msg.m_role },
                                           { "text", msg.m_text },
                                           { "summary", msg.m_reasoning },
                                           { "files", msg.m_attachments } });
        doc["chats"].push_back(std::move(stored));
    }
    // 错误 UTF-8 采用替换策略，序列化不使用异常恢复路径。
    // 大小验证发生在封装前；封装后的平台限制由 protect 再核对。
    auto bytes = doc.dump(-1, ' ', false, Json::error_handler_t::replace);
    // 超限不能截断已有消息再伪装保存成功，应由界面提示用户处理。
    // 拒绝保存不会删除上一个可恢复的存档版本。
    if ( bytes.size() > MAX_BYTES || !protect(bytes, true) ) return false;
    const auto               path = directory / "state";
    Config::StagedOutputFile file(path, std::ios::binary);
    // 只有全部字节写入并完成原子提交，才把本次快照视为已保存。
    // 暂存对象负责清理失败路径，调用者不能手动覆盖旧文件。
    if ( !file.stream().write(bytes.data(), bytes.size()) || !file.commit() )
        return false;
#ifndef _WIN32
    // 目录已限制为本人可进入，最终文件仍独立限制读写权限。
    std::error_code ec;
    Fs::permissions(path, Fs::perms::owner_read | Fs::perms::owner_write, ec);
    if ( ec ) return false;
#endif
    return true;
}
}  // namespace MMM::UI::Agent
