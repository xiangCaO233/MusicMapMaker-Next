# Bassor 下载节点

公开前缀是 `https://bassor.cc/mmm-mirror-download/`。主站和 R2 沿用原地址。客户端和网站只替换官方制品的 URL 前缀，保留文件名和 SHA-256 参数。镜像不签发更新，也不改变版本身份。

## 服务器

以 `xiang` 用户在 Bassor 上运行。需要 Python 3.11 以上、curl、Caddy 以及可持续运行的 systemd 用户服务。创建 `~/data/mmm`、`~/.local/bin`、`~/.config/mmm-mirror` 和 `~/.config/systemd/user`。将仓库的 `scripts/ci/bassor-mirror.py` 放入 `~/.local/bin/`，将 `scripts/ci/bassor.Caddyfile` 放到 `~/.config/mmm-mirror/Caddyfile`。首次可在节点执行 `python3 ~/.local/bin/bassor-mirror.py`，后续用 Runner 按源站摘要触发。

用户服务 `~/.config/systemd/user/mmm-download.service` 的内容如下。

```ini
[Unit]
Description=MMM public download mirror (loopback Caddy)
After=network.target

[Service]
ExecStart=/usr/bin/caddy run --config %h/.config/mmm-mirror/Caddyfile
Restart=on-failure
RestartSec=5
NoNewPrivileges=yes
UMask=0027

[Install]
WantedBy=default.target
```

通过 `systemctl --user daemon-reload` 和 `systemctl --user enable --now mmm-download` 启动。确认 `loginctl show-user xiang -p Linger` 返回 yes。更新 Caddyfile 后先执行 `caddy validate --config ~/.config/mmm-mirror/Caddyfile`，再重启该用户服务。

## HTTPS 入口

在现有 bassor.cc 的 HTTPS 虚拟主机中添加以下 Nginx 规则，测试配置后平滑重载。保留原始 URI 和参数，proxy_pass 地址末尾不能加斜杠。

```nginx
location ^~ /mmm-mirror-download/ {
    proxy_pass http://127.0.0.1:9188;
    proxy_cache off;
    proxy_buffering off;
    proxy_set_header Range $http_range;
    proxy_set_header If-Range $http_if_range;
}
```

公网与本机应当都对 `Range: bytes=0-1023` 返回 206 和 1024 字节。若公网只返回 200 整包，检查实际生效的 location 是否继承了缓存或清空 Range、If-Range 的规则。仅有 Accept-Ranges 响应头不能证明分段下载已生效。携带失效的 If-Range 时则必须返回 200 和完整实体，防止拼接旧版本。

若由现有系统 Caddy 接收完整请求，也可在该站点中配置 `reverse_proxy /mmm-mirror-download/* 127.0.0.1:9188`。两处只需配置一处。不要把整个家目录或对象缓存暴露为文档根。

## 发布与恢复

Debian Runner 上的 `~/.ssh/mmm-bassor` 为独立密钥，`~/.ssh/mmm-bassor.hosts` 固定已核实的主机公钥。节点 authorized_keys 中的对应公钥须带以下限制。

```text
restrict,command="/usr/bin/timeout 1800 /usr/bin/python3 -u /home/xiang/.local/bin/bassor-mirror.py" ssh-ed25519 <公钥>
```

正式发布与热修复沿用原有工作流。主站发布成功后独立的 mirror 任务读取线上两个清单的原始摘要，节点从公开地址增量拉取并校验，全部成功后原子切换 current。保留当前与上一轮快照，重复内容通过硬链接复用。只有当前快照对外可见。

同步失败时可在 Runner 上单独执行 `bash scripts/ci/refresh-bassor.sh`。该命令不发版，会对比公网两个清单的 SHA-256，并检查部分下载和浏览器跨域响应头。若公网 404，先对比 `http://127.0.0.1:9188/mmm-mirror-download/check/check.json` 与公网同路径，确认反代未剥掉路径前缀。若只有带摘要的文件 404，应先核对镜像是否已同步该版本，不应绕过摘要检查。
