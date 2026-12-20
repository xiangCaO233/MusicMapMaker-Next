#include "GalleryTransferProgress.h"

#include "GalleryChartMetadata.h"
#include "ui/project/ProjectOpenProgressState.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>

namespace MMM::UI
{
/// @brief 为一个操作创建初始阶段，后台尚未准备文件也可立即展示。
/// @param stage 公开资产下载或本地发布的准备阶段。
/// @details 此时没有可靠的分母，不沿用上一次操作已经完成的文件数。
GalleryTransferProgress::GalleryTransferProgress(GalleryTransferStage stage)
{
    // 首帧的默认视图也必须切换到对应准备阶段，因此让版本从 1 开始。
    m_current.m_stage    = stage;
    m_current.m_revision = 1;
}

/// @brief 在准备阶段确定文件清单后启动已知范围的传输。
/// @param stage 上传或下载阶段。
/// @param files 本次实际处理项数，忽略的附件在调用前已剔除。
/// @param bytes 已知且未溢出的预计总量；为零时由文件数提供总进度。
/// @pre 一个进度对象只代表一个批次，不能用 start 复用旧批次的累计结果。
void GalleryTransferProgress::start(GalleryTransferStage stage,
                                    std::size_t files, std::uint64_t bytes)
{
    // 契约要求仅为新批次设置一次。阶段、总数和总量必须一并发布。
    const std::lock_guard lock(m_mutex);
    m_current.m_stage      = stage;
    m_current.m_fileCount  = files;
    m_current.m_totalBytes = bytes;
    ++m_current.m_revision;
}

/// @brief 将当前显示位置指向下一个待处理的资产。
/// @param name 公共相对名称，不从本地源文件推断标题。
/// @param bytes 本轮清单预计的长度，可被握手之后的可靠长度更新。
/// @pre 前一个文件已经确认并累计，不能同时处理两个传输。
void GalleryTransferProgress::beginFile(std::string name, std::uint64_t bytes)
{
    // 新文件标识与归零的进度同时替换，避免短暂把上一文件显示为已处理。
    const std::lock_guard lock(m_mutex);
    m_current.m_file      = std::move(name);
    m_current.m_fileBytes = 0;
    m_current.m_fileTotal = bytes;
    m_current.m_fileStage = Network::GalleryAssetTransferStage::Transferring;
    ++m_current.m_revision;
}

/// @brief 发布当前资产的最新确认偏移，数据量与阶段必须来自同一回调。
/// @param completed 未编码的有效字节数，不计额外协议开销。
/// @param total 网络层已判定合法的原始长度。
/// @param stage 当前是缓存检查、实际数据传输还是确认结果。
/// @note 并发读仅尝试接收最新值，跳过中间分块不影响最终进度准确性。
void GalleryTransferProgress::report(std::uint64_t completed,
                                     std::uint64_t total,
                                     Network::GalleryAssetTransferStage stage)
{
    const std::lock_guard lock(m_mutex);
    // 传输前文件仍可能变化。分片层确认的总量替代当前计划长度；
    // 若整批没有可信的计划总量，保持分母未知并继续展示逐文件进度。
    if ( m_current.m_totalBytes != 0 && m_current.m_fileTotal != total ) {
        // 只替换当前文件的预计长度；其他文件不因重新读到大小而重复累计。
        // 服务端清单声明的值可能很大，失去可靠分母时不传递绕回的字节数。
        const auto otherBytes = m_current.m_totalBytes - m_current.m_fileTotal;
        m_current.m_totalBytes =
            total <= std::numeric_limits<std::uint64_t>::max() - otherBytes
                ? otherBytes + total
                : 0;
    }
    m_current.m_fileBytes = completed;
    m_current.m_fileTotal = total;
    m_current.m_fileStage = stage;
    ++m_current.m_revision;
}

/// @brief 本地可选文件在等待前序文件传输时消失，缩减剩余计划。
/// @pre 已调用 beginFile，尚未向服务端发送当前文件的内容。
/// @note 不增加已完成数，避免进度把跳过的附件计为已上传。
void GalleryTransferProgress::skipMissingFile()
{
    const std::lock_guard lock(m_mutex);
    // 分母未知时继续使用文件数量，不从零扣减字节。
    if ( m_current.m_totalBytes >= m_current.m_fileTotal )
        m_current.m_totalBytes -= m_current.m_fileTotal;
    // 已确认的文件数不能倒退；同时清除上一个 beginFile 设置的名称，
    // 防止最后一个可选文件被跳过后仍在发表阶段显示该文件。
    if ( m_current.m_fileCount > m_current.m_completedFiles )
        --m_current.m_fileCount;
    m_current.m_fileTotal = 0;
    m_current.m_fileBytes = 0;
    m_current.m_file.clear();
    ++m_current.m_revision;
}

/// @brief 把当前文件移入已交付计数，不继续加上当前文件的位置。
/// @details 即使进度报告所有片已收齐，摘要或最终确认失败仍不能调用本函数。
/// @pre 单个本地目标已正式交付，或服务器已返回合法的完整资产引用。
/// @note 缓存命中是交付方式之一。单独统计便于说明没有重复下载。
/// @param chart 文件线程在加锁前已完成解析，锁内只移动摘要所有权。
void GalleryTransferProgress::finishFile(
    std::optional<GalleryChartMetadata> chart)
{
    const std::lock_guard lock(m_mutex);
    // 摘要与入口文件完成计数一起对 UI 可见。其余资产不覆盖尚未读取的摘要。
    if ( chart ) {
        m_pendingMetadata = std::move(chart);
        m_current.m_stage = GalleryTransferStage::Downloading;
    }
    // 回调只负责报告读取过程，累计已交付文件由事务调用者单独确认。
    ++m_current.m_completedFiles;
    m_current.m_completedBytes += m_current.m_fileTotal;
    // 将当前字节移入累计值时同时归零偏移，重绘不会看见双重计数。
    m_current.m_fileBytes = 0;
    m_current.m_fileTotal = 0;
    m_current.m_file.clear();
    if ( m_current.m_fileStage == Network::GalleryAssetTransferStage::Cached )
        ++m_current.m_cachedFiles;
    ++m_current.m_revision;
}

/// @brief 保留文件和字节统计，同时推进到下一项批次操作。
/// @param stage 发布请求、谱面解析等在分片完成之后仍有实际工作的阶段。
/// @return 一旦允许进入发表阶段，界面就不能再承诺取消未发表的草稿。
/// @note 解析谱面仍可放弃结果，只有向服务端提交才是不可撤回的边界。
bool GalleryTransferProgress::advanceTo(GalleryTransferStage stage)
{
    const std::lock_guard lock(m_mutex);
    // 在同一临界区裁决取消和发表，防止点击取消后帖子仍上线。
    if ( m_current.m_cancelling ) return false;
    m_current.m_stage = stage;
    ++m_current.m_revision;
    return true;
}

/// @brief 将取消信号传递到网络等待，不向传输层暴露 UI。
/// @note 每个文件都取自相同的源，文件切换期间也不会漏掉取消。
std::stop_token GalleryTransferProgress::stopToken() const
{
    return m_stop.get_token();
}

/// @brief 停止仍可撤销的传输，重复关闭窗口不会触发第二次唤醒。
void GalleryTransferProgress::cancel()
{
    {
        const std::lock_guard lock(m_mutex);
        // 渲染快照可能落后一帧，所以必须重新确认是否已进入最终发布请求。
        if ( m_current.m_stage == GalleryTransferStage::Publishing ||
             m_current.m_cancelling )
            return;
        // 在释放锁之前记录取消，避免网络唤醒与后台进入发表阶段之间有空隙。
        // 后续的进度通知只更新计数，不能清除这个标记。
        m_current.m_cancelling = true;
        ++m_current.m_revision;
    }
    // 取消回调可能唤醒后台等待器，不在进度锁内执行回调。
    m_stop.request_stop();
}

/// @brief 尽力复制后台状态，确保同一帧的计数、文件名和阶段相匹配。
/// @param snapshot UI 独占的跨帧缓存，目标版本与之前显示一致。
/// @warning 只有在真正刷新 UI 时调用，不会等待后台锁，也不执行文件访问。
void GalleryTransferProgress::read(GalleryTransferView&  snapshot,
                                   GalleryChartMetadata& metadata)
{
    // 入口位于热路径。正在发布新值时跳过本帧，不阻塞并且不清空已有状态。
    const std::unique_lock lock(m_mutex, std::try_to_lock);
    // 无新版本时不复制字符串。跨帧复用本机快照也避免依赖通知到达的顺序。
    if ( !lock || m_current.m_revision == snapshot.m_revision ) return;
    snapshot = m_current;
    // 快速缓存命中可能已跳过多个进度版本，摘要必须保留到首次成功读取。
    // 此时仍持有同一把短锁，后台不能同时修改待交付值或跨帧覆盖当前文件计数。
    if ( m_pendingMetadata ) {
        metadata = std::move(*m_pendingMetadata);
        m_pendingMetadata.reset();
    }
}

namespace
{
/// @brief 根据界面语言选择静态进度文案，不捕获线程状态。
/// @param zh 当前是否使用简体中文界面。
/// @param chinese 简体中文界面使用的静态文本。
/// @param english 其它界面语言的英文回退文本。
/// @return 调用处静态文本之一，不创建可被任务保存的临时文本。
const char* localized(bool zh, const char* chinese, const char* english)
{
    return zh ? chinese : english;
}

/// @brief 显示整批资源的阶段；传输完成之后还有发表或项目打开步骤。
/// @param stage 只由发布或下载流程推进的一致阶段。
/// @param zh 当前界面语言。
/// @note 完成字节数不用于推断阶段，服务端提交确认仍可能需要时间。
/// @return 进度区标题。新阶段添加时应和工作线程中的阶段转换同时修改。
const char* stageLabel(GalleryTransferStage stage, bool zh)
{
    using enum GalleryTransferStage;
    switch ( stage ) {
    case PreparingUpload:
        return localized(
            zh, "正在检查并准备发布文件…", "Preparing files to publish…");
    case Uploading:
        return localized(zh, "正在上传展览资产", "Uploading exhibition assets");
    case Publishing:
        return localized(zh, "正在发布展览…", "Publishing exhibition…");
    case PreparingDownload:
        return localized(
            zh, "正在准备展览资产清单…", "Preparing exhibition assets…");
    case Downloading:
        return localized(zh, "正在加载展览资产", "Loading exhibition assets");
    case VerifyingChart:
        return localized(zh, "正在解析谱面…", "Reading the chart…");
    }
    return "";
}

/// @brief 当缓存检查或最终校验耗时较长时，说明当前文件所处的阶段。
/// @param view 既有全局操作方向，也有当前文件的确认阶段。
/// @param zh 当前界面语言。
/// @details 下载的确认是本机摘要和文件校验；上传的确认可能等待远程存储。
/// 使用各自的文案允许用户区分分片已经结束后仍未交付文件的两类情况。
const char* fileStageLabel(const GalleryTransferView& view, bool zh)
{
    using enum Network::GalleryAssetTransferStage;
    switch ( view.m_fileStage ) {
    case CheckingCache:
        return localized(zh, "检查本机缓存", "Checking local cache");
    case Cached:
        return localized(zh, "已从本机缓存还原", "Restored from local cache");
    case Transferring:
        return view.m_stage == GalleryTransferStage::Uploading
                   ? localized(zh, "上传", "Uploading")
                   : localized(zh, "下载", "Downloading");
    case Finalizing:
        return view.m_stage == GalleryTransferStage::Uploading
                   ? localized(zh,
                               "等待服务端确认文件",
                               "Waiting for file confirmation")
                   : localized(zh, "校验下载结果", "Verifying the download");
    }
    return "";
}

/// @brief 将字节数转换为 MiB，仅用于进度行精简显示。
/// @param bytes 尚未进行 Base64 编码的实际资产体积。
/// @return 显示用体积，以二进制单位与本机资源缓存使用的单位对应。
/// @note 用户看到的格式四舍五入不会影响内部精确的文件字节偏移。
double mebibytes(std::uint64_t bytes)
{
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

/// @brief 仅在存在已知总量时展示百分比，否则按 ImGui 帧时间画等待动画。
/// @param fraction 范围在零到一之间的进度，或表示分母未知的负值。
/// @warning 渲染期间为当前进度直接提交一个控件，不等待后台。
void drawProgress(float fraction)
{
    // ImGui 用负数驱动不确定进度；取相位循环避免长时间运行后浮点精度下降。
    // 从 -1 开始让新任务第一帧也处于不确定状态，避免负零被识别为已知 0%。
    ImGui::ProgressBar(fraction >= 0.0F ? fraction
                                        : -1.0F - static_cast<float>(std::fmod(
                                                      ImGui::GetTime(), 30.0)));
}
}  // namespace

/// @brief 显示准备、批量传输、全部文件完成后的操作阶段和当前文件。
/// @param view 渲染线程自己的快照，控件绘制时无须继续持共享槽锁。
/// @param zh 当前界面语言。
/// @details 汇总采用任务内已经交付的长度加当前文件的分片进度。
/// 确认中的文件可以已经传完数据，但只有完整确认后才进入完成数。
/// @warning 活动进度区每帧调用，只做常数数量的状态格式化与控件提交。
void drawGalleryTransferProgress(const GalleryTransferView& view, bool zh)
{
    ImGui::TextUnformatted(stageLabel(view.m_stage, zh));
    if ( view.m_fileCount == 0 ) {
        // 清单尚未就绪时只提供阶段提示，避免用户把等待误读成没有进展。
        drawProgress(-1.0F);
        return;
    }
    // 分母优先使用字节而非文件数，避免大音轨排在末尾时出现虚假的高进度。
    const auto done     = view.m_completedBytes + view.m_fileBytes;
    const auto fraction = view.m_totalBytes == 0
                              ? static_cast<double>(view.m_completedFiles) /
                                    static_cast<double>(view.m_fileCount)
                              : static_cast<double>(done) /
                                    static_cast<double>(view.m_totalBytes);
    drawProgress(static_cast<float>(std::clamp(fraction, 0.0, 1.0)));
    ImGui::TextDisabled(
        localized(zh, "已完成 %zu / %zu 个文件", "%zu / %zu files complete"),
        view.m_completedFiles,
        view.m_fileCount);
    if ( view.m_totalBytes != 0 ) {
        // 显式同时报告总量和已处理量；缓存复制也已取得这些内容。
        ImGui::SameLine();
        ImGui::TextDisabled(
            "%.2f / %.2f MiB", mebibytes(done), mebibytes(view.m_totalBytes));
    }
    if ( view.m_cachedFiles != 0 ) {
        // 缓存数独立于分片大小。显示可重用的文件数，不将其称为网络接收量。
        ImGui::SameLine();
        ImGui::TextDisabled(localized(zh, "缓存 %zu", "%zu cached"),
                            view.m_cachedFiles);
    }
    if ( !view.m_file.empty() ) {
        // 名称保持原文并在窄面板换行，不能为单列长路径挤掉进度条。
        ImGui::PushTextWrapPos(0.0F);
        ImGui::TextUnformatted(view.m_file.c_str());
        ImGui::PopTextWrapPos();
        ImGui::TextDisabled("%s  ·  %.2f / %.2f MiB",
                            fileStageLabel(view, zh),
                            mebibytes(view.m_fileBytes),
                            mebibytes(view.m_fileTotal));
    }
}

/// @brief 展览后台完成后接续正常的项目打开反馈。
/// @param view 主 UI 已接收的项目切换阶段及真实打开比例。
/// @param zh 当前界面语言。
/// @details 传输和项目打开在两个线程中进行，也有独立的成功或失败边界。
/// 进入此阶段直接使用现有项目的进度源，不把解析等待合成一个虚拟网络百分比。
/// @warning 在停靠窗口的可见头部绘制，不重新查询逻辑线程或阻塞场景切换。
void drawGalleryOpenProgress(const ProjectOpenProgressState& view, bool zh)
{
    // 保存提示仍可在加载真正开始前等待用户选择，不伪造百分比。
    ImGui::TextUnformatted(
        view.active
            ? localized(zh, "正在打开谱面会话", "Opening the chart session")
            : localized(
                  zh, "正在等待切换项目…", "Waiting to switch projects…"));
    drawProgress(view.active ? view.fraction : -1.0F);
    if ( view.active && !view.detail.empty() ) {
        // 项目进度详情有时包含正在扫描的目录，窄窗口应折行而不是截掉名称。
        ImGui::PushTextWrapPos(0.0F);
        ImGui::TextUnformatted(view.detail.c_str());
        ImGui::PopTextWrapPos();
    }
}
}  // namespace MMM::UI
