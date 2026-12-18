// 音轨控制实际构造播放参数命令，载荷在此保持按值提交。
#include "ui/imgui/audio/AudioTrackControllerUI.h"

#ifndef MMM_MOBILE
#    include "StemSeparationPanel.h"
#endif

#include "audio/AudioManager.h"
#include "common/LogicCommands.h"
#include "config/AppConfig.h"
#include "config/AudioPresets.h"
#include "config/EditorSettings.h"
#include "config/skin/SkinConfig.h"
#include "imgui.h"
#include "logic/EditorEngine.h"
#include "logic/GalleryAccess.h"
#include "mmm/project/AudioResource.h"
#include "mmm/project/AudioTrackType.h"
#include "mmm/project/Project.h"
#include "ui/UIManager.h"
#include "ui/interaction/EditorInteraction.h"
#include "ui/utils/UIWidgetUtils.h"
#include "ui/workspace/IWorkspacePresentation.h"
#include <cfloat>
#include <cmath>

namespace MMM::UI
{

/// @brief 构造音轨控制器使用的稳定 ImGui 视图名称。
/// @param trackId 音频资源或音效池的稳定标识。
/// @return 带控制器命名前缀的内部窗口 ID。
///
/// 返回值用于 ### 后缀，不面向用户显示；轨道改名不会改变窗口停靠身份。
std::string AudioTrackControllerUI::makeViewName(const std::string& trackId)
{
    return "TrackController_" + trackId;
}

/// @brief 将轨道类型转换为工作区持久化名称。
/// @param type 控制器轨道类型。
/// @return 稳定的英文工作区枚举文本。
const char* AudioTrackControllerUI::trackTypeToWorkspaceName(TrackType type)
{
    return type == TrackType::Effect ? "Effect" : "Main";
}

/// @brief 将工作区持久化名称还原为轨道类型。
/// @param name 工作区记录的英文类型名称。
/// @return Effect 精确匹配音效轨，其余值兼容回退为主轨。
AudioTrackControllerUI::TrackType
AudioTrackControllerUI::workspaceNameToTrackType(const std::string& name)
{
    return name == "Effect" ? TrackType::Effect : TrackType::Main;
}

/// @brief 创建指定音频资源的控制器视图。
/// @param trackId 稳定资源标识，用于配置查找和窗口 ID。
/// @param trackName 面向用户显示的轨道名称。
/// @param type 主轨或音效轨类型。
AudioTrackControllerUI::AudioTrackControllerUI(const std::string& trackId,
                                               const std::string& trackName,
                                               TrackType          type)
    : IUIView(trackName)
    , m_trackId(trackId)
    , m_trackName(trackName)
    , m_type(type)
{
}

/// @brief 关闭视图生命周期时保存最后一次实时调参结果。
/// @warning 低频销毁路径，只在仍有未提交参数时进行一次配置保存。
AudioTrackControllerUI::~AudioTrackControllerUI()
{
    if ( m_audioSettingsSavePending ) Config::AppConfig::instance().save();
}

/// @brief 请求下一次显示时停靠到指定 Dock 节点。
/// @param dockId 目标 ImGui Dock 节点 ID，0 表示不改变停靠位置。
/// @warning UI 状态写入；实际 Docking 只在后续 update 开始时提交。
void AudioTrackControllerUI::requestDockTo(ImGuiID dockId)
{
    // 保留请求直到 ImGui 确认窗口已进入某个 Dock 节点。
    m_pendingDockId = dockId;
}

/// @brief 请求下一次更新时将音轨控制器窗口聚焦到前台。
/// @warning UI 状态写入；请求在下一次 update 中消费一次。
void AudioTrackControllerUI::requestFocus()
{
    m_shouldFocusNextFrame = true;
}

/// @brief 绘制音轨控制器并把用户修改提交到逻辑或音效池。
/// @param sourceManager UI 管理器，用于工程切换占位和分析工具入口。
///
/// 项目音频先复制 AudioTrackConfig 作为本帧编辑草稿，控件完成后仅在 changed
/// 为真时提交整份配置。皮肤音效没有项目配置时直接更新 AudioManager 音效池，
/// 并根据皮肤资源表决定设置是否持久。
///
/// 轨道类型差异：
/// - 主轨提供音量、静音、速度、音调、分析工具和 EQ；桌面项目主轨支持声部分离；
/// - 项目音效轨使用项目 AudioTrackConfig，但不显示主轨专属控件；
/// - 皮肤音效可能没有项目配置，音量和静音直接来自 SFX Pool；
/// - 关闭音效控制器会暂停对应预览。
/// - 关闭主轨控制器会撤销分离作业并移除该控制器的分轨试听，谱面播放不受影响。
///
/// 状态边界：
/// - pendingDockId 只在 ImGui 报告已停靠后清除；
/// - focus 请求提交一次后立即清除；
/// - 工程切换时只绘制占位，不读取项目资源；
/// - 本地配置草稿只在当前帧有效，速度和音高滑块草稿跨帧保留到编辑结束；
/// - 用户变更最终经逻辑命令或 AudioManager 专用接口写入。
/// - 子区域只修改引用参数和 changed 标志，不直接持久化配置；
/// - Clay 描述树在本帧构建并立即渲染，不跨帧保存控件引用；
/// - EQ 在 Clay 内容之后使用 ImGui/ImPlot 单独绘制；
/// - 无项目配置的主轨以禁用态展示 EQ，避免伪造可编辑状态；
/// - 未发生变更时不产生逻辑命令或音频池写入。
/// - 访客资源包仅按 const Project 借用，不将其注册为本机工程。
/// - 音轨只读独立于谱面对象、时间线等协作变更权限。
/// - 只读模式仍显示资源音量和 EQ 配置，控件禁用而非隐藏。
/// - 分析入口在禁用作用域外渲染，读取本机播放缓冲。
/// - 参数提交再次检查只读，防止遗留滑块草稿绕过视觉禁用。
/// - 只读状态不修改音效池，也不提交全局速度或音高命令。
/// - 角色变化立即清空跨帧编辑草稿，释放动作不能误提交。
/// @warning UI 热路径：窗口打开时每帧执行；不得扫描文件、解码音频或等待逻辑
/// 命令完成。项目资源遍历限于当前轻量音频资源列表。
void AudioTrackControllerUI::update(UIManager* sourceManager)
{
    // 与旧占位沿用同一切换标记，也用于阻止分离状态跨项目生命周期。
    const bool projectTransition =
        sourceManager && sourceManager->isProjectTransitionInProgress();
#ifndef MMM_MOBILE
    // 控制器未被绘制时也要停止旧项目的分轨，不能依赖 Dock 是否可见。
    // 持久化工作区可以让同名音轨的控制器重新出现，分离状态必须随前一工程结束。
    if ( !m_isOpen || projectTransition ) m_stemSeparation.reset();
#endif
    if ( !m_isOpen ) {
        // 窗口隐藏也必须提交最后参数，不能等待用户下次打开才持久化。
        if ( m_audioSettingsSavePending ) {
            Config::AppConfig::instance().save();
            m_audioSettingsSavePending = false;
        }
        // 窗口关闭时撤销尚未提交的拖动草稿，不带入下次打开。
        m_speedSliderEditing = false;
        m_pitchSliderEditing = false;
        // 关闭音效轨窗口时停止预览，防止不可见控制器继续发声。
        if ( m_type == TrackType::Effect ) {
            Audio::AudioManager::instance().pauseSoundEffect(m_trackId);
        }
        return;
    }

    // 布局指标按当前 DPI 缓存解析，窗口移动到新显示器后可立即适配。
    float dpiScale = Config::AppConfig::instance().getWindowContentScale();
    const auto& layoutMetrics = getLayoutMetrics(dpiScale);

    if ( m_pendingDockId != 0 ) {
        // Always 条件保持请求有效，直到窗口实际报告为已停靠。
        ImGui::SetNextWindowDockID(m_pendingDockId, ImGuiCond_Always);
    }
    if ( m_shouldFocusNextFrame ) {
        // 聚焦请求只消费一次，避免持续抢夺其他窗口焦点。
        ImGui::SetNextWindowFocus();
        m_shouldFocusNextFrame = false;
    }
    ImGui::SetNextWindowSizeConstraints(getMinWindowSize(dpiScale),
                                        ImVec2(FLT_MAX, FLT_MAX));
    // 默认尺寸只在首次使用生效，之后尊重用户保存的窗口布局。
    ImGui::SetNextWindowSize(ImVec2(400, 500), ImGuiCond_FirstUseEver);
    // 可见标题允许改名，### 后缀以 trackId 维持内部窗口身份。
    const std::string viewName =
        AudioTrackControllerUI::makeViewName(m_trackId);
    std::string windowTitle        = m_trackName + "###" + viewName;
    const bool  wasOpenBeforeBegin = m_isOpen;
    // 注册身份与关闭指针同时交给平台，移动端才能提交原生标签长按菜单。
    // 桌面策略仍使用同样的 Begin 参数，保留原有 X 关闭和停靠行为。
    const bool opened = beginWorkspaceWindow(viewName, windowTitle, &m_isOpen);
    if ( workspaceAllowsHoverFeedback() )
        FeedbackCurrentWindowCloseButton(wasOpenBeforeBegin, &m_isOpen);
    if ( opened ) {
        // 工程切换时不读取可能正在替换的项目和音频资源容器。
        if ( projectTransition ) {
            // 工程身份切换后，旧工程的滑块草稿不能写入新工程资源。
            m_speedSliderEditing = false;
            m_pitchSliderEditing = false;
            Utils::renderProjectTransitionPlaceholder();
            ImGui::End();
            return;
        }

        // 下列服务引用只在本帧使用，不延长工程或音频对象生命周期。
        auto& audio  = Audio::AudioManager::instance();
        auto& engine = Logic::EditorEngine::instance();
        // 音轨浏览借用已发布资源包，编辑资格独立于谱面写入权限。
        const auto* project = sourceManager ? sourceManager->getAudioProject()
                                            : engine.getCurrentProject();
        const bool readOnly = sourceManager && sourceManager->isAudioReadOnly();
        if ( readOnly ) {
            // 切换角色时丢弃本机滑块草稿，避免释放鼠标后提交旧值。
            m_speedSliderEditing = false;
            m_pitchSliderEditing = false;
            ImGui::TextUnformatted(
                TR("ui.collaboration.permissions.read_only").data());
        }

        if ( m_pendingDockId != 0 && ImGui::IsWindowDocked() ) {
            // ImGui 已接受停靠后清除请求，允许用户随后自由拖出窗口。
            m_pendingDockId = 0;
        }
        // Clay 当前上下文切换到本控制器持有的布局上下文。
        makeLayoutCurrent();
        // 默认值保证资源暂不可用时控件仍能以中性状态呈现。
        float volume = 0.5f;
        float speed  = 1.0f;
        float pitch  = 0.0f;
        bool  muted  = false;

#ifndef MMM_MOBILE
        // 资源类型以工程数据为准。已打开的控制器可能仍持有变更前的类型。
        // 两层检查分别限制控制器入口和实时资源类型；同名皮肤音效也不能通过。
        const AudioResource* mainAudio = nullptr;
#endif
        AudioTrackConfig  editedConfig;
        AudioTrackConfig* config = nullptr;
        if ( project ) {
            // 以稳定 ID 查找项目资源；编辑草稿按值复制，不直接改项目容器。
            for ( const auto& res : project->m_audioResources ) {
                if ( res.m_id == m_trackId ) {
                    // 首个 ID 匹配即为目标；资源 ID 在项目内应保持唯一。
#ifndef MMM_MOBILE
                    if ( m_type == TrackType::Main &&
                         res.m_type == AudioTrackType::Main &&
                         !res.m_path.empty() ) {
                        mainAudio = &res;
                    }
#endif
                    editedConfig = res.m_config;
                    config       = &editedConfig;
                    break;
                }
            }
        }

        if ( m_type == TrackType::Main ) {
            // 主轨面板编辑客户端听音方案，资源原始参数仍供谱面导出使用。
            // 草稿仍复用现有 EQ 编辑器的数据形状。
            // 仅在用户实际改变值后写回个人库，不影响原始资源 DSP。
            // 主轨面板无项目资源时也可调整全局监听方案。
            const auto& preset =
                Config::AppConfig::instance().getAudioPresets().current();
            editedConfig.volume      = audio.getBGMGain();
            editedConfig.muted       = audio.isBGMGainMuted();
            editedConfig.eqEnabled   = preset.m_eqPreset != 0;
            editedConfig.eqPreset    = preset.m_eqPreset;
            editedConfig.eqBandGains = preset.m_eqGains;
            editedConfig.eqBandQs    = preset.m_eqQs;
            config                   = &editedConfig;
        }

        if ( config ) {
            // 项目配置提供资源音量与静音；主轨速度和音高另读全局预览状态。
            volume = config->volume;
            muted  = config->muted;
            if ( m_type == TrackType::Main ) {
                // eqEnabled 为 false 时强制显示 None，避免旧 preset
                // 被误认为生效。
                m_currentPreset =
                    config->eqEnabled
                        ? static_cast<Audio::EQPreset>(config->eqPreset)
                        : Audio::EQPreset::None;
            }
        } else {
            if ( m_type == TrackType::Main ) {
                // 主轨缺少项目资源时没有可编辑 EQ，恢复无预设表现。
                m_currentPreset = Audio::EQPreset::None;
            } else {
                // 皮肤音效不属于项目资源，直接从运行时 SFX 池读取当前值。
                volume = audio.getSFXPoolVolume(m_trackId);
                muted  = audio.getSFXPoolMute(m_trackId);
            }
        }

        if ( !config ) {
            // 项目资源消失时舍弃编辑中的值；重现后以项目配置为初值。
            m_speedSliderEditing = false;
            m_pitchSliderEditing = false;
        }

        if ( m_type == TrackType::Main ) {
            // 主音轨速度与音高共享全局实时拉伸器，不读取旧项目资源设置。
            speed = static_cast<float>(audio.getPlaybackSpeed());
            // 使用引擎当前值刷新空闲控件，避免项目里残留的旧音高覆盖预览。
            pitch = static_cast<float>(audio.getPlaybackPitch());
        }

        // 资源字段与实时播放控制分别提交，避免拖动触发项目保存或 PCM 重建。
        bool changed      = false;
        bool speedChanged = false;
        bool pitchChanged = false;

#ifndef MMM_MOBILE
        // 在音轨参数之前绘制分离区域，使较窄的 Dock 也能直接操作。
        // 输入只取已绑定的项目资源，文件选择器与皮肤音效池均不参与。
        // 路径只在本帧借用。子面板负责在变化时缓存来源，并在提交时对工作线程复制。
        // 该区域与参数草稿互不关联，点击分离不会触发项目设置保存。
        // 展览只保留播放控制；切到本地对比标签也不改变主音轨的来源权限。
        if ( mainAudio && m_isOpen &&
             Logic::currentGalleryAccess().canPersist() ) {
            if ( !m_stemSeparation )
                m_stemSeparation = createStemSeparationPanel();
            m_stemSeparation->render(
                project->m_projectRoot, mainAudio->m_path, dpiScale);
        } else {
            // 音轨移除或从主轨转为音效时，立即撤回旧分轨及后台任务。
            // 用户重新添加同名主轨时，从新状态开始，不接续已失效的作业。
            m_stemSeparation.reset();
        }
#endif

        // 每帧清空并重建轻量 Clay 描述树，不保留指向上一帧控件的引用。
        m_contentVBox.clear();
        m_contentVBox
            .setSpacing(
                static_cast<uint16_t>(std::ceil(layoutMetrics.contentSpacing)))
            .setPadding(
                static_cast<uint16_t>(std::ceil(layoutMetrics.contentPadding)),
                static_cast<uint16_t>(std::ceil(layoutMetrics.contentPadding)),
                static_cast<uint16_t>(std::ceil(layoutMetrics.contentPadding)),
                static_cast<uint16_t>(std::ceil(layoutMetrics.contentPadding)));
        size_t rowIndex = 0;

        // 所有控制行共享标签宽度，使滑块和输入框在纵向对齐。
        float maxLabelW = layoutMetrics.labelWidth;

        buildVolumeSection(
            m_contentVBox, rowIndex, maxLabelW, volume, muted, changed);

        if ( m_type == TrackType::Main ) {
            // 主轨额外提供速度、音调和分析入口；可用宽度扣除全部行装饰。
            float availWidgetW = ImGui::GetContentRegionAvail().x - maxLabelW -
                                 layoutMetrics.contentPadding * 2.0f -
                                 layoutMetrics.rowPaddingX * 2.0f -
                                 layoutMetrics.rowSpacing;
            buildSpeedAndPitchSection(m_contentVBox,
                                      rowIndex,
                                      maxLabelW,
                                      availWidgetW,
                                      speed,
                                      pitch,
                                      speedChanged,
                                      pitchChanged);
            // 只读状态在下面禁用参数区之后单独绘制分析入口。
            if ( !readOnly )
                buildAnalysisButtons(m_contentVBox, rowIndex, sourceManager);
        }

        if ( m_type == TrackType::Effect ) {
            // 音效轨以独立预览区代替主轨的速度、音调和分析工具。
            buildEffectPreviewSection(m_contentVBox, rowIndex, maxLabelW);
        }

        // 预留微量顶部空间，防止某些停靠布局下内容盖住 Tab。
        ImGui::Dummy(ImVec2(0, 2 * dpiScale));

        // Clay 返回实际高度；推进 ImGui 游标后，后续 EQ 区从其下方开始。
        ImVec2 startPos = ImGui::GetCursorScreenPos();
        ImGui::BeginDisabled(readOnly);
        ImVec2 sz = m_contentVBox.renderInCurrent(
            startPos, { ImGui::GetContentRegionAvail().x, 0 });
        ImGui::SetCursorScreenPos({ startPos.x, startPos.y + sz.y });

        ImGui::EndDisabled();
        if ( readOnly && m_type == TrackType::Main ) {
            // 分析窗口读取本地播放缓冲，不修改项目，必须置于禁用作用域之外。
            m_contentVBox.clear();
            buildAnalysisButtons(m_contentVBox, rowIndex, sourceManager);
            const auto analysisPosition = ImGui::GetCursorScreenPos();
            const auto analysisSize     = m_contentVBox.renderInCurrent(
                analysisPosition, { ImGui::GetContentRegionAvail().x, 0 });
            ImGui::SetCursorScreenPos(
                { analysisPosition.x, analysisPosition.y + analysisSize.y });
        }

        // EQ 使用 ImPlot/ImGui 原生布局，不嵌入 Clay 的测量与裁剪流程。
        if ( m_type == TrackType::Main ) {
            // 没有项目配置时仍绘制禁用界面，保持窗口结构和功能提示稳定。
            AudioTrackConfig unavailableConfig;
            ImGui::BeginDisabled(!config || readOnly);
            renderEQSection(config ? *config : unavailableConfig, changed);
            ImGui::EndDisabled();
        }

        // 资源配置仅在持久化字段变化时更新，不受全局倍速控件影响。
        if ( changed && !readOnly && m_type == TrackType::Main ) {
            auto& app                       = Config::AppConfig::instance();
            auto& preset                    = app.getAudioPresets().current();
            app.getEditorSettings().bgmGain = volume;
            app.getEditorSettings().bgmGainMuted = muted;
            preset.m_eqPreset = config->eqEnabled ? config->eqPreset : 0;
            preset.m_eqGains  = config->eqBandGains;
            preset.m_eqQs     = config->eqBandQs;
            // 只更新试听图，不提交项目资源命令，也不改变导出的原始音量。
            audio.applyMainTrackPreviewParameters();
            // 运行参数立即生效，连续拖动不序列化完整配置或进行磁盘保存。
            m_audioSettingsSavePending = true;
        }
        if ( changed && !readOnly && m_type != TrackType::Main ) {
            if ( config ) {
                // 把控件结果写回本地草稿，随后整份配置随命令按值发送。
                config->volume = volume;
                config->muted  = muted;
                // 清理旧版主轨资源控制值，阻止下次加载时重新离线处理。
                if ( m_type == TrackType::Main ) {
                    config->playbackSpeed = 1.0F;
                    config->playbackPitch = 0.0F;
                }
            }

            if ( m_type == TrackType::Effect && !config ) {
                // 皮肤声明的音效为永久池资源，动态音效则采用非永久更新。
                bool  isPermanent = true;
                auto& skinData    = Config::SkinManager::instance().getData();
                // audioPaths 是皮肤静态资源清单，不在这里访问文件系统确认路径。
                if ( skinData.audioPaths.count(m_trackId) == 0 ) {
                    isPermanent = false;
                }
                audio.setSFXPoolVolume(m_trackId, volume, isPermanent);
                audio.setSFXPoolMute(m_trackId, muted, isPermanent);
            }

            if ( config ) {
                // 项目配置只能经逻辑命令修改，避免 UI 与逻辑线程并发写容器。
                engine.pushCommand(Logic::CmdUpdateAudioResourceConfig{
                    .id     = m_trackId,
                    .config = *config,
                });
            }
        }
        // 倍速和音高走原有命令队列，继续保持画布时钟的切换边界。
        // 参数先记入客户端库，退出后重启也能恢复用户最终选择。
        // 这些试听参数不参与项目脏标记和谱面导出。
        if ( speedChanged && !readOnly ) {
            // 与画布 Ctrl+Alt 滚轮走同一逻辑命令，不重建资源 PCM 或保存项目。
            // 当前预设名称保持不变，修改只更新其 EQ 与混音字段。
            // 完整重建资源会改变导出结果，这里只发布实时试听节点。
            auto& app = Config::AppConfig::instance();
            app.getAudioPresets().current().m_speed = speed;
            m_audioSettingsSavePending              = true;
            engine.pushCommand(Logic::CmdSetPlaybackSpeed{ speed });
        }
        if ( pitchChanged && !readOnly ) {
            // 主轨变调直接更新全局拉伸器，音频资源和项目文件均不变。
            auto& app = Config::AppConfig::instance();
            app.getAudioPresets().current().m_pitch = pitch;
            m_audioSettingsSavePending              = true;
            engine.pushCommand(Logic::CmdSetPlaybackPitch{ pitch });
        }
    } else {
        // 折叠窗口不提交未完成的交互，下一次展开从项目配置读取。
        m_speedSliderEditing = false;
        m_pitchSliderEditing = false;
    }
    // 只在手势结束后保存一次；光标停留但仍按住滑块时不能写盘。
    // 这里不延迟本地声音反馈，也不以固定等待窗口阻塞 UI。
    if ( m_audioSettingsSavePending && !ImGui::IsAnyItemActive() &&
         !Interaction::mouseDown(ImGuiMouseButton_Left) ) {
        Config::AppConfig::instance().save();
        m_audioSettingsSavePending = false;
    }
#ifndef MMM_MOBILE
    // 点窗口关闭按钮时 Begin 可能不再展开内容，退出也应释放独立的播放节点。
    // 工作区可能直接移除视图，不能把此轮关闭留到下一次 update。
    if ( !m_isOpen ) m_stemSeparation.reset();
#endif
    // Begin 无论是否展开内容都必须配对 End。
    ImGui::End();
}

}  // namespace MMM::UI
