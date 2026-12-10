#!/bin/sh
# @brief 将 SQLite 在线快照发送到专用 NAS 上传账号入口。
# @details 由应用宿主机的用户级 timer 调用，仅在校验通过后使用受限 SSH 密钥。
set -eu
umask 077

# 生产库目录由 Quadlet 挂载。本机只使用私有临时目录，不从运行中的库直接复制页文件。
state="$HOME/.local/share/musicmapmaker-server"
config="$HOME/.config/musicmapmaker-server"
ssh_host=${MMM_NAS_SSH_HOST:-192.168.31.114}
ssh_port=${MMM_NAS_SSH_PORT:-22}
# 直连或经既有 SSH 隧道都使用主机密钥固定，而不是接受首次连接给出的身份。
database="$state/accounts.sqlite3"
# 服务尚未初始化时明确失败，避免无内容的文件被当成成功备份。
test -s "$database"
work=$(mktemp -d "$state/.backup.XXXXXXXX")
snapshot="$work/snapshot.sqlite3"

# 清理范围仅包含本次快照。失败时由 systemd 保留退出状态和 NAS 应答。
cleanup() {
    if [ -f "$snapshot" ]; then unlink "$snapshot"; fi
    rmdir "$work"
}
trap cleanup EXIT
# 系统维护时也走同一清理路径，避免残留一次未完成的快照。
trap 'exit 1' HUP INT TERM

# 宿主机只依赖 Python 的 SQLite 接口。连接只读，可纳入已提交的 WAL 页并防止误建生产库。
# 完整性校验在独立快照运行，失败时不把任何文件发送给 NAS。
python3 - "$database" "$snapshot" <<'PY'
import sqlite3
import sys
from contextlib import closing
from pathlib import Path

# URI 方式传入只读标志，确保路径中有空格或非 ASCII 字符也不改变连接选项。
source_uri = Path(sys.argv[1]).as_uri() + "?mode=ro"
with closing(sqlite3.connect(source_uri, uri=True, timeout=5)) as source:
    with closing(sqlite3.connect(sys.argv[2], timeout=5)) as snapshot:
        # 在线备份 API 根据 SQLite 自己的锁与快照语义复制已提交数据。
        source.backup(snapshot, pages=256)
        # 快照供异机离线恢复。转换快照自己的日志模式，使 SQLite 只需读取单文件。
        if snapshot.execute("PRAGMA journal_mode=DELETE").fetchone() != ("delete",):
            # 模式转换失败时不发出依赖同目录 WAL/SHM 的数据库。
            raise SystemExit("SQLite snapshot did not enter standalone journal mode")
        if snapshot.execute("PRAGMA integrity_check").fetchall() != [("ok",)]:
            # SQLite 完整性检查可返回多行诊断；只有唯一结果 ok 才允许上传。
            raise SystemExit("SQLite snapshot failed integrity_check")
PY
digest=$(sha256sum "$snapshot")
# 只传摘要，不传本机路径。NAS 使用自己的目录和文件名策略。
digest=${digest%% *}

# 密钥在 NAS 侧只能写入快照，并限定来源地址。固定已知主机密钥防止转投。
# SSH 保证传输机密性；NAS 还会核对内容摘要后原子发布。
ssh -o BatchMode=yes -o IdentitiesOnly=yes -o StrictHostKeyChecking=yes \
    -o ConnectTimeout=10 -o UserKnownHostsFile="$config/nas-known-hosts" \
    -i "$config/nas-backup.key" -p "$ssh_port" \
    "xiang2333@$ssh_host" "mmm-sqlite-snapshot $digest" < "$snapshot"
