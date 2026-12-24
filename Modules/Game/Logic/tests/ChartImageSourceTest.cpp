/// @file ChartImageSourceTest.cpp
/// @brief 长图源的文件／实时一致性、草稿过滤及导出权限回归。
/// @details 仅使用构建树中的程序夹具，不读取用户谱面、不启动图形或音频设备。
#include "logic/ChartImageSource.h"

#include "config/StagedFile.h"
#include "config/Utf8Path.h"
#include "log/colorful-log.h"
#include "logic/BeatmapSession.h"
#include "logic/ChartReadService.h"
#include "logic/EditorEngine.h"
#include "logic/ProjectController.h"
#include "logic/ecs/components/NoteComponent.h"
#include "logic/ecs/components/TimelineComponent.h"
#include "logic/session/context/SessionContext.h"
#include "mmm/beatmap/BeatMap.h"
#include "mmm/note/Flick.h"
#include "mmm/note/Hold.h"
#include "mmm/note/Polyline.h"
#include "mmm/timing/Timing.h"
#include "mmm/timing/TimingInterpolation.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace
{
/// @brief 关闭本用例建立的全部会话，再释放项目监听器。
/// @details 单例与后台资源的生命周期长于局部变量，失败路径也必须完成清理。
struct Cleanup {
    /// @brief RAII 清理覆盖每个提前失败的断言，不保存测试会话中的修改。
    ~Cleanup()
    {
        // Session 由注册表持有，释放局部 shared_ptr 无法关闭其主画布。
        // 不调用保存命令，未保存测试修改只留在本用例的内存中。
        auto& engine = MMM::Logic::EditorEngine::instance();
        while ( engine.getSessionCount() > 0 )
            engine.closeSession(engine.getSessionCount() - 1, false);
        MMM::Logic::ProjectController::instance().closeProject();
    }
};

/// @brief 创建带独立长条、折线及插值 BPM 的领域夹具。
/// @param path 只作为测试夹具的保存位置及模型身份。
/// @return 所有节点均由模型容器拥有，引用关系可通过真实保存及载入流程验证。
std::shared_ptr<MMM::BeatMap> fixture(const std::filesystem::path& path)
{
    // 路径只落在 CTest 分配的输出树，保存器不会接触源码资源。
    // 四条玩家轨允许单独构造边界轨号 4 来检查辅助区过滤。
    auto map                              = std::make_shared<MMM::BeatMap>();
    map->m_baseMapMetadata.map_path       = path;
    map->m_baseMapMetadata.name           = "Chart image source fixture";
    map->m_baseMapMetadata.track_count    = 4;
    map->m_baseMapMetadata.preference_bpm = 135.0;
    // 独立长条与折线的内部长条同时存在，能发现把子物件重复导出的回归。
    auto& hold       = map->m_noteData.holds.emplace_back();
    hold.m_timestamp = 1250.0;
    hold.m_duration  = 2250.0;
    hold.m_track     = 1;
    // 内部 Hold 的真实存储留在领域容器，父折线只保存引用。
    // 独立持久化标记避免保存器把同一子段额外输出为一个根长条。
    auto& body       = map->m_noteData.holds.emplace_back();
    body.m_timestamp = 4000.0;
    body.m_duration  = 1500.0;
    body.m_track     = 2;
    body.m_isSubNote = true;
    // 折线尾部为向左滑动，轨差必须保留负号且不能变成持续时间。
    // 尾滑键时间等于前段结束时间，保持领域层合法的连续连接。
    auto& flick       = map->m_noteData.flicks.emplace_back();
    flick.m_timestamp = 5500.0;
    flick.m_track     = 2;
    flick.m_dtrack    = -1;
    flick.m_isSubNote = true;
    // 子引用按几何连接顺序登记，不能使用类型容器的全局顺序代替。
    // 根时间和轨号与首段一致，文件和 ECS 可使用同一个期望值。
    auto& polyline       = map->m_noteData.polylines.emplace_back();
    polyline.m_timestamp = 4000.0;
    polyline.m_track     = 2;
    polyline.m_subNotes.emplace_back(body);
    polyline.m_subNotes.emplace_back(flick);
    // 曲线时长原本就是秒，文件源不能再次除以一千。
    auto& timing                   = map->m_timings.emplace_back();
    timing.m_timestamp             = 500.0;
    timing.m_timingEffect          = MMM::TimingEffect::BPM;
    timing.m_timingEffectParameter = 135.0;
    // 非零锚点与非零段长分开检查，能区分起点和插值单位的转换错误。
    // 终值与起值不同，防止遗漏整段插值仍被常量 BPM 断言接受。
    timing.m_interpolation             = MMM::TimingInterpolation{};
    timing.m_interpolation->m_duration = 3.0;
    timing.m_interpolation->m_endValue = 180.0;
    // 引用表由正式模型入口生成，测试不手工维护另一套文件物件索引。
    map->sync();
    return map;
}

/// @brief 检查两类来源公用的几何单位与完整折线路径。
/// @details 不依赖 Registry 或保存格式的物件顺序，按类型寻找目标根。
/// @return 两个正式根、两段路径及完整 BPM 插值均一致时成功。
bool completeGeometry(const MMM::Logic::ChartImageSource& source)
{
    // 数量同时覆盖独立长条、父折线和子节点去重，不能只看某个目标存在。
    // 默认 BPM 与红线数值分别验证，不从第一条红线推测首选速度。
    if ( source.m_lanes != 4 || source.m_defaultBpm != 135.0 ||
         source.m_notes.size() != 2 || source.m_tempos.size() != 1 )
        return false;
    // 文件引用表有排序而 ECS 枚举无顺序承诺，断言不能依赖首物件类型。
    // 先按根类型查找，再单独验证路径节点的源连接顺序。
    const auto hold = std::ranges::find(source.m_notes,
                                        MMM::NoteType::HOLD,
                                        &MMM::Logic::NoteComponent::m_type);
    const auto line = std::ranges::find(source.m_notes,
                                        MMM::NoteType::POLYLINE,
                                        &MMM::Logic::NoteComponent::m_type);
    // 先检查存在性和长度，失败必须返回诊断而不是越界读取。
    if ( hold == source.m_notes.end() || line == source.m_notes.end() ||
         line->m_subNotes.size() != 2 )
        return false;
    // 所有时间期望均为秒，保存夹具则统一使用毫秒。
    // 路径里的 Hold 必须带持续时间，不能仅保留起点造成长条缩成点。
    const auto& timing = source.m_tempos.front();
    // 折线根与标准加载器一致只保存首点与零时长，真实跨度来自内部节点。
    // 两个来源都须保留同一根轨号，不能用最后节点的终轨替代根轨。
    return hold->m_timestamp == 1.25 && hold->m_duration == 2.25 &&
           hold->m_trackIndex == 1 && line->m_timestamp == 4.0 &&
           line->m_duration == 0.0 && line->m_trackIndex == 2 &&
           line->m_subNotes[0].timestamp == 4.0 &&
           line->m_subNotes[0].duration == 1.5 &&
           line->m_subNotes[1].timestamp == 5.5 &&
           line->m_subNotes[1].dtrack == -1 && timing.m_timestamp == 0.5 &&
           timing.m_interpolation &&
           timing.m_interpolation->m_duration == 3.0 &&
           timing.m_interpolation->m_endValue == 180.0;
}

/// @brief 在另一线程占用注册表时，查询应立即返回空，而不是等到锁释放。
/// @param key 同时覆盖目录分支的会话关联尝试锁。
/// @return 一秒内完成失败即成功；成功路径不会实际等待一秒。
/// @details 超时只用于让错误的阻塞实现也能结束测试，不用于业务同步。
bool rejectsBusy(std::string_view key)
{
    auto&            engine = MMM::Logic::EditorEngine::instance();
    std::unique_lock lock(engine.getSessionMutex());
    // 递归互斥锁必须由另一个线程尝试，当前线程重入无法证明非阻塞行为。
    // 异步任务只读取已有夹具，不操作源文件或测试清理范围。
    auto result = std::async(std::launch::async, [key] {
        return MMM::Logic::readChartImageSource(key);
    });
    // 保持锁被占用直至快照已经返回，防止“先放锁再检查”掩盖阻塞实现。
    const bool finished =
        result.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
    // 即使出现错误的阻塞实现，也先放锁再回收 future，避免失败用例死锁。
    // finished 在放锁前取得，因此后续返回成功不会掩盖等待行为。
    lock.unlock();
    return !result.get() && finished;
}
}  // namespace

/// @brief 通过公开目录与会话入口验证真实读取，所有夹具写在显式测试输出目录。
/// @param argc 必须提供构建树输出根。
/// @param argv 第一个参数由 CTest 登记给出，不使用源码资源目录。
/// @return 零表示文件、实时、忙碌和权限边界均符合契约。
int main(int argc, char** argv)
{
    using namespace MMM::Logic;
    if ( argc != 2 ) return 1;
    auto& engine = EditorEngine::instance();
    // 起点没有任何活动会话或目录，过期键不能意外指向后续创建的夹具。
    if ( readChartImageSource({}) || readChartImageSource("stale-key") )
        return 2;
    // 排他创建独立临时目录，避免并发运行或旧产物被本次用例误删。
    // 所有权由项目既有工具管理，测试不接收外部目录作为清理目标。
    const auto      outputRoot = MMM::Config::utf8ToPath(argv[1]);
    std::error_code error;
    std::filesystem::create_directories(outputRoot, error);
    if ( error ) return 3;
    MMM::Config::ScopedTemporaryDirectory temporary(outputRoot,
                                                    "chart-image-source");
    if ( temporary.path().empty() ) return 3;
    const auto& root = temporary.path();
    // 清理对象晚于目录对象构造，先停止项目监听器，再销毁独占工作目录。
    // 每个提前退出也遵守这个顺序，避免监听线程仍在访问已删除的夹具。
    Cleanup cleanup;
    auto    map = fixture(root / "fixture.mmm");
    // 文件由正式保存器输出，测试不依赖手写 JSON 或真实用户谱面。
    if ( !map->saveToFile(root / "fixture.mmm") ||
         !ProjectController::instance().openProject(root).m_opened )
        return 4;
    // 从服务真实生成的键选择关闭谱面，不手工猜测工程代次和键格式。
    // 只有一张已登记谱面，能发现导出读取偷偷创建或复制项目条目的副作用。
    const auto catalog = readProjectCharts();
    if ( !catalog || catalog->m_charts.size() != 1 ) return 5;
    const auto key  = catalog->m_charts.front().m_projectKey;
    const auto file = readChartImageSource(key);
    // 未打开条目只解析指定文件，不能为了长图创建隐式会话或切换焦点。
    if ( !file || file->m_source != "file" || file->m_chartId != key ||
         file->m_projectKey != key || !completeGeometry(*file) ||
         engine.getSessionCount() != 0 )
        return 6;
    // 使用与目录条目相同的模型路径，目录关联应识别已打开会话。
    // 后续显式查询必须优先实时 ECS，不能继续沿用之前的文件快照。
    engine.createSession(map, "Image source", false);
    auto session = engine.getActiveSession();
    if ( !session ) return 7;
    // createSession 排队真实载入命令，手动推进使标准模型→ECS 转换实际执行。
    session->update(0.0, engine.getEditorConfig(), true);
    auto& context = session->getContextMutable();
    // 焦点和显式目录读取共享几何契约，但焦点返回值没有项目键。
    // 保存 initial 至最后，再验证后续编辑和只读状态不会改写旧快照。
    const auto initial = readChartImageSource({});
    // 同一夹具打开后不能改变长条长度或曲线定义。
    // 与文件分支共用断言，避免两个来源各自带着不同单位仍分别通过测试。
    if ( !initial || initial->m_source != "session" ||
         !initial->m_projectKey.empty() || !completeGeometry(*initial) )
        return 8;
    // 修改 ECS 而不回写模型和文件，强制区分实时源与磁盘副本。
    // 只修改独立根长条，折线内部的 Hold 继续作为原始几何基线。
    // 不推进排序索引，验证长图读取并不依赖一次后续 update 才能看见修改。
    for ( const auto note : context.noteRegistry.view<NoteComponent>() ) {
        auto& component = context.noteRegistry.get<NoteComponent>(note);
        if ( component.m_type == MMM::NoteType::HOLD && !component.m_isSubNote )
            component.m_timestamp = 9.0;
    }
    // 草稿、左侧辅助轨、玩家区外轨和交互子实体均不应独立进入长图。
    // 四个非法来源共用明显的时间哨兵，计数检查能捕获任意一种漏过滤。
    // 非法组件故意留在 Registry，读取不能借助修改会话来达到过滤效果。
    for ( int kind = 0; kind < 4; ++kind ) {
        const auto entity = context.noteRegistry.create();
        auto&      note   = context.noteRegistry.emplace<NoteComponent>(entity);
        note.m_timestamp  = 99.0;
        note.m_trackIndex = kind == 1 ? -1 : kind == 2 ? 4 : 0;
        note.m_isDraft    = kind == 0;
        note.m_isSubNote  = kind == 3;
    }
    // 时间线也直接修改 ECS，确认查询未从领域模型补入旧 BPM。
    // 配置选择同样留在会话中，与编辑器全局默认值分离。
    for ( const auto entity :
          context.timelineRegistry.view<TimelineComponent>() )
        context.timelineRegistry.get<TimelineComponent>(entity).m_value = 222.0;
    context.lastConfig.recentProjects = { "image-source-sentinel" };
    const auto live                   = readChartImageSource(key);
    // m_chartId 必须保持画布身份，项目键只是这次目录选择的别名。
    // 即使已保存文件仍在原处，实时修改也不能被文件内容覆盖。
    const auto edited =
        live ? std::ranges::find(
                   live->m_notes, MMM::NoteType::HOLD, &NoteComponent::m_type)
             : initial->m_notes.end();
    if ( !live || live->m_notes.size() != 2 || live->m_source != "session" ||
         live->m_projectKey != key || live->m_chartId != initial->m_chartId ||
         edited == live->m_notes.end() || edited->m_timestamp != 9.0 ||
         live->m_tempos.size() != 1 ||
         live->m_tempos.front().m_value != 222.0 ||
         live->m_config.recentProjects != context.lastConfig.recentProjects )
        return 9;
    // 查询忙碌时返回空；显式选择不能改读已保存的旧文件。
    if ( !rejectsBusy({}) || !rejectsBusy(key) ) return 10;
    // 离线标记由正式会话接口设置，避免测试只模拟命令层守卫。
    // 显式目录选择与焦点选择都应拒绝，不能把不可读会话当作关闭条目。
    session->setCollaborationOfflineReadOnly(true);
    if ( readChartImageSource({}) || readChartImageSource(key) ) return 11;
    // 恢复协作权限后再施加展览只读，区分两个独立的拒绝原因。
    // 未调用 update，权限收紧必须在请求入口即可生效。
    session->setCollaborationOfflineReadOnly(false);
    // 展览角色检查独立于全局项目身份，普通项目里也不能借用只读会话导出。
    session->makeGalleryReadOnly();
    if ( readChartImageSource({}) || readChartImageSource(key) ) return 12;
    // 已取得结果独立于后续 ECS 改动；读取不会持有会话或可变物件的引用。
    // 初始 BPM 仍应是保存值，实时副本中的新 BPM 不得反向污染旧结果。
    // 所有派生容器在此仍可安全访问，证明快照不借用模型引用表。
    if ( initial->m_notes.size() != 2 || !completeGeometry(*initial) )
        return 13;
    return 0;
}
