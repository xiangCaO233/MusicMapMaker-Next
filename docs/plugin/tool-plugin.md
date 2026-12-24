# Lua 工具插件开发指南

工具插件位于用户配置目录的 `plugins/tools/`，每个 `.lua` 文件对应一个独立 Lua
状态。应用启动时加载一次；在“工具 → 插件列表”中打开窗口，在“工具 → 重载插件”
中重新读取脚本。窗口使用插件 `id` 作为固定 ImGui 内部标识，标题改名不会丢失
停靠位置。首次打开的工具窗口会加入主编辑区 DockSpace；之后可以与其他
ImGui 面板相互停靠或拆分，临时浮动时也留在应用主窗口内部。插件列表
管理窗口遵循相同的停靠方式。

复制下面的最小示例为配置目录中的 `plugins/tools/hello.lua`，再点击“工具 →
重载插件”，即可在“工具 → 插件列表”的“工具插件”区域打开。内置插件的源码
位于仓库 [`assets/plugins/tools/`](../../assets/plugins/tools/)；构建时嵌入程序，
不会覆盖配置目录里的用户脚本。插件目前没有版本协商字段；升级宿主时应检查
本指南中的 API，并保持已发布的 `id` 不变，以保留窗口停靠和最近目录状态。

## 最小示例

```lua
local state = { name = "" }

return {
    type = "tool",
    id = "example.hello",
    name = "示例工具",

    build = function(api)
        return {
            { type = "text", id = "help", label = "输入名称后点击按钮。" },
            { type = "input", id = "name", label = "名称", value = state.name },
            { type = "button", id = "greet", label = "显示问候" },
            { type = "text", id = "result", label = state.message or "" },
        }
    end,

    on_action = function(id, value, api)
        if id == "name" then
            state.name = value
        elseif id == "greet" then
            state.message = "你好，" .. state.name
        end
    end,
}
```

入口脚本必须返回表。`type` 固定为 `tool`；`id` 长度为 1–128，只允许 ASCII
字母、数字、`.`、`_`、`-`，发布后应保持稳定；`name` 是非空窗口标题。
`build(api)` 返回顺序控件数组，`on_action(id, value, api)` 在用户改变控件或
点击按钮后调用。两个函数都必须存在。每次动作结束后宿主重新调用 `build`，
然后把结果缓存为 C++ 控件；普通帧只绘制缓存，不执行 Lua。

插件加载时仅开放 Lua 的 `base`、`table`、`string`、`math` 库。不开放 `io`、
`os`、`package`；文件访问通过明确的宿主 API 完成。各插件使用独立 Lua
状态，不能通过全局变量通信。成功加载后，回调错误或控件声明错误会显示在
插件窗口中；入口语法错误、清单字段无效或重复 `id` 会在工具列表保留一条
不可打开的错误项，显示脚本路径及失败原因。
插件脚本不应依赖执行顺序，或把 `api` 保存到后台线程。

## 控件声明

每个控件都要有插件内唯一的非空 `id`。`label` 是可见文本，`value` 是字符串。

| `type` | 用途 | `value` / `choices` |
| --- | --- | --- |
| `text` | 自动换行的只读文字 | `label` 是正文 |
| `separator` | 带标题分隔线 | `label` 是标题 |
| `button` | 带统一悬浮和点击反馈的按钮 | 点击时 `value` 为空字符串 |
| `input` | 单行文本输入 | `value` 为当前文本，编辑时按需扩容 |
| `multiline` | 多行文本输入 | `value` 为当前文本，编辑时按需扩容 |
| `checkbox` | 布尔开关 | `value` 为 `"true"` 或 `"false"` |
| `combo` | 下拉选择 | `value` 为当前项，`choices` 为字符串数组 |
| `image` | 展示最近一次 `audio_probe` 读取的专辑封面 | 上传中显示 `label` |
| `audio_progress` | 绘制当前插件后台导出的实时进度条 | `label` 是进度提示文本 |
| `row` | 将 2–4 个控件横排，空间不足时纵排 | `children` 为控件数组，`min_column_width` 可选 |

`row` 的每个子项使用上述普通控件声明，不能再嵌套 `row`；容器和子项的 `id`
在整个插件中都必须唯一。`min_column_width` 默认为 240，单位为 ImGui
逻辑像素，可设置为 80–1000。当前区域宽度不足以容纳所有列时，宿主按原顺序
纵向排列，因此同一插件可以停靠在宽编辑区或窄侧栏而无需判断窗口宽度。
输入框与下拉框的 `label` 会显示在控件上方，控件填满所在列；空 `text`
不占据高度。例如：

```lua
{ type = "row", id = "audio_parameters", min_column_width = 230,
  children = {
    { type = "input", id = "speed", label = "倍速", value = state.speed },
    { type = "input", id = "pitch", label = "变调", value = state.pitch },
  } },
```

输入控件的 `on_action` 会在内容变化时调用，插件应立即把新值保存到自身
`state`，供下一次 `build` 返回。长文本输入会随用户编辑按需增长；插件应避免
每次按键都重新生成整份大文本。`on_action` 返回 `false` 时宿主保留当前 C++
控件树而不再次调用 `build`，适合最终文本预览的现场编辑。返回其他值或没有
返回值时会重新构造控件树。

`checkbox` 的动作值是字符串 `"true"` 或 `"false"`；`combo` 的动作值为所选
文本。`button` 的动作值为空字符串。每个控件通过 `id` 在窗口中隔离 ImGui
状态；同一插件不应在不同位置重复使用同一个 `id`。当前控件协议不提供直接
执行原始 ImGui 命令的入口；需要新增控件时应先在宿主定义可缓存的声明类型。

## 文件选择与最近目录

`api.pick_file(purpose)` 打开输入文件选择器；
`api.save_file(purpose, suggested_name)` 打开输出文件选择器。返回 UTF-8
绝对路径；用户取消时返回空字符串。只能在 `on_action` 中调用，在 `build`
或加载期调用会返回空字符串。`purpose` 是插件自己决定的非空用途键，例如
`"audio_input"`、`"audio_output"`，同一插件的不同用途不会互相覆盖。

桌面宿主还提供 `api.pick_files(purpose, extensions)` 和
`api.pick_folder(purpose)`。多选返回 1 起始的 UTF-8 绝对路径数组，取消返回空表，
错误附带 `error` 字段。可选的 `extensions` 用逗号分隔后缀，例如
`"wav,ogg,flac"`，不加点。选目录返回路径字符串，取消返回空字符串。
这两个入口同样只能在用户动作中打开。脚本可先检查对应函数是否存在。

每个插件的用途键和最近目录保存在用户配置目录
`plugin-state/<plugin-id>.json` 中。状态按插件 `id` 隔离，重载和应用重启后继续
使用；只有用户成功选择文件时才写磁盘。插件的 `id` 改变时会得到一份新的
最近目录状态。

```lua
on_action = function(id, value, api)
    if id == "choose_input" then
        local path = api.pick_file("audio_input")
        if path ~= "" then state.input = path end
    elseif id == "choose_output" then
        local path = api.save_file("audio_output", "result.flac")
        if path ~= "" then state.output = path end
    end
end
```

## 帧时间与耗时工作

插件的 `build` 只在加载或用户动作后执行，普通帧没有 Lua/C++ 回调开销。
文件选择器会在用户点击后阻塞当前 UI 线程；音频解码、转码和谱面批量写出等
长任务应由宿主后台服务执行，不能放进 `build` 或任何逐帧绘制代码。窗口
`ImGui::Begin`/`End` 由宿主配对，插件不能直接破坏 ImGui 栈。

LuaJIT 边界的合成测试（系统 LuaJIT 2.1、200000 测量帧）得到：一次空
C++→Lua 调用约 `0.008 µs/帧`；一次 C++→Lua 加 40 次空 Lua→C 调用约
`0.294 µs/帧`。这仅测调用边界，不包含真实 ImGui 控件、纹理、文件 I/O
或音频处理；不能把它当作整帧性能结论。声明式缓存使常态绘制与该边界开销
无关。

与宿主通信的所有 `api` 函数在 UI 线程由用户动作触发。`audio_export` 只提交
后台任务，其进度可由 `audio_progress` 控件逐帧读取，最终结果通过
`audio_status` 返回；谱面读取、预览生成和保存目前是
同步低频操作，大文件操作期间窗口可能短暂停顿。插件应把昂贵调用放在按钮
动作中，避免每次输入字符都重复完整读取或序列化。状态以 Lua 闭包保存；
“重载插件”会重新执行脚本并丢弃这份内存状态。

## 音频宿主 API

内置实现可见于 [`assets/plugins/tools/audio.lua`](../../assets/plugins/tools/audio.lua)。
读取操作在 `on_action` 发起。导出可由 `on_action` 启动，也可从音频完成回调提交下一项。

| 调用 | 返回值 | 说明 |
| --- | --- | --- |
| `api.audio_probe(path)` | 表 | 读取标题、艺术家、专辑、时长、总帧数、声道、采样率、码率与封面存在状态，并补充容器和各流公开的标签及编码信息；失败时返回 `error`。封面像素在低频资源准备阶段上传，随后由 `image` 控件显示。 |
| `api.audio_export(options)` | 错误字符串 | 空字符串表示后台任务已提交；`options` 包含 `input`、`output`、`speed`、`pitch_semitones`、`sample_rate`、`bitrate`。非空字符串解释拒绝原因。 |
| `api.audio_export_batch(options)` | 错误字符串 | 接受 `inputs`、可选的 `charts` 路径数组、目标 `directory`、带点的 `extension`，以及与单文件相同的编码参数。宿主按顺序执行，文件失败后继续处理其他项。 |
| `api.audio_status()` | 表 | `state` 为 `idle`、`running`、`success` 或 `error`；运行时带 `progress`，结束时带 `error`、`frames`、`duration`。 |

工具可声明 `on_audio_export_complete(status, api)`。每次单项或批量任务结束，
宿主在 UI 线程调用一次，随后刷新控件。回调可以继续调用音频导出 API，
也可以记录结果供 `build` 展示。文件选择器仍由 `on_action` 打开。

批量状态还包含 `audio_written`、`charts_written`、`charts_unchanged` 和
`errors`。批次使用一个输出目录，已有文件名以编号避让。选中的谱面以副本
输出，只替换成功转码的音频引用。支持 MMM、Malody、osu!、RM/IMD 和 BMS 系列。
显式引用谱面的副本写在原谱面旁边，RM/IMD 副本与同前缀的转码音频同目录。
同步引用时倍速为 1，使谱面时间与采样时长保持一致。

`audio_probe` 的 `format_tags` 是容器标签数组；`streams` 是流数组，每条流
提供 `index`、`type`、`codec`、`bitrate`、`sample_rate`、`channels`、
`duration`、`attached_picture` 和 `tags`。两种标签数组的元素均含 `key` 与
`value`，保留同名键与 FFmpeg 返回的顺序。`container`、
`container_long_name` 和 `container_duration` 描述封装格式；容器时长未知时为
`0`。基本探测成功但完整流信息读取失败时会返回 `details_error`，其余字段仍
可用。内置音频工具默认只展示摘要，点击“显示完整音频信息”可查看这些详情。

`audio_export` 的变调单位是半音，`0` 保留原音高，支持范围为 `-48` 到
`+48`。输出容器和编码器由文件扩展名选择，是否支持某个扩展名取决于本机
FFmpeg 构建。`sample_rate` 是目标 Hz，`bitrate` 是目标 bit/s；均为非负整数，
`0` 使用编码器默认值。显式采样率必须被目标编码器精确支持；无损或 PCM
格式不接受显式目标码率。后台任务不访问 Lua 或 ImGui；脚本可在下一次用户
操作后调用 `audio_status` 查看结果。如果安装的是尚未更新该接口的 ICE
预编译包，设置非零采样率或码率会返回明确错误；不会假装应用了参数。
当前 macOS 预编译库仍需在原生 Runner 上重建，因此 macOS 上这两个非零参数
也会返回上述错误，默认参数的音频导出仍可使用。

内置音频工具提供 FLAC、WAV、MP3、Ogg、M4A、Opus 和 AAC 输出格式选择，
保存建议名随格式变化。保存对话框中手动输入已知后缀时，工具会同步格式选择；
没有后缀或使用未知后缀时需要重新选择目标文件。
`.ogg` 明确使用 Vorbis，`.opus` 使用 Ogg 封装的 Opus，避免 FFmpeg 构建选项
改变 Ogg 的默认编码器后使目标码率被当作无损参数拒绝。
切换已有输出文件的格式后需要重新选择目标，以重新确认实际写入路径。
FLAC 和 WAV 不显示目标码率输入，导出时传入 `0`；切回有损格式会保留此前输入
的码率。下拉选项表示可尝试的格式，最终能否编码仍由当前 FFmpeg 构建决定。

```lua
local error = api.audio_export({
    input = state.input,
    output = state.output,
    speed = 1.25,
    pitch_semitones = -2,
    sample_rate = 48000,
    bitrate = 192000,
})
if error ~= "" then state.message = error end
```

文件后缀控制实际编码格式，`bitrate` 只设置目标有损码率，不保证压缩器做到
逐秒恒定码率。输出文件不会携带输入音频中的图片或标签；`audio_probe` 的
封面只用于界面展示。导出失败时后端可能留下未完成的输出文件，插件不应将其
标记为可交付结果。`audio_status().frames` 是送入编码器的输入时钟帧数，
显式改变采样率后与容器内部的样本数不同；`duration` 由该输入时钟推算。
输入和输出若指向同一文件，服务会在打开编码器前拒绝导出，保留源文件内容。

## 谱面宿主 API

内置实现可见于 [`assets/plugins/tools/beatmap.lua`](../../assets/plugins/tools/beatmap.lua)。
输入格式为 `.mmm`、`.mc`、`.osu`、`.imd`。`api.beatmap_read(path)` 返回
基本元数据、四类物件与 Timing 等计数，以及按来源列出的 `details` JSON
文本；其中包含谱面属性、背景设置、时间线点、物件的来源属性及加载诊断。
失败时返回 `error`。输出格式必须从输入格式以外的三种格式中选择。

| 调用 | 返回值 | 说明 |
| --- | --- | --- |
| `api.beatmap_set_field(key, value)` | 错误字符串 | 修改内部名称、标题、Unicode 标题、艺术家、Unicode 艺术家、专辑、作者、版本、长度或参考 BPM。 |
| `api.beatmap_set_property(source, key, value)` | 错误字符串 | 修改来源格式属性；`source` 为 `osu`、`malody` 或 `imd`。 |
| `api.beatmap_set_imd_first_bpm(number)` | 错误字符串 | 调整第一个 BPM Timing 点。 |
| `api.beatmap_set_imd_note_parameter(text)` | 错误字符串 | 为所有普通 Note 写入 int32 `Parameter`。 |
| `api.beatmap_preview(output_path)` | 表 | 调用真实写出器生成文本格式的 `text`；IMD 返回 `binary=true`。失败时返回 `error`。不会覆盖目标文件。 |
| `api.beatmap_save(output_path, text)` | 错误字符串 | 文本格式逐字节写入调用方调整后的预览；IMD 从当前模型写出二进制。 |

`beatmap_read` 成功时返回的表包含 `format`（带点的来源后缀）、`name`、
`title`、`title_unicode`、`artist`、`artist_unicode`、`album`、`author`、
`version`、`track_count`、`bgm_track_count`、`bpm`、`map_length`，以及
`details`（格式化 JSON 字符串）。失败时只需检查 `result.error`，此前成功
载入的谱面模型会保留。`details` 中的 `counts` 分别给出普通 Note、Hold、
Flick、折线、Timing、音频事件与注释数量；`source_properties`、
`note_source_properties` 和 `timing_points` 展示各来源格式的特殊字段，另有
`resource_paths`、`background` 与 `load_diagnostics`。折线子物件同样存于
Note/Hold/Flick 容器，其来源属性可出现在 `note_source_properties` 中。

文本预览生成于配置目录的临时区域，成功读取后会删除。内置工具在用户编辑
标题等元数据后要求重新生成预览；用户直接编辑预览文本时不会再次序列化，
点击保存会写出当前文本。IMD 的声明长度通过来源属性 `mapLength` 设置；
其隐式音频命名和采样绑定等可表达性约束由现有 IMD 写出器检查，失败会作为
错误返回，不会悄悄丢弃这些数据。内置工具在保存 IMD 时会再次应用当前输入
框中的参数，避免只修改控件文本却写出旧值。

`beatmap_set_field` 修改当前插件内的谱面模型，不会修改用户输入文件。修改后
应重新调用 `beatmap_preview`，使文本输出与模型一致。IMD 没有可编辑的最终
文本；应通过 `beatmap_set_property`、`beatmap_set_imd_first_bpm` 和
`beatmap_set_imd_note_parameter` 等结构化入口修改。输出路径后缀必须是输入
格式以外的三种之一，`beatmap_save` 会再次核对后缀。文本格式保存时直接写入
传入的 `text`，调用方必须保存并传入用户最后编辑的预览全文。


## 读取项目谱面

展览会话保留谱面、时间线、资源和声部目录的只读查询。插件无法在展览中使用
`beatmap_read`、`beatmap_preview`、`beatmap_save` 进行文件转换，也不能导出谱面长图、音频、
提取音频切片、启动声部分离或切换缓存。临时对比谱的编辑只在本机画布生效，
切换到该标签不会开放文件写出。插件应检查返回的错误，等用户打开普通项目后再发起操作。

这些 API 只在工具插件的 `on_action` 中可用。忙碌、无项目、无相应谱面或参数不合法时返回含 `error` 的表。返回表由插件拥有，修改它不会更改编辑器。

| 函数 | 参数 | 返回 |
| --- | --- | --- |
| `api.project_charts()` | 无 | `projectTitle`、`charts` 和可选的 `focusedChartId`。`charts` 包含完整的项目谱面目录。 |
| `api.chart_context()` | 无 | 当前焦点谱面的身份、标题、轨数、物件数和未保存状态。 |
| `api.chart_query(offset, limit, projectKey, mode)` | 偏移默认 0，页容量默认 65,536、上限 1,000,000。第三个参数可省略。第四个参数可取 `"all"`（默认）或 `"visible"`。 | 同一份谱面上下文，以及 `offset` 和 `objects`。传目录返回的 `projectKey` 查询指定谱面，省略时读取当前焦点。 |

目录行包含 `name`、`relativePath`、`format`、`open`、`focused`。可查询的条目包含 `projectKey`；打开并载入的谱面另有 `chartId`、`title`、`playerLaneCount` 和 `dirty`。Lua 数组从 1 开始，查询偏移和谱面轨道从 0 开始。 `limit` 是单页的物件条数，编辑器索引里的折线子节点和草稿也各占一条。

查询结果含 `source`。值为 `editor` 时读取已打开谱面的内存状态，包括未保存编辑；值为 `file` 时读取未打开谱面的保存文件，只返回已保存的顶层物件。文件读取在显式用户动作中同步完成，不打开标签或切换焦点。物件字段为 `type`、`timeSeconds`、`durationSeconds`、`lane`、`subNote` 和 `draft`。重新打开或切换工程后应重新取目录。翻页保留同一 `projectKey`，下一页偏移为 `page.offset + #page.objects`。每次查询独立读取当时的状态。

上下文字段还包括 `schemaVersion`、`chartId`、`generation`、`title`、`playerLaneCount`、`dirty`、`objectCount`，取得修订号时另带 `revision`。关闭谱面的 `chartId` 等于目录键，`generation` 为空。定向查询会回显 `projectKey`。

```lua
on_action = function(id, _, api)
    if id ~= "inspect" then return end
    local catalog = api.project_charts()
    if catalog.error then
        state.status = catalog.error
        return
    end
    for _, chart in ipairs(catalog.charts) do
        if chart.projectKey and not chart.open then
            local page = api.chart_query(0, 16, chart.projectKey)
            state.status = page.error or (page.title .. " · " .. tostring(page.objectCount))
            return
        end
    end
end
```

外部客户端使用[同一套项目谱面字段](../beatmap-mcp-roadmap.md#项目谱面只读工具)。

### 读取物件的拍位

`api.chart_query` 的两种模式都可在物件起点返回 `beatPosition`。其中 `measure` 和 `beat` 从 1 开始，`beatOffset` 是实际拍内偏移。能识别为常见分拍时，还带最简分数字符串 `subdivision`，如 `"1/3"` 或 `"2/3"`。对不上时该字段为 `nil`，仍可读取 `beatOffset`。首条红线之前等无可用拍位的物件，其 `beatPosition` 为 `nil`，仍保留原始 `timeSeconds`。

长条的尾点读取 `endSeconds` 和 `endBeatPosition`。折线按 `segments` 的 1 起点数组顺序读取，每段的 `beatPosition` 对应实际段首，Hold 段的 `endBeatPosition` 对应尾点。Flick 的两条轨共用该段拍位，尾轨见 `endLane`。每个端点是否有拍位单独判断。

```lua
local function print_position(pos)
    if pos then print(pos.measure, pos.beat, pos.subdivision or pos.beatOffset) end
end

local page = api.chart_query(0, 16)
for _, note in ipairs(page.objects or {}) do
    print_position(note.beatPosition)
    print_position(note.endBeatPosition)
    for _, segment in ipairs(note.segments or {}) do
        print_position(segment.beatPosition)
        print_position(segment.endBeatPosition)
    end
end
```

分数识别、BPM 曲线、换拍号和空红线处理均与 [MCP 物件拍位](../beatmap-mcp-roadmap.md#读取物件的拍位)一致，独立于画布上的分拍和吸附设置。

### 查询当前画布可见区域

```lua
local page = api.chart_query(0, 128, nil, "visible")
if page.error then
    state.status = page.error
    return
end
state.status = string.format("%.3f–%.3f 秒 · %d 个物件",
    page.viewport.startSeconds, page.viewport.endSeconds, page.viewport.objectCount)
```

在 `on_action` 中调用，第三个参数留空以使用当前焦点谱面的主画布。`viewport` 给出最近一次发布的视野与可见物件总数，`objects` 按可见集合分页。跨过边界的长条和折线也会返回，折线子节点归在所属折线内。滚动和缩放会改变后续调用的结果。字段与 [MCP 可见区域查询](../beatmap-mcp-roadmap.md#查询当前画布可见区域)一致。

### 查询谱面时间线

`api.chart_timeline(projectKey, kind)` 在 `on_action` 中使用。两个参数都是必填字符串。先调用 `api.project_charts()` 获取键，再选择 `"bpm"`（红线和节拍衔接）或 `"effects"`（绿线、Jump、HS、Stop 及附带效果）。返回表的 `points` 是 1 起点数组，包含该类全部已写事件。打开的谱面读取未保存的编辑，关闭的谱面读取保存文件。读取失败返回带 `error` 的表。

两类结果都可以从 `point.beatPosition` 读取实际拍位。用 `measure` 和 `beat` 获取从 1 开始的小节与拍号，用 `beatOffset` 获取实际拍内偏移。自由偏移的 `subdivision` 为 `nil`。无法定位的事件（例如第一条红线之前的绿线）的 `beatPosition` 为 `nil`，仍可读取 `timeSeconds`。红线自身是新段拍首，旧段的相位偏差见 `previousBeatOffset`。

```lua
local timeline = api.chart_timeline(chart.projectKey, "bpm")
if timeline.error then
    state.status = timeline.error
    return
end
for _, point in ipairs(timeline.points) do
    local pos = point.beatPosition
    if pos and point.transition == "phase_reset" then
        state.status = string.format("第 %d 小节第 %d 拍 · 相对旧段偏移 %+.4f 拍",
                                     pos.measure, pos.beat, point.previousBeatOffset)
    end
end
```

节奏段、拍号、衔接类别和效果参数见[共用时间线字段](../beatmap-mcp-roadmap.md#时间线查询)。

### 拍位换算与创建 Note

在 `on_action` 中调用 `api.chart_resolve_beat({projectKey = key, measure = 16, beat = 2, subdivision = "1/16"})`。查询提交到后台，在后续用户动作通过 `api.project_media_status()` 领取，秒时间位于 `result.timeSeconds`。拍号和分拍的规则与 [MCP 工具](../beatmap-mcp-roadmap.md#定位拍位与写入-note) 一致。

用 `api.chart_resolve_beat({projectKey = key, timeSeconds = 0.17321})` 反查拍位。领取时从 `result.beatPosition` 读取从 1 开始的 `measure`、`beat` 及实际 `beatOffset`。对不上常见分拍时，`subdivision` 为 `nil`。时间早于首条红线等无法定位的情况通过 `result.error` 报告。秒坐标和拍位坐标须择一传入。

普通 Note 写入在用户动作中提交，直接返回 `operationId` 或 `error`。后续动作可以用 `api.chart_note_status({operationId = id})` 查询。它返回 `pending`、`succeeded`（附 `timeSeconds` 与 `lane`）或 `failed`（附 `message`）。

```lua
local chart = api.chart_context()
if chart.error then return end
local queued = api.chart_add_note({
    chartId = chart.chartId,
    generation = chart.generation,
    lane = 0,
    timeSeconds = 12.345678901234,
})
state.pending_note = queued.operationId
```

也可以用 `measure = 16, beat = 2, subdivision = "1/16"` 替换 `timeSeconds`。轨道从 0 开始。写入进入同一撤销栈，不会自动保存谱面。

### 后台新建谱面

在 `on_action` 调用 `api.chart_create({resourceKey = audioKey, name = "Expert", metadataFrom = chartKey, timelineFrom = chartKey})`，在后续动作通过 `api.project_media_status()` 领取结果。省略 `timelineFrom` 和 `bpm` 时自动测 BPM。该操作保存新文件并更新项目谱面列表，当前编辑标签、播放和选区保持原状态。结果与参数见 [MCP 后台新建谱面](../beatmap-mcp-roadmap.md#后台新建谱面)。

## 读取项目资源、谱面设置与音频

以下函数与 [MCP 媒体工具](../beatmap-mcp-roadmap.md#项目资源谱面设置与音频片段) 使用相同的字段与规则。它们在 `on_action` 中提交后台任务，并立即返回 `{state = "running", tool = ...}` 或带 `error` 的表。每个插件一次可保留一个任务。

| 函数 | 参数 |
| --- | --- |
| `api.project_resources()` | 无。返回项目文件和 `audioResources`。 |
| `api.chart_settings({projectKey = key})` | 键来自 `api.project_charts()`。设置指向的单个歌曲资源是 `configuredMainAudio`，实际 BGM 主音轨和放置位置是 `mainAudioTracks`。 |
| `api.audio_list_stems({resourceKey = key})` | 使用登记主音轨的 `resourceKey`。声部 ID 从返回的 `stems` 取得。 |
| `api.chart_export_long_image({startSeconds = 12, endSeconds = 72, timelineZoomPercent = 25})` | 默认读取焦点，也可传 `projectKey`。可选 `columnSeconds` 和 `drawBeatLines`。详见 [MCP 长图参数和限制](../beatmap-mcp-roadmap.md#导出谱面排列长图)。 |
| `api.audio_slice({resourceKey = key, startSeconds = from, endSeconds = to, stemIds = ids})` | `stemIds` 是从 1 开始的 Lua 字符串数组，省略时取原声。区间基于源时间，最长 30 秒。 |

在后续的 `on_action` 调用 `api.project_media_status()`。无任务返回 `idle`，后台未完成返回 `running`。完成返回 `success` 或 `error`，带 `tool` 与 `result`。失败原因位于 `result.error`。音频切片成功时另外返回 `wav`，谱面长图则返回 `png`。两者都是保留零字节的 Lua 二进制字符串，无需 Base64 解码。领取完成结果会释放任务槽。插件可继续保存该表用于后续动作。

```lua
-- 在一次 on_action 中提交长图请求。
local submitted = api.chart_export_long_image({
    startSeconds = 12, endSeconds = 72, timelineZoomPercent = 25,
    columnSeconds = 15, drawBeatLines = true
})

-- 在后续 on_action 中领取，不在界面线程循环等待。
local status = api.project_media_status()
if status.state == "success" and status.tool == "chart_export_long_image" then
    local png = status.png
    local width, height = status.result.width, status.result.height
end
```

```lua
-- 第一次用户操作提交查询。master_key 来自项目资源或谱面设置。
local submitted = api.audio_slice({
    resourceKey = master_key, startSeconds = 10, endSeconds = 14,
    stemIds = {"vocals"},
})
-- 后续用户操作领取；running 时可以稍后再次领取。
local status = api.project_media_status()
if status.state == "success" and status.tool == "audio_slice" then
    local riff, sample_rate = status.wav:sub(1, 4), status.result.sampleRate
end
```


## 委托主音轨声部分离

桌面工具插件可通过 `api.audio_list_separation_models()` 读取预设，选定能输出所需声部的模型后，在 `on_action` 中调用 `api.audio_start_separation({resourceKey = key, modelId = "scnet", stemIds = {"bass", "drums"}})`。下一次用户动作调用 `api.project_media_status()`，在 `result.jobId` 取得已接受任务的 ID。

通过 `api.audio_separation_status({jobId = id})` 发起一次状态查询，再通过 `api.project_media_status()` 领取。领取完成的状态查询结果会释放插件的短任务槽，长期部署与分离继续由编辑器管理。成功后按同一个主音轨键查询声部或切片。部署默认允许，可传 `deployIfMissing = false` 仅使用已有绑定。

部署、分离进度和用户取消都在 MMM 主窗口。模型目录字段、任务阶段和终态见 [MCP 声部任务文档](../beatmap-mcp-roadmap.md#委托-mmm-部署模型并分离主音轨)。


### 多级声部分离与缓存

`api.audio_list_stems`、`api.audio_slice` 和 `api.audio_start_separation` 都接受可选的 `stemPath` 表。将父列表返回的 `branchKey` 逐级追加到从 1 开始的数组，可以在该节点继续分离或取样。用同一组 `resourceKey` 和 `stemPath` 调用 `api.audio_list_stem_caches` 查询该层缓存，再用列表返回的 `cacheKey` 调用 `api.audio_select_stem_cache`。所有操作的返回值都通过 `api.project_media_status()` 领取。切换后重新列出声部，子键与其父缓存的代次关联。
