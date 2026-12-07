#include "StemSeparationJob.h"
#include "StemModelCatalog.h"

#ifndef __ANDROID__
#    include "StemSeparationWorker.h"
#    include "audio/StemPlaybackStorage.h"
#    include "config/AppPaths.h"
#    include "config/StagedFile.h"
#    include "config/Utf8Path.h"
#    include "ui/utils/UIWidgetUtils.h"

#    include <SDL3/SDL_error.h>
#    include <SDL3/SDL_process.h>
#    include <SDL3/SDL_properties.h>
#    include <SDL3/SDL_timer.h>
#    include <imgui.h>
#    include <implot.h>
#    include <nlohmann/json.hpp>

#    include <algorithm>
#    include <array>
#    include <chrono>
#    include <cmath>
#    include <filesystem>
#    include <fstream>
#    include <limits>
#    include <memory>
#    include <string_view>
#    include <system_error>
#    include <utility>

namespace MMM::UI
{
namespace
{
/// @brief 检查与分离进程一致的输出名，禁止目录分隔和空输出。
/// @param name 包内模型标识、后端输出名或发布声部 ID。
/// @return 限长的 ASCII 标识才返回 true。
/// @details Python 与 C++ 用同一约束，保证声部在两边可无歧义定位。
/// @details 标识会用于路径组件和进程之间的清单，无需为本地化显示放宽字符集。
bool validStemName(std::string_view name)
{
    // 验证首字符之前先检查长度，后端不接收空的目标名。
    if ( name.empty() || name.size() > 48 || name[0] < 'a' || name[0] > 'z' ) {
        return false;
    }
    // 产物名称独立于模型权重文件名，以稳定的 ASCII 标识转交给试听。
    for ( char ch : name ) {
        if ( (ch < 'a' || ch > 'z') && (ch < '0' || ch > '9') && ch != '_' ) {
            return false;
        }
    }
    return true;
}
}  // namespace

/// @brief 从配置目录恢复用户选定的解释器、后端与设备。
/// @details 配置缺失、旧格式或字段类型错误时保留可用默认值。
/// @return 解释器、后端地址及设备偏好组成的快照。
/// @warning 首次打开工具时读取一次，普通渲染帧不得访问该文件。
StemSeparationEnvironment loadStemSeparationEnvironment()
{
    StemSeparationEnvironment environment;
    // 只从本机配置读取可执行路径，外部模型包仅提供模型和权重。
    std::ifstream stream(Config::AppPaths::configRootPath() /
                         "stem-separation.json");
    auto          value = nlohmann::json::parse(stream, nullptr, false);
    // 启动或旧版配置迁移期间文件可能尚未建立，UI 仍可打开并导入已有声部。
    if ( !value.is_object() ) return environment;
    // 解释器路径不接受空值，否则选择器取消会清掉可用的默认环境。
    if ( value.contains("python") && value["python"].is_string() &&
         !value["python"].get_ref<const std::string&>().empty() ) {
        environment.python = value["python"].get<std::string>();
    }
    // 后端允许为空，空值对应等待用户选择实际的推理入口。
    if ( value.contains("backend") && value["backend"].is_string() ) {
        environment.backend = value["backend"].get<std::string>();
    }
    // 不把数字或字符串设备标识隐式解释为布尔值。
    if ( value.contains("cpu") && value["cpu"].is_boolean() ) {
        environment.cpu = value["cpu"].get<bool>();
    }
    return environment;
}

/// @brief 使用项目暂存文件发布完整配置，避免关闭中途留下半份 JSON。
/// @param environment 已由本机用户确认的运行入口及偏好。
/// @return 提交到最终配置文件成功时返回 true。
/// @warning 仅在有实际交互修改时调用，会创建文件并原子重命名。
bool saveStemSeparationEnvironment(const StemSeparationEnvironment& environment)
{
    // 首次使用时也支持尚未存在的用户配置目录。
    if ( !Config::AppPaths::ensureConfigRootPath() ) return false;
    Config::StagedOutputFile file(Config::AppPaths::configRootPath() /
                                  "stem-separation.json");
    // 简单字符串可包含空格或非 ASCII 路径，由 JSON 序列化统一处理。
    file.stream() << nlohmann::json{
        { "python", environment.python }, { "backend", environment.backend },
        { "cpu", environment.cpu },
    }.dump(2);
    // 即使保存失败，旧配置文件仍可用于下次启动。
    return file.commit();
}

/// @brief 读取版本化模型包并冻结配置，避免选择后重新解析外部路径。
/// @param path 用户在文件选择器中选定的 UTF-8 本地路径。
/// @return 可供 GUI 预览与作业共用的文件快照，或可展示的错误原因。
/// @details 模型包只提供模型及权重参数，外部 Python 路径由本机设置提供。
/// 所有声部在投递之前逐项校验，部分可用的结果不会混入列表。
/// @warning 低频文件读取；要求包较小，绝不读取权重内容或启动模型。
std::expected<StemSeparationModel, std::string> readStemSeparationModel(
    const std::string& path)
{
    std::error_code error;
    const auto      configPath =
        std::filesystem::absolute(Config::utf8ToPath(path), error);
    // 限制只读描述文件的大小，防止误选推理权重时阻塞解析大文件。
    if ( error || std::filesystem::file_size(configPath, error) > 65536 ||
         error ) {
        return std::unexpected("无法读取模型包，或文件超过 64 KiB。");
    }
    // 文本流只借用描述文件。模型启动时使用独立快照，原文件可从目录移除。
    std::ifstream stream(configPath);
    // 模型包来自外部文件，语法错误作为普通校验结果返回。
    auto plan = nlohmann::ordered_json::parse(stream, nullptr, false);
    if ( !plan.is_object() || !plan.contains("version") ||
         plan["version"] != 1 || !plan.contains("tracks") ||
         !plan["tracks"].is_object() || plan["tracks"].empty() ) {
        return std::unexpected("模型包须声明 version 1 和非空 tracks。");
    }

    // 保持有序 JSON 中的通道顺序，结果文件读取时直接复用。
    StemSeparationModel model;
    model.name = Config::pathToUtf8(configPath.stem());
    // 每个 route 都能指向独立模型。重复引用相同权重的去重由工作进程完成。
    for ( auto& [name, route] : plan["tracks"].items() ) {
        // 与工作进程共用版本和字段。先校验信息，再展示可用声部。
        if ( !validStemName(name) || !route.is_object() ||
             !route.contains("model") || !route["model"].is_string() ||
             !validStemName(route["model"].get_ref<const std::string&>()) ||
             !route.contains("target") || !route["target"].is_string() ||
             !validStemName(route["target"].get_ref<const std::string&>()) ) {
            return std::unexpected("模型包含无效声部或模型标识。");
        }
        // 只接受用于推理的两类文件，描述文件不声明 Python 或后端命令。
        for ( const auto* field : { "config", "weights" } ) {
            if ( !route.contains(field) || !route[field].is_string() ) {
                return std::unexpected("声部缺少模型配置或权重。");
            }
            // 原路径相对模型包解析。工作进程收到绝对路径，可在独立目录运行。
            const auto local =
                configPath.parent_path() /
                Config::utf8ToPath(route[field].get_ref<const std::string&>());
            // 不接受不存在的路径和目录。完整权重加载由推理后端执行。
            if ( !std::filesystem::is_regular_file(local, error) || error ) {
                return std::unexpected("找不到模型配置或权重。");
            }
            // 保留绝对路径供 JSON 跨进程传输，不将路径解释为命令或工具参数。
            route[field] = Config::pathToUtf8(local);
        }
        model.stems.push_back(name);
    }
    // 保留冻结快照，避免点击分离时重新读取发生变化的描述文件。
    model.plan = plan.dump();
    // 描述路径相同但路由参数发生变化时生成另一套缓存身份。
    model.cacheKey = Audio::makeStemCacheModelKey(
        Config::pathToUtf8(configPath.lexically_normal()) + "\n" + model.plan);
    return model;
}

namespace
{
/// @brief 保证任意时刻最多有一个手动或外部作业占用主窗口。
/// @warning 提交线程争抢，UI 关闭弹窗后释放；用 acquire/release
/// 串联先后两项作业。
std::atomic_flag progressOccupied;
/// @brief 将非 UI 线程提交的单个作业交给帧末主视口。
/// @warning 提交者只在登记时写，UI 只在观察到 pending 后尝试锁。
std::mutex pendingProgressMutex;
/// @brief 受 pendingProgressMutex 保护的待显示对象。
std::shared_ptr<StemSeparationProgress> pendingProgress;
/// @brief 低频边沿通知，空闲帧无需进入互斥区。
/// @warning 提交线程 release 发布，UI acquire 观察是否有待移交的作业。
std::atomic<bool> progressPending{ false };
/// @brief 主窗口独占当前模态的显示引用，工作线程只修改对象中的进度。
std::shared_ptr<StemSeparationProgress> activeProgress;

/// @brief 仅 UI 线程持有的分离资源历史，限制到最近一分钟。
struct StemResourceHistory {
    /// @brief 样本时间，以作业启动为零点。
    std::array<double, 60> m_time{};
    /// @brief CPU、物理内存和 GPU 曲线共享同一组采样时间。
    std::array<std::array<double, 60>, 3> m_values{};
    /// @brief 数组中已填入的有效位置数。
    int m_size = 0;
    /// @brief 当前作业的 UI 时钟起点。
    double m_startedAt = 0.0;
    /// @brief 下次检查采样槽的任务内时间，高帧率时不重复尝试互斥。
    double m_nextRead = 0.0;

    /// @brief 插入整机资源新样本，满时只淘汰最早的一项。
    /// @warning UI 热路径，只有收到约每秒一次的新样本时才移动固定长度数组。
    void append(double elapsed, const StemResourceSample& sample)
    {
        if ( m_size == static_cast<int>(m_time.size()) ) {
            // 保持样本时间与三条曲线按同一顺序移动，供 ImPlot 连续读取。
            std::shift_left(m_time.begin(), m_time.end(), 1);
            for ( auto& series : m_values )
                std::shift_left(series.begin(), series.end(), 1);
            --m_size;
        }
        m_time[m_size] = elapsed;
        const std::array values{ sample.cpu, sample.memory, sample.gpu };
        for ( std::size_t i = 0; i < values.size(); ++i ) {
            // 读不到计数器时断开曲线，零仍表示测量有效但设备空闲。
            m_values[i][m_size] =
                values[i] >= 0.0F ? values[i]
                                  : std::numeric_limits<double>::quiet_NaN();
        }
        ++m_size;
    }
};

/// @brief 通过独立的绘图历史保留后台最新值被消费前的走势。
StemResourceHistory resourceHistory;

/// @brief 在分离模态内绘制当前作业的整机资源曲线。
/// @warning UI 热路径。只尝试取锁，后台更新占用值时仍可绘制旧历史。
void renderResourceHistory(StemSeparationProgress& job, float dpiScale)
{
    // 图形上下文随界面启动和销毁，后台采样无须访问该上下文。
    if ( !ImPlot::GetCurrentContext() ) return;
    // UI 时钟确定横轴位置；后台采样节流使用单调时钟。
    const double elapsed = ImGui::GetTime() - resourceHistory.m_startedAt;
    // 共享槽只存最新值，窗体暂停绘制时后台不会积压待绘制队列。
    std::optional<StemResourceSample> sample;
    if ( elapsed >= resourceHistory.m_nextRead ) {
        // 后台每秒更新一次，界面最多每四分之一秒尝试读取。
        resourceHistory.m_nextRead = elapsed + 0.25;
        std::unique_lock lock(job.resourceMutex, std::try_to_lock);
        // 移出单个采样槽后立即释放互斥，绘图时后台可继续发布数据。
        if ( lock.owns_lock() ) sample = std::exchange(job.pendingResource, {});
    }
    // 消费后槽值清空，帧率高于采样率时不会重复写同一点。
    if ( sample ) resourceHistory.append(elapsed, *sample);
    const int count = resourceHistory.m_size;
    ImGui::TextUnformatted("整机资源占用（含其他进程）");
    // 首次采样和缺少 GPU 计数器分开提示，CPU 与内存仍可继续绘制。
    if ( !count ) {
        ImGui::TextUnformatted("正在采集资源数据…");
    } else if ( !std::isfinite(resourceHistory.m_values[2][count - 1]) ) {
        ImGui::TextUnformatted("GPU 占用不可用");
    }
    // 进度模态不需要图表获取滚轮或鼠标拖动，取消按钮维持原有交互。
    if ( !ImPlot::BeginPlot("##StemResources",
                            ImVec2(420.0F * dpiScale, 180.0F * dpiScale),
                            ImPlotFlags_NoInputs | ImPlotFlags_NoMenus) )
        return;
    // 纵轴固定为百分比，负载变化不因自动缩放而被夸大。
    ImPlot::SetupAxes("时间（秒）", "占用（%）");
    // 开始时保留十秒刻度，随后按当前任务时钟滚动。
    const double right = std::max(10.0, elapsed);
    ImPlot::SetupAxesLimits(
        std::max(0.0, right - 60.0), right, 0.0, 100.0, ImPlotCond_Always);
    // 三个序列同轴比较；硬件峰值序列仅在有计数时出现。
    constexpr std::array labels{ "CPU", "内存", "GPU（最高占用）" };
    // 各列使用同一横轴；无数据的一列不占用图例空间。
    for ( std::size_t i = 0; i < labels.size(); ++i ) {
        const auto& values = resourceHistory.m_values[i];
        if ( std::any_of(values.begin(),
                         values.begin() + count,
                         [](double value) { return std::isfinite(value); }) )
            ImPlot::PlotLine(
                labels[i], resourceHistory.m_time.data(), values.data(), count);
    }
    ImPlot::EndPlot();
}
}  // namespace

/// @brief 读取 Python 已发布的阶段。该文件也用于验证无控制台进程成功退出。
/// @param path 当前声部作业独占的阶段文件。
/// @return 最新 ASCII 阶段名；文件尚未写入时返回空字符串。
/// @warning 仅从文件线程读取；写入中的空行由下一次轮询自然补齐。
std::string readStemWorkerProgress(const std::filesystem::path& path)
{
    // 阶段文件和产物不共用打开句柄，读取不会影响后续目录清理。
    std::ifstream input(path);
    std::string   stage;
    // 文件不存在或暂时不能打开时只略过状态样本，不延迟启动。
    // 调用者只识别固定词；读到半行也不会推进进度或确认成功。
    std::getline(input, stage);
    return stage;
}

/// @brief 启动可等待的声部作业进程。Windows 的后台标志会设置 CREATE_NO_WINDOW。
/// @param args SDL 使用的 UTF-8 参数数组，以空指针结束。
/// @return 由调用者销毁的 SDL 进程对象，创建失败时为空。
/// @details SDL 对后台进程忽略退出码，因此调用者必须核验 Python 的完成标记。
/// 系统仍保留可等待的进程句柄，取消和回收继续沿用统一的后台等待逻辑。
SDL_Process* startStemWorker(const char* const* args)
{
#    ifdef _WIN32
    // Windows GUI 程序没有继承的控制台，普通 console 子程序会额外创建窗口。
    // 与隐藏启动相关的选项限于 Windows，避免 POSIX 分离进程改变原有生命周期。
    const auto properties = SDL_CreateProperties();
    if ( !properties ) return nullptr;
    // SDL 以 void* 属性借用 argv，仅在启动调用内读取参数。
    // 任一属性失败都停止启动，不能意外退回会弹出控制台的默认参数。
    SDL_Process* result = nullptr;
    if ( SDL_SetPointerProperty(
             properties,
             SDL_PROP_PROCESS_CREATE_ARGS_POINTER,
             const_cast<void*>(static_cast<const void*>(args))) &&
         SDL_SetBooleanProperty(
             properties, SDL_PROP_PROCESS_CREATE_BACKGROUND_BOOLEAN, true) ) {
        result = SDL_CreateProcessWithProperties(properties);
    }
    // 启动参数和属性无需等进程结束，存活状态由返回句柄管理。
    SDL_DestroyProperties(properties);
    return result;
#    else
    // POSIX 不分离进程组，保留已有的输出与退出状态。
    return SDL_CreateProcess(args, false);
#    endif
}

/// @brief 创建独立任务状态，前一个任务收尾后才接收下一份请求。
/// @return 当前任务尚未结束时返回空，避免其他作业抢占已有模态。
/// @warning 提交线程可以是 UI、MCP 或 Lua 文件任务；不访问 ImGui 上下文。
std::shared_ptr<StemSeparationProgress> beginStemSeparationProgress(
    StemJobKind kind)
{
    // 预留只做一次原子操作。竞争者不会进入互斥区，也不会影响已有取消令牌。
    if ( progressOccupied.test_and_set(std::memory_order_acquire) ) return {};
    // 手工提交来自图形线程，外部可来自另一线程，两者使用同一个待接管槽。
    auto progress = std::make_shared<StemSeparationProgress>(kind);
    // 只有取得全局资格的提交者能写待办槽，渲染器在帧末接管显示。
    const std::scoped_lock lock(pendingProgressMutex);
    pendingProgress = progress;
    progressPending.store(true, std::memory_order_release);
    return progress;
}

/// @brief 主视口内显示阶段和取消动作，任务真正结束时关闭。
/// @param dpiScale 主视口的内容缩放，保持进度条宽度与编辑器一致。
/// @details 进度条动画只表示当前阶段还有工作。跨阶段顺序由后台事件驱动，
/// 模型的时长与解码或保存时长可以相差悬殊。
/// @warning UI 热路径；读取阶段、停止源和限频资源样本，不访问外部进程。
void renderStemSeparationProgress(float dpiScale)
{
    // 进度条的常态渲染只借用当前对象，排队的引用从提交线程单向移动至 UI。
    // 允许错过一帧，避免等待外部工具线程归还互斥区。
    if ( !activeProgress && progressPending.load(std::memory_order_acquire) ) {
        // 提交尚未释放锁时下一帧再显示。空闲帧和稳定显示期间不检查该锁。
        const std::unique_lock lock(pendingProgressMutex, std::try_to_lock);
        if ( lock.owns_lock() ) {
            activeProgress = std::move(pendingProgress);
            progressPending.store(false, std::memory_order_relaxed);
            // 新作业的采样从空历史开始，部署转入分离时也只显示本次数据。
            resourceHistory.m_size      = 0;
            resourceHistory.m_startedAt = ImGui::GetTime();
            resourceHistory.m_nextRead  = 0.0;
        }
    }
    auto* job = activeProgress.get();
    if ( !job ) return;
    const auto stage = job->stage.load(std::memory_order_relaxed);
    // 阶段与类别只读取一次。同一外部作业可在一个模态内从部署切换到分离。
    // PreparingDeployment 在自动部署前发布，模型已绑定时直接进入分离阶段。
    // 部署阶段范围与工序表对应，分离标签继续使用原先的枚举编号。
    const bool deploying = (stage >= StemSeparationStage::PreparingDeployment &&
                            stage <= StemSeparationStage::Registering) ||
                           (stage == StemSeparationStage::Preparing &&
                            job->kind == StemJobKind::Deployment);
    const char* title = deploying ? "模型部署进度###MainStemSeparationProgress"
                                  : "声部分离进度###MainStemSeparationProgress";
    const bool  finished = stage == StemSeparationStage::Finished;
    // 立即失败或投递被拒绝的作业可能在初次绘制前已经结束。
    // 完成状态只负责关闭现有弹窗，不为极短的作业额外闪出一个原生窗口。
    // 新作业从帧末全局入口打开，即使它的配置面板被关闭也能继续观察和取消。
    // 部署转入分离时仍使用同一 ImGui ID，在交界处不解锁主窗口。
    // 用户的取消信号由原作业继续持有，阶段切换不会分配新令牌。
    if ( !finished && !ImGui::IsPopupOpen(title) ) ImGui::OpenPopup(title);
    // 在主视口居中，独立的停靠控制器不会成为进度框的平台窗口。
    // 定位按主视口坐标请求，跨显示器停靠时不使用控制器的 DPI 坐标。
    const auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5F, 0.5F));
    if ( ImGui::BeginPopupModal(title,
                                nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize |
                                    ImGuiWindowFlags_NoSavedSettings) ) {
        // ImGui 需要在 BeginPopupModal 的同一作用域关闭弹窗，再归还全局引用。
        if ( finished ) {
            ImGui::CloseCurrentPopup();
        } else {
            // 阶段编号对应实际完成边界；模型未提供分块数时不猜测总百分比。
            // 这些标签描述实际工序，较快工序被跳过时不会读取过时的百分比。
            constexpr std::array separationLabels{
                "准备任务",       "转换主音轨", "运行分离模型",
                "校验并整理声部", "解码分轨",   "保存分离结果",
            };
            // 步骤来自安装器发布的工序边界，各步骤耗时无需预先估计。
            constexpr std::array deploymentLabels{ "准备部署",
                                                   "创建独立环境",
                                                   "安装依赖",
                                                   "下载并校验权重",
                                                   "登记模型" };
            const bool           cancelling = job->stop.stop_requested();
            if ( deploying ) {
                // 部署和分离共享准备状态，之后按各自的工序编号。
                // 工序编号与弹窗文案一一对应，后台可以跨过瞬时阶段。
                const auto current =
                    (stage == StemSeparationStage::Preparing ||
                     stage == StemSeparationStage::PreparingDeployment)
                        ? 0U
                        : static_cast<unsigned>(stage) -
                              static_cast<unsigned>(
                                  StemSeparationStage::CreatingEnvironment) +
                              1U;
                ImGui::Text("%u/%zu  %s",
                            current + 1U,
                            deploymentLabels.size(),
                            deploymentLabels[current]);
            } else {
                // 分离编号从准备到保存按枚举顺序递进，完成状态在外层关闭窗口。
                const auto current = static_cast<std::size_t>(stage);
                ImGui::Text("%zu/%zu  %s",
                            current + 1,
                            separationLabels.size(),
                            separationLabels[current]);
            }
            // ImGui 的负进度触发动画，避免把处理阶段比例误报成剩余时间。
            const auto indicator = -static_cast<float>(ImGui::GetTime()) - 1.0F;
            ImGui::ProgressBar(
                indicator,
                ImVec2((deploying ? 360.0F : 420.0F) * dpiScale, 0.0F),
                cancelling ? "正在取消…" : "");
            // 资源记录仅服务推理观察，部署模态专注环境和权重进度。
            if ( !deploying ) renderResourceHistory(*job, dpiScale);
            // 发出停止请求后仍保持模态，等进程回收完毕才归还编辑器输入。
            ImGui::BeginDisabled(cancelling);
            if ( FeedbackButton(deploying ? "取消部署" : "取消分离") )
                activeProgress->stop.request_stop();
            ImGui::EndDisabled();
        }
        ImGui::EndPopup();
    }
    // 已完成的结果仍可在控制器的 future 中读取，释放本指针不影响其结果。
    // 后台的最终阶段在本次读取后发生时，下帧会关闭并释放模态。
    if ( finished ) {
        activeProgress.reset();
        // 只有在实际关闭模态后才允许下一项任务预留同一窗口。
        progressOccupied.clear(std::memory_order_release);
    }
}

/// @brief 生成当前作业的参数，等待推理结束再打开完整声部。
/// @param model 已从描述文件解析出的模型配置与全部目标声部。
/// @param source 同一个作业内各权重共用的原曲文件路径。
/// @param interpreter 含有推理依赖的 Python 解释器。
/// @param backend 用户本机安装的 MSST 入口。
/// @param cpu 允许在无 GPU 的环境强制使用 CPU。
/// @param decodePool 与本文件任务分离的解码池，避免后台线程等待自身。
/// @param progress 与主窗口共享阶段及取消状态，取消由后台转发给 Python。
/// @param useStems 任务开始时的播放模式，用于首次写入新分离结果。
/// @return 完全驻留且源帧对齐的试听目录，或错误原因。
/// @warning 仅后台文件池可调用。可能等待模型推理、转换及音频解码。
std::expected<Audio::StemPlaybackMix, std::string> runStemSeparation(
    const StemSeparationModel& model, const std::string& source,
    const std::string& interpreter, const std::string& backend, bool cpu,
    ice::ThreadPool& decodePool, StemSeparationProgress& progress,
    bool useStems)
{
    // 此令牌同时覆盖等待外部进程、解码和保存，关闭工程也走这个退出路径。
    const auto stop = progress.stop.get_token();
    // 进程已退出时不再写取消文件，临时根会统一清理。
    if ( stop.stop_requested() ) return std::unexpected("已取消分离。");
    const auto identity = Audio::readStemSourceIdentity(source);
    if ( !identity ) return std::unexpected("无法读取原音频文件。");
    std::error_code error;
    // 临时区独立于工程，退出时清理也不会访问原曲所在目录。
    const auto temp = std::filesystem::temp_directory_path(error);
    if ( error ) return std::unexpected("无法获取分离临时目录。");
    // 路径由项目的独占工作目录 helper 创建，并在解码后统一回收。
    Config::ScopedTemporaryDirectory work(temp, "mmm-stems");
    if ( work.path().empty() ) {
        return std::unexpected("无法创建分离临时目录。");
    }
    const auto& path = work.path();
    // 计划通过普通 UTF-8 文件传递，量大时也不受系统命令行长度限制。
    const auto planPath = path / "model.json";
    {
        std::ofstream stream(planPath);
        stream << model.plan;
        // 进程看到的计划必须已关闭，尤其不能让 Windows 句柄影响共享读取。
        stream.close();
        if ( !stream ) return std::unexpected("无法写入分离任务配置。");
    }

    const auto plan = Config::pathToUtf8(planPath);
    // 输出目录留给工作进程创建。成功发布前该路径不会暴露有效声部。
    const auto output    = path / "output";
    const auto outputArg = Config::pathToUtf8(output);
    // 每个任务只观察自己的取消文件，并与模型产物一起清理。
    const auto cancelPath = path / "cancel";
    const auto cancelArg  = Config::pathToUtf8(cancelPath);
    // 阶段文件与完成标记共用一个协议，由后台读取，主线程不访问磁盘。
    // 目录每次启动时独占生成，旧任务的完成标记不能被新进程继承。
    const auto progressPath = path / "progress";
    const auto progressArg  = Config::pathToUtf8(progressPath);
    // Python 入口随二进制嵌入。通过 argv 交接空格、Unicode 与文件路径。
    // SDL 负责桌面平台进程启动，模型包无法注入命令行选项。
    // Python -c 只执行内置脚本；参数数组以空指针结束。
    // 可选 CPU 标志位于尾部，关闭时该位置即参数数组终止符。
    const char* args[]{ interpreter.c_str(),
                        "-c",
                        STEM_SEPARATION_WORKER,
                        source.c_str(),
                        plan.c_str(),
                        outputArg.c_str(),
                        "--backend",
                        backend.c_str(),
                        "--convert-input",
                        "--cancel-file",
                        cancelArg.c_str(),
                        "--progress-file",
                        progressArg.c_str(),
                        cpu ? "--cpu" : nullptr,
                        nullptr };
    // 设备回调与 UI 都不持有进程对象。它的生命周期限定在这份文件任务中。
    std::unique_ptr<SDL_Process, decltype(&SDL_DestroyProcess)> process(
        startStemWorker(args), SDL_DestroyProcess);
    // 创建失败没有可消费的结果，不进入后续解码。
    if ( !process ) {
        return std::unexpected("无法启动模型解释器：" +
                               std::string(SDL_GetError()));
    }
    // 后台文件任务可阻塞；UI 通过 future 就绪状态消费结果。
    // 这里仅在后台线程等待进程句柄。音频队列继续回调，旧组可继续试听。
    // 进程退出后才交回临时目录所有权，避免外部写入与清理相互竞争。
    int result = 0;
    // 从等待线程写标记，UI 线程只发布 stop_token，控制动作不做磁盘 I/O。
    bool cancellationSent = false;
    // 计数器在文件线程初始化和读取；100 ms 循环用于取消和阶段标记，
    // 资源统计只以一秒为间隔发布，避免和推理争抢系统计数器。
    // GPU 的计数器初始化在后台执行，驱动缺失不会中断正在运行的模型。
    StemResourceSampler sampler;
    auto                nextSample = std::chrono::steady_clock::now();
    while ( !SDL_WaitProcess(process.get(), false, &result) ) {
        const auto now = std::chrono::steady_clock::now();
        // 从实际采样时间安排下一次，休眠恢复或驱动延迟后不补采。
        if ( now >= nextSample ) {
            const auto sample = sampler.sample();
            // 系统调用完成才获得槽锁，渲染侧只可能遇到轻量赋值。
            std::scoped_lock lock(progress.resourceMutex);
            progress.pendingResource = sample;
            nextSample               = now + std::chrono::seconds(1);
        }
        if ( stop.stop_requested() && !cancellationSent ) {
            // 让 Python 回收它启动的模型进程，再等待退出。直接杀 Python
            // 会绕过工作目录的析构，并可能留下仍在推理的子进程。
            std::ofstream cancelled(cancelPath);
            cancelled.close();
            // 如果写入失败，不把未送达的通知当成后端已经开始退出。
            cancellationSent = static_cast<bool>(cancelled);
        }
        // Python 的阶段单调推进。偶发读到空文件时保留已知阶段。
        // 轮询可能跨过很短的阶段。界面按最新观测展示，不能为补帧延误结果。
        // 阶段文字与采样独立，以较快频率响应外部工作切换。
        const auto stage = readStemWorkerProgress(progressPath);
        if ( stage == "convert" )
            progress.stage.store(StemSeparationStage::Converting,
                                 std::memory_order_relaxed);
        else if ( stage == "infer" )
            progress.stage.store(StemSeparationStage::Inferring,
                                 std::memory_order_relaxed);
        else if ( stage == "validate" )
            progress.stage.store(StemSeparationStage::Validating,
                                 std::memory_order_relaxed);
        // 只在文件工作线程观察外部进程，UI 渲染和播放不等待该周期。
        SDL_Delay(100);
    }
    if ( stop.stop_requested() ) return std::unexpected("已取消分离。");
    // 取消请求在退出状态解读前优先处理，避免向作者报告推理故障。
    // Windows 无窗口进程不能用 SDL 退出码判定成功。此标记只在 Python
    // 完成全部校验及临时目录收尾后发布，崩溃或失败均不会误当作成功。
    // POSIX 仍会核对真实退出状态，成功标记本身不覆盖退出失败。
    if ( result != 0 || readStemWorkerProgress(progressPath) != "complete" ) {
        return std::unexpected(
            "分离进程失败。请检查所选 Python、MSST 和 FFmpeg。");
    }
    // Python 完成标记只确认外部工序，编辑器还必须完成解码和持久化。
    // 只读声明的产物，不扫描后端目录或猜测额外可用轨道。
    std::vector<std::string> tracks;
    // 只准备所请求的声部数，避免把后端生成的其他音频占进播放缓存。
    tracks.reserve(model.stems.size());
    // 各声部共用已校验的源零点，按预览顺序建立试听目录。
    for ( const auto& stem : model.stems ) {
        tracks.push_back(Config::pathToUtf8(output / (stem + ".wav")));
    }
    // PCM 完全驻留后才收回临时磁盘，播放和区间取样不会访问临时文件。
    // loadAlignedFiles 完成全量解码，允许随后释放任务工作区。
    // 单轨解码失败时整组仍不发布，旧试听节点由 UI 保留。
    // 播放器从已解码音频构建采样索引，完成前仍然保留前一次有效混音。
    progress.stage.store(StemSeparationStage::Decoding,
                         std::memory_order_relaxed);
    auto audition = Audio::StemAudition::loadAlignedFiles(tracks, decodePool);
    if ( !audition ) return std::unexpected("无法解码分离产物。");
    if ( stop.stop_requested() ) return std::unexpected("已取消分离。");
    if ( Audio::readStemSourceIdentity(source) != identity )
        return std::unexpected("分离期间原音频已变更。");

    // 保存解码通过的完整一代。提交失败仍可使用内存结果，但不会替换旧清单。
    Audio::StemPlaybackMix mix{
        .catalog =
            std::make_shared<const Audio::StemAudition>(std::move(*audition)),
        .gains          = std::vector<float>(tracks.size(), 1.0F),
        .enabled        = std::vector<bool>(tracks.size(), true),
        .useStems       = useStems,
        .cacheModelKey  = model.cacheKey,
        .cacheModelName = model.name,
    };
    // 最后阶段覆盖磁盘缓存和播放入口发布；两者完成后才能移除取消控件。
    progress.stage.store(StemSeparationStage::Saving,
                         std::memory_order_relaxed);
    mix.settingsPath =
        Audio::storeStemPlaybackResult(*identity, tracks, mix, stop);
    if ( mix.settingsPath.empty() && stop.stop_requested() )
        return std::unexpected("已取消分离。");
    Audio::attachStemPlaybackBranches(mix, decodePool);
    return mix;
}
/// @brief 复用手动与外部分离对模型、源缓存和播放发布的事务边界。
/// @details 文件事务在模型文件锁内完成。获取源锁失败时不等待其他分离或删除。
/// @warning 仅文件池调用，解码池单独执行 PCM 准备。
std::expected<bool, std::string> separateAndPublishStems(
    const StemSeparationModel& model, const std::string& source,
    const StemSeparationEnvironment& environment, ice::ThreadPool& decodePool,
    StemSeparationProgress& progress, Audio::StemPlaybackSource& playback)
{
    // 保持模型文件在推理与发布期间可用。模型目录删除会看到同一锁，竞争立即失败。
    const auto modelLock = tryLockStemModelFiles();
    if ( !modelLock ) return std::unexpected("正在卸载模型，请稍后分离。");
    // 缓存清理与同源发布序列化。推理失败或取消不会替换内存中的调音台。
    const auto cacheLock = playback.tryLockCache();
    if ( !cacheLock ) return std::unexpected("此音轨已有分离或清理任务。");
    auto result = runStemSeparation(model,
                                    source,
                                    environment.python,
                                    environment.backend,
                                    environment.cpu,
                                    decodePool,
                                    progress,
                                    playback.mix()->useStems);
    // 推理失败的清单不能替换已有混音。只有完全解码的结果才进入发布阶段。
    if ( !result ) return std::unexpected(std::move(result.error()));
    // 磁盘已经提交时，迟到的取消不能让调音台和磁盘选择指向不同代次。
    // 持久化失败但仍可使用的内存结果，在发布之前继续响应取消。
    const bool stored = !result->settingsPath.empty();
    if ( !stored && progress.stop.stop_requested() )
        return std::unexpected("已取消分离。");
    // 推理期间的试听切换仍由用户选择。新声部只替换结果目录。
    result->useStems = playback.mix()->useStems;
    if ( !playback.publish(std::move(*result)) )
        return std::unexpected("无法准备分轨播放。");
    // 已发布的混音通过同源设置队列写出，保持推子编辑与保存顺序一致。
    playback.queueSettingsSave();
    return stored;
}
}  // namespace MMM::UI
#endif
