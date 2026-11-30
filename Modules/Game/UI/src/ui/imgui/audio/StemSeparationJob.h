#pragma once

#include "audio/StemAudition.h"

#include <atomic>
#include <expected>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace MMM::UI
{
/// @brief 外部分离模型包经检查后可展示的声部和已解析配置。
struct StemSeparationModel {
    /// @brief 模型包显示名，来自文件名。
    std::string name;
    /// @brief 发布名按固定顺序排列，可直接用于工作进程产物查找。
    std::vector<std::string> stems;
    /// @brief 已解析相对路径的原始模型包快照。
    std::string plan;
    /// @brief 模型描述与声部计划对应的稳定缓存键。
    std::string cacheKey;
};

/// @brief 用户选择的可复用模型运行环境。
/// @details 只有本机配置和原生选择器可以指定可执行入口。
struct StemSeparationEnvironment {
    /// @brief PATH 中的解释器，或模型虚拟环境的绝对路径。
#ifdef _WIN32
    std::string python = "python";
#else
    std::string python = "python3";
#endif
    /// @brief 用户从已安装的 MSST 环境选择的推理脚本。
    std::string backend;
    /// @brief 禁用加速设备，供 CPU 机器或对照测试使用。
    bool cpu = false;
};

/// @brief 加载本机运行设置，缺失时返回默认值。
/// @warning 低频文件操作。
StemSeparationEnvironment loadStemSeparationEnvironment();

/// @brief 原子保存本机会话可复用的运行设置。
/// @warning 低频文件操作。
bool saveStemSeparationEnvironment(
    const StemSeparationEnvironment& environment);

/// @brief 读取本地模型包并列出其中声明的输出，不启动推理。
/// @warning 用户选择文件后的低频路径。
std::expected<StemSeparationModel, std::string> readStemSeparationModel(
    const std::string& path);

/// @brief 作业的真实处理阶段。模型未报告分块进度时界面显示活动状态。
enum class StemSeparationStage {
    Preparing,
    Converting,
    Inferring,
    Validating,
    Decoding,
    Saving,
    Finished,
};

/// @brief 后台分离和主窗口进度区共享的作业状态。
struct StemSeparationProgress {
    /// @brief 当前处理阶段，任务返回时切到 Finished。
    /// @warning 跨线程。文件线程写、UI 每帧读；此信号不承担任何数据发布，
    /// 结果仍通过原 future 和播放状态发布，因此可以使用 relaxed。
    std::atomic<StemSeparationStage> stage{ StemSeparationStage::Preparing };
    /// @brief 用户请求取消后由工作线程结束进程，最终阶段仍由工作线程发布。
    std::stop_source stop;
};

/// @brief 预留主窗口唯一的分离模态框，已有任务时返回空。
/// @warning 只从点击事件调用；返回的所有权覆盖后台作业生命周期。
std::shared_ptr<StemSeparationProgress> beginStemSeparationProgress();

/// @brief 绘制主视口的分离模态框，独立于控制器是否停靠或可见。
/// @warning UI 每帧调用，只读共享阶段，不等待任务或访问磁盘。
void renderStemSeparationProgress(float dpiScale);

/// @brief 在外部环境内执行分离并将校验通过的结果读入试听目录。
/// @warning 阻塞调用，只能交给后台文件池。decodePool 必须为独立线程池。
std::expected<Audio::StemPlaybackMix, std::string> runStemSeparation(
    const StemSeparationModel& model, const std::string& source,
    const std::string& interpreter, const std::string& backend, bool cpu,
    ice::ThreadPool& decodePool, StemSeparationProgress& progress,
    bool useStems);
}  // namespace MMM::UI
