#include "canvas/AnnotationTableData.h"

#include "event/core/EventBus.h"
#include "event/project/GalleryCanvasAnnotationRequestedEvent.h"
#include "logic/AnnotationTableSnapshot.h"
#include "ui/utils/CanvasTimeFormatContext.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>
#include <vector>

namespace MMM::Canvas
{

/// @brief 消费活动会话的最新完整发布，行与时间格式随各自版本更新。
/// @return Close 表示没有谱面；Pending 表示新谱面的第一份数据还在逻辑侧准备。
/// @note 切换期间回收 UI 自持的快照，其他读者可以继续使用同一代数据。
/// @note 播放标记与协作许可共同决定按钮可用性，修改命令仍由目标会话复核。
/// @warning UI 辅助窗口低频轮询。持有共享句柄跨过逻辑发布边界，无会话锁等待；
/// 仅新 Timing 才遍历 BPM，普通刷新不遍历或复制批注行。
AnnotationTableDataRefreshResult AnnotationTableData::refresh()
{
    auto active = Logic::readActiveAnnotationTable();
    // 此时注册表已撤回活动谱面，包括关闭最后一个标签和切到 Logo。
    // 不保留上次实例身份，否则下一次打开批注表可能复用旧草稿。
    if ( !active ) {
        reset();
        return { AnnotationTableDataStatus::Close, false };
    }
    // 切换到尚未发布的谱面时先撤回旧行和编辑许可。旧行不能用于新会话的命令。
    if ( active->cameraId != m_cameraId ) {
        reset();
        m_cameraId = std::move(active->cameraId);
    }
    // 在逻辑线程处理请求之前，UI 可以绘制加载状态，不能把它当成空表关闭。
    if ( !active->snapshot )
        return { AnnotationTableDataStatus::Pending, false };

    const auto& snapshot = *active->snapshot;
    // 非空发布带零标识，表示逻辑侧确认没有载入谱面。
    if ( !snapshot.instanceId ) {
        reset();
        return { AnnotationTableDataStatus::Close, false };
    }
    // 同一画布也会重新载入；比较独立实例身份，不能只靠缓存修订号。
    if ( snapshot.instanceId != m_beatmapInstanceId ) {
        m_snapshot.reset();
        // 新谱面自带独立的归属视图，不能继承另一个展览的筛选或缓存。
        m_ownOnly = false;
        m_ownRows.clear();
        // 同一个停靠标签可以重新载入其他谱面，旧 BPM 不能作为新数据的缺省值。
        // 此处只丢弃本窗口缓存；导出或其他读者持有的快照继续有效。
        m_timeFormatContext = {};
        m_beatmapInstanceId = snapshot.instanceId;
    }
    // 展览允许到远端修改本人批注，但该模式始终禁止本地谱面写入。
    m_writable = !snapshot.galleryPostId && !snapshot.playing &&
                 !active->offlineReadOnly;
    // 按共享容器身份比较，播放标志变化的发布不会使平台重算整表。
    const bool rowsChanged = !m_snapshot || snapshot.rows != m_snapshot->rows;
    const bool timingChanged =
        !m_snapshot || snapshot.timing != m_snapshot->timing;
    // 空 Timing 代表当前谱面尚无滚动缓存，只在载入新实例时撤回旧锚点。
    if ( timingChanged && snapshot.timing ) {
        // 时间格式器的上下文由 UI 持有；只在逻辑发布新锚点时转换类型。
        auto& context       = m_timeFormatContext;
        context.beatDivisor = snapshot.timing->beatDivisor;
        context.bpmPoints.clear();
        context.bpmPoints.reserve(snapshot.timing->bpmPoints.size());
        for ( const auto& point : snapshot.timing->bpmPoints )
            context.bpmPoints.push_back({ point.time, point.bpm });
    }
    // 行引用的有效期与窗口自己的快照绑定；旧数据在本次提交后才释放。
    // 单独的显示修订号保证 BPM 变化也能刷新派生文本。
    m_snapshot = std::move(active->snapshot);
    // 账号变化也会更新批注行的归属标志。筛选开启时随新版本一起替换可见数据。
    if ( rowsChanged && m_ownOnly ) rebuildOwnRows();
    if ( rowsChanged || timingChanged ) ++m_displayRevision;
    return { AnnotationTableDataStatus::Ready, rowsChanged };
}

/// @brief 返回快照拥有的行，等待新会话发布时返回共享空容器。
/// @return 可借用到下次数据刷新或 reset；跨版本定位应保存行的稳定 ID。
/// @warning 窗口绘制只读取已有句柄，禁止在这里查询逻辑状态。
const std::vector<AnnotationTableRow>& AnnotationTableData::rows() const
{
    // 等待时返回不可变空容器，平台呈现不必为未发布状态构造临时集合。
    static const std::vector<AnnotationTableRow> empty;
    if ( m_ownOnly ) return m_ownRows;
    return m_snapshot && m_snapshot->rows ? *m_snapshot->rows : empty;
}

/// @brief 展览身份由投影提供，打开普通项目时处于关闭状态。
/// @note 读取窗口自己的快照意味着在展示同一页期间不会看到不同代的帖子编号。
/// @warning 每帧可调用，只查询已有 UI 缓存，不重新查找项目、账号或会话。
bool AnnotationTableData::gallery() const
{
    return galleryPostId() > 0;
}

/// @brief 将表格的公开署名查询绑定到与该表相同的谱面快照。
/// @warning 每帧只读不可变快照，禁止重新查询会话线程。
std::int64_t AnnotationTableData::galleryPostId() const
{
    return m_snapshot ? m_snapshot->galleryPostId : 0;
}

/// @brief 更新筛选并使依赖行索引的触屏文本缓存同步失效。
/// @param enabled 是否只留服务端已确认当前账号持有的条目。
/// @note 窗口自行保留选择 ID；新可见行可能拥有不同的索引。
void AnnotationTableData::setOwnOnly(bool enabled)
{
    if ( enabled == m_ownOnly || !gallery() ) return;
    m_ownOnly = enabled;
    if ( enabled )
        rebuildOwnRows();
    else
        // 关闭时恢复借用原始行，并撤回该筛选生成的正文副本。
        m_ownRows.clear();
    ++m_displayRevision;
}

/// @brief 使用服务端归属位匹配，本人匿名条目不会被漏掉。
/// @pre 当前不可变快照已由窗口持有，调用前已经确认使用本人筛选。
/// @note 按发布顺序复制，点击跳转、导出和详情使用同一个结果容器。
void AnnotationTableData::rebuildOwnRows()
{
    m_ownRows.clear();
    const auto& source = m_snapshot->rows;
    // 只在已消费的新版快照上重建，导出和详情都无需重复遍历进行筛选。
    if ( source )
        std::ranges::copy_if(*source,
                             std::back_inserter(m_ownRows),
                             &AnnotationTableRow::galleryOwned);
}

/// @brief 只允许本次展览已经确认归属的远端条目发送编辑请求。
/// @warning 逐行使用时只能比较已有字段；其他客户端的更新由刷新路径处理。
bool AnnotationTableData::canEditGalleryAnnotation(
    const AnnotationTableRow& row) const
{
    return gallery() && row.galleryOwned && row.galleryEntryId > 0;
}

/// @brief 按本次快照的帖子与楼层标识打开共用的批注编辑界面。
/// @warning 仅从显式编辑动作调用。事件不携带 UI 行的指针或引用。
void AnnotationTableData::editGalleryAnnotation(
    const AnnotationTableRow& row) const
{
    if ( !canEditGalleryAnnotation(row) ) return;
    Event::GalleryCanvasAnnotationRequestedEvent request;
    // 展览时间源是整数毫秒，舍入消除还原 double 秒时的二进制误差。
    request.m_postId  = m_snapshot->galleryPostId;
    request.m_timeMs  = std::llround(row.timestamp * 1000.0);
    request.m_entryId = row.galleryEntryId;
    // 接收方仍复核当前展览编号，关闭、切页后的旧请求不得打开另一项目的草稿。
    Event::EventBus::instance().publish(request);
}

/// @brief 撤回当前表格数据，游戏会话及其他读者的生命周期彼此独立。
/// @post 下一次成功发布会重新建立行、时间格式和新实例的编辑许可。
void AnnotationTableData::reset()
{
    // UI 缓存的代数也推进，确保触控派生文本不会复用旧行号。
    ++m_displayRevision;
    // 权限必须和实例同时清空。窗口重开期间不会沿用旧谱面的可写状态。
    m_writable          = false;
    m_beatmapInstanceId = 0;
    m_cameraId.clear();
    m_snapshot.reset();
    // 关闭再打开遵循展览的默认全量视图，不沿用上一会话的归属条件。
    m_ownOnly = false;
    m_ownRows.clear();
    m_timeFormatContext = {};
}

}  // namespace MMM::Canvas
