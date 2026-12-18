#include "ui/StemAutomation.h"

#ifndef MMM_MOBILE
#    include "StemModelCatalog.h"
#    include "StemSeparationJob.h"
#    include "audio/StemPlaybackStorage.h"
#    include "config/AppPaths.h"
#    include "config/Utf8Path.h"
#    include "logic/GalleryAccess.h"
#    include "logic/ProjectController.h"
#    include "logic/ProjectMediaService.h"
#    include "logic/ProjectUiState.h"
#    include "runtime/AppThreadPool.h"

#    include <ice/thread/ThreadPool.hpp>
#    include <nlohmann/json.hpp>

/// @file StemAutomation.cpp
/// @brief 在桌面实例内管理由 MCP 或 Lua 提交的声部作业。
/// @details 外部调用先按项目范围解析资源，再预留唯一主窗口模态。文件线程
/// 选择或部署模型，并复用音频控制器的发布步骤。账簿只保留任务状态和结果值，
/// 调用方无需保持 HTTP 连接，也无需保持 Lua 窗口可见。
#    include <algorithm>
#    include <cstdint>
#    include <deque>
#    include <filesystem>
#    include <memory>
#    include <mutex>
#    include <string>
#    include <string_view>
#    include <system_error>
#    include <utility>
#    include <vector>

namespace MMM::UI
{
namespace
{
/// @brief 跨入口共用的结构化参数和状态值。
using Json = nlohmann::json;

/// @brief 提交时冻结的主音轨和模型。后台从当前项目重新验证文件归属。
struct StemRequest {
    /// @brief 提交时取得的项目内主音轨键，切换项目后不能重用。
    std::string m_resourceKey;
    /// @brief 已解析的真实音频路径，只用于本机解码。
    std::string m_source;
    /// @brief 每个键都绑定父级代次；重跑时重新核对，不能误用同名新声部。
    std::vector<std::string> m_stemPath;
    /// @brief 固定目录中的模型行。外部入口无权指定解释器、下载 URL 或权重文件。
    std::size_t m_modelIndex{};
    /// @brief 选择的目标 ID。已部署模型的完整分离结果仍写入共用缓存。
    std::vector<std::string> m_targets;
    /// @brief 仅当未配置绑定时决定是否允许创建独立环境。
    bool m_deploy{};
};

/// @brief 一次外部作业的阶段和已完成结果。
/// @details 任务开始后 ID 和进度指针不变。账簿和文件线程分别持有任务对象，
/// 最后一个状态查询不会影响正在推理的生命周期。
struct StemTask {
    /// @brief 对客户端公开的实例内序号，序列化为字符串以匹配 Lua 精度。
    std::string m_id;
    /// @brief 与主窗口同一状态，取消和阶段始终由同一个任务持有。
    std::shared_ptr<StemSeparationProgress> m_progress;
    /// @brief 完成后由账簿锁发布；运行中为空，读取无须接触后台线程的输入。
    Json m_result;
};

/// @brief 实例状态不捕获 Lua VM、窗口或 MCP 连接，允许调用方跨请求轮询。
/// @details 主窗口模态槽决定是否允许启动新任务。账簿负责按 ID 查询，
/// 手动分离无需在此额外登记。
struct StemTaskBook {
    /// @brief 只保护有限的任务条目和已完成结果；不跨文件、进程或解码操作。
    std::mutex m_mutex;
    /// @brief 最近的任务保留固定个数，避免长时间运行不断累积响应。
    std::deque<std::shared_ptr<StemTask>> m_recent;
    /// @brief 在账簿锁内发放的下一项任务标识。
    std::uint64_t m_nextId{ 1 };
    /// @brief 退出时禁止仍在文件队列中的 Lua 请求启动新任务。
    bool m_stopping{};
};

/// @brief 编辑器进程持有一份声部任务账簿，应用退出前回收文件线程。
StemTaskBook taskBook;

/// @brief 请求校验失败与正常空模型列表区分。
/// @param message 请求参数错误或宿主无法调度时的说明。
/// @return 错误结果不含任何本机文件路径或部分二进制。
Editor::ProjectMediaResult errorResult(std::string_view message)
{
    return { { { "error", message } }, {} };
}

/// @brief 读取非空字符串字段；不隐式转换数字或其他 JSON 类型。
/// @param args 已解析的单次调用参数。
/// @param key 由宿主定义的协议字段名。
/// @return 借用请求中的字符串；错误类型和未提供统一返回空视图。
std::string_view stringField(const Json& args, std::string_view key)
{
    const auto item = args.find(key);
    return item != args.end() && item->is_string()
               ? std::string_view(item->get_ref<const std::string&>())
               : std::string_view{};
}

/// @brief 将已登记 Main 键解析成真实工程内路径。失效键或路径移出工程时为空。
/// @param key 由项目资源目录或谱面设置发放的键。
/// @return 真实工程根内的规范化主音轨位置，不可用时为空。
/// @warning 重新校验包括文件系统操作，不得在图形或音频实时线程运行。
std::string sourcePath(std::string_view key)
{
    // 保持目录与代次属于同一次已发布快照；只借用不可变的登记项。
    // 旧工程的键不能被重新解释为当前工程中碰巧同名的文件。
    const auto project = Logic::ProjectController::instance().uiSnapshot();
    // 固定快照后再次确认来源权限，防止后台开始时已经切入同名资源的展览。
    if ( !project || !project->m_details || key.empty() ||
         !Logic::currentGalleryAccess().canPersist() )
        return {};
    return Config::pathToUtf8(Logic::resolveProjectMainAudio(*project, key));
}

/// @brief 查询当前阶段的稳定字符串，避免公开 C++ 枚举编号。
/// @param stage 后台发布到共享进度对象的实际阶段。
/// @return
/// 语言无关的标识，调用方按名称判断部署和推理，界面使用自己的本地化名称。
/// @note 短阶段可以在独立两次轮询之间完成，不为客户端抢占界面更新。
std::string_view phaseName(StemSeparationStage stage)
{
    switch ( stage ) {
    case StemSeparationStage::Preparing: return "preparing";
    case StemSeparationStage::PreparingDeployment: return "preparingDeployment";
    case StemSeparationStage::CreatingEnvironment: return "creatingEnvironment";
    case StemSeparationStage::InstallingDependencies:
        return "installingDependencies";
    case StemSeparationStage::DownloadingWeights: return "downloadingWeights";
    case StemSeparationStage::Registering: return "registering";
    case StemSeparationStage::Converting: return "converting";
    case StemSeparationStage::Inferring: return "inferring";
    case StemSeparationStage::Validating: return "validating";
    case StemSeparationStage::Decoding: return "decoding";
    case StemSeparationStage::Saving: return "saving";
    case StemSeparationStage::Finished: return "finished";
    }
    return "preparing";
}

/// @brief 优先读取用户已确认的本机绑定，缺失时只在应用管理目录内安装。
/// @warning 在文件任务调用。安装使用现有进程启动、取消和预设校验。
/// @param request 提交时已匹配内置目录的模型及部署选项。
/// @param progress 向主窗口展示部署阶段，并传递用户取消。
/// @return 对应预设的模型和独立 Python 环境，绑定校验失败时返回可展示消息。
std::expected<BoundStemModel, std::string> prepareModel(
    const StemRequest& request, StemSeparationProgress& progress)
{
    const auto& entry = STEM_MODEL_CATALOG[request.m_modelIndex];
    // 在工作开始时读取最新绑定，避免用模型目录展示时看到的旧状态做安装决策。
    const auto  bindings       = readStemModelBindings();
    const auto& boundDirectory = bindings[request.m_modelIndex];
    if ( !boundDirectory.empty() ) {
        // 已绑定的外部虚拟环境可以复用；模型 ID 和清单必须匹配。
        // 与手动删除使用同一锁。只保护文件校验；分离事务随后独立重新取得文件锁。
        const auto lock = tryLockStemModelFiles();
        if ( !lock ) return std::unexpected("The model files are busy.");
        return bindStemModel(entry, boundDirectory);
    }
    // 已有配置优先，只有完全未绑定的预设才进入默认管理目录的安装流程。
    if ( !request.m_deploy )
        return std::unexpected(
            "The model is unbound. Enable deployIfMissing or bind it in the "
            "editor.");

    // 阶段标记同时选择部署模态和远端状态；安装器将继续推进实际进度。
    progress.stage.store(StemSeparationStage::PreparingDeployment,
                         std::memory_order_relaxed);
    // 使用应用实际配置根，支持便携和隔离环境，不向客户端接收目录参数。
    // 该目录也允许管理员改用预先在控制器中绑定的独立环境。
    const auto      parent = Config::AppPaths::configRootPath() / "stem-models";
    std::error_code error;
    // 父目录按需创建。失败时不进入安装器，后续重试仍用同一个预设目录。
    std::filesystem::create_directories(parent, error);
    if ( error )
        return std::unexpected("Unable to create the managed model directory.");

    // 已存在的目录只允许由用户在音频控制器中绑定。部署器排他创建模型子目录。
    // 部署器自己处理虚拟环境和依赖，不向系统解释器安装包。
    // 从进程完成标记和模型文件两方面确认就绪后再写本机绑定。
    auto installed =
        deployStemModel(entry, Config::pathToUtf8(parent), progress);
    // 只有安装器完成并能解析模型后才持久化绑定，残余目录不接管现有配置。
    if ( !installed ) return installed;
    if ( !saveStemModelBinding(entry, installed->directory) )
        return std::unexpected(
            "The model was installed but its binding could not be saved.");
    return installed;
}

/// @brief 执行一次冻结请求，通过音轨控制器已有的事务发布完整分离目录。
/// @return 所选声部和实际产物信息；失败前不会将不完整的 PCM 发布到调音台。
/// @param request 已通过工具层的模型、声部和主音轨校验。
/// @param progress 跨部署和分离保留同一个停止令牌。
/// @param decode 与当前文件工作线程不同的解码执行器。
/// @details 外部指定目标用于匹配模型输出。完整结果由同源调音台复用；
/// 请求单个声部时不会为其创建一套额外的缓存。
std::expected<Json, std::string> execute(const StemRequest&      request,
                                         StemSeparationProgress& progress,
                                         ice::ThreadPool&        decode)
{
    // 取消可发生在排队时或任何阶段，尚未开始时直接跳过模型和音源处理。
    const auto stop = progress.stop.get_token();
    if ( stop.stop_requested() ||
         sourcePath(request.m_resourceKey) != request.m_source )
        return std::unexpected(
            "The selected main audio is no longer available.");

    // 不把目录的说明文字当作本机模型输出证明。已有绑定或新部署均回到同一个清单。
    auto model = prepareModel(request, progress);
    if ( !model ) return std::unexpected(std::move(model.error()));
    // 手工绑定的目录允许只声明一部分输出，部署后仍要按真实计划复核目标。
    // 读取私有环境的真实模型计划，而不是仅按通用架构推定输出。
    // 例如用户手工绑定的精简计划可能省略未训练目标和剩余混音。
    for ( const auto& id : request.m_targets ) {
        if ( std::ranges::find(model->model.stems, id) ==
             model->model.stems.end() )
            return std::unexpected(
                "The bound model plan does not contain every requested stem.");
    }

    // 下载完成后重新查当前项目，避免已切换工程时开始旧音轨的推理。
    if ( stop.stop_requested() ||
         sourcePath(request.m_resourceKey) != request.m_source )
        return std::unexpected(
            "The selected main audio is no longer available.");
    // 绑定或安装结束后再解析当前层，父缓存可能已在下载期间切换。
    // 拿到指针后用祖先锁二次验证，推理和保存阶段不能抢占正在使用的父 WAV。
    const auto target = Audio::findStemPlaybackTarget(
        request.m_source, request.m_stemPath, decode);
    if ( !target )
        return std::unexpected("The stemPath is unavailable or stale.");
    const auto parents = Audio::tryLockStemPlaybackAncestors(*target);
    if ( !parents )
        return std::unexpected("An ancestor cache changed or is busy.");
    // 同一个原子字段驱动主窗口切换标签；中间不释放模态槽。
    // 只有此前校验完成才显示分离工序，部署失败不会进入这一阶段。
    progress.stage.store(StemSeparationStage::Converting,
                         std::memory_order_relaxed);
    // 推理结果由共用事务保存并发布。提交线程不改变当前试听、静音或独听。
    auto published = separateAndPublishStems(model->model,
                                             target->path,
                                             model->environment,
                                             decode,
                                             progress,
                                             *target->source);
    if ( !published ) return std::unexpected(std::move(published.error()));

    // 回显请求目标和实际发布全集，客户可用精确 ID 调用 audio_slice。
    // 缓存写入失败时仍可使用本次运行的有效内存目录。
    return Json{ { "resourceKey", request.m_resourceKey },
                 { "stemPath", request.m_stemPath },
                 { "modelId", STEM_MODEL_CATALOG[request.m_modelIndex].id },
                 { "modelKey", model->model.cacheKey },
                 { "requestedStemIds", request.m_targets },
                 { "stemIds", model->model.stems },
                 { "cached", *published } };
}

/// @brief 结算任务并结束可取消模态。账簿只保存结果字段，不保存模型或 PCM。
/// @param task 文件线程拥有的作业对象，可能仍被状态查询借用。
/// @param outcome 成功的公开字段，或走失败/取消路径的消息。
/// @note 先结算状态再结束模态，客户端能够在窗体关闭后继续读取最终结果。
void finishTask(StemTask& task, std::expected<Json, std::string> outcome)
{
    const std::scoped_lock lock(taskBook.m_mutex);
    // 成功和取消竞态按实际发布结果结算。已成功提交的缓存不会被晚到的取消标成失败。
    if ( outcome ) {
        task.m_result          = std::move(*outcome);
        task.m_result["state"] = "succeeded";
    } else {
        task.m_result = { { "state",
                            task.m_progress->stop.stop_requested() ? "cancelled"
                                                                   : "failed" },
                          { "message", std::move(outcome.error()) } };
    }
    // 归还主窗口槽的动作由 UI 帧完成，以保证旧弹窗被关闭后才接纳下一项。
    task.m_progress->stage.store(StemSeparationStage::Finished,
                                 std::memory_order_relaxed);
}
}  // namespace

/// @brief 匹配实际发布的声部名，并注明单目标模型最擅长的类别。
/// @return 供调用方选择的精确声部 ID，及是否已经登记本机环境。
/// @note 是否有绑定只用于选择预设，真正运行时还需重新校验文件。
Editor::ProjectMediaResult readStemModels(const Json&)
{
    const auto bindings = readStemModelBindings();
    // 即使没有打开工程也允许列目录，项目范围在提交具体主音轨时核对。
    auto models = Json::array();
    for ( std::size_t index = 0; index < STEM_MODEL_CATALOG.size(); ++index ) {
        const auto& entry = STEM_MODEL_CATALOG[index];
        // 只公开绑定状态和目录预设 ID，运行时路径仍保存在应用配置中。
        models.push_back(
            { { "modelId", entry.id },
              { "name", entry.name },
              { "stemIds", entry.stemIds },
              { "strengths", entry.strengths },
              { "primaryStemId",
                entry.primaryStem.empty() ? Json(nullptr)
                                          : Json(entry.primaryStem) },
              { "bound", !bindings[index].empty() } });
    }
    return { { { "schemaVersion", 1 }, { "models", std::move(models) } }, {} };
}

/// @brief 验证可表达目标后预留主窗口模态，并交由独立文件线程执行。
/// @param args 模型目录键、活动项目主音轨键和至少一个受支持的声部 ID。
/// @return 接受后立即发放任务 ID。安装、推理或取消的结果通过独立读取器领取。
/// @warning 调用本身会读取音源属性并投递文件任务；长作业使用单独的执行槽。
Editor::ProjectMediaResult startStemAutomation(const Json& args)
{
    // 排队前和后台重新解析时分别验证当前项目，展览音轨不能用于分离。
    if ( !Logic::currentGalleryAccess().canPersist() )
        return errorResult("Gallery projects only support audio playback.");
    // 内置目录定义可以部署的模型白名单。UI 导入的自定义模型不接受远端路径输入。
    const auto id   = stringField(args, "modelId");
    const auto item = std::ranges::find_if(
        STEM_MODEL_CATALOG, [id](const auto& entry) { return id == entry.id; });
    if ( item == STEM_MODEL_CATALOG.end() )
        return errorResult(
            "Select a known modelId from audio_list_separation_models.");
    // 参数数量先按模型上限拦截，循环内才复制目标 ID，避免大输入留存在队列。
    const auto selection = args.find("stemIds");
    if ( selection == args.end() || !selection->is_array() ||
         selection->empty() || selection->size() > item->stemIds.size() )
        return errorResult(
            "Specify one or more stemIds supported by the model.");
    // 缺省允许补齐固定预设环境。显式 false 时只允许复用此前保存的绑定。
    const auto deploy = args.find("deployIfMissing");
    if ( deploy != args.end() && !deploy->is_boolean() )
        return errorResult("deployIfMissing must be a boolean.");

    StemRequest request;
    // 模型目录在进程内不变，因此用行号保留后台的精确预设。
    // 用户调用期间的界面目录选择不会替换待执行模型。
    request.m_modelIndex =
        static_cast<std::size_t>(item - STEM_MODEL_CATALOG.begin());
    request.m_deploy = deploy == args.end() || deploy->get<bool>();
    for ( const auto& stem : *selection ) {
        // 目录是唯一允许的类别来源，禁止路径、未知名称和重复声部。
        if ( !stem.is_string() ||
             std::ranges::find(item->stemIds,
                               stem.get_ref<const std::string&>()) ==
                 item->stemIds.end() ||
             std::ranges::find(request.m_targets,
                               stem.get_ref<const std::string&>()) !=
                 request.m_targets.end() )
            return errorResult(
                "stemIds must be distinct and supported by the selected "
                "model.");
        request.m_targets.push_back(stem.get<std::string>());
    }
    // 此处只接受登记的 Main 音源，音效资源、根外链接或过期代次都不会启动部署。
    request.m_resourceKey = stringField(args, "resourceKey");
    request.m_source      = sourcePath(request.m_resourceKey);
    if ( request.m_source.empty() )
        return errorResult(
            "Unknown, unavailable, or expired main audio resourceKey.");

    // 文件池承担外部进程等待，原音频和分轨 PCM 解码使用另一套线程，避免自等。
    auto& runtime = Runtime::AppThreadPool::instance();
    auto* files   = runtime.getFileThreadPool();
    auto* decode  = runtime.get();
    if ( !files || !decode )
        return errorResult("The audio runtime is unavailable.");

    // 开始下载前拒绝无效层级，不消耗时间和空间去处理已无法定位的音源。
    // 只保存公开键和已授权的根路径，真正启动推理时重新匹配当前分离代次。
    const auto path = Logic::parseProjectStemPath(args);
    if ( !path || (!path->empty() && !Audio::findStemPlaybackTarget(
                                         request.m_source, *path, *decode)) )
        return errorResult("The stemPath is unavailable or stale.");
    // 冻结键数组的值。后续客户端请求不影响同一作业的目标树节点。
    request.m_stemPath = *path;

    // 预留任务时仍未启动后台进程，一切失败都能在进入下载安装前返回。
    auto task = std::make_shared<StemTask>();
    {
        const std::scoped_lock lock(taskBook.m_mutex);
        if ( taskBook.m_stopping ) return errorResult("The editor is closing.");
        // 手工分离和部署也占用同一个槽，外部请求不能取代正在显示的进度。
        task->m_progress = beginStemSeparationProgress();
        if ( !task->m_progress )
            return errorResult(
                "A stem deployment or separation is already running.");
        // 从同一序列分配唯一 ID，不依赖指针、用户名、进程 ID 或磁盘路径。
        task->m_id = std::to_string(taskBook.m_nextId++);
        taskBook.m_recent.push_front(task);
        // 全局作业槽保证更早的条目已经结算，只淘汰旧历史，不丢失当前执行对象。
        constexpr std::size_t RETAINED_TASKS = 16;
        if ( taskBook.m_recent.size() > RETAINED_TASKS )
            taskBook.m_recent.pop_back();
    }
    // 生命周期交给文件池。所用任务实现基于 promise，释放提交者的 future
    // 不等待推理。 同一个文件槽可以跨阶段等待子进程，因为部署与推理严格串行。
    auto submitted =
        files->enqueue([task, request = std::move(request), decode] {
            finishTask(*task, execute(request, *task->m_progress, *decode));
        });
    // 文件池关闭时不会有消费者负责收尾，发起者必须结算并通知模态退出。
    if ( !submitted.valid() ) {
        finishTask(*task, std::unexpected("Unable to queue the separation."));
        return errorResult("Unable to queue the separation.");
    }
    return { { { "jobId", task->m_id }, { "state", "accepted" } }, {} };
}

/// @brief 返回任务阶段或一次完整终态，调用方不等待推理。
/// @param args 先前收到的 jobId，外部调用可跨多次 HTTP 请求使用。
/// @return 运行态含当前阶段，终态含成功产物或诊断。过期 ID 返回工具错误。
/// @note 状态读取从账簿取值，不等待工作进程或重做文件校验。
Editor::ProjectMediaResult readStemAutomation(const Json& args)
{
    const auto             id = stringField(args, "jobId");
    const std::scoped_lock lock(taskBook.m_mutex);
    const auto             task =
        std::ranges::find_if(taskBook.m_recent, [id](const auto& candidate) {
            return id == candidate->m_id;
        });
    if ( task == taskBook.m_recent.end() )
        return errorResult("Unknown or expired separation jobId.");
    // 先复制已结算的值。只有忙碌时才读取阶段与停止源，两者都不承担 PCM 的发布。
    auto value = (*task)->m_result;
    if ( value.is_null() ) {
        value = { { "state",
                    (*task)->m_progress->stop.stop_requested() ? "cancelling"
                                                               : "running" },
                  { "phase",
                    phaseName((*task)->m_progress->stage.load(
                        std::memory_order_relaxed)) } };
    }
    // 请求 ID 已与账簿逐项精确匹配，只回显其公开值。
    // 终态重复查询返回同一结果，状态轮询不会消费或重启作业。
    value["jobId"] = id;
    return { std::move(value), {} };
}

/// @brief 退出前拒绝稍后才获得线程的请求，并取消尚未完成的任务。
/// @details 与主循环退出顺序一致，先禁止新请求，再向仍持有模态的任务发送停止。
/// @warning 不在锁内等待文件线程，进程回收由现有后台完成。
void stopStemAutomation()
{
    const std::scoped_lock lock(taskBook.m_mutex);
    // 可能有尚未进入 start 的 Lua 文件任务，退出位也必须覆盖这段窗口。
    taskBook.m_stopping = true;
    // 终态任务的 PCM 已独立发布，退出不需要修改旧结果或发出二次取消。
    // 仍在执行时仅写停止令牌，不在这里回收文件或进程。
    for ( const auto& task : taskBook.m_recent )
        if ( task->m_result.is_null() ) task->m_progress->stop.request_stop();
}
}  // namespace MMM::UI
#endif
