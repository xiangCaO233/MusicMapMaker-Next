#include "ChartReadLua.h"

#include "logic/ChartNoteService.h"
#include "logic/ProjectMediaService.h"
#include "runtime/AppThreadPool.h"
#include "ui/ChartCreationAutomation.h"
#include "ui/export/ChartLongImage.h"
#ifndef MMM_MOBILE
#    include "ui/StemAutomation.h"
#endif

#include <ice/thread/ThreadPool.hpp>
#include <sol/sol.hpp>

/// @file ProjectMediaLua.cpp
/// @brief 将媒体只读服务移交给后台，并在宿主线程归还 Lua 数据。
/// @details 任务不捕获 VM 或任何脚本表。每个插件持有一个状态槽，
/// 任务与结果在同一槽内依次完成和领取，避免意外覆盖未消费的 WAV。
#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace MMM::UI
{
namespace
{
/// @brief 使用 MCP 与 Lua 共用的参数对象，避免脚本入口另行解释数值。
using Json = nlohmann::json;

/// @brief 独立任务结果，插件卸载后仍可由后台线程正常结束。
struct MediaTask {
    /// @brief 编辑器读取结果，以完成位发布。
    Editor::ProjectMediaResult m_result;
    /// @brief 写线程完成后发布，Lua 线程观察到 true 才能移动结果。
    std::atomic<bool> m_done{ false };
};

/// @brief 始终在插件虚拟机线程访问的单任务槽。
struct MediaSlot {
    /// @brief 未消费的任务；不能被下一次查询悄悄覆盖。
    /// @note 工作线程只持有 MediaTask，无法修改插件当前任务槽。
    std::shared_ptr<MediaTask> m_task;
    /// @brief 启动任务的公共工具名。
    std::string_view m_tool;
};

/// @brief 将支持的 Lua 字段投影为与 MCP 相同的调用形状。
/// @details 不读取任意脚本对象、宿主句柄或嵌套 Lua 表。
/// @param args 工具参数表；无参数调用与空对象等价。
/// @return 当前虚拟机已复制出的值，可在后台读取。
/// @details 仅检查传参形状。资源归属、区间和声部选择留到领域读取器统一校验。
Json readArguments(const sol::optional<sol::table>& args)
{
    // 输出只含有限层级的数据，Lua 引用及其元表始终留在 VM 线程。
    auto result = Json::object();
    if ( !args ) return result;
    // 使用 raw_get，避免读取参数时触发插件自定义的元方法。
    // 不复制未识别的表字段，任意嵌套对象也不会进入文件线程。
    for ( const auto key :
          { "projectKey",
            "resourceKey",
            "startSeconds",
            "endSeconds",
            "timelineZoomPercent",
            "columnSeconds",
            "drawBeatLines",
            "stemIds",
            "stemPath",
            "cacheKey",
            "modelId",
            "jobId",
            "deployIfMissing",
            // 拍号和秒坐标都是标量，不允许插件传递任意嵌套表。
            // 会话代次和 ID 用字符串跨 Lua 数字精度边界。
            "chartId",
            "generation",
            "lane",
            // 秒值直接复制，域服务决定是否与拍号互斥。
            "timeSeconds",
            "measure",
            "beat",
            // 分数字符串不经过 Lua 浮点除法。
            "subdivision",
            "operationId",
            // 创建字段只允许同代目录键和基础元数据，不允许文件路径。
            // 仅复制约定字段；任意嵌套表及宿主路径都不会传给后台创建事务。
            // 播放和画布状态不属于 Lua 请求。
            "name",
            "title",
            "titleUnicode",
            "artist",
            "artistUnicode",
            "album",
            "author",
            "version",
            "trackCount",
            "metadataFrom",
            "timelineFrom",
            "bpm" } ) {
        const sol::object value = args->raw_get<sol::object>(key);
        if ( !value.valid() ) continue;
        // 使用真实 Lua 类型，避免自动数字转换导致 Lua 和 MCP 的参数行为分叉。
        switch ( value.get_type() ) {
        case sol::type::string: result[key] = value.as<std::string>(); break;
        case sol::type::boolean: result[key] = value.as<bool>(); break;
        case sol::type::number: result[key] = value.as<double>(); break;
        // 散列键、混合类型与稀疏数组不会成为有效声部列表。
        case sol::type::table:
            // stemIds
            // 的有序列表是唯一支持的嵌套输入。其他表值无法代表数字或键。
            if ( std::string_view(key) == "stemIds" ||
                 std::string_view(key) == "stemPath" ) {
                const auto list = value.as<sol::table>();
                // 不依赖 Lua 对稀疏表的长度定义。只有完整的 1 起点数组可转换。
                std::size_t entries = 0;
                // 实际条目数包括非整数键；任一缺号都会在后续读取被识别为无效。
                for ( const auto& entry : list ) {
                    static_cast<void>(entry);
                    ++entries;
                }
                // 空表保留成空数组而不是缺省项，交由服务判断非法空选择。
                auto ids = Json::array();
                for ( std::size_t i = 1; i <= entries; ++i ) {
                    const sol::object id = list.raw_get<sol::object>(i);
                    // 使用 get_type 确认类型，数值不因 Lua
                    // 可转换为字符串而变成声部名。
                    if ( !id.valid() || id.get_type() != sol::type::string ) {
                        ids = nullptr;
                        break;
                    }
                    ids.push_back(id.as<std::string>());
                }
                result[key] = std::move(ids);
                break;
            }
            [[fallthrough]];
        default:
            // 显式错误类型保留为 JSON null，不能和字段缺省混淆。
            result[key] = nullptr;
            break;
        }
    }
    return result;
}
}  // namespace

/// @brief 注册四项媒体操作及其结果领取入口。
/// @details 闭包仅在插件 VM 中操作 Lua。后台只拥有参数、值结果和函数指针。
/// @param api 当前工具插件的宿主函数表。
/// @param lua 所有输出对象所属的 VM，闭包不跨越虚拟机卸载。
/// @param actionActive 仅用户动作回调打开的许可位，由 Plugin 独占修改。
/// @warning 文件访问经后台队列；调用时只复制请求参数和按需领取值结果。
void bindProjectMediaLua(sol::table& api, sol::state& lua,
                         const bool& actionActive)
{
    auto slot = std::make_shared<MediaSlot>();
    // 每个名字取得自己的共享领域入口。任务槽只属于这个插件实例。
    // 四个入口统一提交方式，因此新增读取器不必复制线程管理与授权检查。
    const auto bind = [&](std::string_view name,
                          Editor::ProjectMediaResult (*reader)(const Json&)) {
        api.set_function(
            std::string(name),
            [&lua, &actionActive, slot, name, reader](
                sol::optional<sol::table> args) {
                // 声明式 build 即使多次重建也不能隐式触发查询。
                // 同一个插件必须先领取旧值，避免下一次提交丢掉大型结果的唯一引用。
                if ( !actionActive )
                    return lua.create_table_with(
                        "error", "仅可在用户动作中查询项目媒体");
                // 即使已经完成，也必须先领取，防止持久化的大结果被另一请求覆盖。
                if ( slot->m_task )
                    return lua.create_table_with(
                        "error", "请先通过 project_media_status 领取已有任务");
                // 文件池与 ICE
                // 解码池分离，查询等待声部分离缓存时不占住解码工作者。
                auto* pool =
                    Runtime::AppThreadPool::instance().getFileThreadPool();
                if ( !pool )
                    return lua.create_table_with("error",
                                                 "文件任务线程池尚未初始化");

                // Lua 表只能在 VM
                // 线程观察。任务排队之前完全复制，工作线程不持锁调用 Lua。
                auto request = readArguments(args);
                // 先确立插件槽，再异步保存结果。插件若卸载，工作线程可独立释放。
                auto task    = std::make_shared<MediaTask>();
                slot->m_task = task;
                slot->m_tool = name;
                // 任务不捕获插件或 Lua 对象。使用发布/获取交接结果，无需 UI
                // 等待。
                pool->enqueue_void([reader,
                                    task    = std::move(task),
                                    request = std::move(request)] {
                    // 首先写值再完成发布；Lua 领取时用 acquire 观察完整结果。
                    task->m_result = reader(request);
                    task->m_done.store(true, std::memory_order_release);
                });
                return lua.create_table_with(
                    "state", "running", "tool", std::string(name));
            });
    };
    // 各操作的名称与 MCP 公共契约一致。脚本不经 HTTP，也不需要网络令牌。
    bind("project_resources", Logic::readProjectResources);
    // 创建和解码都在已有后台槽完成，脚本不会打开向导或切换标签。
    // 继承、检测和文件生成使用同一作业，不会请求 UI 分段确认。
    // 完成状态与现有媒体槽一致，插件可在后续动作领取新文件标识。
    bind("chart_create", createChartFromTools);
    bind("chart_settings", Logic::readChartSettings);
    // 时间线查询可能读取未打开的谱面文件，与媒体查询共用后台任务槽。
    // 查询可能打开项目中的关闭谱面，不能用同步写请求路径读取文件。
    // 以同一 task 槽交付结构化时间，不持有当前插件的 VM。
    bind("chart_resolve_beat",
         [](const Json& args) -> Editor::ProjectMediaResult {
             return { Logic::resolveChartBeat(args), {} };
         });
    bind("audio_list_stems", Logic::readAudioStems);
    bind("audio_slice", Logic::readAudioSlice);
    // PNG 字节在领取时作为 Lua 二进制字符串返回，不经过 Base64。
    bind("chart_export_long_image", UI::exportChartLongImage);
#ifndef MMM_MOBILE
    // 作业仍由插件用户动作提交；接受后的 jobId 可跨后续动作查询。
    bind("audio_list_separation_models", readStemModels);
    bind("audio_start_separation", startStemAutomation);
    bind("audio_separation_status", readStemAutomation);
    // 查询和切换面向根或指定声部，复用同一个异步领取协议。
    bind("audio_list_stem_caches", Logic::readAudioStemCaches);
    bind("audio_select_stem_cache", Logic::selectAudioStemCache);
#endif

    /// @brief 短时编辑入口只提交命令或读回执，同步访问不等待逻辑线程执行。
    /// @details 共享参数转换，只为节点操作暴露值接口，不发布 C++ 对象。
    const auto bindNote = [&](std::string_view name,
                              Json (*invoke)(const Json&)) {
        api.set_function(
            std::string(name),
            [&lua, &actionActive, invoke](sol::optional<sol::table> args) {
                // 插件构建和渲染回调不能隐式提交写入；仅用户动作阶段开放。
                // 关闭用户动作许可时不创建队列项，也不读取会话状态。
                // Lua 轮询与 MCP 轮询不阻塞等待逻辑线程。
                const auto result =
                    actionActive
                        ? invoke(readArguments(args))
                        : Json{ { "error",
                                  "仅可在用户动作中提交或查询 Note 操作" } };
                return projectValueToLua(lua, result);
            });
    };
    bindNote("chart_add_note", Logic::submitChartNote);
    bindNote("chart_note_status", Logic::readChartNoteStatus);

    api.set_function("project_media_status", [&lua, &actionActive, slot] {
        // 避免声明式绘制反复构造大型 Lua 对象或消费动作的结果。
        if ( !actionActive )
            return lua.create_table_with("error",
                                         "仅可在用户动作中领取项目媒体结果");
        // 没有任务时返回明确空闲状态；已提交的任务名称在整个处理期间保持稳定。
        if ( !slot->m_task ) return lua.create_table_with("state", "idle");
        const auto tool = std::string(slot->m_tool);
        // 未完成时只访问原子标志，避免用 Lua 表读取工作线程仍在写入的内容。
        if ( !slot->m_task->m_done.load(std::memory_order_acquire) )
            return lua.create_table_with("state", "running", "tool", tool);

        // 结果进入 Lua 生命周期后释放 C++ 槽，二进制字符串保留嵌入的零字节。
        // 只有当前 VM
        // 线程能领取；移动后槽为空，随后在同一个动作可提交下一次查询。
        auto task = std::move(slot->m_task);
        // 结构化字段与 MCP 对齐。这里只生成 VM
        // 私有表，不暴露编辑器对象或文件句柄。
        auto status = lua.create_table_with(
            "state",
            task->m_result.m_data.contains("error") ? "error" : "success",
            "tool",
            tool,
            "result",
            projectValueToLua(lua, task->m_result.m_data));
        // sol2 把 std::string 推入带显式长度的 Lua 字符串，包含任意 PCM 字节。
        // WAV 消费端可以用字符串长度和子串接口解析二进制，无需自行解码 Base64。
        if ( !task->m_result.m_wav.empty() )
            status["wav"] = std::move(task->m_result.m_wav);
        // Lua 字符串按显式长度复制 PNG 内容，允许包含零字节。
        if ( !task->m_result.m_png.empty() )
            status["png"] = std::move(task->m_result.m_png);
        // 不调用 Lua 文件 API，插件自行决定是否保存已领取的字节。
        // 返回前状态已经独立于任务对象，Lua 可以保留表到后续任意动作。
        return status;
    });
}
}  // namespace MMM::UI
