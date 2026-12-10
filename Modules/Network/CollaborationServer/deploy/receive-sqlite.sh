#!/bin/sh
# @brief NAS 专用 SSH 密钥的固定命令，只接收经过摘要验证的私有快照。
set -eu
umask 077

# 不执行请求方传来的命令或路径。关闭 glob，按固定的两个字段解析 SSH 请求。
set -f
set -- ${SSH_ORIGINAL_COMMAND:-}
# 普通交互会话和附加参数都不会获得上传权限。
test "$#" -eq 2
test "$1" = mmm-sqlite-snapshot
digest=$2
test "${#digest}" -eq 64
case "$digest" in *[!0123456789abcdef]*) exit 2 ;; esac

# QNAP 用户家目录的共享策略与数据目录不同。快照只保存在 0700 的 SSH 私有子目录。
# 创建在同一文件系统的隐式临时文件，传输或校验失败时不会暴露半份数据库。
directory="$HOME/.ssh/musicmapmaker-server/snapshots"
# 接收目录由部署端准备，不能由远端请求指定或创建。
test -d "$directory"
incoming=$(mktemp "$directory/.pending.XXXXXXXX")
cleanup() {
    if [ -f "$incoming" ]; then /bin/rm "$incoming"; fi
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

# 缺失数据、链路中断或意外附加内容均不能发布。文件名由 NAS 时钟与摘要构造，
# 客户端提供的任何字符都不能选定任意路径或覆盖不同内容的既存快照。
cat > "$incoming"
# SSH 传输完成后再读取摘要，验证写入的字节与发送端一致。
actual=$(sha256sum "$incoming")
test "${actual%% *}" = "$digest"
stamp=$(date -u +%Y%m%dT%H%M%SZ)
# 将时钟与摘要一并作为版本标识，可区分同一秒内提交的不同快照。
target="$directory/$stamp-$digest.sqlite3"
mv "$incoming" "$target"
# 只把备份标识返回给定时任务日志，数据库内容始终留在私有目录。
printf '%s\n' "${target##*/}"
