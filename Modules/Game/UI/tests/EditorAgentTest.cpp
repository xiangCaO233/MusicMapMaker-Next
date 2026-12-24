/// @file EditorAgentTest.cpp
/// @brief 无云端账号的编辑器智能体集成回归。
/// @details 使用生产逻辑队列和会话存档；不启动 MCP、部署 CLI 或请求模型。
/// 用户确认的模拟只调用原生谱面预览和提交入口。没有提供账号或真实项目。
/// 附件均由测试写入独立输出目录。工作区测试数据、实际账户和个人对话不参与。
/// 存档恢复、请求上下文和格式识别分别覆盖，便于通过断言名定位失败层。
///
/// 测试分三种数据边界。对会话身份和权限使用逻辑层实际创建的谱面；
/// 对跨进程保留的用户设置使用重新打开的智能体实例；对文件嗅探只需
/// 生成足够判定格式的容器头。这样失败时可区分业务规则和系统依赖。
/// 不用供应商响应来判定权限或持久化。只有离线可复现的调用关系在此断言，
/// 网络协议和模型能力由独立的提供方测试覆盖。
///
/// 运行环境由 CTest 传入，必须验证测试配置路径才能加载和清理智能体存档。
/// 所有生成文件都落在构建目录，测试不要求 Git LFS 或系统音频录制权限。
/// 正向例使用生产接口，不从模拟缓存直接插入编辑器的提交结果。负向例则
/// 尽量提供只在待测字段上出错的输入，避免由其他错误提前返回而覆盖错误分支。
#include "ui/ai/EditorAgent.h"
#include "../src/ui/ai/EditorAgentTask.h"
#include "../src/ui/ai/EditorAgentTools.h"
#include "../src/ui/ai/VoiceInput.h"
#include "common/LogicCommands.h"
#include "config/AppPaths.h"
#include "config/Utf8Path.h"
#include "log/colorful-log.h"
#include "logic/BeatmapSession.h"
#include "logic/ChartEditService.h"
#include "logic/ChartReadService.h"
#include "logic/EditorEngine.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/metadata/MapMetadata.h"

#include <nlohmann/json.hpp>

#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace
{
// 测试驱动保持与生产模块同一名字空间中的 DTO，避免另造兼容层。
using namespace MMM;
using namespace MMM::UI;
/// @brief 缩短工具调用参数，采用与生产解码器相同的 JSON 类型。
using Json = nlohmann::json;

/// @brief 记录断言名；不能把请求正文或密钥写到日志。
/// @param ok 当前断言是否满足。
/// @param label 仅含静态测试语义的错误标识。
/// @return 原断言结果，让同一独立阶段能累积多个失败。
bool check(bool ok, const char* label)
{
    if ( !ok ) XERROR("EditorAgentTest {}", label);
    return ok;
}

/// @brief 预览成功前后分别读取实时谱面，验证两阶段写入和单步撤销。
/// @details 活动会话为独立内存谱。先验证未共享时无法读取，再验证有授权
/// 的本机谱面仅通过受限的几何工具公开。预览应保留旧状态，提交后用原生命令
/// 队列取得回执，最后在同一会话上撤销整批事务。
/// @return 读、预览、提交、失效与撤销均通过时返回 true。
/// @note 测试主动设置对照谱面的元数据题名，未共享时请求中不能出现该标记。
/// 开启共享的对照会确认题名确实存在，保证不因谱面题名为空导致负向断言虚过。
bool edit()
{
    // 不依赖项目目录和磁盘文件，模拟新建后尚未保存的谱面。
    auto map                    = std::make_shared<BeatMap>();
    map->m_baseMapMetadata.name = "Agent test";
    auto& note                  = map->m_noteData.notes.emplace_back();
    note.m_timestamp            = 1000;
    note.m_track                = 0;
    // 固定起始轨道和时间便于区分初始化数据、模型建议和撤销结果。
    map->sync();
    auto& engine = Logic::EditorEngine::instance();
    auto  index  = engine.createSession(map, "Agent test");
    // 单独激活它，使焦点读取走现场快照，而不是读取非活动会话目录。
    engine.setActiveSessionIndex(index);
    auto session = engine.getActiveSession();
    // 手动推进真实逻辑队列，杜绝异步测试用固定延时猜测状态。
    auto advance = [&] { session->update(0, engine.getEditorConfig(), true); };
    advance();
    {
        // 谱面确实存在时关闭共享；工具入口仍不能查询对象、时间线或预览编辑。
        // 对照下方有权调用的真实谱面，避免无授权测试仅因活动会话为空而通过。
        EditorAgent unshared;
        // 关闭共享也要丢弃悬而未决的确认界面。无真实写入通过该状态进入队列。
        unshared.m_preview = "stale preview";
        unshared.setShareChart(false);
        Agent::Tools alone(unshared.m_shareChart ? Logic::readActiveChart(0, 0)
                                                 : std::nullopt);
        // 没有连接提供方。只核对生产提示构造对未分享的现场没有隐式回填。
        AI::Request request;
        Agent::makePrompt(request, unshared, alone);
        const bool hidden =
            !unshared.m_shareChart && unshared.m_preview.empty() &&
            request.m_tools.empty() &&
            !request.m_instruction.contains("Agent test") &&
            alone.call("chart_query", Json::object()).contains("error") &&
            alone.call("chart_timeline", Json::object()).contains("error") &&
            alone
                .call(
                    "edit_preview",
                    { { "operations",
                        R"([{"op":"note.create","lane":0,"timeSeconds":2}])" } })
                .contains("error");
        // 失败时同样释放会话，避免后续用例复用测试谱面的焦点。
        if ( !check(hidden, "active chart behind disabled sharing") ) {
            engine.closeSession(index, false);
            return false;
        }
    }
    // 阳性对照：同一份快照可公开标题，以及预置的一个对象。
    Agent::Tools tools(Logic::readActiveChart(0, 0));
    auto         objects = tools.call("chart_query", { { "limit", 1 } });
    bool         ok      = check(tools.context().contains("Agent test") &&
                                     objects["objects"].size() == 1,
                                 "focused chart");
    // 零时间线条目的谱仍能查询默认 BPM 信息，空页不能等同未授权。
    ok &= check(!tools.call("chart_timeline", Json::object()).contains("error"),
                "timeline");
    // 避免提供商通过编造未公开的工具名提交或更改项目设置。
    ok &= check(tools.call("edit_commit", Json::object()).contains("error"),
                "no automatic commit");
    ok &= check(tools
                    .call("edit_preview",
                          { { "operations", R"([{"op":"metadata.update"}])" } })
                    .contains("error"),
                "geometry only");
    // 同批两个物件应共用一个计划，且预览时不能出现在活动画布。
    // 计划编号只对本机确认端可见，模型侧响应只报告状态和变更数量。
    auto result = tools.call(
        "edit_preview",
        { { "operations",
            R"([{"op":"note.create","lane":1,"timeSeconds":2.0},{"op":"note.create","lane":2,"timeSeconds":3.0}])" } });
    if ( result.contains("error") ) XERROR("Preview: {}", result.dump());
    // 同时验证能获得本机计划和不能由模型获得它。缺任意一项都不能继续提交。
    ok &= check(!tools.m_plan.m_id.empty() && !result.contains("planId") &&
                    tools.call("chart_query", Json::object())["count"] == 1,
                "preview only");
    if ( ok ) {
        // 准备提交后还未运行更新循环，接下来测试会以真实回执作为提交成功条件。
        // 只有宿主拿得到计划编号，在此模拟用户的明确确认。
        auto commit =
            Logic::commitChartEdit({ { "planId", tools.m_plan.m_id } });
        // update 消费在测试线程排队的逻辑命令，读取结果无需等待渲染或回调。
        advance();
        auto outcome = Logic::readChartEditResult(
            { { "operationId", commit["operationId"] } });
        ok &= check(outcome["state"] == "succeeded", "apply");
        // 同一标题与文件路径不代表同一次修订；旧请求不可读取新内容。
        ok &= check(tools.call("chart_query", Json::object()).contains("error"),
                    "stale");
        auto edited = Logic::readActiveChart(0, 0);
        ok &= check(edited && edited->m_objectCount == 3, "two creations");
        // 一次撤销回到仅含初始对象的状态，证明没有逐物件拆成多个单位。
        session->pushCommand(Logic::CmdUndo{});
        advance();
        auto undone = Logic::readActiveChart(0, 0);
        ok &= check(undone && undone->m_objectCount == 1, "one undo");
    }
    engine.closeSession(index, false);
    return ok;
}

/// @brief 每次运行使用 CTest 指定的专用目录；不读取开发机上的连接。
/// @param root 已经由入口核对过的配置根。测试只删除 agent 的测试用状态文件。
/// @details 持久和仅本轮凭据同时设置，保存后重建两个实例核对读取与删除。
/// 把不同对话放入同一存档，明确验证切换通过 ID 取回对应历史，避免用标题匹配。
/// @return 记忆启用状态、模型配置、恢复、删除及消息隔离均正确时返回 true。
/// @note 用例结束后只留下已清理的来源列表和独立空对话，便于后续测试重用配置根。
/// 记忆保留一条用于条目边界用例，因此后者不能硬编码从零开始构造。
/// 每次执行先删除本用例的状态文件，重复运行不会保留既有试验媒体或聊天记录。
bool storage(const std::filesystem::path& root)
{
    std::error_code ec;
    const auto      file = root / "editor-agent" / "state";
    // 只清理本用例创建的单个存档，允许重复运行。
    std::filesystem::remove(file, ec);
    if ( ec ) return false;
    std::string id;
    // 记录两个独立身份，在恢复阶段通过相同标题核对身份隔离。
    std::string sibling;
    {
        EditorAgent a;
        // 未设置来源也能修改偏好，首次使用时两项均开启。
        if ( !a.m_search || !a.m_shareChart ) return false;
        a.setSearch(false);
        // 临时凭据使用能通过本机校验的假值，但不主动刷新模型或启动会话。
        a.addSource("google", "temp", "temporary-key", false);
        a.addSource("openai", "test", "persistent-key", true);
        // 模型选择和来源一起写入快照，重启后还可核对联网与强度偏好。
        a.select(a.m_sourceId, "model", "high");
        // 切换来源不会重置用户关闭的搜索；订阅客户端也不会注册 API 的搜索工具。
        if ( a.m_search || !a.m_sources.front().supportsSearch() ||
             AgentSource{ .m_provider = "codex" }.supportsSearch() ||
             AgentSource{ .m_provider = "claude" }.supportsSearch() )
            return false;
        // 保存不同可见性的两条记忆，确认启用状态影响请求而不影响归档。
        a.saveMemory({}, "private-disabled", false);
        a.saveMemory({}, "use-triplets", true);
        // 分享开关属于智能体选择的一部分，程序重新进入后也需沿用。
        a.setShareChart(false);
        id = a.m_chatId;
        a.renameChat(id, "draft");
        // 附件只写名称以模拟已发历史，不在磁盘创建实际音频或模型请求。
        a.m_messages.push_back({ "user", "first", {}, { "audio.wav" } });
        a.m_messages.push_back({ "assistant", "answer", "summary", {} });
        // 模拟转写已经结束但尚未被输入框消费的状态。切换历史不能继承旧草稿。
        // 最高权限和平行工程的打开入口只属于当前会话，
        // 即使归档重新载入，也不能从聊天历史重放文件权限。
        a.m_access         = AgentAccess::Full;
        a.m_createdProject = "test-project";
        a.m_transcript     = "prior-transcript";
        a.newChat();
        sibling = a.m_chatId;
        // 新对话可与旧对话同名，恢复时只能按身份找到原先消息。
        a.renameChat(sibling, "draft");
        // 切换对话时仅共享显式启用的记忆，不混入上一轮的附件或消息。
        if ( !check(sibling != id && a.m_messages.empty() &&
                        a.m_access == AgentAccess::Ask &&
                        a.m_createdProject.empty() && a.m_transcript.empty(),
                    "new chat drops previous transcript") )
            return false;
        a.m_messages.push_back({ "user", "another-chat", {}, {} });
        a.openChat(id);
        // 恢复时应回到第一条历史，不能把两组内容合并成一个对话。
        if ( !check(a.m_messages.size() == 2 &&
                        a.m_messages.front().m_text == "first",
                    "restored earlier chat by id") )
            return false;
        // 退出流程同步保存，使下一实例读取的是已写完的实际存档。
        a.shutdown();
    }
    {
        // 新实例不能访问 a 的内存状态，断言覆盖真实磁盘恢复。
        EditorAgent b;
        if ( !check(b.m_sources.size() == 1 && b.m_model == "model" &&
                        !b.m_search && b.m_effort == "high",
                    "credentials") )
            return false;
        if ( !check(b.m_chatId == id && b.m_messages.size() == 2 &&
                        b.m_memories.size() == 2 && !b.m_shareChart,
                    "restore") )
            return false;
        // 只准备请求而不派发，检验真正送往提供方前的隔离边界。
        AI::Request req;
        Agent::makePrompt(req, b, Agent::Tools(std::nullopt));
        // 重放只包含消息正文，附件路径和公开思考摘要都不能重传。
        // 控制组只允许启用记忆出现。禁用的记忆也在存档中，排除它未保存而
        // 导致负向断言通过的可能。发送与历史详情都只针对当前会话。
        if ( !check(req.m_instruction.contains("use-triplets") &&
                        !req.m_instruction.contains("private-disabled") &&
                        req.m_messages.size() == 2 &&
                        !req.m_messages.dump().contains("summary") &&
                        !req.m_messages.dump().contains("audio.wav") &&
                        !req.m_messages.dump().contains("another-chat"),
                    "prompt") )
            return false;
        // 删除当前对话后应跳到保留的另一条，不允许打开已删除身份。
        b.deleteChat(id);
        b.openChat(id);
        if ( !check(b.m_chatId == sibling && b.m_messages.size() == 1 &&
                        b.m_messages.front().m_text == "another-chat",
                    "delete active chat leaves sibling") )
            return false;
        // 删除最后一个对话应重置为空的编辑会话，不允许恢复刚删掉的内容。
        b.deleteChat(sibling);
        b.deleteMemory(b.m_memories.front().m_id);
        b.removeSource(b.m_sourceId);
    }
    // 新实例恢复后也不能重新捡起已移除的来源或已删除的对话。
    EditorAgent c;
    return check(c.m_sources.empty() && c.m_memories.size() == 1 &&
                     c.m_messages.empty() && c.m_chats.size() == 1,
                 "delete");
}

/// @brief 在已构造的会话和记忆上验证请求体裁剪边界。
/// @details 不触发网络任务。把三个 64 KiB 用户消息放进允许的字节预算，
/// 故意使保留序列起点落在一个助手回答上，然后确认开头只保留用户角色。
/// 另外构造超过 64 条的短消息，防止条目上限的检查被字节预算掩盖。
/// @return 两种预算均保留最近的合法历史时返回 true。
/// @note 两组请求从空 JSON 数组重新构造，不共享上一轮编码产物。
/// 不应截断 UTF-8、用户消息或把助手消息提升为请求开头；这里通过保留的
/// 整条长字符串和首角色检查字节规则，再通过编号确认短消息规则。
bool replay()
{
    Agent::Tools tools(std::nullopt);
    AgentState   history;
    // 先放满三个消息单位，中间的短助手回应使第一条超出总预算；
    // 余下的助手回应不能作为裁剪后请求的第一条角色消息。
    history.m_messages = { { "user", std::string(65536, 'a'), {}, {} },
                           { "assistant", "orphaned", {}, {} },
                           { "user", std::string(65536, 'b'), {}, {} },
                           { "user", std::string(65536, 'c'), {}, {} } };

    // 制造 192 KiB 加上一条助手正文的输入，总体刚好跨过重放预算。
    AI::Request byteLimited;
    Agent::makePrompt(byteLimited, history, tools);
    // 字节裁剪切掉第一个用户输入后，孤立的助手文本也必须删除。
    if ( !check(byteLimited.m_messages.size() == 2 &&
                    byteLimited.m_messages.front()["role"] == "user" &&
                    byteLimited.m_messages.front()["text"] ==
                        std::string(65536, 'b'),
                "byte budget removes a complete exchange") )
        return false;

    // 去除大文本后只留下极短的递增编号，可准确核对裁剪保留范围。
    history.m_messages.clear();
    for ( int i = 0; i < 65; ++i )
        history.m_messages.push_back({ "user", std::to_string(i), {}, {} });
    AI::Request countLimited;
    Agent::makePrompt(countLimited, history, tools);
    // 单独验证数量边界，短消息的总字节远小于发送预算。
    return check(countLimited.m_messages.size() == 64 &&
                     countLimited.m_messages.front()["text"] == "1" &&
                     countLimited.m_messages.back()["text"] == "64",
                 "count budget keeps newest messages");
}

/// @brief 单条记忆大小、记忆数量和已保存内容的边界。
/// @details 在存档回归清理后创建新的控制器。没有配置可用提供方，不会启动网络。
/// 使用生产保存方法验证边界，失败后不能留下被截断的条目。
/// @return 长度和数量边界均被保留，并且失败不修改已有记忆时返回 true。
/// @note 存储用例可以先留下已启用的一条记忆，本用例以实际初始数量为基准。
/// 同时生成失败更新和成功更新，避免仅检验条数而忽略已有内容是否被覆盖。
bool memoryLimits()
{
    EditorAgent agent;
    // 只检查测试已隔离的配置状态，不加载任意路径作为另一个测试配置根。
    const auto initial = agent.m_memories.size();
    // 先验证非法新增再验证最大的合法长度，避免仅用相对变化误判上限。
    agent.saveMemory({}, std::string(4097, 'x'), true);
    if ( !check(agent.m_memories.size() == initial && !agent.m_error.empty(),
                "oversize memory refused") )
        return false;

    // 最大合法长度要原样保留，不能把达到边界当成超出边界。
    agent.saveMemory({}, std::string(4096, 'y'), false);
    if ( !check(agent.m_memories.size() == initial + 1 &&
                    agent.m_memories.back().m_text.size() == 4096,
                "exact memory size accepted") )
        return false;
    // 更新失败不得改变此前创建的条目内容及其原启用状态。
    const auto lastId = agent.m_memories.back().m_id;
    agent.saveMemory(lastId, std::string(4097, 'z'), true);
    if ( !check(agent.m_memories.size() == initial + 1 &&
                    !agent.m_memories.back().m_enabled &&
                    agent.m_memories.back().m_text.front() == 'y',
                "failed edit leaves memory unchanged") )
        return false;

    // 只填短文本以单独验证条目数量上限，既有条目应仍可在满配额时修改。
    for ( auto count = agent.m_memories.size(); count < 64; ++count )
        agent.saveMemory({}, "limit", false);
    // 限制已经填满，不应通过覆盖向量末尾来容纳新的启用条目。
    agent.saveMemory({}, "overflow", true);
    if ( !check(agent.m_memories.size() == 64 &&
                    agent.m_memories.back().m_text == "limit",
                "memory count limit") )
        return false;
    // 已有条目可以被正确编辑和启用，这一动作不消耗新增配额。
    agent.saveMemory(lastId, "revised", true);
    // 最后验证成功更新确实进入请求。另一条失败新增不能被临时草稿带出。
    AI::Request request;
    Agent::makePrompt(request, agent, Agent::Tools(std::nullopt));
    return check(request.m_instruction.contains("revised") &&
                     !request.m_instruction.contains("overflow"),
                 "edit within full memory list");
}

/// @brief 附件使用容器头识别。文件名故意不带音视频扩展名。
/// @param root 由 CTest 建立的测试输出目录。
/// @return 全部已知签名成功、未知和截断签名失败时返回 true。
/// 合成样本只用于容器判定的回归，不要求远程设备实际解码。
/// 每次覆盖同一个生成文件，防止已有物件或扩展名误影响嗅探。
/// 如果格式识别错误，测试应在网络派发前就失败。本用例不会调用供应商，
/// 也无需实际音频播放或解析压缩后的媒体轨道。
/// 同一用例内核对拒绝输入时消息没有添加附件。只看错误提示不足以确认
/// 错误路径未将原始内容编码到消息中，生产任务虽会丢弃整条请求也要保留该约束。
bool media(const std::filesystem::path& root)
{
    const auto file = root / "attachment";
    // 每次调用都重建一条空消息，用例之间不能继承成功样本的附件。
    const auto sample = [&](std::string_view bytes, const char* mime) {
        {
            // 写完并关闭输出后让生产读取入口打开，确保写入失败也能被测试捕获。
            std::ofstream output(file, std::ios::binary | std::ios::trunc);
            output.write(bytes.data(),
                         static_cast<std::streamsize>(bytes.size()));
            if ( !output ) return false;
        }
        Json       msg   = Json::object();
        const auto error = Agent::attach(msg, { Config::pathToUtf8(file) }, {});
        // 编码发生在供应商选择前。失败时本条消息不能出现伪造的附件对象。
        if ( !mime ) return !error.empty() && !msg.contains("attachments");
        // 必须返回单个媒体项。零项、重复编码或额外附件同样属于回归。
        const auto media = msg.find("attachments");
        if ( !error.empty() || media == msg.end() || media->size() != 1 )
            return false;
        const auto& attachment = media->front();
        // 只传 MIME 和已编码字节，不暴露测试目录及本机路径。
        return attachment["mime"] == mime && attachment["data"].is_string() &&
               !attachment["data"].get_ref<const std::string&>().empty() &&
               !attachment.contains("path");
    };

    /// @brief 一条本地嗅探回归，包含预期 MIME 或拒绝条件。
    struct Case {
        std::string_view m_bytes;  ///< 构造的文件头，非真实音频负载。
        const char*      m_mime;   ///< 预期类型，空值表示拒绝。
        const char*      m_label;  ///< 忽略具体文件名的断言标识。
    };
    // 三组共享容器的样本分别使用音频、图像及视频变体。测试对比变体而非
    // 仅验证某个通用文件头，例如 RIFF 本身不能区分 WebP 和 WAV。
    const std::array fixtures{
        Case{ "RIFF1234WAVE", "audio/wav", "WAV via RIFF brand" },
        Case{ "ID3test", "audio/mp3", "MP3 via ID3" },
        Case{ "fLaCtest", "audio/flac", "FLAC" },
        // M4A 与 MP4 共用 ftyp。错误分类会把音频当成需要先上传的托管视频。
        // 此处同时校验内容类型，防止仅按扩展名决定上传方式。
        Case{ "1234ftypM4A ", "audio/m4a", "M4A via ISO BMFF brand" },
        Case{ "1234ftypisom", "video/mp4", "MP4 via ISO BMFF brand" },
        Case{ "1234ftypqt  ", "video/quicktime", "MOV via QuickTime brand" },
        Case{ "\x1a\x45\xdf\xa3"
              "test",
              "video/webm",
              "WebM via EBML header" },
        Case{ "RIFF1234WEBP", "image/webp", "WebP via RIFF brand" },
        Case{ "1234ftyp", nullptr, "truncated ISO BMFF rejected" },
        Case{ "unknown", nullptr, "invalid media rejected" },
    };
    bool ok = true;
    for ( const auto& fixture : fixtures )
        ok &= check(sample(fixture.m_bytes, fixture.m_mime), fixture.m_label);

    // Ogg 页的固定头是 27 字节，分段表长度在第 26 字节。
    // 明确使用非空分段表能检验嗅探是否跨过表而非固定查找任意位置。
    std::string ogg(27, '\0');
    ogg.replace(0, 4, "OggS");
    ogg[26] = 1;
    ogg.push_back(8);
    ogg += "OpusHead";
    ok &= check(sample(ogg, "audio/ogg"), "Ogg Opus past lacing table");
    // 让页头声称的段表超过实际读入长度，证明不会用截断输入猜测编码。
    ogg.resize(28);
    ogg[26] = 8;
    ok &= check(sample(ogg, nullptr), "truncated Ogg lacing table rejected");
    return ok;
}
}  // namespace
/// @brief 禁止未提供隔离参数时直接运行测试套件接触真实配置。
/// @param argc 参数个数，必须提供单独的测试根目录。
/// @param argv 除程序名称外，只接收 CTest 注册的测试根路径。
/// @return 非零退出码分别代表配置检查、持久化、媒体、谱面、历史裁剪
/// 或记忆预算错误。每个阶段前须已经通过隔离配置校验。
int main(int argc, char** argv)
{
    if ( argc != 2 ) return 1;
    // 除测试目录名外，还要核对应用实际解析出来的配置根。即使手动运行时
    // 忘记环境变量，测试也不能删除常用的 MMM 用户存档。
    const auto root = MMM::Config::utf8ToPath(argv[1]);
    if ( root.filename() != "EditorAgentTest" ||
         MMM::Config::AppPaths::configRootPath() != root / "mmm" )
        return 1;
    // 存储用例最先恢复空测试档，后续用它的已验证状态测试各自的边界。
    if ( !storage(root / "mmm") ) return 2;
    if ( !media(root) ) return 3;
    if ( !edit() ) return 4;
    if ( !replay() ) return 5;
    return memoryLimits() ? 0 : 6;
}
