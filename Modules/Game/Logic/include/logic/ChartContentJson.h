#pragma once

#include "mmm/annotation/BeatmapAnnotation.h"
#include "mmm/metadata/MapMetadata.h"

#include <nlohmann/json.hpp>

#include <array>
#include <string_view>
#include <utility>

namespace MMM::Logic
{
/// @brief 查询与编辑共用的格式来源名称，和原生谱面扩展字段保持一致。
/// @details 域名是稳定的小写协议值，外部不依赖枚举顺序。
/// 静态视图允许预览解析保留来源名称而无需为各属性重复分配字符串。
/// 编辑和查询都只使用保存器可以重新加载的来源。
inline constexpr std::array FORMAT_METADATA_SOURCES{
    std::pair{ MapMetadataType::OSU, std::string_view{ "osu" } },
    std::pair{ MapMetadataType::MALODY, std::string_view{ "malody" } },
    std::pair{ MapMetadataType::RM, std::string_view{ "rm" } },
    std::pair{ MapMetadataType::BMS, std::string_view{ "bms" } },
};

/// @brief 查询和预览共用的谱面批注表示。
/// @param annotation 已读取的值快照或待提交的完整批注。
/// @return 拥有正文和作者的 JSON 对象，无会话、实体或资源路径引用。
/// @note "annotationId" 仅用于编辑独立批注。目标 ID 归于玩家物件、
/// 折线子段或采样各自的域，不能和批注 ID 相互替代。
/// @warning 只在工具请求线程编码批注，不进入渲染和逻辑每刻路径。
/// @details 时间统一为秒；对物件目标它是原生模型保存的回退锚点，
/// 打开编辑器时实际显示仍可以跟随目标。预览新建尚未分配批注 ID。
inline nlohmann::json chartAnnotationJson(const BeatmapAnnotation& annotation)
{
    // 原生批注目标与其编辑字段共用类型名，保持稳定的跨次请求标识。
    // 选择标识的同时保持磁盘上使用的三种目标语义。
    auto kind = "timestamp";
    switch ( annotation.m_targetKind ) {
    case BeatmapAnnotationTargetKind::TIMESTAMP: break;
    case BeatmapAnnotationTargetKind::PLAYER_OBJECT:
        kind = "player_object";
        break;
    case BeatmapAnnotationTargetKind::AUDIO_SAMPLE:
        kind = "audio_sample";
        break;
    }
    // 工具时间坐标统一为秒，原生数据不因查询和回执往返改变单位。
    nlohmann::json row{ { "targetKind", kind },
                        { "timeSeconds", annotation.m_timestamp / 1000.0 },
                        { "author", annotation.m_author },
                        { "content", annotation.m_content } };
    // 物件附着的目标 ID 是原生根、子段或采样 ID，不依赖会话实体句柄。
    if ( !annotation.m_targetId.empty() )
        row["targetId"] = annotation.m_targetId;
    if ( !annotation.m_id.empty() ) row["annotationId"] = annotation.m_id;
    return row;
}
}  // namespace MMM::Logic
