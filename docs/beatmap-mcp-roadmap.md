# 谱面编辑 MCP 服务搭建路线

已开放的工具、参数及权限见[当前实现](#当前实现)。后半部分是设计路线，阶段编号用于规划。

目标使用场景是作者选定当前谱面和一个乐句，让模型听这一段音乐，阅读前后段的写法，提出可以比较的编排，最后由同一编辑器执行、试听和撤销。自动写谱也走相同的提案与提交路径，作者可以预先授权指定谱面、区间和操作类型。

## 当前实现

展览原谱可查询物件、时间线、元数据和项目资源。展览期间无法通过 MCP 创建或编辑谱面，
也不能调用 `chart_export_long_image`、`audio_slice`、`audio_start_separation` 或 `audio_select_stem_cache`。
临时对比谱允许在本机画布试改，关闭后丢弃，切换到该标签不会开放工具写入。

编辑器逻辑层提供 `readActiveChart(offset, limit)`，使用活动会话的实时物件索引，在一次有界读内复制标题、轨数、脏状态和物件页。锁内不做文件 I/O、排序或序列化。编辑器忙碌或索引正在更新时返回不可用，调用者可重试。MCP 和 Lua 消费同一值契约，Lua 由工具插件的用户动作门控，MCP 由软件设置控制是否启用回环监听。

MCP 适配器位于 `Modules/Network/Mcp`，使用独立的 `BeatmapMcp` 构建目标。由应用把谱面读取回调接到 MCP 服务，Lua 插件直接调用同一谱面读取服务。

`ToolRegistry` 持有多态工具实例，按登记顺序发布发现结果并按名称分派。默认工具由 `src/tools/BeatmapTools.cpp` 统一装配，各工具在自己的实现文件中定义参数、读取依赖和响应内容。MCP 协议层处理发现、请求版本与路由头。每个桌面编辑器最多启动一个 `LoopbackServer`，实例持有回环监听端口。`HttpResponseStream` 每请求一份，独立封装单次 JSON 或 SSE 事件输出。谱面、资源和音频工具见下文。`chart_query` 单页默认 65,536 条，显式查询最多 1,000,000 条，时间为秒，轨道与偏移从零开始。每一页读取请求指定的谱面，当前尚无跨请求冻结的快照修订。[MCP 版本规范](https://modelcontextprotocol.io/specification/2026-07-28/basic/versioning)

### 启用本机 MCP

在桌面编辑器打开「设置 → 软件 → 通用设置」，勾选「启用本机 MCP」。默认关闭，开关随用户配置保存，当前实例可以直接启停。开启后，同组会显示连接地址的复制按钮。地址列较窄时，悬停在复制按钮上可查看完整地址。关闭时停止接受新请求，已进入执行的调用可以收尾。退出编辑器也会关闭端点。

客户端选择 Streamable HTTP，将复制的地址设为服务器 URL。同一台机器上的原生 Agent 可以直接连接，无需认证头。客户端需支持 MCP 2026-07-28。官方 TypeScript SDK v2 可设置 `versionNegotiation: { mode: "auto" }` 启用新版协商。入口仅监听 IPv4 回环，校验 `Host` 并拒绝带 `Origin` 的浏览器请求。

已保存为开启状态时，可以用 `MMM_MCP_PORT` 指定端口。省略时由系统分配空闲端口。软件设置关闭时，启动变量不会启用监听。

HTTP 请求正文最大为 1 MiB（1,048,576 字节），首部另计。该预算只用于发往服务的请求，工具返回的 JSON 或 SSE 结果可以更大。

### 项目谱面只读工具

| 工具 | 参数 | 返回 |
| --- | --- | --- |
| `project_charts` | 空对象 | 当前工程的 `projectTitle`、`charts`、有活动谱面时的 `focusedChartId`。目录包括已打开和未打开的谱面。 |
| `chart_context` | 空对象 | 当前焦点谱面的上下文。 |
| `chart_timeline` | `projectKey`、`kind`（`bpm` 或 `effects`），均必填 | 指定谱面该类别的所有已写时间点。 |
| `chart_query` | `mode` 可选（`all` 或 `visible`，默认 `all`），`projectKey` 可选，`offset` 可选（默认 0），`limit` 可选（默认 65,536，上限 1,000,000） | 指定谱面的上下文和一页物件。省略 `projectKey` 时查询当前焦点。 |

### 定位拍位与写入 Note

| 工具 | 参数 | 返回 |
| --- | --- | --- |
| `chart_resolve_beat` | `projectKey` 必填。拍位转秒用 `measure`、`beat` 和可选的 `subdivision`；秒转拍位只传 `timeSeconds`。 | `projectKey`、`timeSeconds` 和 `source`。秒转拍位还返回 `beatPosition`。可定位尚未打开的项目谱面。 |
| `chart_add_note` | `chartId`、`generation`、零起点玩家轨 `lane`，再选 `timeSeconds` 或 `measure`、`beat`、可选 `subdivision` | `{state: "accepted", operationId}`。每次只创建一个普通点按 Note，并建立一条可撤销记录。 |
| `chart_note_status` | `operationId` | `pending`、`succeeded`（附实际 `timeSeconds`、`lane`）或 `failed`（附 `message`）。近期回执最多保留 64 条。 |

`chartId` 和 `generation` 从已打开谱面的 `chart_context` 或 `chart_query` 获取。关闭或重载谱面后重新获取。写入时校验谱面代次和轨道，进入正常的编辑历史和协作权限检查。显式秒坐标按原值写入。拍号坐标则由执行时的红线解析，所以之前入队的 BPM 修改也会生效。本机客户端可以在 MCP 服务开启时使用写入工具。

小节、拍号从 1 开始。首条有效红线是第 1 小节第 1 拍。缺少小节拍数时用 4 拍，遇到显式拍号变化时另起一小节。无红线时，以零秒和谱面首选 BPM（未设时 120）定位。分拍是当前拍内的有理偏移，`"1/16"` 表示向后偏移一拍的十六分之一，`"1/4"` 表示偏移一个十六分音符时值（四分音符为一拍时）。省略分拍即拍首。BPM 曲线使用编辑器的反解算法，跨越拍内相位重置或小节截断的旧坐标会报错。

秒转拍位读取指定谱面的实际 BPM、曲线和拍号，字段与 `chart_query` 的 `beatPosition` 一致。它返回从 1 开始的 `measure`、`beat` 和连续的 `beatOffset`（单位为拍）。命中常见分拍时附带最简分数 `subdivision`，自由偏移只保留连续值。输入 `timeSeconds` 保留原值。第一条红线之前的时间不可定位。若首条红线位于零秒前，可查询从该红线开始的负时间。

```json
{"name":"chart_resolve_beat","arguments":{"projectKey":"<目录返回的键>","timeSeconds":0.17321}}
```

例如首条红线在零秒、速度为 120 BPM 时，上例的 `beatPosition` 为 `{"measure":1,"beat":1,"beatOffset":0.34642}`。

```json
{"name":"chart_add_note","arguments":{"chartId":"<打开谱面的标识>","generation":"<打开代次>","lane":0,"timeSeconds":12.345678901234}}
```

```json
{"name":"chart_add_note","arguments":{"chartId":"<打开谱面的标识>","generation":"<打开代次>","lane":0,"measure":16,"beat":2,"subdivision":"1/16"}}
```

### 批量预览、提交与撤销

打开本地可写谱面，先用 `chart_query` 或 `chart_timeline` 取得 `chartId`、`generation` 和 `revision`。正式根 Note、Hold、Flick 和 Polyline 使用 `objectId`，时间线事件使用 `timingId`。折线子段通过所属根和路径中的 `segmentId` 寻址。草稿根物件使用 `draftId`。关闭谱面仅提供读取。

| 工具 | 参数 | 返回 |
| --- | --- | --- |
| `edit_preview` | `chartId`、`generation`、`baseRevision`（读取时的 `revision`）、`operations`（1–128 项） | `planId` 和按请求顺序排列的 `changes`，每项有 `before`、`after`，新建没有前值，删除没有后值。预览不会分配物件或写入历史。 |
| `edit_commit` | `planId` | `accepted` 和 `operationId`。同一计划同时或重复提交只执行一次，操作编号保持不变。 |
| `edit_result` | `operationId` | `prepared`、`pending`、`succeeded`、`conflict` 或 `failed`。成功附新修订及每项的实际 `objectId`、`timingId` 或 `sampleId`；错误和冲突说明原因。 |

四类物件各支持 `.create`、`.update`、`.delete`，例如 `flick.update`。新建需要零起点的 `lane` 及起点。更新、删除使用 `objectId`，同一根物件在一批里最多接收一次原地变更。所有操作可选 `ref` 供回显。几何更新沿用已有根物件的注释、采样和配色。

- 起点用 `timeSeconds` 或 `position`（含 `measure`、`beat`，可选 `subdivision`）。拍位与 `chart_resolve_beat` 相同，预览冻结为实际秒数。
- Hold 新建须用 `endSeconds` 或 `endPosition` 给出尾点，尾点必须晚于起点。更新省略尾点时保留时长。
- Flick 新建须给出绝对尾轨 `endLane`，头尾轨必须不同。更新省略尾轨时保留原来的相对跨轨距离。
- Polyline 新建须给出非空的有序 `segments`。Hold 段需要 `type: "hold"` 和一个尾点，Flick 段需要 `type: "flick"` 和 `endLane`。每段从上一段尾点（首段从根）开始，两种段须交替。所有端点须在玩家轨范围内。
- Polyline 更新省略 `segments` 时整体平移。提交替换路径时，段可带同一折线中同类型的已有 `segmentId`，用来保留该段身份、注释、采样和配色。省略 ID 会新建该段，未引用的旧段会删除。查询和预览中的段起点 `lane`、`timeSeconds` 用于展示实际几何，构造编辑请求时只填写尾点和适用的 ID。
- 单条新路径最多 128 段，整批折线修改前后的段数合计最多 2048。根与子段使用同一条编辑历史。

示例批次：

```json
{
  "chartId": "<chartId>",
  "generation": "<generation>",
  "baseRevision": 12,
  "operations": [
    {"op": "hold.create", "ref": "sustain", "lane": 2, "timeSeconds": 8, "endSeconds": 9.5},
    {"op": "note.update", "objectId": "<first note>", "position": {"measure": 5, "beat": 2}},
    {"op": "hold.delete", "objectId": "<old hold>"},
    {"op": "flick.update", "objectId": "<old flick>", "endLane": 3},
    {"op": "polyline.create", "lane": 0, "timeSeconds": 12, "segments": [
      {"type": "flick", "endLane": 1},
      {"type": "hold", "endSeconds": 13}
    ]}
  ]
}
```

提交前逐项复核打开代次、修订、轨道和目标身份。有冲突时整批无改动，需要重新读取并预览；同一计划再次提交不会重放。成功时整批进入同一条编辑历史，编辑器的撤销和重做一次处理全部操作，文件由正常保存流程落盘。计划和回执只在当前进程保留最多 32 项，已排队项不会被逐出。当前批次写入适用于本地可写项目，联机房间、只读项目或正在进行的编辑手势不接受批次写入。

#### 批量移动、复制、镜像和量化

从 `chart_query` 取正式根 Note、Hold、Flick、Polyline 的 `objectId`，按所需顺序放入 `objectIds`。同一批次可以混合变换、音符增删改和时间线事件。展开所有变换组后，本批仍最多有 128 个成员。操作不会读取或改变编辑器当前选区和剪贴板。

| 操作 | 参数和行为 |
| --- | --- |
| `objects.move` | `deltaSeconds` 及 `deltaLanes` 均可省略，至少提供一个非零值。负值向前或向左。整条长条、滑键和折线随根平移。 |
| `objects.copy` | 可用相同字段偏移，全部省略时在原位复制。每个副本及其折线子段得到新 ID，保留源采样、颜色和内嵌批注。源可以同时被同批另一组修改，复制始终取预览基线上的旧值。 |
| `objects.mirror` | 按整个玩家轨区的中线左右反转。Flick 和折线的横段同时反转方向。 |
| `objects.quantize` | `divisionsPerBeat` 为 1–192。按冻结的 BPM 及其曲线寻找源秒上最近的分拍，等距时选靠前的点。红线可作为新网格的起点。Hold 的两端分别吸附，折线相邻段共用同一端点。 |

越过零秒、轨道越界或量化让任一长条或纵段失去正时长时，整批预览会报错。每个已有物件在同一批内最多接受一次原地写入，也可以被不同复制组读取。完全没有变化的批次会被拒绝。部分成员已经对齐或位于镜像轴上时，其条目带 `changed: false`。

预览和回执为每个组成员各返回一项，`index` 仍是原始操作在 `operations` 里的下标。用 `objectId` 匹配原地变换，用 `sourceObjectId` 匹配复制来源。复制的 `before` 为 `null`，新 ID 在提交成功后的回执中以 `objectId` 返回。

```json
{
  "chartId": "<chartId>",
  "generation": "<generation>",
  "baseRevision": 12,
  "operations": [
    {"op": "objects.move", "objectIds": ["<note>", "<hold>"], "deltaSeconds": 1.25},
    {"op": "objects.copy", "objectIds": ["<note>"], "deltaLanes": 1},
    {"op": "objects.mirror", "objectIds": ["<flick>"]},
    {"op": "objects.quantize", "objectIds": ["<polyline>"], "divisionsPerBeat": 4}
  ]
}
```

#### 物件批注与采样绑定

`chart_query` 返回物件及其折线子段的 `annotation` 和 `sampleBinding`。使用 `objects.set_properties` 传入 `edits` 数组，每项通过 `objectId` 指定正式玩家物件，另可指定该物件路径中的 `segmentId`。一组可同时编辑 Note、Hold、Flick、折线根和多个子段。预览按根返回一条变化，`before` 和 `after` 数组按该根的目标输入顺序列出属性，根条目省略 `segmentId`。

- 省略字段会保留原值。用空字符串清除批注，用 `null` 解除目标自身的采样绑定。折线首段无绑定时仍沿用播放引擎原有的根绑定回退。批注上限为 8192 个 UTF-8 字节。
- 新绑定使用 `project_resources.audioResources` 中类型为 `effect` 的 `resourceId`。可指定非负有限音量倍率，省略时使用 1。项目资源自身的音量保持独立。
- 批次可混用时间线与其他物件操作。对同一根的属性补丁放在同一组，每个根或子段只出现一次。现有规则依然允许读取该根作为复制来源，且一个根只接受一次原地变更。每项补丁占一个展开后的批次名额。

```json
{
  "op": "objects.set_properties",
  "edits": [
    {"objectId": "<note>", "annotation": "重拍", "sampleBinding": {"resourceId": "<effect>", "volume": 0.75}},
    {"objectId": "<polyline>", "annotation": "过门"},
    {"objectId": "<polyline>", "segmentId": "<segment>", "sampleBinding": null}
  ]
}
```

#### BGM 自动采样物件

用 `project_charts` 的 `projectKey` 调用 `chart_settings`。`audioSamples` 按锚点列出 BGM 轨上的自动播放事件，包括 Main、Effect 和未解析资源的旧事件。打开谱面时同时返回 `chartId`、`generation`、`revision`，以及每个事件的 `sampleId`。关闭谱面的列表仍可读取。资源无法解析时 `resourceId` 为 `null`。

- `sample.create` 需要 `timeSeconds` 或 `position`、零基 `bgmTrack`，以及 `project_resources` 中登记的 Main 或 Effect `resourceId`。默认 `offsetMs` 为 0、`volume` 为 1。
- `sample.update` 需要 `sampleId` 和至少一个可改字段。可单独修改锚点、轨道、资源、有符号整数毫秒偏移或非负音量倍率。省略字段会保留原值。实际播放时间为锚点加偏移，允许先于谱面零点。
- `sample.delete` 只需 `sampleId`。同一时刻、同一轨道上的事件依然拥有独立身份。每个事件在批次中最多接收一次原地变更。
- 可使用现有 BGM 轨或批次预览时的第一条新轨。新增轨道时，预览在 `bgmLaneCount` 返回前后轨数，整批撤销会恢复原轨数。删除采样保留轨道布局。

暂停播放后可将这些操作与玩家物件及时间线操作混在同一批。预览分别显示锚点与实际起播时间，提交和整批撤销沿用 `edit_commit` 与编辑器历史。

```json
[
  {"op": "sample.create", "bgmTrack": 0, "timeSeconds": 12.5, "resourceId": "<effect>", "offsetMs": -15, "volume": 0.75},
  {"op": "sample.update", "sampleId": "<existing>", "position": {"measure": 8, "beat": 2}, "offsetMs": 0},
  {"op": "sample.delete", "sampleId": "<obsolete>"}
]
```

#### 谱面元数据与轨道布局

`chart.update` 每批可出现一次。它可修改 `title`、`author`、`difficulty`（对应原生 `version`）、`playerLaneCount`、`bgmLaneCount` 和 `draftLaneCount`。可只传要改的字段。标题只同步原先与标准标题相同的 Unicode 标题，独立译名保留。打开谱面的 `chart_settings.metadata` 返回三个轨数，其中草稿宽度来自项目设置。

- 玩家轨数支持 1–32，BGM 可以缩到零轨，草稿至少保留一轨。BGM 轨号从零开始，草稿保留靠右的负轨号。改变玩家轨数保留 BGM 相对轨和草稿负轨位置。
- 缩轨的 `affectedObjects` 列出轨道域、对象 ID、锚点、越界轨及结果。Flick 的尾轨和折线子段也会检查，折线只按根报告一次。
- 同批可显式移动或删除受影响的玩家物件、BGM 采样及草稿物件，预览显示 `moved` 或 `deleted`。如果最终仍越界，预览返回 `blocked` 和完整清单，无可提交计划。扩展后的轨道可供同批新建使用。
- 改变轨数时须暂停播放。文本、布局与同批物件共用一次提交、撤销和重做。

```json
{"op":"chart.update","title":"曲名","author":"谱师","difficulty":"Another","playerLaneCount":4,"bgmLaneCount":2,"draftLaneCount":3}
```

#### 谱面级批注与扩展元数据

`chart_settings` 返回谱面级 `annotations`，与 `chart_query` 中的物件批注分别管理。每条记录包含 `annotationId`、`targetKind`、`timeSeconds`、`author` 和 `content`。附着物件的批注还带 `targetId`，可以是正式根、折线子段或 BGM 采样 ID；返回的时间是原生批注的回退锚点。

- `annotation.create` 传 `author`、非空 Markdown `content` 和 `target`。目标可为 `{"kind":"timestamp","timeSeconds":8.25}`，也可用 `position` 指定拍位。正式物件用 `{"kind":"player_object","objectId":"<root>"}`，可另传 `segmentId`。BGM 采样用 `{"kind":"audio_sample","sampleId":"<sample>"}`。同批移动目标时按其最终位置保存新批注锚点；同批删除该目标时拒绝计划。
- `annotation.update` 传 `annotationId` 和新正文。删除用 `annotation.delete` 和 `annotationId`。改作者或目标可在同一批中删建。每条正文最多 8192 字节，谱面最多保存 4096 条。
- `chart.update.formatMetadata` 对 `osu`、`malody`、`rm`、`bms` 的原生键按字段更新。字符串原样设置，空字符串也会保存，`null` 删除该键。预览只列出触及的键，省略的键保持原值。

```json
[
  {"op":"annotation.create","author":"谱师","content":"复核这一段的节奏","target":{"kind":"timestamp","timeSeconds":8.25}},
  {"op":"annotation.update","annotationId":"<existing>","content":"已核对采样起点"},
  {"op":"chart.update","formatMetadata":{"osu":{"Tags":"reviewed","Source":null}}}
]
```

谱面级批注和完整来源属性随原生 `.mmm` 保存。外部格式的保留范围取决于该格式的导出器。

#### 草稿轨物件

`draft.note`、`draft.hold`、`draft.flick` 和 `draft.polyline` 均支持 `.create`、`.update`、`.delete`。更新和删除使用 `chart_query` 返回的根 `draftId`，折线更新仍用 `segmentId` 保留已有子段。几何字段与同类型玩家物件一致，`lane` 和 `endLane` 使用从 `-draftLaneCount` 到 `-1` 的轨号。

同批可以先声明缩轨，再用更新或删除清理占用。预览按最终布局检查每个保留物件的根轨和尾轨，受影响的旧物件使用 `draftId` 定位。新建草稿在提交成功后分配 `draftId`。草稿物件和宽度随工程草稿数据保存。

```json
[
  {"op":"chart.update","draftLaneCount":2},
  {"op":"draft.flick.update","draftId":"<move>","lane":-2,"endLane":-1},
  {"op":"draft.hold.delete","draftId":"<remove>"},
  {"op":"draft.note.create","lane":-1,"timeSeconds":8.25}
]
```

#### 时间线事件

`bpm`、`scroll`、`jump`、`hs`、`stop` 各支持 `.create`、`.update`、`.delete`，可以与音符混在同一批。创建时给出位置和起始参数，自定义插值可从公式推导起值。更新按 `timingId` 指定事件，可修改位置、参数或插值。删除只需 `timingId`。同一事件在批次中只能出现一次。`timingId` 限当前打开的谱面代次，撤销、重做或重开谱面后可重新查询。

- 位置使用 `timeSeconds` 或 `position`。绝对时间可位于音频原点之前。同一批次的拍位都按预览时的红线换算，批次里的 BPM 改动应用后才影响下一次查询和预览。
- BPM 的字段是 `bpm`，范围 0.1–10000。其余类型使用 `value`。SCROLL 和 HS 以倍率计，JUMP 以有符号的等效毫秒计，STOP 以正的冻结秒数计。
- 更新已有时间点时保留源格式元数据。省略 `interpolation` 保留曲线。曲线内部不能包含其它同类点，也不能与其它同类曲线重叠。校验使用整批修改后的范围，允许清除、移动或删除旧曲线的同时在原范围添加事件。
- 预览会列出每项的实际前后值。整批原子提交后只推进一次修订，撤销和重做也各只操作一次历史。

```json
{
  "chartId": "<chartId>",
  "generation": "<generation>",
  "baseRevision": 12,
  "operations": [
    {"op": "bpm.update", "timingId": "<红线 ID>", "bpm": 156},
    {"op": "stop.create", "position": {"measure": 8, "beat": 1}, "value": 0.25},
    {"op": "jump.delete", "timingId": "<Jump ID>"}
  ]
}
```

#### 时间线插值曲线

`bpm`、`scroll`、`jump` 和 `hs` 的 `create`、`update` 可携带 `interpolation`。新建时间点或给普通点加曲线时传 `duration` 和 `end_value`（自定义函数可推导终值）。更新已有曲线可只传要改的键。传 `"interpolation": null` 清除曲线，原时间点、起值和 `timingId` 仍保留。STOP 是独立等待事件。

- `duration` 统一使用秒，至少 0.001。默认线性曲线（`curve: 0`），可用 `chart_timeline` 输出的原生数字枚举指定形状，贝塞尔使用 `curve: 6` 和 `control: [x1,y1,x2,y2]`。
- `variable` 为 `time` 或 `beat`。新曲线默认为秒域，使用 `samples_per_second`（默认 16）。拍域用 `beat_step: [分子,分母]`（默认 `[1,2]`），`beat_duration` 和拍域的 `samples_per_second` 由最终红线派生。BPM 曲线使用秒域。
- `function` 指定编辑器支持的数学表达式，自动选择自定义曲线。表达式中的 `t` 从段首开始，单位由 `variable` 决定。函数计算起终值，显式提供的 `bpm`、`value` 或 `end_value` 须与函数端值一致。
- 新的拍位输入按编辑前节拍定位。拍域曲线按同批最终 BPM 积分；预览的 `reboundCurves` 列出因 BPM 改动而产生的已有曲线派生变更。若新 BPM 让已有曲线超出采样预算或函数定义域，预览返回其 `timingId`，同批可修改或清除该曲线。

```json
[
  {"op":"bpm.create","timeSeconds":8,"bpm":120,"interpolation":{"duration":4,"end_value":240}},
  {"op":"scroll.create","timeSeconds":10,"interpolation":{"duration":2,"variable":"beat","beat_step":[1,2],"function":"1+t/8"}},
  {"op":"jump.update","timingId":"<已有 JUMP 点>","interpolation":{"samples_per_second":24}},
  {"op":"hs.update","timingId":"<已有 HS 点>","interpolation":null}
]
```

原生 `.mmm` 文件保存完整曲线定义。外部格式沿用既有导出采样规则。

#### 应用时间线模板

`timing.apply_template` 接受从时间线模板目录导出的原生 v1 定义。若导出的是模板库，传入 `templates` 中的一项。使用 `timeSeconds` 或 `position` 指定模板中零偏移的基准点。按秒模板保留秒偏移，按拍模板使用编辑前的 BPM 时间线换算落点。拍域插值曲线按整批提交后的 BPM 重新绑定。

`range` 可选，指定后须提供 `endSeconds` 或 `endPosition`。下界默认是基准点，可传 `startSeconds` 或 `startPosition` 容纳基准点之前的内容。范围两端均可落点，也允许插值段刚好结束在上界。范围只限制写入位置，模板保持原有偏移，任一时间点或插值段超界都会拒绝整批。

```json
{
  "op": "timing.apply_template",
  "ref": "chorus",
  "timeSeconds": 10,
  "range": {"startSeconds": 9, "endSeconds": 12},
  "template": {
    "version": 1, "name": "Chorus", "variable": "time", "anchor": 1,
    "points": [
      {"offset": -1, "end": -1, "effect": "hs", "value": 1},
      {"offset": 0, "end": 0, "effect": "scroll", "value": 1.25},
      {"offset": 2, "end": 2, "effect": "stop", "value": 0.25}
    ]
  }
}
```

模板可与其它编辑混用。待新增的点沿用现有同类时间点和插值段的冲突规则，同批可移动或删除冲突项。预览按模板原序逐点返回差异，`index` 是输入操作下标，`templateIndex` 是模板内从零开始的下标。提交回执按相同下标返回新建的 `timingId`。模板点各占一个展开名额，整批上限 128 项。一次撤销可恢复整批前态。

#### 修改 BPM 并补偿流速

`bpm.set_with_scroll_compensation` 将半开区间 `[start, end)` 内的 BPM 统一为指定值，保留已有红线的时刻和来源属性。起点可用 `startSeconds` 或 `startPosition`，终点可用 `endSeconds` 或 `endPosition`，两端都必填。拍位按编辑前的节拍解析。

```json
{
  "op": "bpm.set_with_scroll_compensation",
  "ref": "chorus-tempo",
  "bpm": 180,
  "startPosition": {"measure": 5, "beat": 1},
  "endSeconds": 32
}
```

在固定参考 BPM 下，基础流速与 `BPM × SV` 成正比。补偿会按旧红绿线的速度变化重新计算 SV，保留停滚和反向滚动，必要时在起点补红线并在终点恢复原 BPM 和有效 SV。音符时间保持不变，节拍网格和依赖 BPM 的拍域曲线按最终红线重新计算。

谱面须已有显式参考 BPM。与范围内部交叠的 BPM 或 SCROLL 插值段无法用普通绿线精确补偿，预览会拒绝整批。每批可指定一个补偿范围，并与音符或其他类型的事件编辑一起提交；其它 BPM 或 SCROLL 写入需另批执行。预览和回执按原始 `index` 和可选的 `ref` 关联所有生成的红绿线，每个实际变更占用一个展开名额。

### 后台新建谱面

`chart_create` 接受从 `project_resources` 获得的 Main 音轨 `resourceKey`。使用 `name` 或 `title` 给谱面命名。可填写 `titleUnicode`、`artist`、`artistUnicode`、`album`、`author`、`version` 和 `trackCount`（1–32）。`metadataFrom` 接受 `project_charts` 的键，可从已打开或关闭的谱面继承这些字段，显式值优先。默认建四轨，新谱面的主音轨始终使用本次选择。

- 提供 `timelineFrom` 时，导入使用同一主音轨的源谱面的时间线，包括全部红线、效果和曲线。从源谱面的实际 BGM 起播位置换算到新谱面的零秒；同一音轨有多个不同的起点时拒绝创建。
- 省略 `timelineFrom` 和 `bpm` 时，对所选主音轨的前 120 秒运行内置 BPM 检测，写入检测到的首拍相位。检测失败时不创建文件。也可显式填写 `bpm` 以在零秒写入恒定 BPM。

成功返回 `state: "created"`、`projectKey`、`relativePath`、`open: false`、`projectSaved`、`tempoMode`、`bpm` 和 `timingCount`。新谱面文件落盘并加入当前项目，`projectSaved` 单独反映项目配置是否保存成功。整个过程不弹出向导、不打开新标签，不更改当前谱面、选区或播放。临时只读工程和已切换的工程不会被写入。

```json
{"name":"chart_create","arguments":{"resourceKey":"<主音轨键>","name":"Expert","metadataFrom":"<谱面键>","timelineFrom":"<同音轨谱面键>","trackCount":6}}
```

### 项目资源、谱面设置与音频片段

| 工具 | 参数 | 返回 |
| --- | --- | --- |
| `project_resources` | 空对象 | `projectTitle`、`files` 和 `audioResources`。文件清单包含可访问的项目普通文件，跳过符号链接、根目录下的 `.mmm` 和 `.git`。登记音频包括 `resourceKey`、`resourceId`、`relativePath`、`type`（`main` 或 `effect`）和资源配置。 |
| `chart_settings` | `projectKey` | `metadata`（通用设置）、`formatMetadata`（原格式字段）、`annotations`（谱面级批注）、`configuredMainAudio`、`mainAudioTracks` 和 `audioSamples`（BGM 自动采样）。打开谱面同时返回编辑身份及修订。 |
| `audio_list_stems` | `resourceKey` | 已选分离结果的 `modelKey`、`modelName`、`durationSeconds`、`separated` 和 `stems`。每条声部有精确 `id`、起止秒数和调音台的推子、静音、独听状态。若没有可用分离结果，`separated` 为 false，列表为空。切回原声试听后，已选分离结果仍可查询。 |
| `audio_slice` | `resourceKey`、`startSeconds`、`endSeconds`，可选 `stemIds` | 一个标准 MCP 音频内容块（Base64 PCM16 WAV，`audio/wav`）。`structuredContent` 含实际起止秒数、源类型、模型键、声部 ID、采样率、声道数和帧数。 |

先用 `project_charts` 获取 `projectKey`。打开的谱面读实时内存，包括未保存的设置和 BGM 放置；关闭的谱面读保存文件。`configuredMainAudio` 是设置里配置的单个歌曲资源，没有可解析的绑定时为 null。`mainAudioTracks` 列出 BGM 轨道上实际出现的所有 Main 资源，按 `resourceKey` 分组。每条 `placements` 包含 `timeSeconds`、有符号 `offsetMs`、`effectiveStartSeconds`、统一轨道 `track`、BGM 区内轨道 `bgmTrack` 和线性 `gain`，轨道从零开始。配置歌曲可以没有放置，其他主音轨也可以只通过放置参与播放。

`resourceKey` 从 `project_resources` 或 `chart_settings` 原样转交。打开新项目或重开后重新读取键。旧资源指向根外时仍可按 ID 辨认，绝对文件位置不会作为项目路径公开，切片只接受可读取的项目内 Main 资源。

音频切片使用原曲坐标，区间为 `[startSeconds, endSeconds)`，端点分别四舍五入到最近的源帧，单次最长 30 秒。省略 `stemIds` 读取原声；填写数组则按 `audio_list_stems` 返回的精确 ID 选择一个或多个声部，以单位增益混合并在量化时限幅。切片不应用谱面速度、BGM 放置偏移或调音台推子。超出曲尾、空选择、未知或重复 ID 均返回错误。长段可连续请求相邻区间，客户端需要支持音频内容块以消费 WAV。[MCP 音频结果格式](https://csharp.sdk.modelcontextprotocol.io/v1/concepts/tools/tools.html)

```json
{"name":"audio_slice","arguments":{"resourceKey":"<主音轨键>","startSeconds":12,"endSeconds":20,"stemIds":["vocals","drums"]}}
```

### 委托 MMM 部署模型并分离主音轨

| 工具 | 参数 | 返回 |
| --- | --- | --- |
| `audio_list_separation_models` | 空对象 | `models`，每项含 `modelId`、`name`、支持的 `stemIds`、`primaryStemId`（有专门训练目标时）、适用说明 `strengths` 和本机绑定状态 `bound`。 |
| `audio_start_separation` | `resourceKey`、`modelId`、非空 `stemIds`，可选 `deployIfMissing`（默认 true） | 验证后立即返回 `{jobId, state: "accepted"}`，随后后台部署和分离。 |
| `audio_separation_status` | `jobId` | 运行时为 `running` 或 `cancelling`，附 `phase`。终态为 `succeeded`、`failed` 或 `cancelled`；成功附 `modelId`、`modelKey`、`resourceKey`、`requestedStemIds`、实际产出 `stemIds` 及缓存状态，失败或取消附 `message`。 |

先选主音轨，再从模型目录选出覆盖所需声部的预设。同一请求使用一个模型，选择的声部必须由该模型输出。MMM 保存该模型完整的分离结果，方便音频控制器和后续查询复用。例如分离贝斯与鼓后，可以把同一个 `resourceKey` 交给 `audio_list_stems`，再挑任意组合调用 `audio_slice`。

已有本机绑定优先复用。模型未绑定且允许部署时，MMM 在自身配置目录的 `stem-models/<modelId>` 下创建独立虚拟环境，并保存经校验的绑定。调用方只选择内置预设，目录、权重地址与解释器由 MMM 管理。已有绑定损坏会返回错误，以便在音频控制器中修复绑定。若本机缺少受支持的 Python，部署会报告原因。

部署和分离共用主窗口的进度模态，与手动任务互斥。部署成功后同一模态切换到分离进度，用户可在当前阶段取消。分离期间现有播放模式仍由用户控制，成功后新声部立即进入同一主音轨的调音台。新模型接管当前分离结果，已保存的旧结果仍可在控制器中切换。 同一编辑器实例保留最近 16 项外部任务以便轮询。任务提交有本机写入副作用，谱面本身保持只读。

```json
{"name":"audio_start_separation","arguments":{"resourceKey":"<主音轨键>","modelId":"scnet","stemIds":["drums","bass"]}}
```

### 多级声部与缓存选择

`audio_list_stems`、`audio_start_separation`、`audio_slice` 都接受可选的 `stemPath`。省略或传空数组表示主音轨。列表中可继续分离的声部带 `branchKey`；把它追加到当前 `stemPath` 就可读取、分离或切换该声部。子节点的 `stemIds` 只从该层列表选择。对非根节点省略 `stemIds` 读取父声部原声。时间从选定输入的起点计算。

例如从主音轨分出 `vocals` 和 `other`，从列表复制 `other.branchKey`，再把 `stemPath: ["<other 的 branchKey>"]` 加到分离鼓和贝斯的请求。分离完成查询相同路径，再继续追加更深层的键。主音轨为根，最多再选择 6 层子输入。

| 工具 | 参数 | 返回 |
| --- | --- | --- |
| `audio_list_stem_caches` | `resourceKey`，可选 `stemPath` | 同层的 `caches`，包含 `cacheKey`、模型名、大小、`reusable` 和 `active`。 |
| `audio_select_stem_cache` | `resourceKey`、`cacheKey`，可选 `stemPath` | 切换该层缓存，恢复它自己的后代并启用该层分轨播放。切换后重新读取声部键，旧代次的键会失效。 |

音频控制器在父调音台下用可折叠边框展示每个声部。展开后可选择模型、切换缓存及使用当前层的调音台。子层分轨替换自己的父声部，继承父层静音、独听和增益，旁支不受影响。需要已落盘的父 WAV 才会提供可继续分离的键。

每层分离输入的身份由原曲版本或父代次中的 WAV 决定。一个模型的新结果发布到独立代次，子缓存随该父 WAV 保存；删除父缓存会一并回收其后代。更换任一级活动模型只替换那条分支，重新选回旧缓存则恢复属于旧代次的后代和各层推子。后台分离与切换缓存先按根到叶锁定活动祖先，避免作业写入已退出的分支。

播放回调借用每层独立的不可变混音状态，沿选中的分支向下合并增益和时间偏移，最终只混入叶级或显式选择的父原声。切换推子、静音、独听和输出模式均不重建播放时间线。文件线程恢复当前选中的各级结果，其他模型缓存留在磁盘，切换时才解码。

### 谱面目录与查询详情

目录行包含 `name`、`relativePath`、`format`、`open`、`focused`。可查询的工程条目带 `projectKey`。已打开条目另有 `chartId`，载入完成后提供实时 `title`、`playerLaneCount` 和 `dirty`。无焦点时省略 `focusedChartId`，关闭的谱面没有实时字段。

`limit` 计算的是单页 `objects` 的条目数。Note、Hold、Flick 和 Polyline 各占一条，编辑器索引中的折线子节点和草稿也分别计数。

先调用 `project_charts`，取目标行的 `projectKey`，再将该值原样交给 `chart_query`。

```json
{"name":"chart_query","arguments":{"projectKey":"<目录返回的值>","offset":0,"limit":16}}
```

查询返回 `source: "editor"` 时反映打开会话的内存状态，包括未保存编辑。返回 `source: "file"` 时，物件来自未打开谱面的保存文件，只包含保存后的顶层物件。查询不会打开标签或切换焦点。翻页继续使用同一 `projectKey`，下一页偏移为 `offset + objects.length`。切换或重新打开工程后重新取目录。无法读取时返回 `isError: true`。独立分页调用读取当时的状态，编辑或保存可改变后续页。

谱面上下文字段为 `schemaVersion`、`chartId`、`generation`、`title`、`playerLaneCount`、`dirty`、`objectCount` 和 `source`，已打开谱面的快照另带编辑历史修订 `revision`。关闭谱面的 `chartId` 等于目录键，`generation` 为空。查询页还带 `offset` 和 `objects`，传入目录键时一并回显 `projectKey`。每个物件包含 `type`、`timeSeconds`、`durationSeconds`、`lane`、`subNote` 和 `draft`。

Lua 入口、返回字段和例子见[工具插件谱面 API](plugin/tool-plugin.md#读取项目谱面)。

### 读取物件的拍位

在 `all` 和 `visible` 两种模式下，每条可定位的 `objects` 项都有 `beatPosition`，表示该物件的起点。拍位和物件时间取自同一次谱面读取，包括未保存的红线。关闭的谱面以保存文件为准。

```json
{"timeSeconds": 0.16666666666666666, "beatPosition": {"measure": 1, "beat": 1, "beatOffset": 0.3333333333333333, "subdivision": "1/3"}}
```

- `measure` 和 `beat` 从 1 开始，编号与 `chart_resolve_beat` 一致。拍位使用红线、拍号和 BPM 曲线，画布分拍、吸附、绿线、Jump、HS 和 Stop 都不参与计算。无红线时使用谱面首选 BPM，零秒作为第一拍。
- `beatOffset` 是实际拍内偏移，以一拍为单位，范围为 `[0, 1)`。`timeSeconds` 是物件的原始秒值。
- `subdivision` 只在偏移落到常见分拍的容差内时提供，采用最简分数，拍首为 `"0/1"`。候选分母为 1 至 24、32、48 和 64，容差为百万分之一拍。原先写在 `1/3` 或 `2/3` 的物件切到四分后仍返回原有拍位。未匹配时省略 `subdivision`，直接用 `beatOffset` 或 `timeSeconds`。
- 在首条红线前等无法编号的位置，省略该端点的拍位字段，保留对应的秒值。首尾分别定位，起点无拍位时，尾点仍可有拍位。

长条的 `beatPosition` 对应头部，`endBeatPosition` 对应 `endSeconds` 所在的尾部。两端各按该时刻的红线、拍号和 BPM 曲线计算。谱面格式存有负时长时，尾点可以早于头部。

折线根的 `beatPosition` 对应路径起点，`segments` 按谱面保存顺序列出完整路径。每段的 `beatPosition` 对应实际段首。Hold 段还带 `endSeconds` 和可用的 `endBeatPosition`。Flick 的起轨和尾轨发生在同一时刻，共用该段的 `beatPosition`，可用 `lane` 和 `endLane` 区分。可见查询返回的折线也带完整路径，包括跨出可见区的节点。

### 导出谱面排列长图

用 `chart_export_long_image` 查看指定区间的排列。先用较低倍率观察整体密度、左右手分布与折线走向，再缩小时间范围、提高倍率检查细节。需要精确拍位时，用同一谱面的 `chart_query` 对照。

```json
{"name":"chart_export_long_image","arguments":{"startSeconds":12,"endSeconds":72,"timelineZoomPercent":25,"columnSeconds":15,"drawBeatLines":true}}
```

这个请求返回四列 PNG。列从左向右排列，每列从下向上读。时间栏标明各列起止，最后一列按实际时长绘制。跨列长条和折线会在各列边界裁切，恰好落在分列点的单点音符只出现在后一列。

| 参数 | 规则 |
| --- | --- |
| `projectKey` | 可选，来自 `project_charts`。省略时读焦点谱面。已打开的谱面包含未保存修改，未打开的谱面读取项目内文件。过期键不会回退到焦点。 |
| `startSeconds`、`endSeconds` | 必填，谱面时间，包含两个端点。可从负秒数开始，终点须大于起点，单次最长 600 秒。 |
| `timelineZoomPercent` | 1 到 1000，支持小数。默认 100，即每秒 480 像素。只改变纵向时间间距，轨宽固定。 |
| `columnSeconds` | 1 到 600 的整数，默认 15。需要单列时，设为不小于选区时长的整数。 |
| `drawBeatLines` | 默认 `true`，传 `false` 隐藏分拍线。 |

返回的 `content` 包含 `type: "image"`、`mimeType: "image/png"` 的内容块，`data` 为 Base64。`structuredContent` 包含 `source`（`session` 或 `file`）、谱面标识、时间与布局参数、`playerLaneCount`、`width`、`height`、`columns`、`columnOrder`、`timeDirection` 和 PNG 的原始字节数 `byteLength`。图片只显示正式玩家轨，采用当前皮肤和线性时间尺，排除草稿、BGM 区、账号头像及署名。调用不会切换标签、移动播放位置或写文件。

单图上限为 3200 万像素、压缩后 8 MiB。超限时返回错误，可缩短区间或降低倍率。编辑器、换肤或另一项长图导出忙碌时稍后重试。展览原谱、展览临时对比谱及离线只读协作会话不允许导出。

### 查询当前画布可见区域

```json
{"name":"chart_query","arguments":{"mode":"visible","limit":128}}
```

`visible` 使用当前焦点谱面的主画布，请省略 `projectKey`。返回 `viewport.startSeconds`、`viewport.endSeconds` 和 `viewport.objectCount`，分别为可见的谱面时间边界与区域匹配总量。滚动、缩放或调整画布尺寸后，下一次请求读取新发布的视野。

`objects` 来自渲染器的根物件候选，按可见时间区间筛选。横跨边界的 Hold 和 Polyline 仍计入，折线子节点不会重复列为独立物件。筛选后按时间、轨道排序，再应用 `offset` 和 `limit`。全谱 `objectCount` 保持原义，翻可见页时使用 `viewport.objectCount`。当前没有可用的主画布视野时返回工具错误。刚切换谱面、编辑器忙碌或卷轴缓存正在刷新时，可以在下一次画布更新后重试。两次请求之间视野可能变化，翻页时可比对区间。采用单个上下边界时间区间；复杂卷轴折返中的离散可见区间暂未单独返回。

### 时间线查询

将 `project_charts` 返回的键原样传入。已打开谱面读取编辑器内存（包括未保存的时间点），未打开谱面读取保存文件。结果包含 `schemaVersion`、`chartId`、`projectKey`、`title`、`source`、`kind` 和按时间升序排列的完整 `points` 数组。有效谱面没有该类时间点时返回空数组，无法读取时返回工具错误。已打开谱面还会返回与查询同一时刻的 `generation`、`revision` 和每个可寻址事件的 `timingId`。osu! 红线在效果页中的附带行是派生视图，编辑该红线使用 BPM 页返回的 ID。

```json
{"name":"chart_timeline","arguments":{"projectKey":"<目录返回的值>","kind":"bpm"}}
```

| `kind` | `points` 字段 |
| --- | --- |
| `bpm` | 每条红线有 `type: "bpm"`、`timeSeconds`、段首 `bpm`、段首 `beatLengthSeconds` 和 `firstBeat`。有下一条红线时附带 `endTimeSeconds`、实际累计拍数 `beatSpan`，并在段内占有拍号时返回包含式终点 `lastBeat`。有来源记录时返回每小节的拍数 `beatsPerMeasure`。 |
| `effects` | `type` 为 `scroll`、`jump`、`hs`、`stop` 或 `osu_effect`。每项有 `timeSeconds`。Scroll 和 HS 的 `value` 是倍率，Jump 的 `value` 是用于滚动位移的等效毫秒，Stop 的 `value` 是冻结秒数。附带 osu! 特效时返回 `osuEffects` 位掩码，红线的附带效果以独立 `osu_effect` 行返回。 |

两类结果的每条可定位事件都带 `beatPosition`，格式与 `chart_query` 一致。`measure` 和 `beat` 从 1 开始，`beatOffset` 是实际拍内偏移（单位为拍）。只在偏移命中常见分拍时附带最简分数 `subdivision`，例如 `"1/3"`。自由偏移保留原始 `timeSeconds` 和 `beatOffset`。位于第一条红线之前的事件省略 `beatPosition`，保留 `timeSeconds`。没有红线时，以零秒、谱面首选 BPM 和默认每小节四拍计算。

红线位置按新段拍首返回 `"0/1"`。需要分析新红线是否截断旧拍时，读取该红线的 `previousBeatOffset`。同一时刻的效果点按生效的红线计算。绿线、Jump、HS、Stop 等效果的参数会改变表现，它们的拍位按原始谱面时间和 BPM 曲线计算。

BPM 的时间段为左闭右开。拍号从第一条红线的 1 开始，上一段不足一拍的尾部也占一个拍号。同刻红线仍逐条返回，零长度段不占拍号。最后一段省略结束字段。有上一段时，`previousBpm` 是切换前的实际 BPM，`previousBeatOffset` 是切换点相对上一段最近整拍的有符号偏差，单位为拍（整拍容差为 0.000001 拍）。`transition` 可取：

- `initial` 表示第一条红线。
- `continuous` 表示 BPM 相同且在整拍边界衔接。
- `tempo_change` 表示 BPM 改变且在整拍边界衔接。
- `phase_reset` 表示 BPM 相同但在拍内重置。
- `tempo_and_phase_change` 表示 BPM 改变且在拍内重置。

带插值的点附有 `interpolation`。它沿用原生曲线字段 `duration`（秒）、`end_value`、`curve`、`control`、`samples_per_second`，以及拍域或自定义函数适用时的 `variable`、`beat_step`、`beat_duration`、`function`。BPM 拍数按曲线积分。导出采样率控制写出离散点的密度，时间线查询返回原始红线与采样率，累计拍数不随采样率变化。

## 一、现有编辑面与接入顺序

`LogicCommand` 中，开始、更新、结束拖动各占一个变体，房间确认和视口更新也在其中。反过来，测 BPM、检查重叠和格式写出还有独立入口。估算协议规模应统计作者能表达的意图、读取的数据和可验证的写入结果。下表按这个口径盘点。阶段编号见末节。[命令全集](../Modules/Game/Common/include/common/LogicCommandFwd.h) · [命令载荷](../Modules/Game/Common/include/common/LogicCommands.h) · [编辑菜单和工具入口](../Modules/Game/UI/src/ui/imgui/menu/actions)

| 编辑能力 | 当前涉及的功能 | 对外表达与接入阶段 |
| --- | --- | --- |
| 工程与谱面 | 新建工程、模板建谱、多谱切换、打开、临时工程转存、移除、备份 | S1 列出已授权会话和谱面，S5 才开放有文件副作用的任务。[工程服务](../Modules/Game/Logic/src/logic/ProjectCommandService.cpp) |
| 元数据与轨道 | 标题、作者、难度、格式扩展属性、玩家/BGM/草稿轨数 | S1 读取；S3 按字段修改。缩轨须报告受影响对象；区分三类轨道。[谱面设置](../Modules/Game/Logic/src/logic/BeatmapSettingsSnapshot.cpp) |
| 玩家物件 | Note、Hold、Flick、Polyline、折线子节点、时间位置、颜色与调色板、采样绑定 | S2 普通键与长条；S3 滑键、整条路径及节点编辑。按类型验证各自字段。[物件模型](../Modules/MMM/include/mmm/note) |
| 选区与批量编辑 | 点选、框选、全选、拖动、画笔、擦除、剪切/复制/粘贴、镜像粘贴、对齐、撤销/重做 | S2 以拍区间、轨道、类型或对象 ID 选取，S3 组合移动、复制、镜像、量化；快照固定成员，保留作者的 UI 选区和剪贴板。[编辑动作](../Modules/Game/Logic/src/logic/session/ActionController_Editing.cpp) |
| 节奏与表现时间线 | BPM、SCROLL、JUMP、HS、STOP；插值、模板、批量事件、修改 BPM 并补偿速度 | S1 查询拍与时间映射；S3 区分节拍变化、视觉运动和停顿，预览受影响的后续区间。[时间模型](../Modules/MMM/include/mmm/timing) |
| 音频与采样 | 导入、资源重命名、采样放置和音量、草稿轨、BGM、键音、DSP、试听静音与增益 | S1 读引用，S3 编辑谱内采样，S4 提取试听片段，S5 处理资源文件。指定干声、工程混音或独听声部。[资源服务](../Modules/Game/Logic/src/logic/ProjectResourceService.cpp) |
| 注记与作者意图 | 物件注记、谱面注记、物件扩展元数据 | S1 查询已有注记，S3 写入已采纳的设计说明。模型的草案注解随提案存放。[注记类型](../Modules/MMM/include/mmm/annotation) |
| 检查、分析与对照 | 重叠检查、密度预览、波形、BPM 测量/检测与标记导入、对照画布、数据源替换 | S1 暴露可复现指标，S4 加入音乐与排列解释。替换数据源需独立预览变更范围。[密度计算](../Modules/Game/Logic/src/logic/PreviewDensity.cpp) · [分析工具](../Modules/Game/UI/src/ui/imgui/menu/actions/tools) |
| 播放与观察 | 定位、播放、速率、音高、预览、画布导航、截图、教学输入限制 | S1 读当前位置；S4 显式请求片段试听与图像预览。鼠标、相机和教学状态保留为交互层能力。[播放控制](../Modules/Game/Logic/src/logic/session/PlaybackController.cpp) |
| 交换与交付 | MMM、Malody、osu!、RM/IMD 读写；BMS 写出、打包、变速导出、音频批量导出 | S5 按实际读写方向发布格式能力；预检折线、时间效果和资源引用的损失，再生成目标产物。[格式实现](../Modules/MMM/src/beatmap) · [BMS 包导出](../Modules/Game/Logic/src/logic/BmsPackageExportService.cpp) |
| 扩展与协作 | Lua 工具有文件级谱面读取、字段编辑和写出预览；房主排序并广播分类增量 | Lua 可作格式样例；在线会话的写权限和确认归房主。S5 前协作会话只开放已授权读取。[插件接口](plugin/tool-plugin.md) · [协作架构](collaboration/architecture.md) |

## 二、让模型听、读和设计

一次编排跨越三类数据。**证据**回答“哪一拍听到或读到了什么”，**解释**回答“作者可能在强调什么”，**候选编排**回答“具体要放哪些物件”。三类记录分开保存。每条解释关联证据、分析方法和适用区间；每个候选注明采纳了哪些解释。作者可以拒绝“这次转向代表旋律上行”，同时保留检测到的起音和原谱。

| 能力 | 输入与产出 | 校验与降级 |
| --- | --- | --- |
| 分段听音 | 输入工程音频资源、拍区间及两侧上下文。解码器输出限长片段，携带 MIME、采样率、源帧范围、谱面偏移、节奏图版本。具备音频输入的客户端把片段交给模型，模型按时间标出重拍、起音、延音、音色切换、乐句边界及听感依据。 | 客户端接收音频和模型实际可听是两项能力；接入验收要实测两者。只有文本输入时返回节拍、瞬态、能量等特征，并标识依据。已有[波形分析](../Modules/Game/UI/src/ui/imgui/audio/WaveformAnalysis.cpp)和[BPM 检测](../Modules/Game/UI/src/ui/imgui/menu/actions/tools/BpmAutoDetector.cpp)可作为提取入口。 |
| 音色与声部分解 | 工程已有独立音轨时直接独听。只有混音时，由可选分离器生成鼓、低音、人声等估计声部；每轨保留相同源时间轴、模型版本和内容摘要。允许模型分别听声部，再回听同一拍的混音。 | 声部是估计值，串音、弱瞬态和分离误差随结果返回。不同声部的同一瞬态按时间聚类并保留来源，避免生成双份音符。缺少分离器时仍可用混音完成提案。 |
| 阅读 Note 排列 | 对参考段按拍序提取同时起音组、轨道序列、间隔、长条占轨、滑向与密度。按相对拍和相对轨归一化，找重复、移位、镜像、变奏；输出原对象 ID 与反例。 | 将“每半拍交替两轨”这类可重算描述与“左右手呼应”这类解释分栏。手法推测带键数、指法假设和置信说明；跨段 Hold 纳入占轨。 |
| 规划 Polyline 表意 | 模型先描述乐句手势，例如“延音保持位置，音色切换时折返”；再给出有拍点、目标轨和音乐依据的锚点。路径编译器产出明确的 Hold/Flick 序列及各次转向，返回时间–轨道图和试听位置。 | 检查起止轨、轨道边界、子物件交替、Hold 与相邻 Flick 时间严格衔接、父物件取首子物件位置。模型给出备选走向；交叉占轨、转折频率、目标格式损失随预览显示。[Polyline 不变量](../Modules/MMM/include/mmm/note/Polyline.h) |
| 段落规划与比较 | 输入作者指定的难度、主次声部、留白和参考段。先产出按乐句排列的意图表，再生成若干覆盖相同区间的候选，报告密度曲线、节奏覆盖、并键数、占轨冲突和引用动机。 | 结构校验决定候选能否提交；音乐表现交由作者在相同混音、速度与上下文下 A/B 试听。模型解释可回溯，主观评分不充当正确答案。 |

**贯穿验收的案例。** 作者选中八拍副歌，要求“前四拍延续主歌的交替，后四拍用折线跟随人声尾音”。读取相邻主歌的排列与副歌的混音，比较鼓点和人声起音。候选 A 保留鼓重拍，尾音用一次折返；B 减少伴奏落键，折线延长到下一次换气。两案返回相同时间窗、实际对象差异、对应试听片段及可读路径。作者只采纳 B 的后四拍时，重新预览该子集并检查跨段长条。一次提交形成一条撤销记录。该案例既验证听音和读谱，也能暴露时间偏移、误删前半段和路径断裂。

### 优先前置功能：音轨分离与试听

工程已有独立音轨时直接读取。只有立体声混音时，使用预训练音乐源分离模型估计人声和乐器声部。第一版以人声、鼓、贝斯、其他四轨建立基准，允许任意组合。公开评测支持把 **SCNet / SCNet-large 放到首轮验证的首位**。模型返回各权重支持的类别，“其他”可能同时含有多种乐器。

| 场景 | 优先验证的模型 | 选型依据 |
| --- | --- | --- |
| 四轨通用分离 | 官方 SCNet 与 SCNet-large，Demucs `htdemucs` 作为对照 | 在同一项公开评测的 MUSDB18-HQ 测试上，官方 SCNet Small 与 Large 的平均 SDR 分别为 9.03 和 9.70 dB。原论文报告标准 SCNet 的 CPU 推理耗时约为其 HT Demucs 对照的 48%。作者确认官方发布的两种权重采用 MIT 许可证，可按要求署名分发。[评测表 3](https://reference-global.com/article/10.5334/tismir.366?tab=figures-and-tables) · [SCNet 论文](https://arxiv.org/abs/2401.13276) · [官方权重授权确认](https://github.com/starrytong/SCNet/issues/35) |
| 更干净的人声 | 人声专用 BS-RoFormer 或 Mel-Band RoFormer | 在 Multisong MVSep 的人声评测中，多个特定 RoFormer 权重超过 SCNet Large。记录具体权重与推理参数，单独核对分发条件。[评测表 1 与表 9](https://reference-global.com/article/10.5334/tismir.366?tab=figures-and-tables) |
| 吉他与钢琴 | 专用 RoFormer 权重或 Banquet，`htdemucs_6s` 作为对照 | 评测中的吉他 BS-RoFormer 为 7.12 dB，对照为 5.24 dB。钢琴 Mel-Band RoFormer 为 5.71 dB，对照为 2.23 dB。Banquet 论文在 MoisesDB 上也报告吉他和钢琴优于六轨 HT Demucs，并需要评估查询音频的准备成本。[评测表 4 与表 5](https://reference-global.com/article/10.5334/tismir.366?tab=figures-and-tables) · [Banquet 论文](https://arxiv.org/abs/2406.18747) |
| 底鼓、军鼓、踩镲 | 鼓组专用 DrumSep，或具备相应输出的 SCNet XL / Mel-Band RoFormer 权重 | 按需实测鼓件拆分。评测中各模型的强项随鼓件变化，尤其要检查踩镲串音和瞬态保留。[评测表 8](https://reference-global.com/article/10.5334/tismir.366?tab=figures-and-tables) · [可用权重目录](https://github.com/ZFTurbo/Music-Source-Separation-Training/blob/main/docs/pretrained_models.md) |

#### 按声部分别选模型

每个目标声部独立选择权重，例如人声用 KimberleyJSN 的 Mel-Band RoFormer，贝斯用官方 SCNet-large 的 bass 输出，鼓组用鼓分离评测中胜出的权重。默认让每个模型读取同一份原始混音，只保留指定输出。模型如果必须同时算出多个通道，仍可复用同一次推理，按配置决定每条声部是否采用。鼓件等细分允许单独评估“原曲直出”和“以已分离鼓组为输入”，作业清单记录实际输入以及上游版本，避免级联误差被当成独立证据。

- **选择依据。** 每个声部维护一份候选和回退顺序。用同一批有参考分轨的写谱曲目逐轨比较，登记权重、设备和推理参数。鼓优先看瞬态定位与弱起音召回，人声和钢琴看延音、稀疏段串音及音头保留，贝斯看低频音头与底鼓混淆。SDR、耗时和峰值内存一并记录。默认选择该声部在项目样本上实测通过、且符合分发条件的权重。
- **权重许可。** 已确认官方 SCNet 与 SCNet-large 权重为 MIT。KimberleyJSN 人声 Mel-Band RoFormer 的权重仓库标 MIT。Becruily 吉他权重的作者声明一般限非商业使用。ViperX、其他社区钢琴、鼓件或 SCNet XL 权重按具体文件核对，未确认的保留为评测候选。登记权重来源、版本、SHA-256、许可证据和允许的分发方式，分别核对代码、运行库和权重。[SCNet 作者确认](https://github.com/starrytong/SCNet/issues/35) · [KimberleyJSN 人声模型](https://huggingface.co/KimberleyJSN/melbandroformer) · [Becruily 吉他权重授权答复](https://huggingface.co/becruily/mel-band-roformer-guitar/discussions/9)
- **试听与混音。** 每条独立提取轨按原曲帧坐标对齐、保留增益，可单独听，也可与其他声部组合试听。不同模型可能重复提取同一瞬态，也可能遗漏同一成分。全开时可通过 A/B 对照原曲。需要剩余轨时，可单独评估原曲减去已选声部的差分，标识为“残差”并披露伪影。鼓组与军鼓等父子轨在同一混音中互斥，各自仍可独立读取。
- **缓存与 MCP。** 只运行当前请求的声部，按源内容、目标声部、权重、参数及上游输入版本缓存。各声部独立发布进度与结果。MCP 清单返回轨道角色、分析轨或可混音组、来源和模型版本；取样继续用轨道 ID 与原曲时间范围。同一声部换模型时生成新产物 ID，已引用旧版本的分析保持可复查。

**运行与数据。** 编辑器启动可选的本地工作进程执行分离，显示进度，允许取消。第一轮以 CPU 能完成为准，显卡加速按三平台实测纳入支持范围。主程序按需加载产物，无须加载 Python 或模型运行库。先分离完整曲目并缓存，再按时间切片，给连续试听和跨片段拼接提供统一源帧坐标。缓存以来源内容、预处理参数、模型与权重版本为键。每组声部附清单，记录可用声部 ID、来源资源、采样率、帧数和原音频起点。执行前核对代码、权重及运行库的分发条件。作业失败或取消时保留原曲及上次成功结果。单轨通过完整性及对齐检查后发布，整组替换则在全部成员检查通过后发布。

**编辑器试听。** 针对原曲和分离结果提供 A/B 切换。分离结果的每轨独立启停，支持独听、全开和全关。任意组合共享播放头、定位、循环区间和速度设置。全关时声部总线静音，播放头照常推进。切换时用短增益过渡，原曲与分轨组合互斥以避免叠加。第一版将这些控制保存为试听状态，谱面的 BGM、键音绑定及导出遵循现有工程设置。现有播放控制已处理键音与草稿/BGM 的静音命令，可从同一播放入口接入独立试听总线。[现有播放控制](../Modules/Game/Logic/include/logic/session/PlaybackController.h)

**MCP 与 Lua 复用。** 已接入的 `audio_list_stems` 返回音频管理器当前分离结果的声部 ID 和源时间区间。`audio_slice` 使用同一份声部目录，按源秒数读取原声、独立声部或所选声部的混音。两项均可在编辑器切回原声试听后继续调用。后续可以增加原生分轨目录、单请求返回多份独立切片，以及绑定谱面节奏修订的按拍查询和时钟映射。

**落地顺序。** 先用原始音频和已知对齐的人工分轨实现播放、切片与列表契约，再接模型验证来源对齐和分离质量。这样在模型选型完成前，编辑器和 MCP 已可使用真实多轨素材。第一版回归覆盖任意轨道组合、全关、播放中启停、seek/循环、首尾越界处理、试听与 MCP 取样的一致性，以及分离失败和缓存失效。用有参考分轨的样本测相对延迟和串音，并记录低、中、高配置设备的耗时与峰值内存。模型质量决定某个声部可作何种分析依据。

#### 编辑器内分离与混音

在音轨列表中打开项目主音轨的控制器，展开“声部分离”。模型目录列出可部署模型、擅长的声部及当前绑定状态。选择某一行的“部署”并指定父目录，MMM 会从对应发布者或上游项目链接下载权重、创建该模型自己的虚拟环境、安装依赖并保存绑定。首次部署需要本机可用的 Python 3.11 或 3.12，分离还需要 FFmpeg。也可通过“绑定已有”复用完整的模型目录或其 `env` 子目录。各模型的绑定在下次启动时恢复。分离直接以该控制器对应的主音轨为输入，结果自动进入同一区域的混音台，可逐轨调节推子、启停和独听。音效轨控制器没有此入口。

已登记的模型由各发行方提供。MMM 在用户指定目录下载并校验配置、权重和运行时。项目发布包只包含部署和调用代码，模型各自沿用上游发布条件。KimberleyJSN 的权重标注 MIT。Becruily 两个模型的发布页未标注权重许可证，ViperX 的 UVR 发布资产也未单独注明。

| 目录模型 | 最适合的用途 | 发布来源 |
|---|---|---|
| HTDemucs / HTDemucs 6s | 通用分轨，六轨版增加吉他和实验性的钢琴 | [Demucs](https://github.com/facebookresearch/demucs) |
| SCNet / SCNet-large | 人声、贝斯、整组鼓和其他，两版分别使用匹配的配置 | [SCNet 作者](https://github.com/starrytong/SCNet) · [对应的 MSST 预训练权重](https://github.com/ZFTurbo/Music-Source-Separation-Training/blob/84b1eac0887756b4f1a9d7a1ff49105939749ed2/docs/pretrained_models.md) |
| DrumSep | 先由 HTDemucs 从主音轨提取整组鼓，再细分为底鼓、军鼓、通鼓和镲片（含踩镲） | [DrumSep 作者](https://github.com/inagoy/drumsep) · [MSST 发布资产](https://github.com/ZFTurbo/Music-Source-Separation-Training/releases/tag/v1.0.5) |
| KimberleyJSN Mel-Band RoFormer | 提取人声，伴奏由原混音减去人声得到 | [作者权重](https://huggingface.co/KimberleyJSN/melbandroformer) |
| Becruily Mel-Band RoFormer 人声版与伴奏版 | 分别优先提取人声或伴奏，另一轨取混音差值 | [人声](https://huggingface.co/becruily/mel-band-roformer-vocals) · [伴奏](https://huggingface.co/becruily/mel-band-roformer-instrumental) |
| Becruily Mel-Band RoFormer 吉他版 | 提取吉他，原混音减去吉他得到其余混音。作者允许非商业使用 | [模型与配置](https://huggingface.co/becruily/mel-band-roformer-guitar/tree/e9624f565871f933ac48b7b2af3fbadf763bf438) · [作者授权答复](https://huggingface.co/becruily/mel-band-roformer-guitar/discussions/9) |
| ViperX BS-RoFormer 1297 | 提取人声，伴奏由原混音减去人声得到 | [MSST 配置索引](https://github.com/ZFTurbo/Music-Source-Separation-Training/blob/84b1eac0887756b4f1a9d7a1ff49105939749ed2/docs/pretrained_models.md#vocal-models) · [UVR 权重](https://github.com/TRvlvr/model_repo/releases/tag/all_public_uvr_models) |

公开的音乐分轨版 SCNet XL 只输出整组鼓。需要进一步拆鼓件时选 DrumSep。已有 MSST 模型仍可通过“高级 · 自定义模型”导入并使用其独立配置。

外部模型包是 JSON 描述文件，引用发布者提供的配置和权重。相对路径以 JSON 所在目录为基准。`tracks` 的键是编辑器显示的声部 ID，`target` 是推理后端实际写出的声部名。单模型可用一个包列出多个输出，组合包也可指定不同模型各取一轨。以下文件名是本地示例，需要与实际下载的权重匹配。[MSST 推理入口](https://github.com/ZFTurbo/Music-Source-Separation-Training#how-to-inference)

```json
{
  "version": 1,
  "tracks": {
    "vocals": {
      "model": "mel_band_roformer",
      "target": "vocals",
      "config": "models/vocals.yaml",
      "weights": "models/vocals.ckpt"
    },
    "bass": {
      "model": "scnet",
      "target": "bass",
      "config": "models/scnet.yaml",
      "weights": "models/scnet.th"
    }
  }
}
```

```bash
python scripts/audio/separate_stems.py original.wav plan.json output-stems \
  --backend /path/to/Music-Source-Separation-Training/inference.py --cpu
```

上述命令用于独立调试，要求源文件是 44.1 kHz 双声道 PCM16 WAV。编辑器入口会先用 FFmpeg 转换普通音频，然后运行同一分离进程，检查声道、采样率和帧数。只有所有目标声部通过检查且完全解码后才替换当前混音台。源工程和上一组试听会在失败时保留。模型推理需要自行提供可信的环境、模型配置与权重。

## 三、服务边界与操作目录

**首选接入方式为编辑器内置 Streamable HTTP 端点。** 作者在编辑器中启用本机 MCP，将当前实例展示的 `http://127.0.0.1:<端口>/mcp` 设为客户端 URL。本机原生客户端可直接发送 MCP JSON-RPC 请求。每个实例显示自己的监听地址，服务校验回环 `Host` 并拒绝带 `Origin` 的请求。

请求路径为 **本机 MCP 客户端 → 编辑器 HTTP 接入层 → 谱面查询或编辑服务**。接入层在后台处理连接、协议和 DTO；查询读取发布的快照，写入排入逻辑线程，由编辑器维护当前未保存的修改和撤销历史。关闭客户端后仍可继续手工编辑。云端模型由本机客户端代调时也沿用此路径；只有 MCP 客户端自身运行在远端时才需要另行设计可达端点。

MCP 定义 stdio 和 Streamable HTTP 两种标准传输。stdio 适合客户端按命令启动子进程，本项目的编辑器通常已经由作者打开；直接连接实例可省去桥接进程及平台专用 IPC。S0 记录目标客户端的 URL 和媒体支持情况；遇到仅支持 stdio 的实际客户端时，再评估复用同一 HTTP 端点的薄适配器。协议版本与领域 schema 独立登记。[MCP 传输规范](https://modelcontextprotocol.io/specification/2026-07-28/basic/transports) · [Filesystem 参考实现](https://github.com/modelcontextprotocol/servers/blob/main/src/filesystem/index.ts) · [Playwright MCP 独立服务示例](https://github.com/microsoft/playwright-mcp#standalone-mcp-server)

| 提议工具 | 主要输入 → 输出 | 执行归属 |
| --- | --- | --- |
| `project_charts` / `chart_context` | 工程目录与当前焦点；或直接获取焦点谱面上下文 | 编辑器发布只读上下文 |
| `chart_query` | 区间、类型、字段、游标 → 有版本的对象、事件、注记或统计页 | 会话快照；跨页沿用同一版本 |
| `chart_export_long_image` | 谱面、秒区间与时间线缩放 → 分列 PNG | 与编辑器长图导出共用画布和编码器 |
| `audio_list_stems` / `audio_slice` | 主音轨 → 当前分离声部。源秒数与所选声部 → 限长混音 WAV 和实际帧区间 | 共用编辑器的声部目录与切片服务 |
| `analysis_start` / `job_get` / `job_cancel` | 分析类型、输入引用、参数 → 任务状态、证据或产物引用 | 后台分析；分离、特征、排列分析分别声明支持度 |
| `edit_preview` | 基线、目标、带类型的操作列表 → 计划 ID、差异、诊断、预览资源 | 领域规划器；适用于人机共同编辑与自动写谱 |
| `edit_commit` / `edit_result` | 计划 ID、请求键 → 结果、新修订、对象映射及历史条目 | 逻辑线程；支持断线查询 |
| `chart_export` | 已授权目标、格式、选项、基线 → 预检或产物任务 | 工程服务；单独授权文件写入 |

工具数量可以保持稳定。每个操作族单独发布版本化 JSON Schema，以带判别字段的联合类型表达参数，例如 `note.create`、`hold.resize`、`selection.mirror`、`timing.insert`、`polyline.replace_path`。查询目录返回当前格式、版本和权限允许的子集。schema 中登记单位、必填字段、批量上限、失败码、撤销语义与样例；从同一注册表生成工具描述、校验与覆盖清单。只读资源可承载长结果，核心工具保留分页读取路径。SDK 与实现语言在 S0 按客户端互通、包体积和三平台可分发性选定。[MCP 工具契约参考](https://modelcontextprotocol.io/specification/2026-07-28/server/tools)

## 四、编辑契约与一致性

下面是一段四轨谱面的建议 wire payload。拍号坐标以谱面约定的拍零点为原点，拍数用约分后的有理数，玩家轨道从 0 开始。区间统一为左闭右开；查询支持“在区间内起音”和“与区间相交”两种模式。绝对时间另设显式单位，解析拍坐标时绑定同一节奏图；遇到停顿边界须返回所用边界侧或要求消歧。

```json
{
  "schemaVersion": 1,
  "chartId": "chart-1",
  "generation": "open-3",
  "baseRevision": 42,
  "operations": [
    {"op": "note.create", "ref": "accent", "beat": [32, 1], "lane": 0},
    {"op": "hold.create", "ref": "tail", "beat": [65, 2], "endBeat": [34, 1], "lane": 2}
  ]
}
```

1. **标识与作用域。** `chartId + generation` 区分同文件的不同打开实例。检查已有[物件身份](../Modules/Game/Logic/src/logic/session/NoteIdentity.cpp)在复制、撤销、重载和格式往返时的行为；缺少持久身份的类型先使用会话内稳定句柄。计划内的临时引用在成功时映射为实际 ID。只读游标、计划和媒体引用均绑定版本和有效期。
2. **预览。** 在不可变基线上解析选区，按顺序求值操作并检查最终状态。返回增删改数量、受影响区间、示例差异、完整分页结果及逐操作诊断。按目标格式区分非法数据、可编辑但导出有损、审美提示。相同输入应生成相同语义差异。
3. **提交。** UI、插件与外部写入共享变更通知；应覆盖直接修改元数据等入口。逻辑线程在应用点复核实例、修订和授权，提交预览时已冻结的差异。实施前验证批量历史能容纳对象、时间线和子物件，任一失败均保持原状态；整批成功后只发布一次修订和一次撤销记录。协作开启时最终成功须等房主确认。[会话分发](../Modules/Game/Logic/src/logic/session/BeatmapSession_Commands.cpp)
4. **重试与恢复。** 编辑结果区分排队、已应用、冲突、失败。请求键绑定调用者、谱面实例和请求摘要；同键同内容返回原结果，同键不同内容报错。冲突返回当前修订与需重读区间，客户端重新预览。HTTP 连接中断后按请求键查询；编辑器重启时明确返回旧实例已结束及结果是否可判定，禁止自动重放未知结果。
5. **边界与预算。** 背景线程做音频解码、分离、序列化和预览准备；逻辑线程独占短时提交。按缓存键复用音频内容摘要、解码参数、分离器版本和片段范围；拍坐标派生结果另绑定节奏图修订。限制作业数、音频字节数、响应大小与单批对象数。上限由 S1/S4 基准测定并随能力查询返回。
6. **授权。** 分开授权读谱、向模型提供音频片段、区间编辑、文件导出；外部分析供应商获得音频需要作者选择。自动模式可限定轨道、时间范围和对象数。编辑器记录计划摘要、修订和调用结果，允许作者随时撤销授权。远程 HTTP、多用户托管属于后续部署决策。

## 五、实施顺序与验收门槛

| 阶段 | 交付物与依赖 | 合入前可复验的结果 |
| --- | --- | --- |
| S0 领域盘点与协议冻结 | 建立“现有入口 → 作者意图 → 领域类型 → 可用格式 → 测试”清单；登记 92 个命令以及 UI/文件入口的覆盖、合并或保留理由。冻结 v1 坐标、身份、修订、权限、错误及样例。 | 用同一组 schema 验证合法与非法样例；确认目标客户端支持的协议版本、音频内容、资源读取方式；记录兼容矩阵。 |
| S1 本机只读 | 完成回环 HTTP 端点、实例选择、快照、分页和能力查询。先覆盖对象、时间线、轨道、音频引用。 | 用支持 URL 的客户端完成工具发现与查询；覆盖无认证头连接、端口占用和非法 Origin；两个编辑器实例互不串谱；能读到未保存的编辑；关闭、切谱或翻页期间编辑有确定结果。在大谱播放中比较开启前后帧时间、逻辑更新与峰值内存。 |
| 音频前置任务 | 可与 S1/S2 并行。先完成多轨试听、轨道身份和取样，再用本地模型生成四类声部。 | 来自编辑器与 MCP 的相同轨道组合和区间应对齐，模型关闭时仍可试听原曲和原生音轨。 |
| S2 可撤销的最小写入 | Note/Hold 增改删、预览与原子提交、请求去重。支持人工采纳与有范围的自动提交。 | 同一候选提交两次只生成一批物件；并发手改造成冲突；中途失败无残留。撤销/重做后逐字段比较、保存并重开。 |
| S3 完整编排语义 | 批量变换、注记、采样、时间线和 Polyline；增加排列读取与路径可视化。 | 用跨区长条、折线两端、变 BPM、STOP、镜像越界、缩轨样例逐项验收；复用[放置与时间线等回归](../Modules/Game/Logic/tests)，补充端到端协议断言。 |
| S4 音乐理解与辅助创作 | 基于音频前置任务的声部读取与节拍特征，结合 S2/S3 完成从意图到候选的闭环。 | 使用有权使用的已知分轨、已知起音及人工标注谱段。测片段首尾帧偏差、声部对齐、起音偏差、排列检索及折线合法率；记录运行耗时和硬件。用第二节副歌案例分别验收可听音、纯文本与无分离器路径，作者试听比较。 |
| S5 格式与协作交付 | 汇入导出预检、任务取消、工程资产操作，最后接房主权威提交。 | 格式能力矩阵逐格做写出/可读格式回读，显式报告无法表示的数据。验证访客只读、房主拒绝、同类并发和断线恢复。文件写入失败保留原工程。 |

首批评审可以直接以三个产物为准：**领域操作注册表、可往返的谱段样例、两个候选的差异与试听记录**。它们分别检验接口能否演进、编排是否忠实落地，以及模型是否真正帮助作者做决定。
