#pragma once

#include "common/LogicCommands.h"

namespace MMM::Logic
{
struct SessionContext;

/// @brief 动作控制器，负责处理撤销/重做栈的维护以及各类实体的编辑指令操作。
class ActionController
{
public:
    /// @brief 构造函数
    /// @param ctx 会话上下文引用
    ActionController(SessionContext& ctx) : m_ctx(ctx) {}

    /// @brief 处理撤销命令
    /// @param cmd 命令数据
    void handleCommand(const CmdUndo& cmd);

    /// @brief 处理重做命令
    /// @param cmd 命令数据
    void handleCommand(const CmdRedo& cmd);

    /// @brief 处理复制选中实体的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdCopy& cmd);

    /// @brief 处理剪切选中实体的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdCut& cmd);

    /// @brief 处理删除选中实体的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdDeleteSelected& cmd);

    /// @brief 仅删除教学查询标出的那个错误根物件及其折线子投影。
    void handleCommand(const CmdRemoveComposeLessonNote& cmd);

    /// @brief 处理镜像选中实体的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdMirrorSelected& cmd);

    /// @brief 处理对齐选中物件至常用分拍的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdAlignSelectedToCommonBeats& cmd);

    /// @brief 处理将自定义颜色应用到选中音符的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdApplyNoteColorToSelection& cmd);

    /// @brief 对选中 Note 和长条头写入采样选择，整批共享一次撤销。
    void handleCommand(const CmdApplyNoteHitSoundToSelection& cmd);

    /// @brief 处理将完整调色盘应用到选中音符的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdApplyNotePaletteToSelection& cmd);

    /// @brief 处理将当前画笔调色盘应用到单个音符的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdApplyBrushPaletteToEntity& cmd);

    /// @brief 处理清除单个音符自定义配色的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdClearNoteColorOverrides& cmd);

    /// @brief 可撤销地清除当前谱面所有正式音符的持久化颜色。
    /// @param cmd 无附加参数的批量清理命令。
    void handleCommand(const CmdClearAllNoteColorOverrides& cmd);

    /// @brief 处理粘贴实体的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdPaste& cmd);

    /// @brief 处理更新时间轴事件(如BPM)的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdUpdateTimelineEvent& cmd);

    /// @brief 处理批量更新时间轴事件的命令。
    /// @param cmd 命令数据。
    void handleCommand(const CmdUpdateTimelineEvents& cmd);

    /// @brief 原子更新 BPM 与同时间戳保持预设流速 SV。
    /// @param cmd BPM 和 Scroll 的目标状态。
    void handleCommand(const CmdUpdateBpmWithKeepSpeedSv& cmd);

    /// @brief 保留选中红线并批量创建或更新配套普通绿线。
    /// @param cmd 选中实体集合；数值与权限在权威编辑路径重新校验。
    /// @warning 仅用户提交时扫描并索引时间线，不用于每帧或播放更新。
    void handleCommand(const CmdKeepSpeedForBpmEvents& cmd);

    /// @brief 处理删除时间轴事件的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdDeleteTimelineEvent& cmd);

    /// @brief 一次删除整组时间线，并完整保存元数据和插值段供撤销恢复。
    /// @param cmd 同一次用户操作选择的实体集合。
    void handleCommand(const CmdDeleteTimelineEvents& cmd);

    /// @brief 处理创建时间轴事件的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdCreateTimelineEvent& cmd);

    /// @brief 处理批量创建时间轴事件的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdCreateTimelineEvents& cmd);

    /// @brief 处理批量替换谱面 Timing 列表的命令
    /// @param cmd 命令数据
    void handleCommand(const CmdReplaceBeatmapTimings& cmd);

    /// @brief 处理玩家物件或折线子物件注释修改命令。
    /// @param cmd 注释目标与内容。
    void handleCommand(const CmdSetNoteAnnotation& cmd);

    /// @brief 处理谱面多批注的新建或正文修改命令。
    /// @param cmd 批注目标、作者与 Markdown 正文。
    void handleCommand(const CmdUpsertBeatmapAnnotation& cmd);

    /// @brief 处理谱面多批注删除命令。
    /// @param cmd 待删除批注的稳定标识。
    void handleCommand(const CmdRemoveBeatmapAnnotation& cmd);

    /// @brief 处理从其他谱面替换当前谱面数据的命令。
    /// @param cmd 命令数据。
    void handleCommand(const CmdReplaceBeatmapData& cmd);

    /// @brief 强制同步当前的谱面数据(通常在批量编辑后调用)
    void syncBeatmap();

private:
    SessionContext& m_ctx;  ///< 全局会话上下文引用
};

}  // namespace MMM::Logic
