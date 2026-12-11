# MusicMapMaker-Server

该模块构建独立可执行文件 `MusicMapMaker-Server`。现有房间目录与 WebRTC 信令继续使用 `/mmm-collaboration`，谱面操作和资源继续由 DataChannel 传输。账户与创作统计共用监听器，在独立的 `/mmm-account` 路径和后台线程处理。

启动方式：

```text
MusicMapMaker-Server --config /path/to/config.json
```

配置将信令监听地址、监听端口、TLS、容量与 ICE 服务分开。客户端同样只配置服务器地址、信令端口和 TLS 开关，不依赖固定 URL。`ice.address`、`stunPort`、`turnPort` 与 TURN 长期凭据会被服务端组合成 libdatachannel 支持的 ICE URI，并在房间配对时下发。`enableTurnTcp` 默认为 `false`，仅在使用支持 TURN/TCP 的 ICE 后端时开启。

生产部署建议由 Caddy 或 Nginx 在 HTTPS 入口代理 `/mmm-collaboration` 到本服务的回环地址；Coturn 需要独立开放 STUN/TURN 监听端口以及受限的 UDP relay 端口范围。

## 账户和写谱周报

客户端从「设置 → 创作者」用创作者名称与密码登录，或验证邮箱后注册。邮件验证码有效期 10 分钟，单次使用，最多尝试 5 次。认证后客户端取得可由服务端吊销的单设备会话。在进程内保存会话和待补传活动，应用重启后重新登录。

忘记密码可在创作者登录页选择「找回密码」。填写已绑定的邮箱，输入收到的六位验证码并设置新密码。恢复邮件复用账户 SMTP 配置、模板和发送冷却，验证码十分钟内有效且只可使用一次。重置完成后回到登录页，使用新密码重新登录；此前该账号的设备会话会被注销。

登录后可在创作者账号详情使用绑定邮箱重置，或验证旧密码后修改密码。注册和重置都需要输入两次新密码。修改成功会注销该账号的所有设备会话。

「记录创作时间」默认开启，创作者登录后才累计时长。可在「查看 → 创作统计」关闭记录，账号退出入口位于设置的创作者账号页。每次有效操作更新计时锚点。仅当与前一次有效操作相隔不超过 45 秒时，累计这两次之间的实际时长。第一次操作只建立锚点；相隔 46 秒时中间整段为零，从第二次操作重新起算。最后一次操作之后不补记任何时间。

有效操作包括新建谱面、自动或手动测量 BPM、编辑谱面或 Note 元数据、编写谱面或物件批注（均包含输入框光标移动）、新建或编辑时间线及其属性和按钮、切换编辑工具、主动定位播放头、在项目音频工具选择或取消绑定音效与主音轨，以及在谱面、草稿区或 BGM 区放置和编辑物件。拖动对象时每帧更新锚点，包含因吸附导致位置不变的帧。播放自行推进、远端跟随和后台分析结果不产生操作。

客户端只同步已结算的 UTC 时段（秒）与平台。登录后暂时断网仍可记录，已累计的待传时段在退出和重启后保留在本机，留给原账号及原服务。选择退出登录时立即停止采集，先同步所有已结算时段，收到确认后再退出。同步失败时保留时段并重试，可取消退出。会话失效也会停止采集。旧版的匿名批次保留在本机。重新连接时先拉取远端统计，再提交本机待传时段；服务端按位集并集合并，确认成功后客户端才清理对应批次。

累计创作时间覆盖所有历史记录，跨平台重叠的秒只计一次。统计周以客户端本地周一零点开始。日均为本周总时长除以 7，最活跃日并列时显示第一个达到最大值的日期。平台时长独立统计 Windows、Linux、macOS、Android 和 iOS。历史里程碑展示首次创作与已使用的平台数。

协议接受版本为 `1` 的小型 WebSocket JSON 文本帧，每个连接一次只发送一条在途请求。客户端通过 WSS 验证服务器证书。

| `type` | 请求字段 | 响应 |
| --- | --- | --- |
| `register` | `username`、`email` | `challenge`、`expiresInSeconds` |
| `login` | `username`、`password` | `token`、`expiresInSeconds`、`username` |
| `verify` | `challenge`、`code`、`password` | `token`、`expiresInSeconds`、`username` |
| `reset_password` | `email` | `challenge`、`expiresInSeconds` |
| `verify_password_reset` | `challenge`、`code`、新 `password` | `passwordReset`、`username` |
| `profile` | `token` | `username`、`email`、`avatarBase64`、`avatarLength`、`avatarDigest` |
| `set_avatar` | `token`、`avatarBase64`，分片上传另提供 `offset`、`total` | `nextOffset` 或完整资料的第一页 |
| `get_avatar` | `token`、`offset`、`avatarDigest` | `avatarBase64`、`avatarLength`、`avatarDigest` |
| `record_activity` | `token`、`platform`、UTC 秒 `start`、`end` | `recorded` |
| `record_activity_batch` | `token`、`intervals`，每项含 `platform`、`start`、`end`，最多 32 项 | `recorded` |
| `activity_week` | `token`、8 个 UTC 秒 `dayBoundaries`，覆盖七个连续本地日 | `serverNow`、`days`、`totalSeconds`、`lifetimeSeconds`、`dailyAverageSeconds`、`mostActiveDay`、`platformSeconds`、`milestones` |
| `logout` | `token` | `revoked` |

操作失败返回 `error`。时段使用半开区间，单段最多 120 秒。批量补传接受更久的离线历史，旧单段接口接受 31 天内的区间。

用户名允许 1–32 个 UTF-8 字符，按输入保留大小写。登录、注册查重和历史用户名保留均按原始拼写匹配，因此 `Bassor` 和 `bassor` 可以属于不同账号。升级保留已有用户名的存储拼写。新注册必须在 `verify` 提交密码，至少四个字符，最多 256 个 UTF-8 字节。服务端按账户独立加盐存储 PBKDF2-SHA256 摘要，并限制连续登录尝试。

已有无密码账户可通过 `login {username,email,passwordRequired:true}` 取得邮箱验证码，再通过带密码的 `verify` 完成升级。旧客户端的无密码邮箱流程仍适用于无密码账户。已设置密码的账户使用密码登录。旧账号首次设密时保留该账户的创作记录。

客户端的账号设置接受宽、高均不超过 2048 像素的 PNG 或 JPEG，校验后将图片居中裁成 160×160 的 PNG。账户接口接收最多 256×256 像素、编码前最多 120 KiB 的 PNG，以 Base64 文本存入当前账户所在的 SQLite 行。单帧最多携带 8 KiB Base64。大图上传在同一 WSS 连接中按零基字节偏移逐片发送，最后一片收齐并校验成功才替换旧头像。上传空字符串可移除头像。

个人资料只返回给已认证的账户本人。资料中的 `avatarBase64` 包含首片，`avatarLength` 为总编码长度，`avatarDigest` 为完整 Base64 文本的 SHA-256。客户端可按已接收的字节数请求下一片，头像更换后旧摘要的读取返回 `avatar_changed`。

## 独立容器与 NAS

1. 在 debsrv 的构建目录用 `-DMMM_SERVER_ACCOUNTS=ON` 启用账户功能并构建 `MusicMapMaker-Server`。默认链接仓库的 Linux 预编译 SQLite 与 curl。使用 `-DSOURCES_BUILD=ON` 时初始化固定的 SQLite、curl 等 Git 子模块，由源码生成依赖。Linux 的同一份 curl 同时支持客户端的 HTTP(S)/WebSocket 和服务器邮件所需的 SMTP(S)。信令独立模式继续接受没有 `accounts` 字段的配置。
2. 以 debsrv 上编译出的 `build/bin/MusicMapMaker-Server` 为唯一构建上下文内容，用 `deploy/Containerfile` 构建 `localhost/musicmapmaker-server:local`。使用 rootless Podman 运行 `deploy/musicmapmaker-server.container`，配置与邮件环境放在 `~/.config/musicmapmaker-server/`（权限 0700，文件权限 0600），SQLite 在线目录放在应用宿主机的 `~/.local/share/musicmapmaker-server/`（权限 0700）。在 rootless 用户的 `~/.config/containers/systemd/` 安装 Quadlet 后重载用户 systemd，启动 `musicmapmaker-server.service`。
3. 容器监听 `0.0.0.0:24864`，Quadlet 只发布到应用宿主机回环。由现有 HTTPS 入口代理 `/mmm-account` 和 `/mmm-collaboration`，保持路径与 WebSocket 升级头。账户配置的 `behindTlsProxy` 只用于受控的本机反代入口。
4. 以 `config.example.json` 为底稿，将 `bindAddress` 改为 `0.0.0.0`，添加下方的 `accounts` 配置。邮件可使用与 [Fider](https://docs.fider.io/hosting-instance/#e-mail-sender) 相同的 SMTP 中继与 `EMAIL_SMTP_*` 变量，参见 `deploy/mail.env.example`。当前支持 STARTTLS 或隐式 TLS，并校验中继证书。每封邮件同时提供 HTML 卡片和纯文本正文。HTML 卡片使用配置标题，并将正文第一个 `{{code}}` 显示为可复制的大号验证码。模板和配置只在进程启动时读取，修改后需重启容器。

```json
{
  "accounts": {
    "database": "/var/lib/musicmapmaker/accounts.sqlite3",
    "behindTlsProxy": true,
    "mail": {
      "subject": "MusicMapMaker 邮箱验证码",
      "body": "你的邮箱验证码\n{{code}}\n验证码 10 分钟内有效。如果你没有发起这次操作，可以忽略此邮件。"
    }
  }
}
```

SQLite 在线库的 WAL 和 SHM 由应用宿主机本地文件系统维护。`deploy/backup-sqlite.sh` 通过 SQLite 在线备份 API 生成单文件快照，校验后经受限 SSH 密钥发到 NAS 私有目录。NAS 使用 `deploy/receive-sqlite.sh` 验证 SHA-256 后发布。宿主机可用 `deploy/musicmapmaker-server-backup.{service,timer}` 每日备份，通过私有 `backup.env` 配置 `MMM_NAS_SSH_HOST` 和 `MMM_NAS_SSH_PORT`，在 `nas-known-hosts` 固定已验证的 NAS 主机密钥。

还原时停止应用容器，先备份现有数据库目录，再用已校验快照恢复并重新启动。旧协作服务并行运行时，可把新容器映射到独立回环端口，继续使用原有 `/mmm-collaboration` 代理和默认端口。账户路径接入公网前须先完成 SMTP 投递验证，并确认反代变更不会关闭正在使用的旧 WebSocket。

本机回归使用 Python、`websockets>=15` 和 `openssl`。测试创建临时数据库与回环 TLS SMTP 夹具。

```sh
python3 Modules/Network/CollaborationServer/tests/editor-activity-integration.py \
  build/bin/MusicMapMaker-Server build/tests/Suites/MMMTestSuite_Network
```

## P2P 与 TURN 回退

客户端始终使用可靠有序的 WebRTC DataChannel 传输协作数据。ICE 会先尝试本机候选和 STUN 发现的公网候选；只有双方网络无法直接打洞时，才会选择 TURN relay 候选。因此信令服务不承载谱面与资源流量，TURN 也不是默认数据路径。

当前客户端使用的 ICE 后端只启用已经验证的 TURN/UDP，生产配置必须保持 `enableTurnTcp` 为 `false`。服务端应开放 TCP/UDP 3478 和 UDP 49160～49200；若 Coturn 位于一对一 NAT 后，还必须用 `external-ip=公网地址/私网地址` 保持 relay 端口号原样映射。

## Coturn 部署

`deploy/musicmapmaker-coturn.service` 固定使用已经通过长期凭据 Allocate、ChannelBind 和双向 relay 验证的 `coturn/coturn:4.15.0-r0`。不要把生产 unit 改回浮动的 `latest`；升级 Coturn 时必须先在外网执行完整 TURN 认证与 relay 数据测试。Coturn 4.17 改变了 nonce 默认行为，不能只用 STUN Binding 成功作为升级验收。

把 `deploy/turnserver.conf.example` 复制到 `~/.config/coturn/turnserver.conf` 后，替换公网地址、私网地址、realm 和随机长期凭据。相同用户名与密码需要写入协作服务器 JSON；凭据不得提交到仓库或输出到进程诊断日志，诊断完成后应立即轮换。

## 谱面展览馆

使用账户功能构建服务（`MMM_SERVER_ACCOUNTS=ON`）。部署时保留现有 `accounts` 配置，在同一 JSON 的顶层加入独立的 `gallery` 对象。公网反代将 WebSocket 路径 `/mmm-gallery` 转发到现有服务。协作路径、账户路径和监听端口继续按原配置运行。遗漏 `gallery` 时不开放展览服务。

```json
{
  "gallery": {
    "database": "/srv/mmm/gallery/gallery.sqlite3",
    "spoolPath": "/srv/mmm/gallery/spool",
    "storage": {
      "path": "/mnt/nas/mmm-exhibits"
    }
  }
}
```

`storage` 统一存放展览资产，包括谱面、音频、封面和其他附件。`database` 保存帖子、批注、评论与资产引用；它必须与账户库分开。`spoolPath` 收纳未完成的分块上传及回收日志，应使用本地可写目录。备份时同时保存展览数据库和资产存储。

也可以将整个 `storage` 对象设为 `{"url":"https://objects.example.net/mmm-gallery","tokenEnv":"MMM_GALLERY_OBJECT_TOKEN"}`。对象服务在基础地址后接收 MMM 生成的对象键，须支持 `PUT`、带字节范围及 `Content-Range` 的 `GET`，以及回收用的 `DELETE`。`tokenEnv` 可省略；设置时由服务进程从该环境变量读取 Bearer 凭据。客户端通过 MMM 服务传输展览资产，既无需访问存储地址也无需持有存储凭据。这里的远端使用 HTTP 对象接口。若已有 Git LFS 存储，可在其后端另设这个对象入口或单独挂载目录。

访客可以进入只读展览并浏览谱面及配套资源。客户端将展览作为临时项目打开，沿用普通项目的未保存确认。展览画布与侧栏讨论共享同一篇帖子，登录创作者可新增评论和时间批注，并编辑本人条目或调整匿名状态。条目写入支持以 `baseRevision` 比较共享修订。发生冲突时，客户端重新读取当前记录再提交。两台设备编辑同一条目时，客户端保留未提交的输入。

匿名展览只公开去除 Creator 和来源扩展字段的谱面副本，服务端保留原始字节与所有权。匿名副本使用独立对象键，原始资产即使已知 ID 也无法通过展览接口下载。匿名副本在客户端以 AES-256-GCM 认证加密持久缓存。发表者自行填写的标题、音频标签、图片像素和附件名称仍可以包含署名。已向读者公开过的原谱字节无法撤回。

旧匿名帖缺少公开副本时可读取讨论和附件，重新发布生成匿名副本后才能打开谱面。升级前同时备份展览数据库及资产目录，回退到旧版服务时需要使用迁移前的数据库。

客户端按已发表资产的字节数和 SHA-256 校验本机副本。命中时只取摘要，无需重新传输资产。按需下载的谱面、音频、封面和其他资产共享 MMM 配置目录下的 `gallery-cache/objects-v1`，持久文件及写入暂存合计最多 512 MiB。写入前淘汰最久未使用的缓存。用户另外保存的文件不参与淘汰，也不计入这项上限。
