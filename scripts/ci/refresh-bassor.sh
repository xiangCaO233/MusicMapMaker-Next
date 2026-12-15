#!/usr/bin/env bash
# 在网站与 R2 已完成发布后刷新第三个节点，只使用不可执行的清单摘要。
# 本脚本也可单独重试，不创建版本、重新签名或重发热修复。
set -euo pipefail
key="$HOME/.ssh/mmm-bassor"
base=https://bassor.cc/mmm-mirror-download
# SSH 使用独立命令参数，不消耗调用者的输入流。
# 长时间校验大文件时仍保留心跳，断链后由下一轮复用已完成对象。
ssh_opts=(-n -o BatchMode=yes -o ConnectTimeout=15 -o ServerAliveInterval=15 -o ServerAliveCountMax=4)

# 先读取同一发布锁下的源站清单，保留固定顺序。
# 不通过网页跳转取摘要，避免把 CDN 的旧缓存当作新发布基线。
root=/home/podman/data/caddy/web/mmm/download
sums="$(ssh "${ssh_opts[@]}" podman@xiang233.top "sha256sum '$root/check/check.json' '$root/assets/manifest.json'")"
# 仅传十六进制摘要，不向节点暴露源站部署路径。
mapfile -t hashes < <(awk '{ print $1 }' <<<"$sums")
[[ ${#hashes[@]} == 2 && ${hashes[0]} =~ ^[0-9a-f]{64}$ && ${hashes[1]} =~ ^[0-9a-f]{64}$ ]]

# 独立的固定主机密钥文件和受限登录键只用于触发镜像刷新。
# Bassor 验证这两个摘要后自行拉取公开文件，不接触 R2 或站点的私钥。
ssh -F /dev/null "${ssh_opts[@]}" -o StrictHostKeyChecking=yes -o IdentitiesOnly=yes \
    -o "UserKnownHostsFile=$key.hosts" -i "$key" xiang@bassor.cc "${hashes[@]}"

# 落盘成功不保证公网代理正确。回读两个固定入口，再验证浏览器使用的 Range。
# 任一失败都应使镜像步骤失败，便于单独诊断，不能回滚已公开的主站。
tmp="$(mktemp -d)"
trap 'rm -rf -- "$tmp"' EXIT
get=(curl -q -gfsS --connect-timeout 10 --max-time 45 --retry 2)
names=(check/check.json assets/manifest.json)
for i in 0 1; do
    "${get[@]}" "$base/${names[i]}?check=${hashes[i]}" -o "$tmp/$i"
    echo "${hashes[i]}  $tmp/$i" | sha256sum -c -
done
# 热修复资源包可能在独立版本路径下，不能硬编码初版 assets.zip。
suffix="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["package"]["url"].split("/download/",1)[1])' "$tmp/1")"
# 未转发 Range 时服务器可能直接发送上百兆整包。超出探测上限立即中止，
# 同时给出可定位的响应码，避免日志里只剩 curl 的大小限制错误。
if ! code="$("${get[@]}" -H 'Origin: https://mmm.xiang233.top' --range 0-1023 --max-filesize 1024 \
    -w '%{http_code}' -D "$tmp/headers" "$base/$suffix" -o "$tmp/sample")" || [[ "$code" != 206 ]]; then
    echo "Bassor 分段下载失败（HTTP $code），请检查反代的 Range 转发和缓存配置。" >&2
    exit 1
fi
# 忽略 Range 的整包和缺少 CORS 的部分响应都无法用于自动测速。
grep -qi '^Content-Range: bytes 0-1023/' "$tmp/headers"
grep -qi '^Access-Control-Allow-Origin: https://mmm\.xiang233\.top[[:space:]]*$' "$tmp/headers"
grep -qi '^Access-Control-Expose-Headers:.*Content-Range' "$tmp/headers"
[[ "$(wc -c < "$tmp/sample")" == 1024 ]]

# 用小清单验证过期的 If-Range。若代理只转发 Range，就会错误地返回 206。
# 复用刚验收的清单地址，完整响应必须与发布端字节相同。
code="$("${get[@]}" --range 1-1 -H 'If-Range: "mmm-stale-version"' --max-filesize 16777216 \
    -w '%{http_code}' "$base/${names[0]}?check=${hashes[0]}" -o "$tmp/conditional")"
if [[ "$code" != 200 ]] || ! cmp -s "$tmp/0" "$tmp/conditional"; then
    echo "Bassor 续传验证失败（HTTP $code），请检查反代的 If-Range 转发和清单版本。" >&2
    exit 1
fi
