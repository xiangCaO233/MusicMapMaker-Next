#include "logic/session/ActionController.h"

#include "common/LogicCommandMutationClassification.h"
#include "config/EditorConfig.h"
#include "log/colorful-log.h"
#include "logic/ecs/components/TimelineComponent.h"
#include "logic/ecs/system/ScrollCache.h"
#include "logic/session/TimelineSpeedCompensation.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/timing/TimingInterpolation.h"
#include "mmm/timing/TimingTemplate.h"
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace
{

// 通过会话命令和动作栈验证时间线编辑，不启动 UI，也不保存谱面文件。
// “一次撤销”描述历史记录分组，不表示跨线程原子操作或失败事务的完整回滚保证。

/// @brief 使用小容差比较时间线数值。
/// @param lhs 左值。
/// @param rhs 右值。
/// @return 两个数值足够接近时返回 true。
/// @note 严格差值比较拒绝非有限结果，不将 NaN 当作有效时间或效果值。
bool near(double lhs, double rhs)
{
    // 时间与数值使用同一确定容差，不让近似 SV 匹配窗口成为断言本身的宽容差。
    return std::abs(lhs - rhs) < 1e-9;
}

/// @brief 不抛异常地读取一个时间线元数据值。
/// @param metadata 待查询的时间线元数据。
/// @param source 元数据来源类型。
/// @param key 元数据键。
/// @return 找到时返回对应值，否则返回空。
/// @note 返回字符串副本，可在实体被撤销删除之后保留断言所需的值。
/// @note 空字符串与缺少键不同：存在但为空仍返回有值 optional。
std::optional<std::string> timingMetadataValue(
    const MMM::TimingMetadata& metadata, MMM::TimingMetadataType source,
    const std::string& key)
{
    const auto sourceIt = metadata.timing_properties.find(source);
    if ( sourceIt == metadata.timing_properties.end() ) {
        // 缺少来源分组与缺少组内键都表示未找到，不通过下标访问补建空条目。
        return std::nullopt;
    }
    const auto valueIt = sourceIt->second.find(key);
    // 只读查询不能改变被测元数据，否则测试助手可能掩盖实际丢字段的问题。
    if ( valueIt == sourceIt->second.end() ) {
        // 不能返回默认空字符串，否则“字段丢失”会与合法空值混淆。
        return std::nullopt;
    }
    // 不从其他格式分组寻找后备键，也不解析或规范化字段中的分拍 JSON 文本。
    return valueIt->second;
}

/// @brief 查找指定类型的 Timeline 组件。
/// @param context 当前测试会话上下文。
/// @param effect 要查找的 Timeline 类型。
/// @return 找到时返回组件观察指针，否则返回空。
/// @pre 夹具中每种被查询效果至多一项，否则返回哪项取决于 Registry 遍历顺序。
/// @note 指针只在组件继续存在时有效，撤销删除后必须重新查询。
/// @note 只用于小型测试夹具，不把遍历 Registry 的助手放入生产每帧查询路径。
const MMM::Logic::TimelineComponent* findTimeline(
    const MMM::Logic::SessionContext& context, MMM::TimingEffect effect)
{
    // 查询只观察组件，不创建缺少的时间点，也不改变选中状态。
    const auto view =
        context.timelineRegistry.view<const MMM::Logic::TimelineComponent>();
    for ( const auto entity : view ) {
        // 按效果种类定位，不依赖实体编号或创建顺序在撤销重做后保持一致。
        const auto& timeline =
            view.get<const MMM::Logic::TimelineComponent>(entity);
        if ( timeline.m_effect == effect ) {
            return &timeline;
        }
    }
    return nullptr;
}

/// @brief 查找指定类型的 Timeline 实体。
/// @param context 当前测试会话上下文。
/// @param effect 要查找的 Timeline 类型。
/// @return 找到时返回实体，否则返回 entt::null。
/// @note 返回的是当前 Registry 身份，不代表持久化时间点 ID。
/// @pre 场景为每种效果构造至多一项，助手不按时间进一步筛选同类型事件。
entt::entity findTimelineEntity(const MMM::Logic::SessionContext& context,
                                MMM::TimingEffect                 effect)
{
    // 句柄允许跨更新保留；跨删除后只能先检查 valid，不能直接解引用旧组件。
    const auto view =
        context.timelineRegistry.view<const MMM::Logic::TimelineComponent>();
    for ( const auto entity : view ) {
        if ( view.get<const MMM::Logic::TimelineComponent>(entity).m_effect ==
             effect ) {
            return entity;
        }
    }
    // 未找到用空句柄表示，调用方不可用整数零代替 entt::null。
    return entt::null;
}

/// @brief 验证批量创建、撤销和重做均保留 Timing metadata。
/// @return 行为符合预期时返回 true。
/// @note 初次创建检查两项核心字段，重做后这里只检查 BPM 及其 beat 元数据。
bool testBatchCreatePreservesMetadata()
{
    // 撤销以实体视图为空判定，不以 undo 栈长度减少代替真正删除时间点。
    // 上下文先于控制器创建，借用上下文的控制器会先析构，不跨会话保留引用。
    MMM::Logic::SessionContext   context;
    MMM::Logic::ActionController controller(context);

    // 来源分组与 beat 键都要保留；只保留字符串而丢失所属格式也不能视为兼容。
    MMM::TimingMetadata metadata;
    metadata.timing_properties[MMM::TimingMetadataType::MALODY]["beat"] =
        "[8,1,4]";

    MMM::Logic::CmdCreateTimelineEvents command;
    command.events.push_back({ 12.5, MMM::TimingEffect::BPM, 180.0, metadata });
    // 两项采用不同时间和数值，避免调换条目后仍碰巧满足核心字段检查。
    command.events.push_back({ 13.0, MMM::TimingEffect::SCROLL, 1.25 });
    // 同批次混合有元数据和无元数据两项，检测前一条 metadata
    // 被错误复用到后一条。
    controller.handleCommand(command);

    if ( context.timelineRegistry.storage<MMM::Logic::TimelineComponent>()
             .size() != 2 ) {
        XERROR("Timeline batch create did not create two events");
        return false;
    }

    // 分别按 BPM 和 SCROLL 查找，不能只靠创建数量证明正确类型的时间点已经生成。
    const auto* bpm    = findTimeline(context, MMM::TimingEffect::BPM);
    const auto* scroll = findTimeline(context, MMM::TimingEffect::SCROLL);
    if ( !bpm || !scroll || !near(bpm->m_timestamp, 12.5) ||
         !near(bpm->m_value, 180.0) || !near(scroll->m_timestamp, 13.0) ||
         !near(scroll->m_value, 1.25) ) {
        XERROR("Timeline batch create changed core fields");
        return false;
    }

    const auto beat = timingMetadataValue(
        bpm->m_metadata, MMM::TimingMetadataType::MALODY, "beat");
    // 原始 beat 字符串是格式元数据，不根据秒时间重新计算出另一种等价写法。
    if ( !beat || *beat != "[8,1,4]" ) {
        XERROR("Timeline batch create dropped metadata");
        return false;
    }
    if ( !scroll->m_metadata.timing_properties.empty() ) {
        // 空元数据项不能继承同批 BPM 的 MALODY 分组，检查整个属性表为空。
        XERROR("Timeline batch create changed default metadata");
        return false;
    }

    context.actionStack.undo(context);
    // 只撤销一次，整个创建批次应消失，不能要求对每个时间点分别撤销。
    if ( !context.timelineRegistry.view<const MMM::Logic::TimelineComponent>()
              .empty() ) {
        XERROR("Timeline batch undo did not remove created events");
        return false;
    }

    context.actionStack.redo(context);
    // 旧 bpm 观察指针已因删除失效，重新查找后才能读取恢复出的组件。
    bpm = findTimeline(context, MMM::TimingEffect::BPM);
    if ( !bpm ) {
        XERROR("Timeline batch redo did not restore BPM event");
        return false;
    }
    const auto redoneBeat = timingMetadataValue(
        bpm->m_metadata, MMM::TimingMetadataType::MALODY, "beat");
    if ( !redoneBeat || *redoneBeat != "[8,1,4]" ) {
        // 按完整字符串比较，重做不能丢失分拍分子、分母或把元数据转成另一表示。
        XERROR("Timeline batch redo dropped metadata");
        return false;
    }
    return true;
}

/// @brief 混合 BPM、SV 和 STOP 的批量删除只需一次撤销，并完整恢复原组件。
/// @return 删除、撤销、重做及失效目标过滤均符合约定时为真。
/// @details 初始组件直接建立在隔离 Registry 中，不用创建动作占用撤销历史。
/// 保留格式元数据与插值定义，防止只恢复时间和值的简化删除实现误过。
/// 一次撤销要求三个实体同帧恢复，不能用历史条目计数代替真实 Registry 状态。
/// 单次重做要求整个批次消失，恢复后的实体也不能被遗留为重复副本。
/// 删除命令还需归入 Timelines 权限域，避免联机只读状态下漏掉新命令。
/// 所有数据仅存在于本次会话上下文，不依赖谱面文件或 UI 快照回流。
bool testBatchDeleteIsAtomic()
{
    using namespace MMM;
    using namespace MMM::Logic;
    SessionContext                   context;
    ActionController                 controller(context);
    const std::array                 effects{ TimingEffect::BPM,
                                              TimingEffect::SCROLL,
                                              TimingEffect::STOP };
    std::array<entt::entity, 3>      entities{};
    std::array<TimelineComponent, 3> original{};
    for ( std::size_t i = 0; i < entities.size(); ++i ) {
        original[i] = TimelineComponent{ 2.0 + i, effects[i], 120.0 + i };
        original[i]
            .m_metadata.timing_properties[TimingMetadataType::MALODY]["beat"] =
            "[4,1,2]";
        entities[i] = context.timelineRegistry.create();
        context.timelineRegistry.emplace<TimelineComponent>(entities[i],
                                                            original[i]);
    }
    // 原曲线必须作为值快照保留，删除后无法再从 ECS 或 UI 快照补回。
    original[1].m_interpolation = TimingInterpolation{};
    context.timelineRegistry.get<TimelineComponent>(entities[1]) = original[1];
    // 其他类型实体可以共享同一个 Registry，但批量 Timing 删除不能销毁它们。
    // 单独保存该实体身份，在删除后确认它仍然存活。
    const auto nonTimeline = context.timelineRegistry.create();
    const auto expired     = context.timelineRegistry.create();
    context.timelineRegistry.destroy(expired);
    // 重复、空、已销毁和非 Timeline 句柄不能制造额外条目或触发无效组件读取。
    CmdDeleteTimelineEvents command;
    command.entities.assign(entities.begin(), entities.end());
    command.entities.insert(command.entities.end(),
                            { entities[1], entt::null, expired, nonTimeline });
    // UI 发布新命令之后，权限门闩必须看到时间线变更，而非默认的只读命令。
    // 这里只验证类别，房间授予或拒绝该类别仍由现有协作策略负责。
    if ( requiredBeatmapMutationFlags(command) !=
         BeatmapMutationFlags::Timelines )
        return false;
    controller.handleCommand(command);
    // 初始撤销栈为空，删除后的唯一条目必须就是本次选择的全部目标。
    // 同时检查 ECS 已清空，不能让只合并历史但没有执行删除的实现通过。
    if ( !context.timelineRegistry.view<const TimelineComponent>().empty() ||
         context.actionStack.getUndoStackSize() != 1 ||
         !context.timelineRegistry.valid(nonTimeline) )
        return false;
    // 直接使用生产 ActionStack 撤销一次，不循环发出多次 undo 来拼出整批恢复。
    context.actionStack.undo(context);
    // 单次撤销恢复整批；重新按稳定实体身份读取，不保留删除前的组件指针。
    for ( std::size_t i = 0; i < entities.size(); ++i ) {
        if ( !context.timelineRegistry.all_of<TimelineComponent>(entities[i]) )
            return false;
        // 删除前观察指针已失效；按实体重新查询还可检测错误的重建身份。
        // 元数据比较整个来源映射，不只检查某个可能恰好默认存在的键。
        const auto& restored =
            context.timelineRegistry.get<TimelineComponent>(entities[i]);
        if ( restored.m_effect != original[i].m_effect ||
             !near(restored.m_timestamp, original[i].m_timestamp) ||
             !near(restored.m_value, original[i].m_value) ||
             restored.m_metadata.timing_properties !=
                 original[i].m_metadata.timing_properties ||
             restored.m_interpolation != original[i].m_interpolation )
            return false;
    }
    // 一次 undo 就应回到初始历史水位，不能残留同批其他目标等待继续撤销。
    if ( context.actionStack.getUndoStackSize() != 0 ) return false;
    context.actionStack.redo(context);
    if ( !context.timelineRegistry.view<const TimelineComponent>().empty() ||
         context.actionStack.getUndoStackSize() != 1 )
        return false;
    // 此次重做复用 BatchTimelineAction 内保存的条目，不能重新从 UI 选择取目标。
    // 全失效批次不占历史；反复按 Delete 不能产生空撤销步骤。
    // 原命令包含已删除句柄以及非 Timeline 实体，二次执行应保持幂等。
    controller.handleCommand(command);
    controller.handleCommand(CmdDeleteTimelineEvents{});
    return context.actionStack.getUndoStackSize() == 1;
}

/// @brief 验证批量更新合并为一次撤销并保留 Timing metadata。
/// @return 批量更新、撤销和重做均符合预期时返回 true。
/// @note 更新命令不显式提供 metadata，应保持原组件中的格式扩展信息。
bool testBatchUpdateIsAtomic()
{
    // 更新后元数据检查针对 BPM，SCROLL 在这个场景中没有非空 metadata。
    // “Atomic”在此仅指批量历史分组，测试未注入中途失败，也未建立并发写入场景。
    // 新上下文使创建和更新历史独立，第一次 undo
    // 应针对更新而不是其他场景的动作。
    MMM::Logic::SessionContext   context;
    MMM::Logic::ActionController controller(context);

    MMM::TimingMetadata metadata;
    metadata.timing_properties[MMM::TimingMetadataType::MALODY]["beat"] =
        "[4,0,1]";
    MMM::Logic::CmdCreateTimelineEvents createCommand;
    createCommand.events.push_back(
        { 5.0, MMM::TimingEffect::BPM, 120.0, metadata });
    createCommand.events.push_back({ 6.0, MMM::TimingEffect::SCROLL, 10000.0 });
    // 初始 SV 与 BPM 数值明显不同，能检查批量条目是否被错误套用同一个新值。
    controller.handleCommand(createCommand);

    const entt::entity bpmEntity =
        findTimelineEntity(context, MMM::TimingEffect::BPM);
    const entt::entity scrollEntity =
        findTimelineEntity(context, MMM::TimingEffect::SCROLL);
    if ( bpmEntity == entt::null || scrollEntity == entt::null ) {
        // 在使用 Registry::get 之前验证夹具创建成功，避免断言访问无效句柄。
        XERROR("Timeline batch update setup did not create entities");
        return false;
    }

    MMM::Logic::CmdUpdateTimelineEvents updateCommand;
    updateCommand.events.push_back({ bpmEntity, 5.0, 180.0 });
    // 使用已创建实体的句柄进行更新，不通过效果类型重新创建一批替代实体。
    updateCommand.events.push_back({ scrollEntity, 6.0, 10.0 });
    // 两项保持各自时间不变，只更新效果数值，隔离批量修改与元数据保留规则。
    controller.handleCommand(updateCommand);

    const auto& updatedBpm =
        context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
            bpmEntity);
    const auto& updatedScroll =
        context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
            scrollEntity);
    const auto updatedBeat = timingMetadataValue(
        updatedBpm.m_metadata, MMM::TimingMetadataType::MALODY, "beat");
    // beat 在本测试中是应原样保留的格式扩展，不能因 BPM 数值变化而清空它。
    // 读取执行后的真实组件，不检查 updateCommand
    // 本身，确保断言覆盖命令应用过程。
    if ( !near(updatedBpm.m_value, 180.0) ||
         !near(updatedScroll.m_value, 10.0) || !updatedBeat ||
         *updatedBeat != "[4,0,1]" ) {
        XERROR("Timeline batch update changed unexpected fields");
        // 元数据 optional
        // 的存在性已在解引用之前检查，丢字段应报告失败而非崩溃。
        return false;
    }

    context.actionStack.undo(context);
    if ( !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                   .m_value,
               120.0) ||
         !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(scrollEntity)
                   .m_value,
               10000.0) ) {
        XERROR("One undo did not restore all batch-updated Timeline events");
        return false;
    }

    // 若两项各压入一条历史，一次 undo 只恢复最后一项，这组双值断言会失败。
    // 不再提交任何新命令，直接重做应恢复同一批新值，而不是重新计算或重新创建事件。
    context.actionStack.redo(context);
    if ( !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                   .m_value,
               180.0) ||
         !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(scrollEntity)
                   .m_value,
               10.0) ) {
        XERROR("One redo did not restore all batch-updated Timeline events");
        // 重做也只调用一次，不能用循环 redo 隐藏批次拆成多条动作的问题。
        return false;
    }
    // 接着模拟多选拖动：两种效果沿时间轴移动相同距离。
    // 此时已有创建和参数编辑历史，移动必须只增加一条新历史。
    // 不清空栈，可以检测撤销是否误吞前一次独立操作。
    const auto previousHistory = context.actionStack.getUndoStackSize();
    MMM::Logic::CmdUpdateTimelineEvents moveCommand;
    moveCommand.events.push_back({ bpmEntity, 7.5, 180.0 });
    moveCommand.events.push_back({ scrollEntity, 8.5, 10.0 });
    controller.handleCommand(moveCommand);
    // 旧 Malody beat 与移动后的秒时间不再一致，应在移动时清除。
    // 撤销则恢复完整旧元数据，不能仅恢复时间和数值。
    /// @brief 检查整组平移前后位置及元数据，不复用执行前的组件引用。
    /// @param bpmTime BPM 的预期位置。
    /// @param scrollTime 绿线的预期位置。
    /// @param hasBeat 是否仍应保留移动前的 Malody 拍位。
    const auto matches = [&](double bpmTime, double scrollTime, bool hasBeat) {
        const auto& bpm =
            context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
                bpmEntity);
        const auto& scroll =
            context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
                scrollEntity);
        const auto beat = timingMetadataValue(
            bpm.m_metadata, MMM::TimingMetadataType::MALODY, "beat");
        return near(bpm.m_timestamp, bpmTime) &&
               near(scroll.m_timestamp, scrollTime) &&
               near(bpm.m_value, 180.0) && near(scroll.m_value, 10.0) &&
               (hasBeat ? beat && *beat == "[4,0,1]" : !beat);
    };
    // 同时检查历史长度和真实组件，不能用批次数量代替执行结果。
    if ( context.actionStack.getUndoStackSize() != previousHistory + 1 ||
         !matches(7.5, 8.5, false) )
        return false;
    context.actionStack.undo(context);
    // 一次撤销恢复两个不同位置；此前参数编辑仍然保留。
    // 连续两次撤销才成功的实现会在这里立即失败。
    if ( context.actionStack.getUndoStackSize() != previousHistory ||
         !matches(5.0, 6.0, true) )
        return false;
    context.actionStack.redo(context);
    // 重做同样只调用一次，验证两种效果与元数据状态同步恢复。
    // 原实体身份不变，防止实现以删旧建新掩盖时间变化。
    return context.actionStack.getUndoStackSize() == previousHistory + 1 &&
           matches(7.5, 8.5, false);
}

/// @brief 验证 BPM 编辑与新增保速 SV 合并为一次撤销。
/// @return 新建、撤销和重做均同时处理 BPM 与 SV 时返回 true。
/// @note 本场景目标处没有 SV，联动操作需要同时包含一个更新和一个创建。
bool testBpmKeepSpeedCreatesSvAtomically()
{
    // 重做末尾只核对实体有效性与两项数值，不逐项重复初次执行的时间断言。
    // 初始创建本身是一条历史；后续 undo 应只撤销联动修改，不删除原来的 BPM。
    MMM::Logic::SessionContext   context;
    MMM::Logic::ActionController controller(context);
    controller.handleCommand(MMM::Logic::CmdCreateTimelineEvent{
        5.0, MMM::TimingEffect::BPM, 120.0 });
    const entt::entity bpmEntity =
        findTimelineEntity(context, MMM::TimingEffect::BPM);
    if ( bpmEntity == entt::null ) return false;

    // 从 120 改为 180，传入保速倍率 2/3；本测试检查联动应用，不负责计算该倍率。
    // 同时将时间从 5 移到 6，新增 SV 必须跟随新时间而不是停留在旧 BPM 处。
    controller.handleCommand(MMM::Logic::CmdUpdateBpmWithKeepSpeedSv{
        .bpmEntity   = bpmEntity,
        .newTime     = 6.0,
        .newBpm      = 180.0,
        .scrollValue = 2.0 / 3.0,
    });
    // 传给命令的是确定的目标倍率，渲染投影和速度保持的像素效果不在此验证。
    const entt::entity scrollEntity =
        findTimelineEntity(context, MMM::TimingEffect::SCROLL);
    if ( scrollEntity == entt::null ) {
        // 查找新 SV 的身份供撤销后验证删除；不能只看 BPM 变化就认为联动完成。
        XERROR("BPM keep-speed command did not create an SV");
        return false;
    }
    const auto& bpm =
        context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
            bpmEntity);
    const auto& scroll =
        context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
            scrollEntity);
    // BPM 与 SV 的时间和值都检查，避免新增点存在但放错时刻或保留默认倍率。
    if ( !near(bpm.m_timestamp, 6.0) || !near(bpm.m_value, 180.0) ||
         !near(scroll.m_timestamp, 6.0) || !near(scroll.m_value, 2.0 / 3.0) ) {
        XERROR("BPM keep-speed command produced incorrect BPM or SV fields");
        return false;
    }

    context.actionStack.undo(context);
    if ( !context.timelineRegistry.valid(bpmEntity) ||
         context.timelineRegistry.valid(scrollEntity) ||
         !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                   .m_timestamp,
               5.0) ||
         !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                   .m_value,
               120.0) ) {
        XERROR("One undo did not restore BPM and remove created keep-speed SV");
        // BPM 存活且新增 SV 消失才正确，删除两个实体不是合法的联动撤销。
        return false;
    }

    // 撤销已删除新增 SV，不能继续使用前面缓存的 scroll 组件引用读取恢复结果。
    // 重做复用动作记录中的实体身份；检查原 scrollEntity
    // 再次有效而非随便找到一个 SV。
    context.actionStack.redo(context);
    return context.timelineRegistry.valid(scrollEntity) &&
           near(context.timelineRegistry
                    .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                    .m_value,
                180.0) &&
           near(context.timelineRegistry
                    .get<const MMM::Logic::TimelineComponent>(scrollEntity)
                    .m_value,
                2.0 / 3.0);
}

/// @brief 验证 BPM 编辑与已有同时间戳 SV 更新合并为一次撤销。
/// @return 更新、撤销和重做均同时处理 BPM 与 SV 时返回 true。
/// @note SV 与目标时间相差半微秒，覆盖近似同刻匹配，不要求原始 double
/// 完全相等。
bool testBpmKeepSpeedUpdatesSvAtomically()
{
    // 夹具只有一个目标 SV，不验证多个近邻候选之间的优先级选择。
    // 与新增分支不同，撤销时已有 SV 必须继续存在，并恢复其原值和原时刻。
    MMM::Logic::SessionContext          context;
    MMM::Logic::ActionController        controller(context);
    MMM::Logic::CmdCreateTimelineEvents createCommand;
    createCommand.events.push_back({ 5.0, MMM::TimingEffect::BPM, 120.0 });
    constexpr double NEAR_DESTINATION_SV_TIME = 7.0000005;
    // 该差值大于断言 near 的 1e-9，能检测撤销是否真实恢复了原始 SV 时间。
    createCommand.events.push_back(
        { NEAR_DESTINATION_SV_TIME, MMM::TimingEffect::SCROLL, 1.5 });
    controller.handleCommand(createCommand);

    const entt::entity bpmEntity =
        findTimelineEntity(context, MMM::TimingEffect::BPM);
    const entt::entity scrollEntity =
        findTimelineEntity(context, MMM::TimingEffect::SCROLL);
    controller.handleCommand(MMM::Logic::CmdUpdateBpmWithKeepSpeedSv{
        .bpmEntity   = bpmEntity,
        .newTime     = 7.0,
        .newBpm      = 240.0,
        .scrollValue = 0.5,
    });

    /// @brief 检查本场景两个已知实体的时间与数值。
    /// @param bpmTime BPM 的预期秒时间。
    /// @param bpmValue BPM 的预期数值。
    /// @param scrollTime 同一 SV 实体的预期秒时间。
    /// @param scrollValue SV 的预期倍率。
    /// @pre 两个实体仍有效；本场景要求更新原实体，而非删旧建新。
    const auto fieldsMatch = [&](double bpmTime,
                                 double bpmValue,
                                 double scrollTime,
                                 double scrollValue) {
        // 执行、撤销与重做共用同一助手，三个阶段保持相同字段检查口径。
        // 每次调用重新从 Registry 读取，不捕获上一次更新前的组件副本。
        const auto& bpm =
            context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
                bpmEntity);
        const auto& scroll =
            context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
                scrollEntity);
        // 直接读取原 scrollEntity，能够识别错误地新增替代点而未更新原点的实现。
        return near(bpm.m_timestamp, bpmTime) && near(bpm.m_value, bpmValue) &&
               near(scroll.m_timestamp, scrollTime) &&
               near(scroll.m_value, scrollValue);
    };
    if ( !fieldsMatch(7.0, 240.0, 7.0, 0.5) ) {
        // 命中近似同刻 SV 后应对齐到精确目标 7.0，不能保留那半微秒偏差。
        XERROR("BPM keep-speed command did not update existing destination SV");
        return false;
    }
    context.actionStack.undo(context);
    if ( !fieldsMatch(5.0, 120.0, NEAR_DESTINATION_SV_TIME, 1.5) ) {
        // 撤销恢复原 BPM 和原 SV 的不同时间，不能把两者都设回同一个时刻。
        XERROR("One undo did not restore BPM and existing SV");
        return false;
    }
    context.actionStack.redo(context);
    return fieldsMatch(7.0, 240.0, 7.0, 0.5);
}

/// @brief 验证所有创建与修改命令都会拒绝负 BPM，并允许零 BPM。
/// @return 单项、批量与保速联动入口均保持非负 BPM 时返回 true。
/// @note 本测试针对命令层 BPM
/// 下界，不推广为其他数值入口或所有时间线效果的范围规则。
bool testNegativeBpmMutationsAreRejected()
{
    // 只测试有限负数和零，不覆盖 NaN、无穷或上界超限的其他数值策略。
    // 使用独立空会话覆盖命令层，不依赖 ImGui 或渲染快照。
    // ActionController 是这些 BPM
    // 编辑入口共享的命令处理边界，不在此执行磁盘保存。
    MMM::Logic::SessionContext   context;
    MMM::Logic::ActionController controller(context);

    // 单项创建是最底层入口；负 BPM 不应生成实体或撤销记录。
    // 该断言同时确保非法命令不会把会话标记成可撤销变更。
    controller.handleCommand(MMM::Logic::CmdCreateTimelineEvent{
        1.0, MMM::TimingEffect::BPM, -120.0 });
    // 先从空栈开始测非法单项创建，后续栈大小才能精确区分各次合法提交。
    // 空 Registry 证明动作未执行，而非执行后又被数值计算回退。
    // 空撤销栈证明非法输入未产生隐藏的无效操作。
    if ( findTimelineEntity(context, MMM::TimingEffect::BPM) != entt::null ||
         context.actionStack.getUndoStackSize() != 0U ) {
        XERROR("Single Timeline creation accepted a negative BPM");
        return false;
    }

    // 批量创建混合负数与零值；只应保留合法的零 BPM。
    // 零值覆盖命令层的非负下边界，避免实现误改为严格大于零。
    MMM::Logic::CmdCreateTimelineEvents createCommand;
    createCommand.events.push_back({ 2.0, MMM::TimingEffect::BPM, -1.0 });
    // -1 接近下界，与 -120 配合，避免仅针对特定非法数值的处理碰巧通过。
    createCommand.events.push_back({ 3.0, MMM::TimingEffect::BPM, 0.0 });
    // 混合合法与非法项验证按条目过滤，不要求一个非法项否决整个创建批次。
    controller.handleCommand(createCommand);
    // 查找结果必须对应零值项，因为负数项应在构造 BatchAction 前被过滤。
    // 单条撤销记录确认批量命令仍保持原子提交语义。
    const entt::entity bpmEntity =
        findTimelineEntity(context, MMM::TimingEffect::BPM);
    if ( bpmEntity == entt::null ||
         !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                   .m_value,
               0.0) ||
         context.actionStack.getUndoStackSize() != 1U ) {
        XERROR("Batch Timeline creation did not enforce the zero BPM boundary");
        return false;
    }

    // 先写入正常 BPM，随后验证表格使用的单项更新无法写入负数。
    // 非法更新必须保留原值，也不得额外压入撤销动作。
    controller.handleCommand(
        MMM::Logic::CmdUpdateTimelineEvent{ bpmEntity, 3.0, 120.0 });
    controller.handleCommand(
        MMM::Logic::CmdUpdateTimelineEvent{ bpmEntity, 3.0, -120.0 });
    // 先建立 120 的有效旧值，非法更新不能通过“原本就是默认值”碰巧保持正确。
    // 组件值必须停留在前一条合法更新写入的 120。
    // 动作栈只包含批量创建与合法单项更新两条记录。
    if ( !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                   .m_value,
               120.0) ||
         context.actionStack.getUndoStackSize() != 2U ) {
        XERROR("Single Timeline update accepted a negative BPM");
        return false;
    }

    // 后面继续使用同一个合法 BPM，任何一次非法更新都可能污染后续检查基线。
    // 批量更新同样不得绕过约束；全非法批次应直接成为无操作。
    // 这覆盖时间线表格搜索替换最终下发的批量命令路径。
    MMM::Logic::CmdUpdateTimelineEvents updateCommand;
    updateCommand.events.push_back({ bpmEntity, 4.0, -60.0 });
    // 非法条目还试图移动时间，后续保速拒绝断言会检查原时间仍为 3.0。
    controller.handleCommand(updateCommand);
    // 全非法批次没有可执行条目；这里直接检查数值和撤销栈数量。
    // 撤销栈数量不变可证明未生成空 BatchAction。
    if ( !near(context.timelineRegistry
                   .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                   .m_value,
               120.0) ||
         context.actionStack.getUndoStackSize() != 2U ) {
        XERROR("Batch Timeline update accepted a negative BPM");
        return false;
    }

    // 保速联动会同时修改 BPM 与 SV；负 BPM 必须在创建 SV 前整体拒绝。
    // 原 BPM、时间和动作栈数量均应保持不变。
    controller.handleCommand(MMM::Logic::CmdUpdateBpmWithKeepSpeedSv{
        .bpmEntity   = bpmEntity,
        .newTime     = 5.0,
        .newBpm      = -30.0,
        .scrollValue = 4.0,
    });
    // 保速命令必须在组装 BPM 与 Scroll 条目前整体返回。
    // 因此测试同时确认没有额外创建同时间点的 Scroll 实体。
    const auto& bpmAfterRejectedBinding =
        context.timelineRegistry.get<const MMM::Logic::TimelineComponent>(
            bpmEntity);
    // 从真实组件读取拒绝后的状态，不用命令对象中的 newTime/newBpm 代替结果。
    if ( !near(bpmAfterRejectedBinding.m_timestamp, 3.0) ||
         !near(bpmAfterRejectedBinding.m_value, 120.0) ||
         findTimelineEntity(context, MMM::TimingEffect::SCROLL) != entt::null ||
         context.actionStack.getUndoStackSize() != 2U ) {
        XERROR("Keep-speed Timeline update accepted a negative BPM");
        return false;
    }

    // 最后写入零 BPM，确认所有负数拒绝逻辑没有误伤合法边界值。
    // 成功更新应只新增一条撤销记录。
    controller.handleCommand(
        MMM::Logic::CmdUpdateTimelineEvent{ bpmEntity, 3.0, 0.0 });
    // 从正值改为零才是可观察的成功更新，直接重复写入零可能被无变化策略跳过。
    // 零值应真实持久化到组件，而不是仅在输入框中暂存。
    // 第三条撤销记录证明边界值按正常更新流程提交。
    return near(context.timelineRegistry
                    .get<const MMM::Logic::TimelineComponent>(bpmEntity)
                    .m_value,
                0.0) &&
           context.actionStack.getUndoStackSize() == 3U;
}

/// @brief 验证选中红线批量补偿、已有绿线更新及整批历史恢复。
/// @return 混合选择只产生目标 SV，重复提交幂等且撤销重做完整时返回 true。
/// @note 使用非默认参考 BPM，确保倍率来自谱面设置而不是硬编码 120。
/// @note 直接建立夹具不产生历史，以精确断言一次批量动作的边界。
/// @note 快照或窗口是否打开不影响命令有效性，测试不引入 UI 依赖。
/// @note 秒时间保留导入舍入差，恢复断言不能用显示精度近似代替。
/// @note 修改参考 BPM 后复用同一控制器，覆盖参考值被构造期缓存的回归。
/// @note 每轮补偿只建立一条历史，不能因选中红线数量拆分撤销。
/// @note 补偿撤销只恢复 SV，参考 BPM 的独立修改不能被回滚。
bool testSelectedBpmKeepSpeedBatch()
{
    // 纯内存夹具没有项目路径、音频设备或配置文件副作用。
    // 所有实体在本例创建，句柄不与其他 Registry 混用。
    // 补偿参数与 UI 相同，由逻辑端读取当前元数据后计算。
    MMM::Logic::SessionContext context;
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    // 180 让两个倍率都不等于默认 1，可识别创建成功却没计算的问题。
    // 不设置渲染偏移，位置来自原始时间而非视觉时间。
    context.currentBeatmap->m_baseMapMetadata.preference_bpm = 180.0;
    MMM::Logic::ActionController controller(context);
    auto&                        registry = context.timelineRegistry;
    // 此助手只构造独立组件；动作本身仍通过生产控制器进入动作栈。
    // 不模拟加载器的默认 BPM 或默认 SV，避免默认点掩盖本次补偿效果。
    const auto add = [&](double time, MMM::TimingEffect effect, double value) {
        const auto entity = registry.create();
        registry.emplace<MMM::Logic::TimelineComponent>(
            entity, time, effect, value);
        return entity;
    };
    // 一项缺绿线，另一项已有绿线，两种分支共同进入一条历史。
    // 不同 BPM 能检测错误复用第一个选中项倍率的行为。
    // 第三项提供负向覆盖，不能按全谱面自动补偿。
    const auto first      = add(1.0, MMM::TimingEffect::BPM, 120.0);
    const auto second     = add(2.0, MMM::TimingEffect::BPM, 240.0);
    const auto unselected = add(3.0, MMM::TimingEffect::BPM, 360.0);
    // 零 BPM 在模型中合法，但固定 SV 无法补偿，预期无修改。
    // 插值首值虽正，整段仍不能用常量倍率抵消。
    const auto zero  = add(4.0, MMM::TimingEffect::BPM, 0.0);
    const auto curve = add(5.0, MMM::TimingEffect::BPM, 120.0);
    registry.get<MMM::Logic::TimelineComponent>(curve).m_interpolation =
        MMM::TimingInterpolation{};
    // 半微秒误差模拟格式的秒换算，不应再创建另一条绿线。
    // 原倍率故意不正确，避免更新分支被幂等返回绕过。
    // 撤销必须恢复微小时间差，不能只恢复整数秒。
    const auto existing = add(2.0000005, MMM::TimingEffect::SCROLL, 2.0);
    // beat 是位置缓存，custom 是与位置无关的格式字段。
    // 同时设置二者才能区分派生键清理与误删整个来源分组。
    auto& metadata =
        registry.get<MMM::Logic::TimelineComponent>(existing).m_metadata;
    metadata.timing_properties[MMM::TimingMetadataType::MALODY]["beat"] =
        "[2,0,1]";
    metadata.timing_properties[MMM::TimingMetadataType::MALODY]["custom"] =
        "keep";
    // 基线在夹具完成后记录，不因无效选择或循环顺序改变。
    // 空动作栈要求整批补偿成为唯一可撤销动作。
    const auto initialCount =
        registry.view<MMM::Logic::TimelineComponent>().size();
    // 重复句柄、非 BPM、失效句柄都不能扩大修改集合。
    MMM::Logic::CmdKeepSpeedForBpmEvents command{
        { first, second, first, zero, curve, existing, entt::null }
    };
    controller.handleCommand(command);
    // 按时间和类型找新增绿线，不依赖遍历顺序或实体递增规则。
    // 保存其身份供撤销后检查销毁，而非只看全表计数。
    entt::entity created = entt::null;
    for ( const auto entity : registry.view<MMM::Logic::TimelineComponent>() ) {
        const auto& timing =
            registry.get<MMM::Logic::TimelineComponent>(entity);
        if ( timing.m_effect == MMM::TimingEffect::SCROLL &&
             near(timing.m_timestamp, 1.0) )
            created = entity;
    }
    // 两条红线分别得到 1.5 和 .75；现有绿线身份不能被删除重建。
    // 对齐近似时间戳时清除派生 beat，但保留其他格式私有字段。
    // 同时约束值、定位、数量和元数据，单有绿线不能证明正确。
    // 120*1.5 与 240*.75 均应等于预设 180。
    // 总数只增一项，更新已有绿线不能删除后重建副本。
    if ( created == entt::null ||
         context.actionStack.getUndoStackSize() != 1U ||
         registry.view<MMM::Logic::TimelineComponent>().size() !=
             initialCount + 1U ||
         !near(registry.get<MMM::Logic::TimelineComponent>(created).m_value,
               1.5) ||
         !near(registry.get<MMM::Logic::TimelineComponent>(existing).m_value,
               .75) ||
         !near(
             registry.get<MMM::Logic::TimelineComponent>(existing).m_timestamp,
             2.0) ||
         timingMetadataValue(
             registry.get<MMM::Logic::TimelineComponent>(existing).m_metadata,
             MMM::TimingMetadataType::MALODY,
             "beat") ||
         timingMetadataValue(
             registry.get<MMM::Logic::TimelineComponent>(existing).m_metadata,
             MMM::TimingMetadataType::MALODY,
             "custom") != "keep" ) {
        XERROR(
            "Selected BPM keep-speed batch produced incorrect SV or metadata");
        return false;
    }
    // 源 BPM 不能被顺便规范化或删除，仍承担节拍定位职责。
    // 红线值与时间分开检查，避免只验证绿线这一半结果。
    // 插值保留证明跳过规则没有把曲线退化成普通点。
    // 红线保持数值、时间和插值结构，未选中红线也不能参与补偿。
    if ( !near(registry.get<MMM::Logic::TimelineComponent>(first).m_value,
               120.0) ||
         !near(registry.get<MMM::Logic::TimelineComponent>(second).m_timestamp,
               2.0) ||
         !near(registry.get<MMM::Logic::TimelineComponent>(unselected).m_value,
               360.0) ||
         !registry.get<MMM::Logic::TimelineComponent>(curve).m_interpolation )
        return false;
    controller.handleCommand(command);
    // 二次提交应识别出已正确的新绿线。
    // 若新增第二条历史，即使值相同也得多次撤销才能恢复。
    if ( context.actionStack.getUndoStackSize() != 1U ) return false;
    // 只撤销一次，不能循环逐条撤销掩盖批次拆散的问题。
    // 红线不是动作条目，撤销后仍应作为稳定实体存在。
    context.actionStack.undo(context);
    // 一次撤销既移除新增绿线，又恢复已有绿线的时间、值和 beat 元数据。
    if ( registry.valid(created) ||
         context.actionStack.getUndoStackSize() != 0U ||
         registry.view<MMM::Logic::TimelineComponent>().size() !=
             initialCount ||
         !near(
             registry.get<MMM::Logic::TimelineComponent>(existing).m_timestamp,
             2.0000005) ||
         !near(registry.get<MMM::Logic::TimelineComponent>(existing).m_value,
               2.0) ||
         timingMetadataValue(
             registry.get<MMM::Logic::TimelineComponent>(existing).m_metadata,
             MMM::TimingMetadataType::MALODY,
             "beat") != "[2,0,1]" )
        return false;
    // 重做使用原动作，不依赖 UI 重选或再次计算倍率。
    // 旧绿线句柄稳定，仍可查询恢复后的值。
    context.actionStack.redo(context);
    // 重做恢复同一批目标，不额外修改红线或生成多余事件。
    if ( registry.view<MMM::Logic::TimelineComponent>().size() !=
             initialCount + 1U ||
         !near(registry.get<MMM::Logic::TimelineComponent>(existing).m_value,
               .75) )
        return false;
    // 用此前未补偿的目标，播放限制失效必然新增实体或历史。
    // 已幂等目标无法区分播放拒绝和正常执行。
    context.isPlaying = true;
    controller.handleCommand(
        MMM::Logic::CmdKeepSpeedForBpmEvents{ { unselected } });
    // 播放中以及无可补偿红线的提交都不产生历史。
    // 恢复编辑后提交无效混合选择，空批次不能进入动作栈。
    // 它与播放保护是两条独立的无操作路径。
    context.isPlaying = false;
    controller.handleCommand(
        MMM::Logic::CmdKeepSpeedForBpmEvents{ { zero, curve, existing } });
    // 无效提交后历史仍为一条重做后的动作，不依赖 UI 按钮禁用。
    if ( context.actionStack.getUndoStackSize() != 1U ) return false;
    // 谱面设置修改的是 preference_bpm；复用控制器与原选择，检验读取最新值。
    // 新参考值与首条红线、已有 SV 对应速度均不同，不能误用任一旧状态。
    context.currentBeatmap->m_baseMapMetadata.preference_bpm = 270.0;
    controller.handleCommand(command);
    // 120 * 2.25 与 240 * 1.125 都等于最新参考 BPM，仍是一条批量历史。
    // 补偿本身不得修改参考 BPM；新增历史才能单独撤销这一轮补偿。
    if ( context.actionStack.getUndoStackSize() != 2U ||
         !near(registry.get<MMM::Logic::TimelineComponent>(existing).m_value,
               1.125) ||
         !near(context.currentBeatmap->m_baseMapMetadata.preference_bpm,
               270.0) )
        return false;
    // 重做后新增绿线的身份可能改变，按稳定时间与类型查找其新倍率。
    bool updatedFirst = false;
    for ( const auto entity : registry.view<MMM::Logic::TimelineComponent>() ) {
        const auto& timing =
            registry.get<MMM::Logic::TimelineComponent>(entity);
        if ( timing.m_effect == MMM::TimingEffect::SCROLL &&
             near(timing.m_timestamp, 1.0) )
            updatedFirst = near(timing.m_value, 2.25);
    }
    // 撤销只恢复本批绿线，不把谱面设置中的参考 BPM 回滚成旧值。
    // 它与最初整批创建的撤销不同，覆盖已有补偿被再次更新的路径。
    context.actionStack.undo(context);
    return updatedFirst && context.actionStack.getUndoStackSize() == 1U &&
           near(registry.get<MMM::Logic::TimelineComponent>(existing).m_value,
                .75) &&
           near(context.currentBeatmap->m_baseMapMetadata.preference_bpm,
                270.0);
}

/// @brief 验证重复时间的红线覆盖规则和 SV 插值段保护。
/// @return 同时间只生成一条绿线，段首及段内不被固定补偿破坏时返回 true。
/// @note 段尾是合法的新状态边界，应该允许普通保速点接续。
bool testSelectedBpmKeepSpeedBoundaries()
{
    MMM::Logic::SessionContext context;
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    context.currentBeatmap->m_baseMapMetadata.preference_bpm = 120.0;
    MMM::Logic::ActionController controller(context);
    auto&                        registry = context.timelineRegistry;
    const auto add = [&](double time, MMM::TimingEffect effect, double value) {
        const auto entity = registry.create();
        registry.emplace<MMM::Logic::TimelineComponent>(
            entity, time, effect, value);
        return entity;
    };
    // 同时间以较大实体值的选中项覆盖，输入顺序特意反转。
    // 只能得到一个 .5 绿线，不能按不稳定选择顺序生成两个倍率。
    const auto earlier = add(1.0, MMM::TimingEffect::BPM, 120.0);
    const auto later   = add(1.0, MMM::TimingEffect::BPM, 240.0);
    const auto start   = add(2.0, MMM::TimingEffect::BPM, 240.0);
    const auto inside  = add(2.5, MMM::TimingEffect::BPM, 240.0);
    const auto end     = add(3.0, MMM::TimingEffect::BPM, 240.0);
    // 默认曲线长一秒，2、2.5、3 秒分别为段首、内部和段尾。
    // 段首保护曲线，内部保护互斥区间，段尾允许接续。
    const auto scroll = add(2.0, MMM::TimingEffect::SCROLL, 1.0);
    registry.get<MMM::Logic::TimelineComponent>(scroll).m_interpolation =
        MMM::TimingInterpolation{};
    const auto initialCount =
        registry.view<MMM::Logic::TimelineComponent>().size();
    controller.handleCommand(MMM::Logic::CmdKeepSpeedForBpmEvents{
        { later, earlier, start, inside, end } });
    // 排除原曲线，只看新增点，避免原事件干扰倍率断言。
    // 错误创建段首或内部点会使时间集合检查失败。
    std::size_t compensated = 0;
    for ( const auto entity : registry.view<MMM::Logic::TimelineComponent>() ) {
        const auto& timing =
            registry.get<MMM::Logic::TimelineComponent>(entity);
        if ( timing.m_effect != MMM::TimingEffect::SCROLL || entity == scroll )
            continue;
        // 只允许重复时间合并后的点和插值段尾，二者都应得到 .5 倍率。
        if ( (!near(timing.m_timestamp, 1.0) &&
              !near(timing.m_timestamp, 3.0)) ||
             !near(timing.m_value, .5) )
            return false;
        ++compensated;
    }
    // 任一合法目标缺失都失败，全部跳过不能伪装安全通过。
    // 也必须保留插值描述，否则数量正确仍可能破坏段落。
    if ( compensated != 2U ||
         !registry.get<MMM::Logic::TimelineComponent>(scroll).m_interpolation )
        return false;
    context.actionStack.undo(context);
    // 段落完整意味着不必重新创建曲线或设置参数。
    // 此处只约束显式编辑结果和历史，不对连续播放性能作结论。
    // 撤销只移除补偿点，原插值段与全部红线仍然存在。
    return registry.view<MMM::Logic::TimelineComponent>().size() ==
               initialCount &&
           registry.get<MMM::Logic::TimelineComponent>(scroll)
               .m_interpolation.has_value();
}

/// @brief 验证未进入撤销栈的元数据编辑仍会参与未保存状态判断。
/// @return 标脏、保存和清空语义符合预期时返回 true。
/// @note markSaved 仅更新内存中的保存基线，不调用文件写入或验证磁盘内容。
/// @note 不可撤销的脏标记与 undo/redo 历史索引是不同状态，空栈也可以未保存。
bool testNonUndoableDirtyState()
{
    // 仅验证显式状态操作，不据此断言所有业务编辑命令都已正确发送脏通知。
    // 不实例化 ActionController，这个场景只检查动作栈自身的脏状态协议。
    MMM::Logic::SessionContext context;
    // 初始空栈应为清洁状态，后续标脏必须能与这个正向基线区分。
    if ( context.actionStack.isDirty() ) {
        XERROR("A new action stack was unexpectedly dirty");
        return false;
    }

    context.actionStack.markDirty();
    // 不推入可撤销命令，直接验证独立脏状态能参与 isDirty 判断。
    if ( !context.actionStack.isDirty() ) {
        // markDirty
        // 后仍清洁会让元数据修改遗漏保存提示，即使没有可撤销动作也应失败。
        XERROR("Non-undoable metadata changes were not marked dirty");
        return false;
    }

    context.actionStack.markSaved();
    // 不模拟文件保存成功或失败，只检查动作栈接受“已保存”通知后的状态。
    // 保存基线应清除不可撤销变更的脏标记，不能仅比较 undo 栈长度。
    if ( context.actionStack.isDirty() ) {
        XERROR("Saving did not clear non-undoable metadata changes");
        return false;
    }

    const auto asyncSaveRevision = context.actionStack.captureSaveRevision();
    // 捕获动作只读取令牌，不应提前清理当前状态或为后续修改预留保存点。
    context.actionStack.markDirty();
    // 后台任务只能确认创建快照时的修订；期间的新修改必须阻止旧结果清脏。
    if ( context.actionStack.markSavedIfUnchanged(asyncSaveRevision) ||
         !context.actionStack.isDirty() ) {
        XERROR("A stale asynchronous save cleared newer changes");
        return false;
    }
    const auto latestRevision = context.actionStack.captureSaveRevision();
    // 未再修改时，同一修订对应的完成结果应正常建立新保存基线。
    // 这里复用栈外修改覆盖最小场景；可撤销动作、undo 和 redo
    // 由相同修订计数保护。
    if ( !context.actionStack.markSavedIfUnchanged(latestRevision) ||
         context.actionStack.isDirty() ) {
        XERROR("The current asynchronous save revision was not accepted");
        return false;
    }

    // 保存和清空是两条独立重置入口，再标脏一次才能确保 clear
    // 不是借用已清洁状态。
    context.actionStack.markDirty();
    // 再次推进修订后 clear 应建立新会话基线，不继承此前异步令牌的身份。
    context.actionStack.clear();
    // 清空后恢复新会话语义，不能继续保留旧项目的不可撤销变更标记。
    // 再次标脏后清空，覆盖会话关闭或重新载入时不能遗留未保存提示的语义。
    if ( context.actionStack.isDirty() ) {
        XERROR("Clearing the action stack kept non-undoable changes dirty");
        return false;
    }
    return true;
}

/// @brief 模板从权威红线定位整组，并保持单次撤销及失败无部分写入。
/// @return 实际组件落点、元数据、历史和实例检查全部成立时返回真。
/// @note 模板请求中不携带预先算好的事件，测试可发现误用旧 UI BPM 的实现。
/// @note 请求没有预展开事件，落点必须由提交时的 BPM 决定。
/// @note 普通 HS 允许负值，不能因模板校验误伤效果语义。
/// @note 检查真实注册表，而非只检查命令的模板字段。
bool testTemplatePlacementTransaction()
{
    MMM::Logic::SessionContext context;
    // 实例令牌来自真实谱面对象，不能用常量伪造身份检查成功。
    // 此夹具不打开项目包，生命周期仅由当前独立上下文保持。
    // 控制器读到的红线完全来自真实创建和更新命令。
    // 因此可以覆盖从命令队列定义到实际实体写入的完整转换。
    // 测试结束自动释放值状态，不需要文件清理。
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    MMM::Logic::ActionController controller(context);
    controller.handleCommand(
        MMM::Logic::CmdCreateTimelineEvent{ 0, MMM::TimingEffect::BPM, 100 });
    const auto bpmEntity = findTimelineEntity(context, MMM::TimingEffect::BPM);
    // 请求的来源按 100 BPM 定义，但提交前目标红线已经改成 200 BPM。
    // 半拍应对应 150 ms，不能继续用窗口预览中的 300 ms。
    MMM::TimingTemplate draft;
    draft.m_variable = MMM::TimingVariable::Beat;
    MMM::TimingTemplatePoint before, anchor;
    before.m_offset                         = -.5;
    before.m_timing.m_timingEffect          = MMM::TimingEffect::SCROLL;
    before.m_timing.m_timingEffectParameter = 100;
    anchor.m_timing.m_timingEffect          = MMM::TimingEffect::HS;
    anchor.m_timing.m_timingEffectParameter = -2;
    anchor.m_timing.m_metadata
        .timing_properties[MMM::TimingMetadataType::OSU]["volume"] = "40";
    draft.m_points = { before, anchor };
    draft.m_anchor = 1;
    MMM::Logic::CmdCreateTimelineEvents command;
    command.templateDefinition    = draft;
    command.templateAnchorSeconds = 2;
    command.templateBeatmapInstanceId =
        reinterpret_cast<std::uintptr_t>(context.currentBeatmap.get());
    controller.handleCommand(
        MMM::Logic::CmdUpdateTimelineEvent{ bpmEntity, 0, 200 });
    // 创建和更新红线已有两条历史，模板应恰好追加一条。
    // 后续失败均以这条已成功历史为基线，避免空场景假通过。
    // 通过实际实体的元数据验证从模板到批量动作的完整复制。
    const auto baseline = context.actionStack.getUndoStackSize();
    controller.handleCommand(command);
    const auto* scroll = findTimeline(context, MMM::TimingEffect::SCROLL);
    const auto* hs     = findTimeline(context, MMM::TimingEffect::HS);
    if ( !scroll || !hs || !near(scroll->m_timestamp, 1.85) ||
         !near(hs->m_timestamp, 2) || !near(hs->m_value, -2) ||
         hs->m_metadata.timing_properties !=
             anchor.m_timing.m_metadata.timing_properties ||
         context.actionStack.getUndoStackSize() != baseline + 1 )
        return false;
    // 一次撤销移除整组，重做保留当次已决定的落点和来源属性。
    // 历史重做不再受后来目标 BPM 换算影响。
    context.actionStack.undo(context);
    if ( findTimeline(context, MMM::TimingEffect::SCROLL) ||
         findTimeline(context, MMM::TimingEffect::HS) )
        return false;
    context.actionStack.redo(context);
    scroll = findTimeline(context, MMM::TimingEffect::SCROLL);
    if ( !scroll || !near(scroll->m_timestamp, 1.85) ) return false;
    // 目标 HS 段内部将拒绝另一组；先合法的 Scroll 也不能提前写入。
    // 先建立占用区间，再观察失败后实体数量与撤销栈都保持不变。
    MMM::Logic::CmdCreateTimelineEvent segment{ 3, MMM::TimingEffect::HS, 1 };
    segment.interpolation             = MMM::TimingInterpolation{};
    segment.interpolation->m_duration = 2;
    controller.handleCommand(segment);
    const auto count =
        context.timelineRegistry.view<MMM::Logic::TimelineComponent>().size();
    const auto history            = context.actionStack.getUndoStackSize();
    command.templateAnchorSeconds = 4;
    controller.handleCommand(command);
    if ( context.timelineRegistry.view<MMM::Logic::TimelineComponent>()
                 .size() != count ||
         context.actionStack.getUndoStackSize() != history )
        return false;
    // 旧实例窗口和负实际落点都不能向当前谱面写入任何条目。
    // 这些失败不得挤掉现有撤销历史或触发空批次动作。
    // 当前 200 BPM 半拍是 150 ms，基准 50 ms 将使提前点为负。
    // 领域放置应拒绝整个组，不夹紧到零秒或跳过这一项。
    // 随后将目标放远但撤销实例身份，单独覆盖旧窗口提交路径。
    // 合法数值不能弥补失效谱面身份，两个条件都必须成立。
    command.templateAnchorSeconds = .05;
    controller.handleCommand(command);
    command.templateAnchorSeconds     = 8;
    command.templateBeatmapInstanceId = 0;
    controller.handleCommand(command);
    // 最后同时比较实体与历史，证明失败没有分配物件或撤销记录。
    // 不依赖 UI 弹窗显隐，也不需要实际音频或联机设备。
    // 协作广播仍由既有对象变更路由观察批量动作产生的实体修改。
    return context.timelineRegistry.view<MMM::Logic::TimelineComponent>()
                   .size() == count &&
           context.actionStack.getUndoStackSize() == history;
}

/// @brief 验证测量 BPM 替换对旧红绿线逐段保速并可整体撤销。
/// @return 所有段的实际缓存速度、特效和参考 BPM 均正确时返回 true。
/// @note 测试真实 ScrollCache，避免只检查生成的绿线数值却遗漏基准变化。
/// @details 样本覆盖旧绿线、旧红线重置和新红线新增的三个速度边界。
/// 还检查 Jump 后的积分位置，证明保速没有只在采样点碰巧成立。
/// 比较缓存中原始速度，避免 UI 线性映射开关掩盖变速错误。
/// 显式参考值设置为 120，而旧最长 BPM 为 240，确保基准规则生效。
/// 旧绿线和旧红线不处于同刻，覆盖重置与继续滚动两个分支。
/// 新红线在 3 秒改变 BPM，检测新增红线同刻补偿。
/// 样本还覆盖新红线之后的尾段，防止只修复旧时间点。
bool testMeasuredBpmReplacementKeepsVisualSpeed()
{
    MMM::Logic::SessionContext context;
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    context.currentBeatmap->m_baseMapMetadata.preference_bpm = 120.0;
    context.currentBeatmap->m_baseMapMetadata.map_length     = 8.0;
    // 参考 BPM 与旧最长段 BPM 故意不同，检测缓存是否误用最长段。
    // 独立会话动作历史不继承其他测试先前的编辑记录。
    MMM::Logic::ActionController controller(context);
    auto&                        registry = context.timelineRegistry;
    const auto add = [&](double time, MMM::TimingEffect effect, double value) {
        // 真实 ECS 组件是命令处理器的权威输入，不使用领域容器代替。
        // 每种效果给定独立时刻，便于定位遗漏的状态边界。
        registry.emplace<MMM::Logic::TimelineComponent>(
            registry.create(),
            MMM::Logic::TimelineComponent{ time, effect, value });
    };
    // 旧绿线在 1 秒将速度加倍，旧红线在 2 秒重置 SV；两处均须成为补偿边界。
    add(0.0, MMM::TimingEffect::BPM, 120.0);
    add(1.0, MMM::TimingEffect::SCROLL, 2.0);
    add(2.0, MMM::TimingEffect::BPM, 240.0);
    add(2.5, MMM::TimingEffect::JUMP, 50.0);
    add(2.7, MMM::TimingEffect::HS, 0.5);
    // Jump 和 HS 是非 BPM 特效，替换时须保留原值与原时刻。
    // 旧缓存先按原红绿线重建，速度断言来自运行时公式。

    MMM::Config::EditorConfig config;
    config.visual.enableLinearScrollMapping = false;
    MMM::Logic::System::ScrollCache cache;
    const auto                      refresh = [&] {
        // 替换和撤销后都重建缓存，避免拿旧的派生状态断言。
        cache.rebuild(registry, config, context.currentBeatmap.get());
    };
    refresh();
    const std::array<double, 4> samples{ 0.5, 1.5, 2.5, 3.5 };
    std::array<double, 4>       originalSpeeds;
    for ( std::size_t i = 0; i < samples.size(); ++i )
        originalSpeeds[i] = cache.getSpeedAt(samples[i]);
    const double originalPosition = cache.getUnscaledRawAbsY(4.0);
    // 四个样本落在每个状态边界后的稳定区间。
    // 绝对位置样本跨过 Jump，能检测位移幅度变化。

    MMM::Logic::CmdReplaceBeatmapTimings command;
    command.keepNonBpmTimings = true;
    for ( const auto& [time, bpm] :
          { std::pair{ 0.0, 180.0 }, std::pair{ 3.0, 90.0 } } ) {
        // 来源时间戳是毫秒，内部 ECS 时间由命令转换为秒。
        // 新红线与旧红线不完全重合，用于检测遗漏旧边界。
        MMM::Timing timing;
        timing.m_timestamp             = time * 1000.0;
        timing.m_timingEffect          = MMM::TimingEffect::BPM;
        timing.m_timingEffectParameter = bpm;
        command.timings.push_back(timing);
    }
    controller.handleCommand(command);
    // 命令一次提交红线、补偿绿线和参考元数据，再观察缓存状态。
    refresh();
    for ( std::size_t i = 0; i < samples.size(); ++i ) {
        if ( !near(cache.getSpeedAt(samples[i]), originalSpeeds[i]) ) {
            XERROR("Measured BPM replacement changed visual scroll speed");
            return false;
        }
    }
    // Jump 以当前速度形成位移，等速也应让后续绝对位置保持一致。
    // 只匹配瞬时速度仍可能遗漏 Jump 导致的累计位置变化。
    // 特效实体必须仍存在，不能通过删除 Jump 伪造位置一致。
    if ( !near(cache.getUnscaledRawAbsY(4.0), originalPosition) ||
         !findTimeline(context, MMM::TimingEffect::JUMP) ||
         !findTimeline(context, MMM::TimingEffect::HS) ||
         context.currentBeatmap->m_baseMapMetadata.preference_bpm != 120.0 )
        return false;
    context.actionStack.undo(context);
    refresh();
    // 一次撤销应删除生成的补偿线，并恢复原有五条时间点。
    // 撤销后重新计算速度，不能只检查组件数量。
    if ( registry.view<MMM::Logic::TimelineComponent>().size() != 5 ||
         !near(cache.getSpeedAt(1.5), originalSpeeds[1]) )
        return false;
    return true;
}

/// @brief 验证缺失参考 BPM 和曲线时拒绝保速替换，显式设置与替换同撤销。
/// @return 拒绝无副作用、有效设置可撤销恢复零值时返回 true。
/// @details 参考值作为命令的一部分进入同一动作，不依赖另一个元数据命令。
/// 旧曲线拒绝须发生在动作入栈之前，避免部分红线替换。
/// 测试先以缺失参考值拒绝，再以同一命令显式补足并成功提交。
/// 成功提交后撤销必须恢复未设置状态，不能退化为首条新红线 BPM。
/// 最后插入旧曲线，确认预检在动作执行之前完成。
/// 三个阶段共用同一控制器以检查历史记录没有意外累积。
/// 缺失参考值时先从旧缓存读取速度，再验证新参考值不会改变屏幕速度。
/// 原谱面没有显式参考值，撤销也必须恢复这个缺省状态。
bool testMeasuredBpmReplacementRequiresReference()
{
    MMM::Logic::SessionContext context;
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    context.currentBeatmap->m_baseMapMetadata.preference_bpm = 0.0;
    context.currentBeatmap->m_baseMapMetadata.map_length     = 10.0;
    // 零值代表目标未设置参考 BPM，不使用来源首红线隐式填入。
    MMM::Logic::ActionController controller(context);
    auto&                        registry = context.timelineRegistry;
    // 旧缓存以唯一的 120 BPM 红线为隐式基准，绿线把原速放大为 1.5 倍。
    registry.emplace<MMM::Logic::TimelineComponent>(
        registry.create(),
        MMM::Logic::TimelineComponent{ 0.0, MMM::TimingEffect::BPM, 120.0 });
    registry.emplace<MMM::Logic::TimelineComponent>(
        registry.create(),
        MMM::Logic::TimelineComponent{ 0.0, MMM::TimingEffect::SCROLL, 1.5 });
    MMM::Config::EditorConfig config;
    config.visual.enableLinearScrollMapping = false;
    MMM::Logic::System::ScrollCache cache;
    cache.rebuild(registry, config, context.currentBeatmap.get());
    const double                         originalSpeed = cache.getSpeedAt(1.0);
    MMM::Logic::CmdReplaceBeatmapTimings command;
    command.keepNonBpmTimings = true;
    MMM::Timing red;
    red.m_timingEffect          = MMM::TimingEffect::BPM;
    red.m_timingEffectParameter = 180.0;
    command.timings.push_back(red);
    // 预先放入有效来源红线；拒绝不能误归因于空输入。
    // 无显式参考值不得根据新 BPM 猜测，也不能创建撤销记录。
    controller.handleCommand(command);
    if ( context.actionStack.getUndoStackSize() != 0 ||
         registry.view<MMM::Logic::TimelineComponent>().size() != 2 )
        return false;
    command.referenceBpmToSet = 150.0;
    controller.handleCommand(command);
    cache.rebuild(registry, config, context.currentBeatmap.get());
    // 显式参考 BPM 与替换同批提交，恰好增加一条撤销记录。
    if ( context.actionStack.getUndoStackSize() != 1 ||
         context.currentBeatmap->m_baseMapMetadata.preference_bpm != 150.0 ||
         !near(cache.getSpeedAt(1.0), originalSpeed) )
        return false;
    context.actionStack.undo(context);
    // 撤销恢复原始零值，而非回退为新红线的 180 BPM。
    // 元数据与 Timeline 任一残留都说明动作没有保持整体边界。
    if ( context.currentBeatmap->m_baseMapMetadata.preference_bpm != 0.0 ||
         registry.view<MMM::Logic::TimelineComponent>().size() != 2 )
        return false;

    // 旧滚动曲线不能由若干离散补点精确替代，拒绝且不增加历史。
    MMM::Logic::TimelineComponent curve{ 0.0, MMM::TimingEffect::SCROLL, 1.0 };
    curve.m_interpolation = MMM::TimingInterpolation{};
    // 曲线参数形状不参与拒绝判定；其语义是连续变化而非普通点。
    registry.emplace<MMM::Logic::TimelineComponent>(registry.create(), curve);
    controller.handleCommand(command);
    // 曲线仍在原地，历史仍为空，证明没有做部分替换。
    return context.actionStack.getUndoStackSize() == 0 &&
           registry.view<MMM::Logic::TimelineComponent>().size() == 3;
}

/// @brief 用实际 ScrollCache 验证范围内等速和范围外的原节奏恢复。
/// @details 曲线尾刚好接到起点；后续依次覆盖反向、Malody 继承、普通红线
/// 重置、停止以及终点补点。中段 Jump 用来验证累计位置而不仅是当前速度。
/// @note 不通过原公式反推预期像素；用同一个真实缓存分别重建编辑前后状态。
/// @note 无需 UI、磁盘或外部音源；会话自己的历史栈完成组件恢复。
/// @return 计划拒绝路径无写入，成功路径维持速度及积分，撤销恢复实体数。
bool testRangedBpmCompensation()
{
    using MMM::TimingEffect;
    using namespace MMM::Logic;
    SessionContext context;
    context.currentBeatmap = std::make_shared<MMM::BeatMap>();
    // 与目标 BPM 不同的固定基准，防止基准跟着变动时表面上仍保持同一倍率。
    // map_length 覆盖全部样点，并使结束边界独立于谱面尾。
    context.currentBeatmap->m_baseMapMetadata.preference_bpm = 120.0;
    context.currentBeatmap->m_baseMapMetadata.map_length     = 8.0;
    auto&      registry = context.timelineRegistry;
    const auto add      = [&](double       time,
                              TimingEffect effect,
                              double       value) -> TimelineComponent& {
        // 注册表会决定同刻事件次序；用真实实体构建与缓存一致的输入。
        return registry.emplace<TimelineComponent>(
            registry.create(), time, effect, value);
    };
    // 第一条红线的尾值 150 与段首 120 不同，能够识别错误的起点继承。
    // 曲线在新范围左端正好结束，不能被当作交叠或让虚拟尾覆盖新的红线。
    // 左端后的采样涵盖红线再次变化之前的区间，能检测缺少起点补偿。
    auto& initial    = add(0.0, TimingEffect::BPM, 120.0);
    auto& curve      = initial.m_interpolation.emplace();
    curve.m_duration = 1.0;
    curve.m_endValue = 150.0;
    // 原速取目标开始前的有效倍率，不能默认为 1。
    add(.5, TimingEffect::SCROLL, 1.25);
    // 反向段上的位移脉冲必须按负速度积分。
    // 放在两条红绿线之间，避免同时测试不同类型同刻触发顺序。
    add(2.0, TimingEffect::SCROLL, -2.0);
    add(2.5, TimingEffect::JUMP, 75.0);
    auto& inherited = add(3.0, TimingEffect::BPM, 240.0);
    // 格式域的存在本身决定继承行为，不读取具体扩展字段的文本。
    // 这个红线改值以后仍须保留其来源属性。
    inherited.m_metadata
        .timing_properties[MMM::TimingMetadataType::MALODY]["probe"] = "keep";
    add(4.0, TimingEffect::BPM, 60.0);
    // 普通红线将负速复位，再用显式零值形成独立停滚段。
    // 恢复端点前的 1.5 是生效倍率，需要在新恢复红线后补回。
    add(4.5, TimingEffect::SCROLL, 0.0);
    add(5.25, TimingEffect::SCROLL, 1.5);
    // 终点之后有另一条未触及的普通红线，确保原来的后续变化仍能重置。
    // 6 秒没有原事件，必须确实产生恢复边界，不能借 7 秒的普通红线掩盖错误。
    add(7.0, TimingEffect::BPM, 100.0);
    // 与运行时使用同一个遍历顺序；复制组件不会标脏或预留实体槽。
    const auto view          = registry.view<const TimelineComponent>();
    const auto originalCount = view.size();
    std::vector<SpeedTimingPoint> baseline;
    for ( const auto entity : view ) {
        const auto& point = view.get<const TimelineComponent>(entity);
        // 与 MCP 捕获一致，Jump 留在运行时但不参与基础速度规划。
        if ( point.m_effect == TimingEffect::BPM ||
             point.m_effect == TimingEffect::SCROLL )
            baseline.push_back({ entity, point });
    }
    // 范围跨越曲线时整批拒绝；预算不足也不能留下部分补偿。
    // 有意给后一例保留合法区间，只减少展开名额，区分两类拒绝的原因。
    // 第一例覆盖红线曲线内部；同一曲线仅在下一次合法规划中作为起点前态。
    if ( planBpmRangeWithScrollCompensation(baseline, .5, 6, 180, 120, 128) ||
         planBpmRangeWithScrollCompensation(baseline, 1, 6, 180, 120, 2) )
        return false;
    // 正常规划仍不在会话中留下注入点；下面通过动作写入预览的内容。
    auto planned =
        planBpmRangeWithScrollCompensation(baseline, 1, 6, 180, 120, 128);
    if ( !planned || planned->empty() || view.size() != originalCount )
        return false;
    MMM::Config::EditorConfig config;
    // 线性映射会掩盖任何作用于基础速度的错误，必须在非线性模式下比较。
    config.visual.enableLinearScrollMapping = false;
    System::ScrollCache cache;
    const auto          refresh = [&] {
        // 强制从权威事件重建。否则可能在提交后读取编辑前的缓存而得到假阳性。
        cache.rebuild(registry, config, context.currentBeatmap.get());
    };
    refresh();
    // 在曲线内部、起止点、反向、停滚和恢复后的区间连续观测实际积分。
    // 相同速度但不同 Jump 位移会让绝对位置断言失败。
    const std::array times{ .25, 1.0, 1.3, 2.2, 2.6, 3.5,
                            4.1, 4.8, 5.9, 6.0, 6.5, 7.5 };
    const auto       measure = [&] {
        // 两个观测量从相同运行时快照读取，保证时间点和积分状态一致。
        std::array<std::pair<double, double>, times.size()> values;
        for ( std::size_t i = 0; i < times.size(); ++i )
            values[i] = { cache.getSpeedAt(times[i]),
                          cache.getUnscaledRawAbsY(times[i]) };
        return values;
    };
    // 保存基线之后才执行动作，测量器始终访问同一个会话。
    const auto before  = measure();
    const auto matches = [&] {
        refresh();
        const auto after = measure();
        // 逐点比较而非取平均，避免前后的速度误差或正反向位移相抵。
        for ( std::size_t i = 0; i < times.size(); ++i ) {
            if ( !near(before[i].first, after[i].first) ||
                 !near(before[i].second, after[i].second) ) {
                XERROR("Ranged BPM compensation changed scroll mapping at {}",
                       times[i]);
                return false;
            }
        }
        return true;
    };
    // 通过正常动作栈执行，复核撤销会移除所有恢复点和补偿点。
    context.actionStack.pushAndExecute(
        std::make_unique<BatchTimelineAction>(std::move(*planned), "range bpm"),
        context);
    // 自动新增的多条红绿线要与原地更新共同进入同一历史记录。
    // 数值相同也可能来自误写参考值，所以单独核对谱面元数据。
    if ( !matches() || context.actionStack.getUndoStackSize() != 1 ||
         context.currentBeatmap->m_baseMapMetadata.preference_bpm != 120.0 )
        return false;
    context.actionStack.undo(context);
    // 回退后重新取速度和积分，并检查自动补入的实体都已移除。
    // 重建后的积分位置必须与首次观测一致，不能仅靠实体数判断撤销成功。
    return matches() && view.size() == originalCount;
}

}  // namespace

/// @brief 运行批量 Timeline 创建元数据测试。
/// @return 全部测试通过时返回 0。
/// @note 包含创建、更新、BPM/SV 联动、负值拒绝与独立脏状态，不只检查 metadata。
int main()
{
    // 日志区分夹具建立、命令执行和历史恢复阶段，整体退出码仍是最终通过依据。
    // 本测试无需真实 ImGui 上下文，元数据与动作恢复直接走共享逻辑入口。
    // 测试不接收外部路径，所有实体和元数据都在本次进程内按确定顺序构造。
    // 各场景独立创建上下文，短路失败不会影响下一次运行的动作栈初态。
    // 退出零才表示全部场景均已运行，不能只凭没有错误日志判断每项都执行过。
    return testTemplatePlacementTransaction() &&
                   testBatchCreatePreservesMetadata() &&
                   testBatchUpdateIsAtomic() && testBatchDeleteIsAtomic() &&
                   testBpmKeepSpeedCreatesSvAtomically() &&
                   testBpmKeepSpeedUpdatesSvAtomically() &&
                   testSelectedBpmKeepSpeedBatch() &&
                   testSelectedBpmKeepSpeedBoundaries() &&
                   testMeasuredBpmReplacementKeepsVisualSpeed() &&
                   testRangedBpmCompensation() &&
                   testMeasuredBpmReplacementRequiresReference() &&
                   testNegativeBpmMutationsAreRejected() &&
                   testNonUndoableDirtyState()
               ? 0
               : 1;
}
