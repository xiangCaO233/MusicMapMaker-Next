"""在 Bassor 节点按已发布的两份清单增量拉取 MMM 制品。

SSH 强制命令只接受两份清单的 SHA256，不能指定任意主机、目录或脚本。
同步使用普通用户身份，Caddy 只读取已验收的快照。
"""
from concurrent.futures import ThreadPoolExecutor
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
from urllib.parse import unquote, urlsplit

# 用户服务与同步器共用同一文件系统，快照切换和硬链接均不跨卷。
# 上游入口是固定常量，主站页面、历史区和其他业务不参与镜像。
BASE = Path.home() / "data/mmm"
CDN = "https://downloads.xiang233.top"
ORIGIN = "https://mmm.xiang233.top"
MANIFESTS = ("download/check/check.json", "download/assets/manifest.json")


def digest(path):
    """流式复核本地字节，避免信任文件名或占用整包大小的内存。"""
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def records(value):
    """仅遍历当前发布对象，历史版本没有强制镜像义务。"""
    # 各平台的 variants 以数组保存，同一 SHA 可能在多个平台重复出现。
    # 递归入口仅由 sync 选定的当前记录调用，不能传整个版本历史。
    if isinstance(value, list):
        for entry in value:
            yield from records(entry)
    elif isinstance(value, dict):
        if "url" in value:
            # 只接受发布器固定的命名空间。解码后再次按段校验路径，
            # 避免编码过的点段、斜杠或绝对路径把写入带到快照之外。
            url = urlsplit(value["url"])
            parts = unquote(url.path, errors="strict").split("/")
            sha = value.get("checksum", value.get("sha256", "")).removeprefix("sha256:")
            size = value["size"]
            # 制品的缓存键、清单校验值和查询摘要必须一致。
            # 限制单个对象的大小也能拦住异常的网络响应和错误的清单单位。
            if (url.scheme != "https" or url.netloc != "downloads.xiang233.top"
                    or parts[:2] != ["", "download"] or len(parts) < 3
                    or any(p in ("", ".", "..") or "\\" in p for p in parts[2:])
                    or not re.fullmatch("[0-9a-f]{64}", sha)
                    or url.query != "sha256=" + sha or url.fragment
                    or type(size) is not int or not 0 <= size <= 2**31):
                raise ValueError("无效下载记录")
            yield Path(*parts[1:]), sha, size, value["url"]
        # 主程序下面还嵌有更新器、变体、调试符号和资源包。
        for child in value.values():
            yield from records(child)


def fetch(url, target, sha, size):
    """只把成功且校验通过的下载加入对象缓存，失败的临时文件立即移除。"""
    # 大包优先走国内直连；资源文件在官网会重定向，直接读取 CDN。
    # 两个来源均由本地常量确定，不跟随跨站跳转，也不使用发布密钥。
    urls = [url] if "/assets/files/" in url else [ORIGIN + url[len(CDN):], url]
    for source in urls:
        with tempfile.NamedTemporaryFile(dir=target.parent) as temp:
            # 传输时限制时间和长度，异常响应不能无限占用磁盘。
            result = subprocess.run(["curl", "-q", "-gfsS", "--retry", "2", "--connect-timeout", "10",
                                     "--max-time", "600", "--max-filesize", str(size or 1),
                                     "-o", temp.name, source])
            # 即使回源返回 200，也要排除错误页、被截断的对象及旧缓存。
            # 临时文件和对象同目录，完成校验后才为对象创建可复用的硬链接。
            path = Path(temp.name)
            if (not result.returncode and path.stat().st_size == size and digest(path) == sha):
                path.chmod(0o644)
                os.link(path, target)
                return
    raise ValueError(f"下载或校验失败 {urlsplit(url).path}")


def manifests(expected):
    """固定清单可能经过边缘缓存，读取时绕过旧缓存并与发布端字节对照。"""
    bodies = []
    # 清单在内存中解析，限制响应长度并要求两次读取来自同一发布。
    # 独立连接失败只作有限重试，不能拖过整个 SSH 任务的截止时间。
    # 按固定顺序计算字节级摘要，不重新序列化 JSON。
    # 每个清单都需与发布机读出的结果一致，不能只比较版本字符串。
    for key in MANIFESTS:
        body = subprocess.check_output(["curl", "-q", "-gfsS", "--retry", "2", "--max-time", "45",
                                        "--max-filesize", "16777216",
                                        f"{CDN}/{key}?check={time.time_ns()}"])
        bodies.append(body)
    hashes = [hashlib.sha256(body).hexdigest() for body in bodies]
    # 首次在本机人工初始化允许不传摘要，受限 SSH 入口必须提供两个值。
    if expected is not None and hashes != expected:
        raise ValueError("CDN 清单与本轮发布不一致")
    return bodies


def sync(root, expected):
    """完整快照就绪后原子切换；保留上次快照以便恢复，大文件按摘要硬链接。"""
    bodies = manifests(expected)
    app, assets = map(json.loads, bodies)
    # 先检查快照的完整性，防止把上游维护页或空清单作为成功同步。
    # 不能接受一份用新平台替换旧平台却没有任何可下载文件的清单。
    groups = (app["platforms"], assets["package"], assets["files"])
    # 容器非空并不代表存在有效制品，例如只含版本号的占位记录。
    if any(next(records(group), None) is None for group in groups):
        raise ValueError("清单缺少当前程序或资产")
    # 分离对象缓存与公开路径，允许多个平台共享同一资源包。
    # 普通发布和程序热修复都以完全相同的方式提取当前引用。
    cache = root / "objects"
    cache.mkdir(exist_ok=True)
    jobs = {}
    links = {}
    # 热修复可只更新其中一份清单，不能把两个不同的修订号当作错误。
    for path, sha, size, url in records(list(groups)):
        # 清单不能将固定 JSON 入口当作普通制品，否则写清单将同时修改硬链接源。
        if path.as_posix() in MANIFESTS:
            raise ValueError("制品路径与固定清单冲突")
        if links.setdefault(path, sha) != sha or jobs.setdefault(sha, (url, size))[1] != size:
            raise ValueError(f"清单冲突 {path}")

    def verify(sha):
        """一个摘要只有一个工作线程，多个文件名可共享同一份字节。"""
        target = cache / sha
        url, size = jobs[sha]
        # 先检查长度，避免明显损坏的对象还要读完整个大文件。
        # 即使名称和长度一致也要复核内容，才能跳过网络传输。
        if target.exists():
            if target.stat().st_size == size and digest(target) == sha:
                return 0
            # 不就地覆盖硬链接，正在读取旧快照的连接保持原有文件描述符。
            target.unlink()
        fetch(url, target, sha, size)
        return size

    # 中断后只清理未发布暂存区，校验过的对象可供重试复用。
    stage = root / "staging"
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir()
    # 多个小资源共享有限的并发槽，避免连接数随资源总数增长。
    # 工作线程失败会在读取结果时向上传播，此时仍由旧快照提供服务。
    with ThreadPoolExecutor(max_workers=5) as pool:
        transferred = sum(pool.map(verify, jobs))
    for path, sha in links.items():
        # 带摘要的请求只能命中该版本，发布窗口中缺件返回 404，不能返回同名旧包。
        for dest in (stage / path, stage / "by-sha256" / sha / path):
            dest.parent.mkdir(parents=True, exist_ok=True)
            os.link(cache / sha, dest)
    # 两个固定清单与其实际引用的全部对象在同一快照中发布。
    # 不改写上游 URL，避免把镜像变成新的信任来源。
    for key, body in zip(MANIFESTS, bodies):
        dest = stage / key
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(body)
    # 全量校验期间若上游已切换，拒绝发布过时组合。
    if manifests(expected) != bodies:
        raise ValueError("同步期间清单发生变化")
    # staging、已发布目录和软链接位于同一个父目录。
    # 使用临时软链接再替换入口，读者不会遇到先删旧入口再建新入口的空档。
    current = root / "current"
    previous = current.readlink() if current.is_symlink() else None
    snapshot = root / f"snapshot-{time.time_ns()}"
    stage.rename(snapshot)
    pending = root / "next"
    pending.unlink(missing_ok=True)
    pending.symlink_to(snapshot.name)
    pending.replace(current)
    # 仅回收本工具的快照和失去所有公开硬链接的对象。
    for old in root.glob("snapshot-*"):
        if old.name != snapshot.name and old.name != str(previous):
            shutil.rmtree(old)
    # 即使上一个版本更换了同名文件，仍有快照硬链接的对象不能回收。
    # 意外断电留下的下载临时文件也仅在成功发布后清理。
    for obj in cache.iterdir():
        if obj.stat().st_nlink == 1:
            obj.unlink()
    print(app["version"], len(links), "files,", transferred, "new bytes", flush=True)


if __name__ == "__main__":
    # 强制入口仅接受固定长度摘要，不解释调用者提供的 shell 字符串。
    command = os.environ.get("SSH_ORIGINAL_COMMAND")
    if command is not None and not re.fullmatch(r"[0-9a-f]{64} [0-9a-f]{64}", command):
        raise SystemExit("需要两份清单的 SHA256")
    # SSH 键本身还需 restrict 和固定命令，不能授予 Runner 普通 shell。
    # Python 的文件锁覆盖读取、校验、提交和回收四个阶段。
    # 这样人工重试也不会与 CI 同时删除对方的暂存文件。
    os.umask(0o022)
    with (BASE / "sync.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        sync(BASE, command.split() if command is not None else None)
