#pragma once

#include "GalleryChartMetadata.h"

#include "network/GalleryClient.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>

namespace MMM::UI
{
struct ProjectOpenProgressState;

/// @brief 一批展览资产共享的工作阶段，独立于单个文件的传输阶段。
enum class GalleryTransferStage : std::uint8_t {
    PreparingUpload,    ///< 检查引用并写出匿名副本。
    Uploading,          ///< 按清单顺序上传全部资产。
    Publishing,         ///< 所有资产已确认，正在提交帖子。
    PreparingDownload,  ///< 准备本次会话专用的目录和清单。
    Downloading,        ///< 先还原谱面，再下载或还原配套资产。
    VerifyingChart      ///< 入口谱面已落盘，正在检查它的可读性。
};

/// @brief 文件线程发布给 UI 的一致状态；传输百分比不能代表帖子操作完成。
struct GalleryTransferView {
    /// @brief 仅在进度发生变化时更新 UI 保留的副本。
    std::uint64_t m_revision{};
    /// @brief 用户已放弃结果，等待文件线程释放暂存资源。
    bool m_cancelling{};
    /// @brief 整个任务的阶段文案来源。
    GalleryTransferStage m_stage = GalleryTransferStage::PreparingUpload;
    /// @brief 当前文件的缓存、分片或最终确认阶段。
    Network::GalleryAssetTransferStage m_fileStage =
        Network::GalleryAssetTransferStage::Transferring;
    /// @brief 业已通过完整校验并确认交付的文件数。
    std::size_t m_completedFiles{};
    /// @brief 本轮任务实际使用的清单项数。
    std::size_t m_fileCount{};
    /// @brief 已交付文件的总大小，包括已经验证的本地缓存。
    std::uint64_t m_completedBytes{};
    /// @brief 清单已知的总大小，未知时保留零并按文件数展示。
    std::uint64_t m_totalBytes{};
    /// @brief 当前文件已确认的字节位置。
    std::uint64_t m_fileBytes{};
    /// @brief 当前文件已声明并校验的字节长度。
    std::uint64_t m_fileTotal{};
    /// @brief 已验证的缓存命中数，避免把还原的字节解释为网络流量。
    std::size_t m_cachedFiles{};
    /// @brief 应显示的当前文件短名称，不包含宿主机临时目录。
    std::string m_file;
};

/// @brief 界面和单个后台传输任务共享的进度槽。
/// @details 后台任务只更新短状态，锁范围不包含任何文件或网络操作。
/// 进度槽不持有 UI 对象，窗口关闭时通知在途资产收尾。
class GalleryTransferProgress
{
public:
    /// @brief 初始化可立即绘制的准备阶段，无需等待文件线程调度。
    explicit GalleryTransferProgress(GalleryTransferStage stage);

    /// @brief 预检成功后锁定本批清单数量和已知的总字节数。
    void start(GalleryTransferStage stage, std::size_t files,
               std::uint64_t bytes);

    /// @brief 将内部状态切到当前文件，并清理上一文件的显示偏移。
    void beginFile(std::string name, std::uint64_t bytes);

    /// @brief 处理网络层确认的字节进度，与文件线程处在同一调用栈。
    void report(std::uint64_t completed, std::uint64_t total,
                Network::GalleryAssetTransferStage stage);

    /// @brief 从计划中去掉在发起传输前消失的可选附件，不计入已传文件。
    void skipMissingFile();

    /// @brief 只在上传确认或下载校验完整成功后累计文件。
    /// @param chart 只有入口谱面携带摘要，随后音频分片不再重复这一数据。
    void finishFile(std::optional<GalleryChartMetadata> chart = std::nullopt);

    /// @brief 入口文件就绪后进入解析，或在整批上传确认后提交帖子。
    /// @return 取消先于阶段切换时返回假，调用方不得继续提交。
    [[nodiscard]] bool advanceTo(GalleryTransferStage stage);

    /// @brief 每个文件共享本批令牌，取消后不得启动下一条连接。
    [[nodiscard]] std::stop_token stopToken() const;

    /// @brief 由关闭或取消动作触发，已经提交发布的帖子不再接受撤回。
    void cancel();

    /// @brief 将最近状态读到 UI 自己的副本。并发写入时保留上一帧。
    /// @warning 渲染期间只允许尝试加锁，绝对不能等待背景线程。
    /// @param metadata 接收一次性的谱面摘要；普通进度刷新保留原值。
    void read(GalleryTransferView& snapshot, GalleryChartMetadata& metadata);

private:
    /// @brief 仅保护一份小型进度值；调用者不会持锁执行传输或 UI 绘制。
    std::mutex m_mutex;
    /// @brief 生命周期覆盖界面和工作线程，取消只触发当前批次的等待器。
    std::stop_source m_stop;
    /// @brief 后台作者的当前状态，UI 不允许直接借用字符串存储。
    GalleryTransferView m_current;
    /// @brief 单一 UI 消费者接收后移走，后续分片不会复制四个谱面字符串。
    std::optional<GalleryChartMetadata> m_pendingMetadata;
};

/// @brief 绘制文件批次进度以及经确认的当前阶段和文件详情。
/// @warning 渲染期间仅消费调用者传入的 UI 本地快照。
void drawGalleryTransferProgress(const GalleryTransferView& view, bool zh);

/// @brief 资源就绪后接续项目控制器提供的本机加载进度。
/// @warning 渲染期间只读 UI 管理器内的项目加载快照。
void drawGalleryOpenProgress(const ProjectOpenProgressState& view, bool zh);

}  // namespace MMM::UI
