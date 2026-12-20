"""使用真实信令进程和客户端检查展览持久化、权限以及独立资源存储。

在进程外建立两个完整服务器夹具，分别使用本地目录和 HTTP 对象服务。
客户端探针必须链接实际切片传输代码，避免脚本与生产双方各自实现后相互兼容。
线程回复只核对稳定标识，明确排除以列表顺序猜测父帖或以展示身份推断权限。
测试在重启前后都访问 SQLite 持久状态和对象，防止只通过单进程内存缓存。
"""

import base64
import hashlib
import json
import os
import re
import secrets
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from runpy import run_path

from websockets.sync.client import connect


class ObjectBackend(BaseHTTPRequestHandler):
    """模拟管理员配置的独立对象服务，只接受经过鉴权的 PUT 和 Range。

    对象服务与 MMM 子进程无共享文件。HTTP 读写是它们唯一的交互点。
    夹具允许在回环使用明文 HTTP，真实远端由 MMM 的 TLS 策略验证。
    """

    # 独立后端在 MMM 子进程重启后继续保留已写对象。
    # 仅测试服务器请求能改变这里的内容，不提供客户端访问对象服务的 URL。
    objects = {}
    reads = 0

    def log_message(self, *_args):
        """避免把本地请求路径和临时凭据写入测试日志。"""

    def verify(self):
        """断言生产组件给对象服务携带管理员侧凭据。"""
        # 此认证只用于循环夹具；后端若没有收到管理员令牌立即拒绝资源操作。
        # 访客能够从 MMM 下载，说明转发端确实代发了请求，而未要求访客持有凭据。
        if self.headers.get("Authorization") == "Bearer test-gallery-objects":
            return True
        self.send_error(401)
        return False

    def do_PUT(self):
        """完整接收一个对象，测试不依赖真实 NAS 或待发邮件。"""
        if not self.verify():
            return
        # 实际接收的内容用于后续与原始二进制逐字节比较，能发现截断或分片错位。
        # 以请求路径作为对象索引，阻断从其它目录或文件名误取已有对象。
        size = int(self.headers["Content-Length"])
        self.objects[self.path] = self.rfile.read(size)
        self.send_response(201)
        self.end_headers()

    def do_DELETE(self):
        """模拟凭据保护的对象回收，幂等重试时允许对象已不存在。"""
        if not self.verify():
            return
        self.send_response(204 if self.objects.pop(self.path, None) is not None else 404)
        self.end_headers()

    def do_GET(self):
        """只按声明的范围返回原数据，并严谨标明整个对象长度。"""
        if not self.verify():
            return
        # 不包含对应 PUT 的读取不能成功，确保下载没有用到本地临时上传文件。
        # 仅统计实际对象读取。客户读取已发表摘要不经过这个后端。
        type(self).reads += 1
        data = self.objects.get(self.path)
        if data is None:
            self.send_error(404)
            return
        # Range 是双端闭区间。末端靠近 EOF 时用真实内容长度修正。
        # 不允许全量读取作为替代品，固定夹具要求有界网络传输。
        start, end = map(int, re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers["Range"]).groups())
        end = min(end, len(data) - 1)
        piece = data[start : end + 1]
        # 生产端可用 Content-Range 核对分页推进，Content-Length 只指当前片段。
        self.send_response(206)
        self.send_header("Content-Length", str(len(piece)))
        self.send_header("Content-Range", f"bytes {start}-{end}/{len(data)}")
        self.end_headers()
        self.wfile.write(piece)


@contextmanager
def service(executable, directory, backend_port):
    """按真实入口加载展览配置，子进程结束后释放回环端口。"""
    # 端口由内核分配，可与同一个 CTest 批次的协作测试并行执行。
    # 账号与展览必须始终使用不同数据库，重启时沿用同一路径。
    config = directory / "server.json"
    config.write_text(json.dumps({
        "port": 0, "bindAddress": "127.0.0.1", "enableTls": False,
        "accounts": {
            "database": str(directory / "accounts.db"),
            "mail": {"subject": "test {{code}}", "body": "{{code}}"},
        },
        "gallery": {
            "database": str(directory / "gallery.db"),
            "spoolPath": str(directory / "spool"),
            # 两种配置都用同一位置存放所有类别的展览资产。
            # 基础 URL 带非空路径，验证对象键追加到配置位置下。
            # 凭据只在服务进程环境中传递，配置 JSON 不保存密钥。
            "storage": ({"url": f"http://127.0.0.1:{backend_port}/assets",
                         "tokenEnv": "MMM_GALLERY_FIXTURE_TOKEN"}
                        if backend_port else {"path": str(directory / "assets")}),
        },
    }), encoding="utf-8")
    # 夹具不发送邮件；将 SMTP 指向不会监听的回环端口，隔离本机开发邮箱配置。
    # HOME 及状态根目录仅指向本次夹具，退出时不会接触实际账户会话。
    env = dict(os.environ, HOME=str(directory), XDG_STATE_HOME=str(directory),
               EMAIL="smtp", EMAIL_SMTP_HOST="127.0.0.1", EMAIL_SMTP_PORT="2",
               EMAIL_NOREPLY="gallery@example.test", EMAIL_SMTP_USERNAME="",
               EMAIL_SMTP_PASSWORD="", MMM_GALLERY_FIXTURE_TOKEN="test-gallery-objects")
    with subprocess.Popen([executable, "--config", str(config)], env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as child:
        try:
            # 读取服务端分配的端口作为就绪条件，避免固定 sleep 形成时序依赖。
            for line in child.stdout:
                match = re.search(r"listening on port (\d+)", line)
                if match:
                    # 子进程退出或后续断言失败时，finally 仍能终止已启动服务。
                    yield int(match[1])
                    break
            else:
                raise AssertionError("Gallery server did not start")
        finally:
            # 关闭监听后以 SQLite 持久化数据重启验证。
            child.terminate()
            child.wait(timeout=10)


def seed_account(directory, name, avatar=""):
    """模拟已注册的设备会话，隔离 SMTP 夹具和展览行为。"""
    # 明文仅保留在请求进程，数据库使用和正常注册相同的 SHA-256 摘要格式。
    token = secrets.token_hex(32)
    with sqlite3.connect(directory / "accounts.db") as db:
        # 只在服务准备好模式后插入测试账户，验证过程使用实际会话查询而非假认证。
        # 头像沿用账户端已有的 PNG/Base64 表示，展览读取不需要新的存储格式。
        user = db.execute("INSERT INTO account(username,email,avatar_base64) VALUES(?,?,?) RETURNING id",
                          (name, f"{name.lower()}@example.test", avatar)).fetchone()[0]
        # 令牌的有效时间覆盖完整对象传输和重启，同一次测试重启仍使用原凭据。
        db.execute("INSERT INTO session(digest,account_id,expires) VALUES(?,?,?)",
                   (hashlib.sha256(token.encode()).hexdigest(), user, int(time.time()) + 900))
    return token


def rpc(port, action, token=None, route="mmm-gallery", **fields):
    """发一条真实协议请求，分别验证访客和登录后响应的投影。"""
    with connect(f"ws://127.0.0.1:{port}/{route}", proxy=None) as socket:
        # 不在访客请求里补占位令牌，验证缺少令牌的公开只读入口。
        # 每条命令使用新连接，保证整个发布流程不会依赖连接句柄充当身份。
        request = {"version": 1, "type": action, **fields}
        if token is not None:
            request["token"] = token
        # 客户端首先保留原始 Unicode 字段语义，服务器必须送回 JSON 而非内部日志。
        socket.send(json.dumps(request, ensure_ascii=False))
        response = json.loads(socket.recv(timeout=6))
        # 即使拒绝写入或越权，协议应答也保留版本并返回机器可读错误。
        assert response["version"] == 1
        return response


def native_file(probe, port, action, path, kind_or_id, token=""):
    """以标准输入传递会话，调用生产 C++ 的连续分片传输。"""
    # 进程参数不传令牌，避免夹具泄漏到进程列表。
    # 超时限制为测试故障提供边界，探针成功时只在标准输出返回结果对象。
    # 所有探针进程共享一个独立本机配置，覆盖跨进程读取且不污染真实用户缓存。
    env = dict(os.environ, MMM_CONFIG_ROOT=str(path.parent / "client-config"))
    outcome = subprocess.run([probe, "GalleryClientProbe", str(port), action, str(path), kind_or_id],
                             input=token, capture_output=True, text=True, env=env,
                             timeout=25, check=False)
    # 探针自身通过失败退出表示任意分片传输、长度校验或磁盘提交失败。
    # 主动取消必须是业务结果。崩溃、测试超时和普通协议错误均不满足断言。
    if action.startswith("cancel-"):
        assert outcome.returncode == 1, (action, outcome.returncode, outcome.stdout[:400])
        assert json.loads(outcome.stdout) == {"error": "cancelled"}
    else:
        assert outcome.returncode == 0, (action, outcome.returncode, outcome.stdout[:400])
    return json.loads(outcome.stdout)


def verify_image_cache(probe, port, directory, post, entry, creator, avatar, cover, image):
    """跨进程、跨入口读取同一份图片，断网命中与损坏回源分开验证。"""
    # 所有探针进程只共享文件。服务器的对象后端在本机目录与 HTTP 两种模式下
    # 都执行以下断言，确认客户端缓存与服务端的实际存储路径无关。
    cache = directory / "client-config/mmm/gallery-cache/objects-v1"
    output = directory / "preview.png"
    digest = hashlib.sha256(avatar.encode("ascii")).hexdigest()
    png = base64.b64decode(avatar)
    ids = json.dumps([post, entry])
    # 清空输出后用另一个进程读取，排除误用上次交付文件或进程内状态。
    assert native_file(probe, port, "entry-avatar", output, digest, ids)["size"] == len(png)
    assert output.read_bytes() == png
    output.unlink()
    # 绑定但不监听的本机端口保证不能发出成功的资料请求。
    with socket.socket() as offline:
        offline.bind(("127.0.0.1", 0))
        closed = offline.getsockname()[1]
        assert native_file(probe, closed, "creator-avatar", output, digest, creator) == {
            "size": len(png), "digest": digest}
        assert output.read_bytes() == png
        # 即使已存在正确的本机内容，非法公开身份也不能直接取得图像。
        assert native_file(probe, closed, "creator-avatar", output, digest, "-")["size"] == 0
        # 匿名投影缺少摘要，即使磁盘有原图也不能凭楼层取回。
        assert native_file(probe, closed, "entry-avatar", output, "", ids)["size"] == 0
        # 同长度篡改不能误命中，恢复网络后用公开资料首段重新确认版本。
        item = cache / ("avatar-" + digest)
        item.write_bytes(b"!" + item.read_bytes()[1:])
        assert native_file(probe, closed, "entry-avatar", output, digest, ids)["size"] == 0
        assert native_file(probe, port, "creator-avatar", output, "", creator)["digest"] == digest
        assert item.read_text("ascii") == avatar
        assert native_file(probe, closed, "entry-avatar", output, digest, ids)["size"] == len(png)

        # 正常下载和列表封面共享原始对象，不在预览路径复制出第二份缓存。
        assert native_file(probe, port, "download", output, cover["id"])["downloaded"]
        output.unlink()
        # 伪造的过期投影必须在下载前被拒绝，即便真实对象已经在磁盘上。
        # 用另一份合法摘要检查版本绑定，不以格式错误代替版本不匹配。
        assert native_file(probe, port, "stale-cover", output, cover["id"], digest)["rejected"]
        assert not output.exists()
        key = cover["sha256"]
        assert native_file(probe, closed, "cached-cover", output, key)["size"] == len(image)
        assert output.read_bytes() == image
        # 验证失败不应发布任何内容。先检查纯缓存读取，再独立触发下载修复，
        # 避免第二次网络取回的正确图片掩盖第一次校验未生效。
        (cache / key).write_bytes(b"!" + image[1:])
        assert native_file(probe, closed, "cached-cover", output, key)["size"] == 0
        assert not native_file(probe, port, "download", output, cover["id"]).get("cached")
        assert (cache / key).read_bytes() == image


def verify_comment_images(port, probe, directory, owner, other, post, png):
    """在运行中的展览服务验证正文、批注与图像附件的发布契约。

    未发布的草稿只归上传者拥有。发布响应的修订号、公开投影和对象下载
    在本函数及下一次服务启动中分别读取，覆盖进程缓存被清空后的行为。
    """
    # 由真实探针生成每个草稿的对象 ID 与摘要。测试不伪造 SQLite 图片行，
    # 从而让下面的权限检查经过生产鉴权、切片传输和最终写入三个入口。
    kind = "comment_image"
    source = directory / "本地私有图片.png"
    source.write_bytes(png)
    first = native_file(probe, port, "upload", source, kind, owner)["asset"]
    # 图像内容相同也不能合并上传所有权。不同账号分别拥有自己的对象键，
    # 同一个账号的两张图则故意逆序提交，检验返回顺序用的是作者选择。
    second = native_file(probe, port, "upload", source, kind, other)["asset"]
    third = native_file(probe, port, "upload", source, kind, other)["asset"]
    # 草稿已经写到对象后端，但在楼层提交前不能通过摘要或实际读取越过访问边界。
    # 同时检查清单与分片两个入口，防止一个入口遗漏新对象类别的公开条件。
    for action, fields in (
        ("gallery_asset_info", {}),
        ("gallery_asset_chunk", {"offset": 0}),
    ):
        assert rpc(port, action, assetId=first["id"], **fields)["error"] == "not_found"
    original = rpc(port, "gallery_entry_revision", id=post)["revision"]
    common = dict(id=post, anonymous=True)
    # 错误队列绝不会消耗合法草稿，也不能发布半条评论或推进修订。
    for images, reason in (
        ([first, second], "asset_not_ready"),
        ([dict(first, sha256="0" * 64)], "asset_not_ready"),
        ([first, first], "invalid_images"),
        ([first] * 5, "invalid_images"),
        ({"id": first["id"]}, "invalid_images"),
    ):
        # 使用同一个仍未领取的有效图片。旁边的非法引用不能导致有效对象提前公开。
        # 重复的句柄和超过协议容量的清单不能落到对象库的发布路径。
        assert rpc(port, "gallery_add_comment", owner, images=images,
                   **common)["error"] == reason
    assert rpc(port, "gallery_add_comment", owner, body="  ", images=[],
               **common)["error"] == "invalid_entry"
    # 加图不会绕过批注的时间约束，也不会提前消费同一个合法附件草稿。
    assert rpc(port, "gallery_add_annotation", owner, timeMs=-1,
               images=[first], **common)["error"] == "invalid_time"
    assert rpc(port, "gallery_upload_begin", owner, kind=kind,
               size=8 * 1024 * 1024 + 1)["error"] == "invalid_asset"
    # 用非图片内容通过真实协议传输完整字节，确认拒绝发生在完成阶段，
    # 而不是错误地依赖本机文件选择器提前排除 SVG。
    bad = b"<svg></svg>"
    invalid = rpc(port, "gallery_upload_begin", owner, kind=kind,
                  size=len(bad))["assetId"]
    # 即便分片传输完整，图片格式错误仍不能生成可发表的对象摘要。
    assert rpc(port, "gallery_upload_chunk", owner, assetId=invalid,
               offset=0, data=base64.b64encode(bad).decode())["offset"] == len(bad)
    assert rpc(port, "gallery_upload_finish", owner, assetId=invalid)["error"] == "invalid_image"
    assert rpc(port, "gallery_entry_revision", id=post)["revision"] == original

    # 新主楼可以只有图片。匿名只影响呈现，后代回复仍沿用该根和直接父级。
    root = rpc(port, "gallery_add_comment", owner, images=[first], **common)
    assert root["threadRootId"] == root["id"] and root["revision"] == original + 1
    assert rpc(port, "gallery_add_comment", owner, images=[first],
               **common)["error"] == "asset_not_ready"
    # 覆盖补充平面、变体序列、肤色和零宽连接符。客户端渲染以返回的原文本为准，
    # 服务端不把表情替换为问号、名称、HTML 或上传图片对象。
    emoji_body = "节奏🎵 🙂 👍🏽 👩‍💻 🇨🇳"
    reply = rpc(port, "gallery_add_comment", other, body=emoji_body,
                images=[third, second], parentId=root["id"], **common)
    assert reply["threadRootId"] == root["id"]
    # 普通文字编辑不接收替换清单。图片内容允许补写正文，也允许恢复纯图片。
    # 先主动尝试移除清单，再恢复空正文，可发现编辑语句误删既有引用。
    edit = dict(id=post, kind="comment", entryId=root["id"])
    assert rpc(port, "gallery_edit_entry", owner, body="", images=[],
               **edit)["error"] == "invalid_images"
    assert rpc(port, "gallery_edit_entry", owner, body=emoji_body, **edit)["updated"]
    assert rpc(port, "gallery_edit_entry", owner, body="", **edit)["updated"]
    page = rpc(port, "gallery_entries", id=post, kind="comment", rootsOnly=True)
    # 匿名主楼和匿名回复仍可由无令牌的访客阅读；这里检查结构和内容而非作者视图。
    row = next(item for item in page["entries"] if item["id"] == root["id"])
    assert not row["body"] and not row["author"] and row["anonymous"]
    assert row["previews"][0]["body"] == emoji_body
    # 折叠列表仅提供回复的附件计数，展开之前不借预览暴露可下载键。
    assert row["previews"][0]["imageCount"] == 2 and "images" not in row["previews"][0]
    expected = [{key: image[key] for key in ("id", "kind", "size", "sha256")}
                for image in (first, third, second)]
    assert row["images"] == expected[:1]
    # 收件人看到的原评论只有图片，匿名回复则带有表情和逆序提交的两张图。
    # 直接比对讨论区投影，不能将两组图合并，也不能暴露上传时的文件名或作者。
    notices = rpc(port, "gallery_notifications", owner, kind="reply")["notifications"]
    received = next(item for item in notices if item["entryId"] == reply["id"])
    # 匿名作者和公开附件是两种独立的显示条件。即使没有可跳转的个人资料，
    # 图片仍使用同一个公开资源协议，正文仍保留原始的 Unicode 序列。
    assert received["body"] == emoji_body and not received["targetBody"]
    assert received["images"] == expected[1:] and received["targetImages"] == expected[:1]
    assert not received.get("creatorId") and not received.get("author")
    # 点赞的来源和目标都是原评论，附件只出现一次。撤销点赞保持后续夹具状态。
    assert rpc(port, "gallery_set_reaction", other, id=post, entryId=root["id"],
               reaction=1)["likes"] == 1
    likes = rpc(port, "gallery_notifications", owner, kind="like")["notifications"]
    # 点赞人的头像属于操作发起者，图片属于被点赞的楼层。
    # 按楼层匹配而非取最新消息，避免依赖服务端是否合并了其他提醒。
    liked = next(item for item in likes if item["entryId"] == root["id"])
    assert liked["images"] == expected[:1] and "targetImages" not in liked
    assert rpc(port, "gallery_set_reaction", other, id=post, entryId=root["id"],
               reaction=0)["likes"] == 0
    # 公开清单只保留摘要与键。原始文件名和属主没有进入图片方法或匿名预览。
    assert all("name" not in image for image in row["images"])
    assert not (set(image["id"] for image in expected)
                & set(asset["id"] for asset in rpc(port, "gallery_get", id=post)["post"]["assets"]))
    # 实际上传两帧的 GIF：第二个图像块使用不同颜色，也有自己的帧延时。
    # 测试保留编码字节，避免服务端接纳 GIF 后偷偷替换为静态首帧。
    animation = bytes.fromhex(
        "47494638396101000100800000000000ffffff"
        "21f904000a0000002c0000000001000100000202440100"
        "21f90400140000002c00000000010001000002024c01003b")
    gif_path = directory / "批注.gif"
    gif_path.write_bytes(animation)
    gif = native_file(probe, port, "upload", gif_path, kind, owner)["asset"]
    assert rpc(port, "gallery_asset_info", assetId=gif["id"])["error"] == "not_found"
    point = rpc(port, "gallery_add_annotation", owner, timeMs=1500,
                images=[gif], **common)
    assert point["revision"] == rpc(port, "gallery_entry_revision", id=post)["revision"]
    # 修改批注的位置并补充表情文字，确认附件归属与正文、位置相互独立。
    annotation_edit = dict(id=post, kind="annotation", entryId=point["id"])
    assert rpc(port, "gallery_edit_entry", owner, body=emoji_body,
               timeMs=1600, **annotation_edit)["updated"]
    # 只保留读端必须返回的稳定字段，排除文件选择时的名称。
    annotation = {key: gif[key] for key in ("id", "kind", "size", "sha256")}
    # 返回稳定标识供新进程读取，避免仅根据旧网页持有的列表缓存判断迁移结果。
    return root["id"], emoji_body, expected, point["id"], annotation, animation


def verify_public_avatar(port, directory, token, post, reply, hidden_note,
                         original, replacement):
    """用访客视角查阅实名头像，并验证可见性与头像版本不会跨续页串用。"""
    identity = dict(id=post, entryId=reply)
    # 摘要的输入是从账户库导出的 Base64。用 Python 独立求值区分 PNG 底层摘要。
    digest = hashlib.sha256(original.encode("ascii")).hexdigest()
    # 账户和展览的尺寸上限不同，列表只携带摘要。分页端点单独确认总长。
    page = rpc(port, "gallery_entry_avatar", **identity)
    # 对整个应答匹配，确保访客除了图像和传输元数据之外得不到账户其他字段。
    assert page == dict(version=1, avatarBase64=original[:8192],
                        avatarLength=len(original), avatarDigest=digest)
    received = page["avatarBase64"]
    while len(received) < len(original):
        # 真实客户端按消费的字节数继续读取，不假定最后一段一定填满。
        chunk = rpc(port, "gallery_entry_avatar", **identity, offset=len(received),
                    avatarDigest=digest)
        # 各段由不同 WebSocket 获得，续页不能依赖首帧所在的连接。
        assert chunk["avatarLength"] == len(original) and chunk["avatarDigest"] == digest
        # 空成功应答会让拼接卡在同一偏移，因此续页检查必须包含进展。
        assert 0 < len(chunk["avatarBase64"]) <= 8192
        received += chunk["avatarBase64"]
    assert received == original

    # 头像公开性绑定到具体楼层，即使同一个作者同时有实名和匿名记录。
    # 登录用户自身也必须遵循相同投影，以免带凭据的预加载缓存泄漏身份。
    for viewer in (None, token):
        assert rpc(port, "gallery_entry_avatar", viewer, id=post,
                   entryId=hidden_note)["error"] == "not_found"
    # 改用其他帖编号不能凭全局楼层 ID 跳过范围校验。
    assert rpc(port, "gallery_entry_avatar", id=post + 1,
               entryId=reply)["error"] == "not_found"
    for offset in (8192, -1, 2**64 - 1):
        # 续页没有绑定摘要，或偏移在无符号到有符号转换前已不合法。
        assert rpc(port, "gallery_entry_avatar", **identity,
                   offset=offset)["error"] == "invalid_avatar"

    # 此时访客已拿到有图楼层的固定 ID 和摘要。切换后用同一身份信息重试。
    assert rpc(port, "gallery_set_anonymous", token, **identity,
               target="comment", anonymous=True)["updated"]
    # 匿名开关应使面向该楼层的已知缓存键也失去分片读取资格。
    assert rpc(port, "gallery_entry_avatar", token, **identity, offset=8192,
               avatarDigest=digest)["error"] == "not_found"
    # 列表不能偷偷复用旧楼层对象里的摘要，即便访问者恰好是作者并能编辑。
    hidden = rpc(port, "gallery_entries", token, id=post, kind="comment")["entries"][1]
    assert hidden["id"] == reply and hidden["anonymous"] and "avatarDigest" not in hidden
    assert rpc(port, "gallery_set_anonymous", token, **identity,
               target="comment", anonymous=False)["updated"]

    # 模拟另一个已登录设备更改账户头像；楼层内容和修订保持不变。
    with sqlite3.connect(directory / "accounts.db") as db:
        db.execute("UPDATE account SET avatar_base64=? WHERE username=?",
                   (replacement, "GalleryBob"))
    # 同一条公开评论读取新的摘要，不必重复发表条目才能让头像换版。
    changed = rpc(port, "gallery_entries", id=post, kind="comment")["entries"][1]
    assert changed["avatarDigest"] == hashlib.sha256(replacement.encode("ascii")).hexdigest()
    assert changed["avatarDigest"] != digest
    # 新图长度不影响当前读取的拒绝原因，先检查续页所属的快照。
    assert rpc(port, "gallery_entry_avatar", **identity, offset=8192,
               avatarDigest=digest)["error"] == "avatar_changed"
    # 过时的续传失败不能破坏新快照；用列表更新的摘要直接开始一轮读取。
    assert rpc(port, "gallery_entry_avatar", **identity,
               avatarDigest=changed["avatarDigest"])["avatarBase64"] == replacement[:8192]


def verify_comment_thread(port, alice, bob, post, root, reply, annotation):
    """验证根楼层分页、固定的回复归属与同帖范围校验。

    使用两个独立会话交叉回复。匿名行既应保留本人操作能力，也应隐藏署名。
    串内分页游标取子回复而非根楼层，第二页不应重复第一批 ID。
    """
    # 先提交另一个根楼层，确保串内分页不能用简单的全局 ID 范围替代根关联。
    other = rpc(port, "gallery_add_comment", alice, id=post, body="其他讨论",
                anonymous=False)
    assert other["threadRootId"] == other["id"]
    # 回复预览的字符预算不可在 UTF-8 字符内部切断，详情应保留相同条目的原文。
    nested_body = "回" * 520
    nested = rpc(port, "gallery_add_comment", bob, id=post, body=nested_body,
                 anonymous=True, parentId=reply)
    assert nested["threadRootId"] == root
    # 另一个根楼层也有回复，以验证计数和游标既不串楼也不跨到批注。
    rpc(port, "gallery_add_comment", bob, id=post, body="其他串的回复",
        anonymous=False, parentId=other["id"])
    for index in range(7):
        # 两条已有回复加七条新回复，触发八条的分页上限并覆盖尾页。
        rpc(port, "gallery_add_comment", alice, id=post, body=f"分页回复 {index}",
            anonymous=False, parentId=root)
    main = rpc(port, "gallery_entries", id=post, kind="comment", rootsOnly=True)
    assert [(item["id"], item["replyCount"]) for item in main["entries"]] == [
        (root, 9), (other["id"], 1)]
    # 中间有批注和回复占用条目编号，但第二条主评论仍应紧邻第一条。
    assert [item["floor"] for item in main["entries"]] == [1, 2]
    # 模拟通知从不连续的全局游标直达第二楼，进一步验证详情页的根投影。
    jump = rpc(port, "gallery_entries", id=post, kind="comment", rootsOnly=True,
               cursor=other["id"] - 1)
    assert [item["floor"] for item in jump["entries"]] == [2]
    detail = rpc(port, "gallery_entries", id=post, kind="comment", threadId=other["id"])
    assert detail["root"]["floor"] == 2
    assert all("floor" not in child for item in main["entries"] for child in item["previews"])
    # 主楼首屏的两项是该串最早回复，较新的回复不应抢占匿名楼层的稳定位置。
    # 计数仍表示该串的总量，供客户端决定是否显示继续查看入口。
    previews = main["entries"][0]["previews"]
    assert [item["id"] for item in previews] == [reply, nested["id"]]
    assert previews[1]["body"] == "回" * 512 + "…" and not previews[1]["author"]
    # 展开前也能画实名头像。匿名预览即使与带头像的实名回复相邻，也不会复用其键。
    assert len(previews[0]["avatarDigest"]) == 64 and "avatarDigest" not in previews[1]
    assert len(main["entries"][1]["previews"]) == 1
    first = rpc(port, "gallery_entries", bob, id=post, kind="comment", threadId=root)
    last = rpc(port, "gallery_entries", bob, id=post, kind="comment", threadId=root,
               cursor=first["nextCursor"])
    # 每一页返回相同根与修订，正文和权限仍遵循与未过滤列表相同的匿名投影。
    assert first["root"] == last["root"] and first["revision"] == last["revision"]
    assert first["root"]["id"] == root and first["root"]["threadRootId"] == root
    assert first["root"]["anonymous"] and not first["root"]["author"]
    assert "avatarDigest" not in first["root"]
    assert len(first["entries"]) == 8 and len(last["entries"]) == 1 and last["nextCursor"] is None
    entries = first["entries"] + last["entries"]
    # 串内不产生第二套楼层，跨页仍保留同一主楼序号。
    assert first["root"]["floor"] == 1 and all("floor" not in item for item in entries)
    assert [item["id"] for item in entries] == sorted({item["id"] for item in entries})
    # 根关联一律相同，但回复子楼层时仍保留其直接编号用于展示引用。
    assert all(item["threadRootId"] == root for item in entries)
    assert entries[0]["avatarDigest"] == previews[0]["avatarDigest"]
    assert entries[1]["parentId"] == reply
    assert all(item["parentId"] == root for item in (*entries[:1], *entries[2:]))
    assert entries[1]["id"] == nested["id"] and entries[1]["own"] and not entries[1]["author"]
    assert entries[1]["body"] == nested_body
    # 不能用子项或无关批注充当主楼，也不能把两种分页入口混合使用。
    for invalid in (reply, annotation):
        assert rpc(port, "gallery_entries", id=post, kind="comment",
                   threadId=invalid)["error"] == "not_found"
    for scope in (dict(threadId=0), dict(rootsOnly=1), dict(threadId=root, rootsOnly=True)):
        assert rpc(port, "gallery_entries", id=post, kind="comment",
                   **scope)["error"] == "invalid_thread"
    assert rpc(port, "gallery_entries", id=post, kind="annotation",
               threadId=root)["error"] == "invalid_thread"
    return nested["id"]


def verify_post_activity_and_mute(port, post, owner, other):
    """验证主评论、批注通知以及按帖子保存的静默偏好。"""
    # 发布者还应收到他人新主评论；主评论没有引用目标楼层，也不重复通知。
    # 按来源条目编号匹配，避免同时存在已读回复时依赖查询结果的排列顺序。
    top_level = rpc(port, "gallery_add_comment", other, id=post,
                    body="展览主评论", anonymous=True)
    notices = rpc(port, "gallery_notifications", owner,
                  kind="reply")["notifications"]
    top_notice = next(item for item in notices
                      if item["entryId"] == top_level["id"])
    # 主评论自身就是导航目标。收到匿名评论时只能显示匿名身份，
    # 不应借用帖子作者的姓名，更不能把发信账号的真实名字透传到消息页。
    assert top_notice["threadRootId"] == top_level["id"]
    assert {"author", "creatorId", "avatarDigest"}.isdisjoint(top_notice)
    assert top_notice["entryKind"] == "comment" and top_notice["postActivity"]
    assert "targetBody" not in top_notice and "targetImages" not in top_notice
    assert rpc(port, "gallery_read_notifications", owner, kind="reply",
               throughId=top_notice["id"])["read"]

    # 帖主可以分别静默评论、批注和点赞。掩码只影响之后产生的通知。
    # 先从帖子详情读取服务端持久值，再重复写入相同掩码，覆盖读写幂等性。
    assert rpc(port, "gallery_get", owner, id=post)["post"]["muteMask"] == 0
    assert rpc(port, "gallery_set_mute", owner, id=post, muteMask=2)["muteMask"] == 2
    assert rpc(port, "gallery_set_mute", owner, id=post, muteMask=2)["muteMask"] == 2
    assert rpc(port, "gallery_get", owner, id=post)["post"]["muteMask"] == 2
    # 非法掩码不能覆盖已有偏好，尤其不能将未知高位截断成零而取消静默。
    for invalid in (-1, 8, 1.5):
        assert rpc(port, "gallery_set_mute", owner, id=post,
                   muteMask=invalid)["error"] == "invalid_mute"
    before_muted = {item["id"] for item in rpc(
        port, "gallery_notifications", owner, kind="reply")["notifications"]}
    # 比较完整通知编号集合而非未读数，因为静默前的消息可能仍保留在历史中。
    assert rpc(port, "gallery_add_annotation", other, id=post, body="静默批注",
               timeMs=4321.5, anonymous=True)["id"]
    after_muted = rpc(port, "gallery_notifications", owner,
                      kind="reply")["notifications"]
    assert {item["id"] for item in after_muted} == before_muted
    # 解除批注静默后，发布者活动通知应包含批注类型和谱面时间点。
    # 批注定位使用谱面毫秒值，匿名展示不能省略时间，也不能暴露目标评论字段。
    assert rpc(port, "gallery_set_mute", owner, id=post, muteMask=0)["muteMask"] == 0
    annotation = rpc(port, "gallery_add_annotation", other, id=post,
                     body="有提示的批注", timeMs=9876.25, anonymous=True)
    activity = rpc(port, "gallery_notifications", owner,
                   kind="reply")["notifications"]
    notice = next(item for item in activity if item["entryId"] == annotation["id"])
    assert notice["entryKind"] == "annotation" and notice["postActivity"]
    assert notice["timeMs"] == 9876.25 and notice["seen"] is False
    assert "targetBody" not in notice and "targetImages" not in notice
    # 模拟收到列表后在另一连接继续评论并点赞。读旧页时必须保留新消息，
    # 即使点赞的编号也在确认范围内，跨分类的未读标志仍各自独立。
    root = rpc(port, "gallery_add_comment", owner, id=post, body="新楼层", anonymous=False)
    assert rpc(port, "gallery_set_reaction", other, id=post,
               entryId=root["id"], reaction=1)["likes"] == 1
    newer = rpc(port, "gallery_add_comment", other, id=post,
                parentId=root["id"], body="第二次回复", anonymous=False)
    assert rpc(port, "gallery_read_notifications", owner, kind="reply",
               throughId=notice["id"])["read"]
    claim = rpc(port, "gallery_claim_notifications", owner)
    # 收件人同时是展览发布者和被回复人。这里应只有一次回复提醒，
    # 即使批量已读请求晚到，重复产生的通知也不能被旧编号掩盖。
    assert claim["unreadReplies"] == 1 and claim["unreadLikes"] == 1
    rows = rpc(port, "gallery_notifications", owner, kind="reply")["notifications"]
    # 两条回复在同一秒内发出时也要能区分，逐条比对可排除读错对象。
    # 只验证总数会遗漏误读新回复、保留旧批注这一对相反的错误。
    assert [row["entryId"] for row in rows if not row["seen"]] == [newer["id"]]
    assert rpc(port, "gallery_read_notifications", owner, kind="reply",
               throughId=max(row["id"] for row in rows))["read"]
    claim = rpc(port, "gallery_claim_notifications", owner)
    assert claim["unreadReplies"] == 0 and claim["unreadLikes"] == 1

    # 静默评论和赞时，仍可发言、点赞和查看原消息。直接回复和主评论
    # 走不同的通知触发器，两条路径都需要遵守收件人对这个展览的设置。
    assert rpc(port, "gallery_set_mute", owner, id=post, muteMask=5)["muteMask"] == 5
    # 同一帖子对两个账号返回各自的设置。只使用帖子编号缓存详情时，
    # 第二个账号可能错误继承发布者的静默，后续写入就会覆盖原偏好。
    assert rpc(port, "gallery_get", other, id=post)["post"]["muteMask"] == 0
    assert rpc(port, "gallery_add_comment", other, id=post, body="静默主楼", anonymous=False)["id"]
    assert rpc(port, "gallery_add_comment", other, id=post,
               parentId=root["id"], body="静默回复", anonymous=False)["id"]
    # 必须换一条未获过赞的批注，重复给旧楼层点赞会被幂等逻辑吞掉，
    # 即便静默判断失效也不会产生新的通知，导致错误通过。
    point = rpc(port, "gallery_add_annotation", owner, id=post, body="保留点赞",
                timeMs=500, anonymous=False)
    assert rpc(port, "gallery_set_reaction", other, id=post,
               entryId=point["id"], reaction=1)["likes"] == 1
    claim = rpc(port, "gallery_claim_notifications", owner)
    assert claim["unreadReplies"] == 0 and claim["unreadLikes"] == 1
    likes = rpc(port, "gallery_notifications", owner, kind="like")["notifications"]
    # 静默之前的赞仍应可读；取消旧提醒再创建新提醒也会得到相同总数。
    assert [row["entryId"] for row in likes if not row["seen"]] == [root["id"]]
    assert rpc(port, "gallery_read_notifications", owner, kind="like",
               throughId=max(row["id"] for row in likes))["read"]
    assert rpc(port, "gallery_claim_notifications", owner)["unread"] == 0


def verify_reactions_and_inbox(port, post, comment, reply, note, owner, other):
    """覆盖持久回复通知、单值反应、取消和消息权限。"""
    # 此处 owner 是展览发布者，other 是参与者；切换角色才能区分帖子活动
    # 与直接回复通知，也能查出静默配置误用为全局或按用户而非按帖子保存。
    # 回复记录属于接收者，定位的是实际回复及其主楼，不是帖子的第一页。
    replies = rpc(port, "gallery_notifications", owner, kind="reply")["notifications"]
    incoming = next(item for item in replies if item["entryId"] == reply)
    assert incoming["postId"] == post and incoming["entryId"] == reply
    assert incoming["threadRootId"] == comment and not incoming["seen"]
    assert incoming["author"] == "GalleryBob"
    assert incoming["entryKind"] == "comment" and not incoming["postActivity"]
    # 无图消息保留原来的响应字段，旧客户端仍能直接读取正文。
    assert "images" not in incoming and "targetImages" not in incoming
    assert rpc(port, "gallery_notifications", other, kind="reply")["notifications"] == []
    assert rpc(port, "gallery_read_notification", other,
               notificationId=incoming["id"])["seen"] is False
    claimed = rpc(port, "gallery_claim_notifications", owner)
    assert claimed["delivered"] == 2
    assert claimed["unreadReplies"] == 2 and claimed["unreadLikes"] == 0
    # 第二台连接只看到相同的未读数，不再收到提醒。
    repeated = rpc(port, "gallery_claim_notifications", owner)
    assert repeated["delivered"] == 0 and repeated["unread"] == 2
    assert repeated["unreadReplies"] == 2 and repeated["unreadLikes"] == 0
    # 同一帖子活动还包含批注提醒。逐条确认后才断言该分类已全部读完。
    for item in rpc(port, "gallery_notifications", owner,
                    kind="reply")["notifications"]:
        assert rpc(port, "gallery_read_notification", owner,
                   notificationId=item["id"])["seen"]
    assert all(item["seen"] for item in rpc(
        port, "gallery_notifications", owner, kind="reply")["notifications"])
    assert rpc(port, "gallery_claim_notifications", owner)["unreadReplies"] == 0

    # 单票接口仅允许对有效的评论和批注点赞，不能借另一帖的编号写入。
    # 这里由 Alice 给 Bob 的批注点赞，随后会以 Bob 的收件箱校验类别和撤销。
    assert rpc(port, "gallery_set_reaction", id=post, entryId=comment,
               reaction=1)["error"] == "unauthorized"
    # 批注和评论共享点赞接口，但讨论串只接受评论作为父条目。
    # 在提交前返回业务错误，不能依赖数据库写入失败来拒绝非法楼层。
    assert rpc(port, "gallery_add_comment", owner, id=post, parentId=note,
               body="无效的回复目标", anonymous=False)["error"] == "invalid_parent"
    annotation_like = lambda value: rpc(
        port, "gallery_set_reaction", owner, id=post, entryId=note,
        reaction=value)
    # 重放同一请求模拟成功回执丢失。先验证计数，再查收件箱，
    # 分别防止重复累加和仅在消息表重复写入两类问题。
    assert annotation_like(1)["likes"] == 1
    assert annotation_like(1)["likes"] == 1
    # 三态之外的输入不能影响已写入的赞与通知。
    assert annotation_like(2)["error"] == "invalid_reaction"
    annotation_likes = rpc(port, "gallery_notifications", other,
                           kind="like")["notifications"]
    assert len(annotation_likes) == 1 and annotation_likes[0]["entryId"] == note
    # 客户端用条目类别区分讨论串和批注表；时间点只是辅助信息，
    # 同时出现的多条批注依赖上面的 entryId 才能唯一定位。
    assert annotation_likes[0]["entryKind"] == "annotation"
    assert annotation_likes[0]["timeMs"] is not None
    assert rpc(port, "gallery_claim_notifications", other)["delivered"] == 1
    # 赞切换为踩时移除原有赞通知；重放同一选择不能增加第二票。
    for _ in range(2):
        vote = annotation_like(-1)
        assert (vote["likes"], vote["dislikes"], vote["reaction"]) == (0, 1, -1)
    assert not rpc(port, "gallery_notifications", other, kind="like")["notifications"]
    # 重新读页校验持久化投影，而非只校验写入回显。
    row = next(item for item in rpc(port, "gallery_entries", owner, id=post,
               kind="annotation")["entries"] if item["id"] == note)
    assert row["reaction"] == -1 and row["dislikes"] == 1
    assert annotation_like(0)["dislikes"] == 0
    assert rpc(port, "gallery_set_reaction", other, id=post + 1, entryId=comment,
               reaction=1)["error"] == "not_found"
    reaction = lambda value: rpc(port, "gallery_set_reaction", other, id=post,
                                 entryId=comment, reaction=value)
    assert reaction(1)["likes"] == 1
    assert reaction(1)["likes"] == 1
    assert rpc(port, "gallery_claim_notifications", owner)["delivered"] == 1
    likes = rpc(port, "gallery_notifications", owner, kind="like")["notifications"]
    assert len(likes) == 1 and likes[0]["entryId"] == comment
    assert likes[0]["author"] == "GalleryBob"
    assert rpc(port, "gallery_likers", other, id=post, entryId=comment)["error"] == "not_found"
    people = rpc(port, "gallery_likers", owner, id=post, entryId=comment)["likers"]
    assert [person["author"] for person in people] == ["GalleryBob"]

    # 点踩替换赞并立即撤回已经交付的消息。列表仍提供聚合数量。
    changed = reaction(-1)
    assert changed["likes"] == 0 and changed["dislikes"] == 1
    assert rpc(port, "gallery_notifications", owner, kind="like")["notifications"] == []
    assert rpc(port, "gallery_claim_notifications", owner)["unread"] == 0
    assert rpc(port, "gallery_likers", owner, id=post, entryId=comment)["likers"] == []
    guest_row = rpc(port, "gallery_entries", id=post, kind="comment")["entries"][0]
    assert guest_row["reaction"] == 0 and guest_row["dislikes"] == 1
    self_row = rpc(port, "gallery_entries", other, id=post, kind="comment")["entries"][0]
    assert self_row["reaction"] == -1
    assert reaction(0)["dislikes"] == 0
    assert reaction(1)["reaction"] == 1 and reaction(0)["reaction"] == 0
    assert rpc(port, "gallery_claim_notifications", owner)["delivered"] == 0


def drop_deletion_schema(db):
    """只撤销 v8 的新增对象，使旧库升级夹具不带未来的索引与触发器。"""
    db.executescript("""
        DROP TRIGGER gallery_retire_asset;
        DROP TRIGGER gallery_retire_image;
        DROP INDEX gallery_parent;
        DROP INDEX gallery_recipient_entry;
        DROP INDEX gallery_source_entry;
        DROP TABLE gallery_sequence;
        DROP TABLE gallery_reclaim;
    """)


def verify_deletion(port, post, owner, other, historical, root, reply, nested, point):
    """用真实账户验证删除归属、匿名楼层、修订冲突与混合署名的整串级联。"""
    def remove(user, entry, kind="comment", **fields):
        return rpc(port, "gallery_delete_entry", user, id=post, entryId=entry,
                   kind=kind, **fields)

    def detail():
        return rpc(port, "gallery_get", id=post)["post"]

    # 旧账号编号已被复用。仅匹配数字编号会让新账号取得旧批注的删除权。
    assert remove(other, historical, "annotation")["error"] == "not_found"
    assert remove(None, root)["error"] == "unauthorized"
    assert remove(other, root, own=True)["error"] == "not_found"
    # 展览作者也不能越权单删他人的楼中楼，伪造类别不能误删自己的批注。
    assert remove(owner, reply)["error"] == "not_found"
    assert remove(owner, point)["error"] == "not_found"
    assert remove(other, point, "annotation")["error"] == "not_found"
    before = detail()
    rev = rpc(port, "gallery_entry_revision", id=post)["revision"]
    assert remove(other, reply, baseRevision=rev-1)["error"] == "revision_conflict"
    # 删除中间回复保留下游图片，引用转到原始主楼；主楼回复数只减一。
    assert remove(other, reply, baseRevision=rev)["revision"] == rev + 1
    thread = rpc(port, "gallery_entries", id=post, kind="comment", threadId=root)
    assert thread["root"]["replyCount"] == 1
    assert [(row["id"], row["parentId"]) for row in thread["entries"]] == [(nested, root)]
    assert thread["entries"][0]["images"]
    # 另一位账号在保留回复下继续发言，整楼删除需跨越作者与直接父级。
    child = rpc(port, "gallery_add_comment", other, id=post, parentId=nested,
                body="嵌套回复", anonymous=False)["id"]
    assert rpc(port, "gallery_set_reaction", other, id=post, entryId=root, reaction=1)["likes"]
    assert remove(owner, root)["deleted"]
    # 另一个客户端仍停在串内时，需要明确收到不存在才能退出旧视图。
    assert rpc(port, "gallery_entries", id=post, kind="comment", threadId=root)["error"] == "not_found"
    assert remove(other, child)["error"] == "not_found"
    assert rpc(port, "gallery_set_reaction", other, id=post, entryId=nested,
               reaction=1)["error"] == "not_found"
    # 总数包括所有回复，新增一条又随主楼一起删除，不影响原先其他串。
    assert detail()["comments"] == before["comments"] - 3
    assert detail()["annotations"] == before["annotations"]
    assert remove(owner, point, "annotation")["deleted"]
    assert detail()["annotations"] == before["annotations"] - 1
    # 刚删除了最高编号。新回复不可复用，否则延迟重发会误删不同的内容。
    fresh = rpc(port, "gallery_add_comment", other, id=post, body="新楼", anonymous=False)
    assert fresh["id"] > child and remove(other, child)["error"] == "not_found"
    assert rpc(port, "gallery_delete_post", id=post)["error"] == "unauthorized"
    assert rpc(port, "gallery_delete_post", other, id=post)["error"] == "not_found"
    # 发帖人已经改名，旧署名仍可验证归属，且撤下整帖后删除操作不能再次成功。
    assert rpc(port, "gallery_delete_post", owner, id=post)["deleted"]
    assert rpc(port, "gallery_delete_post", owner, id=post)["error"] == "not_found"
    # 目录和画布走不同查询。删除后不能让修订探针继续返回上一版标记。
    assert rpc(port, "gallery_entry_revision", id=post)["error"] == "not_found"
    assert rpc(port, "gallery_get", id=post)["error"] == "not_found"


def run(executable, probe, directory, backend_port):
    """覆盖资源上传、匿名开关、讨论线程、批注过滤和重启后的公开读取。"""
    chart_path = directory / "示例谱面.mmm"
    audio_path = directory / "audio.ogg"
    public_chart_path = directory / "exhibition.mmm"
    legacy_cover_path = directory / "bg.PNG"
    # 多字节文件名通过本地路径、协议 JSON 和下载清单的三处转换。
    # 循环字节包含零和不可作为 UTF-8 的字节，可发现文本化传输的破坏。
    chart_path.write_bytes(b"Private Creator" + bytes(range(256)) * 209)
    # 为 SHA 与内容测试选用不同原谱和匿名字节，避免两个版本意外共享摘要也能通过。
    public_chart_path.write_bytes(b"Anonymous export" + bytes(range(256)) * 191)
    # 两个真实对象都跨越分片边界，防止只验证单次收发。
    audio_path.write_bytes(bytes(range(256)) * 401)
    # 模拟旧客户端按普通资源上传谱面背景。文件后缀保留大小写兼容性。
    # 真实 PNG 避免夹具把已损坏但有正确扩展名的数据误认为可展示背景。
    # 直传背景路径不创建单独的 cover 字段，验证服务端旧帖投影。
    legacy_cover_path.write_bytes(bytes.fromhex(
        "89504e470d0a1a0a0000000d4948445200000001000000010804000000b51c0c02"
        "0000000b4944415478da6364f80f00010501012718e3660000000049454e44ae426082"))
    with service(executable, directory, backend_port) as port:
        # 两套集成回归共用合法 PNG 生成器，使附件和账户的格式约束保持一致。
        sample_avatar = run_path(str(Path(__file__).with_name(
            "editor-activity-integration.py")))["sample_avatar"]
        bob_avatar = sample_avatar()
        updated_avatar = sample_avatar(112, 112)
        alice = seed_account(directory, "GalleryAlice")
        bob = seed_account(directory, "GalleryBob", bob_avatar)
        # 空展览列表是合法结果，访客不得以 anonymous 为由跳过发表所需会话。
        assert rpc(port, "gallery_list")["posts"] == []
        # 鉴权必须先于判断目标是否存在，否则错误顺序会遗漏入口身份约束。
        assert rpc(port, "gallery_add_comment", id=1, body="guest")["error"] == "unauthorized"
        chart = native_file(probe, port, "upload", chart_path, "chart", alice)["asset"]
        # 音频跨多个分片。中止一次上传后重新选择原文件应当能发布，
        # 也不能让上次取消的草稿占用下一次上传的偏移。
        native_file(probe, port, "cancel-upload", audio_path, "audio", alice)
        audio = native_file(probe, port, "upload", audio_path, "audio", alice)["asset"]
        projection = native_file(probe, port, "upload", public_chart_path,
                                 "anonymous_chart", alice)["asset"]
        legacy_cover = native_file(probe, port, "upload", legacy_cover_path,
                                   "resource", alice)["asset"]
        # 用户可以选择与匿名导出同名的原谱。两种公开投影的文件名相同，存储对象仍不同。
        # 匿名切换时每次只对外返回其中一个，普通附件的重名约束不需要放宽。
        projection["name"] = chart["name"]
        # 独立计算原文件哈希，不能用客户端和服务端转发的同一个错误值相互验证。
        for resource, source in ((chart, chart_path), (audio, audio_path)):
            assert resource["sha256"] == hashlib.sha256(source.read_bytes()).hexdigest()
            # 即使知道对象 ID，未发表草稿也不公开下载校验清单。
            assert rpc(port, "gallery_asset_info", assetId=resource["id"])["error"] == "not_found"
        # 知道对象编号仍不能绕过未发表草稿的可见性约束。
        assert rpc(port, "gallery_asset_chunk", assetId=chart["id"], offset=0)["error"] == "not_found"
        # 将谱面和音频作为单一发布清单；另一账户不应能冒用已上传的附件。
        post = dict(title="合奏 · 展览", body="已匿名", anonymous=True,
                    assets=[chart, audio, projection, legacy_cover])
        # 旧客户端也必须提交音频资产。失败的清单不消耗同一批尚未发布的上传。
        silent_post = dict(post, assets=[chart, projection])
        assert rpc(port, "gallery_publish", alice, **silent_post)["error"] == "missing_main_audio"
        assert rpc(port, "gallery_publish", bob, **post)["error"] == "asset_not_ready"
        # 失败不得销毁真正作者完整的上传，Alice 仍使用同一份清单发布。
        post_id = rpc(port, "gallery_publish", alice, **post)["id"]
        # 公开响应中没有能把匿名帖子同账户关联的身份字段。
        # 作者自身只收到操作资格标志，还须使用同一份公用匿名展示。
        public = rpc(port, "gallery_get", id=post_id)["post"]
        assert public["anonymous"] and not public["author"] and not public["own"]
        assert "GalleryAlice" not in json.dumps(public) and "userId" not in public
        # 同一检查覆盖公开 ID 与独立头像接口。
        # 仅知道帖编号不足以从另一接口恢复匿名发布者的身份。
        assert "creatorId" not in public
        assert rpc(port, "gallery_post_avatar", id=post_id)["error"] == "not_found"
        assert rpc(port, "gallery_get", alice, id=post_id)["post"]["own"]
        # 单张背景自动出现在列表和详情。公开者身份和普通资源类型不因此改变。
        # 两个入口比较相同资产 ID，确保列表不会猜中其他帖子上的同名图片。
        # 这里只验证对外展示；通过详情清单确认原资产类型仍然未被改写。
        listed = rpc(port, "gallery_list")["posts"][0]
        assert listed["id"] == post_id
        assert listed["coverId"] == public["coverId"] == legacy_cover["id"]
        assert listed["coverDigest"] == public["coverDigest"] == legacy_cover["sha256"]
        # 匿名态只返回匿名稿。就算知道原谱对象键，也不能查询到摘要或读取分片。
        details = {asset["id"]: asset for asset in public["assets"]}
        assert chart["id"] not in details
        assert details[projection["id"]]["kind"] == "chart"
        assert details[projection["id"]]["anonymousProjection"]
        assert details[projection["id"]]["name"] == projection["name"]
        assert details[legacy_cover["id"]]["kind"] == "resource"
        # 发表者自己也读取同一份公开投影，带本人凭据不能绕过资产路由。
        # 再用另一个创作者阻止仅依赖“已登录”的错误实现。
        for token in (None, alice, bob):
            assert rpc(port, "gallery_asset_info", token,
                       assetId=chart["id"])["error"] == "not_found"
            assert rpc(port, "gallery_asset_chunk", token, assetId=chart["id"],
                       offset=0)["error"] == "not_found"
        # 摘要从公开稿自身计算，且该类型必须使用密文缓存。
        for resource in (projection, audio):
            manifest = rpc(port, "gallery_asset_info", assetId=resource["id"])["asset"]
            assert all(manifest[key] == resource[key] for key in ("id", "size", "sha256"))
            assert manifest["encryptedCache"] == (resource is projection)
            assert details[resource["id"]]["sha256"] == manifest["sha256"]
        saved_public_chart = directory / "saved-anonymous.mmm"
        assert native_file(probe, port, "download", saved_public_chart, projection["id"])["downloaded"]
        assert saved_public_chart.read_bytes() == public_chart_path.read_bytes()
        # 新进程必须命中持久缓存，回读校验后才交付已脱敏的谱面。
        assert native_file(probe, port, "download", saved_public_chart, projection["id"])["cached"]
        # 本机对象使用摘要命名。命中验证的是解密内容，文件中的字节不能等于公开谱面。
        # 二次下载依赖同一安装密钥，不应将派生稿复制到普通明文缓存中。
        # 只断言可识别文本不在磁盘对象内，避免测试依赖具体的密文编码版本。
        cipher = (directory / "client-config/mmm/gallery-cache/objects-v1" /
                  projection["sha256"]).read_bytes()
        assert b"Anonymous export" not in cipher and b"Private Creator" not in cipher
        # 原始谱面没有借用匿名副本的下载结果写入缓存。
        assert not (directory / "client-config/mmm/gallery-cache/objects-v1" /
                    chart["sha256"]).exists()
        if backend_port:
            # 同一个对象服务同时收到不同类型的完整内容。
            assert chart_path.read_bytes() in ObjectBackend.objects.values()
            assert audio_path.read_bytes() in ObjectBackend.objects.values()

        # 评论可回复指定楼层，批注则独立锚定谱面毫秒；二者不能共享父项。
        # 不同用户交叉发布，有助发现误用帖主 ID 作为所有条目作者的错误。
        comment = rpc(port, "gallery_add_comment", alice, id=post_id,
                      body="主题回复", anonymous=True)["id"]
        # 公开身份和匿名身份可参与同一个讨论串，子回复不继承父楼层的模式。
        reply = rpc(port, "gallery_add_comment", bob, id=post_id,
                    body="回复该楼", anonymous=False, parentId=comment)["id"]
        note = rpc(port, "gallery_add_annotation", bob, id=post_id, body="听切分",
                   timeMs=1234.5, anonymous=True)["id"]
        rpc(port, "gallery_add_annotation", alice, id=post_id, body="尾音", timeMs=2000,
            anonymous=False)["id"]
        verify_reactions_and_inbox(port, post_id, comment, reply, note, alice, bob)
        # 回复引用匿名作者的楼层时，仍返回父楼层 ID 而不公开其署名。
        entries = rpc(port, "gallery_entries", id=post_id, kind="comment")["entries"]
        assert entries[1]["id"] == reply and entries[1]["parentId"] == comment
        assert not entries[0]["author"] and entries[1]["author"] == "GalleryBob"
        # 即便共有多帧大的头像，只需一个定长键即可渲染讨论列表的可见区。
        assert "avatarDigest" not in entries[0] and "avatarBase64" not in entries[1]
        assert entries[1]["avatarDigest"] == hashlib.sha256(bob_avatar.encode("ascii")).hexdigest()
        # 两个不同会话拿到同一个实名标识，匿名楼层始终不能通过标识关联到账号。
        creator_id = entries[1]["creatorId"]
        assert len(creator_id) == 32 and "creatorId" not in entries[0]
        # 使用访客连接读取资料，验证没有依赖当前讨论者的登录令牌。
        # 按完整字段精确比较响应，使活动、邮箱等私有属性不能混入。
        creator = rpc(port, "public_creator", route="mmm-account", creatorId=creator_id)
        assert creator == dict(
            version=1, creatorId=creator_id, username="GalleryBob",
            avatarBase64=bob_avatar[:8192], avatarLength=len(bob_avatar),
            avatarDigest=entries[1]["avatarDigest"])
        # 续段仍使用首段摘要，仅提供原图的字节和长度。
        if len(bob_avatar) > 8192:
            page = rpc(port, "public_creator", route="mmm-account", creatorId=creator_id,
                       offset=8192, avatarDigest=creator["avatarDigest"])
            assert page["avatarBase64"] == bob_avatar[8192:16384]
            assert "username" not in page
        # 支持延期取图的资料首帧仍带当前身份和统计，绝不夹带图片正文。
        header = rpc(port, "public_creator", route="mmm-account", creatorId=creator_id,
                     deferAvatar=True, includeActivity=True)
        assert header["avatarDeferred"] and header["avatarBase64"] == ""
        assert header["avatarDigest"] == creator["avatarDigest"] and "days" in header
        verify_image_cache(probe, port, directory, post_id, reply, creator_id,
                           bob_avatar, legacy_cover, legacy_cover_path.read_bytes())
        verify_public_avatar(port, directory, bob, post_id, reply, note,
                             bob_avatar, updated_avatar)
        # 替换头像后的无版本请求必须先确认新摘要，不能沿用账号上一次的图。
        changed = directory / "changed.png"
        refreshed = native_file(probe, port, "creator-avatar", changed, "", creator_id)
        assert refreshed["digest"] == hashlib.sha256(updated_avatar.encode("ascii")).hexdigest()
        assert changed.read_bytes() == base64.b64decode(updated_avatar)
        nested = verify_comment_thread(port, alice, bob, post_id, comment, reply, note)
        # 本人过滤依据服务端作者关系，匿名批注仍可从作者自己的列表找回。
        # 小数毫秒的位置须原样往返，不可在数据库的 INTEGER 列上截断。
        mine = rpc(port, "gallery_entries", bob, id=post_id, kind="annotation", filter="mine")["entries"]
        assert len(mine) == 1 and mine[0]["id"] == note and mine[0]["timeMs"] == 1234.5
        # 访客默认列表包含所有人的记录，过滤不会修改共享存储。
        annotations = rpc(port, "gallery_entries", id=post_id, kind="annotation")["entries"]
        assert len(annotations) == 2
        # 匿名作者有真实头像和公开评论，无头像的实名作者也不应出现可下载摘要。
        assert all("avatarDigest" not in item for item in annotations)
        # 直接请求实名无头像楼层时，同一端点提供零长度回退。
        assert rpc(port, "gallery_entry_avatar", id=post_id,
                   entryId=annotations[1]["id"])["avatarLength"] == 0
        # 模拟两个已看到同一修订的客户端。另一项写入后，旧基线不能覆盖现有记录。
        # 版本与楼层内容一起推进，端点只认事务提交后的修订。
        # 第一次编辑只修改正文，用于验证遗漏时间仍保留精确毫秒的兼容性。
        base = rpc(port, "gallery_entry_revision", id=post_id)["revision"]
        revised = rpc(port, "gallery_edit_entry", bob, id=post_id, kind="annotation",
                      entryId=note, body="细听切分", baseRevision=base)
        assert revised["revision"] == base + 1
        denied = rpc(port, "gallery_edit_entry", bob, id=post_id, kind="annotation",
                     entryId=note, body="过时内容", baseRevision=base)
        assert denied["error"] == "revision_conflict" and denied["revision"] == base + 1
        # 重新拉列表而不是只看错误码，确认旧请求没有先修改条目再报告冲突。
        updated = rpc(port, "gallery_entries", id=post_id, kind="annotation")
        assert updated["revision"] == base + 1
        assert updated["entries"][0]["body"] == "细听切分"
        assert updated["entries"][0]["timeMs"] == 1234.5
        # 评论和批注只能由自己的作者进行匿名切换。
        denied = rpc(port, "gallery_set_anonymous", alice, id=post_id, target="annotation",
                     entryId=note, anonymous=False)
        # 帖主也不能替其他创作者改匿名标志，只有实际发表人能执行切换。
        assert "error" in denied
        # 三类记录各自维护发布时的作者和公开标志；逐项更新后再从访客视角核对。
        for target, owner, entry_id in (("post", alice, None), ("comment", alice, comment),
                                        ("annotation", bob, note)):
            patch = dict(id=post_id, target=target, anonymous=False)
            if entry_id is not None:
                patch["entryId"] = entry_id
            assert rpc(port, "gallery_set_anonymous", owner, **patch)["updated"]
        # 切换以后用新访客连接验证投影，不能以登录作者手中的缓存作依据。
        assert rpc(port, "gallery_get", id=post_id)["post"]["author"] == "GalleryAlice"
        assert rpc(port, "gallery_entries", id=post_id, kind="comment")["entries"][0]["author"] == "GalleryAlice"
        assert rpc(port, "gallery_entries", id=post_id, kind="annotation")["entries"][0]["author"] == "GalleryBob"
        # 恢复公开后 URI 指向原谱对象，匿名稿不再参与公共资产读取。
        # 匿名对象留在存储，但切换后即使持有旧 ID 也得不到摘要。
        assert rpc(port, "gallery_asset_info", assetId=projection["id"])["error"] == "not_found"
        assert rpc(port, "gallery_asset_info", assetId=chart["id"])["asset"]["sha256"] == chart["sha256"]
        # 展览没有改变原有账户入口和现存会话。
        assert rpc(port, "profile", alice, route="mmm-account")["username"] == "GalleryAlice"

    # 回到旧版数据库布局，测试启动迁移从实际存在的嵌套父编号装配索引。
    # 只去除串级派生字段和触发器，已有各层回复、匿名状态及修订完全保留。
    with sqlite3.connect(directory / "gallery.db") as db:
        drop_deletion_schema(db)
        db.executescript("""
            DROP TRIGGER gallery_notify_reply;
            DROP TRIGGER gallery_notify_post_activity;
            DROP TABLE gallery_notification;
            DROP TABLE gallery_mute;
            DROP TABLE gallery_reaction;
            DROP TABLE gallery_comment_image;
            DROP TRIGGER gallery_entry_insert_thread;
            DROP INDEX gallery_thread_page;
            ALTER TABLE gallery_entry DROP COLUMN thread_reply_count;
            ALTER TABLE gallery_entry DROP COLUMN thread_root_id;
            PRAGMA user_version=3;
        """)

    with service(executable, directory, backend_port) as port:
        # 启动进程已销毁掉首次发布时的全部缓存，以访客身份重读元数据和文件。
        assert rpc(port, "gallery_get", id=post_id)["post"]["author"] == "GalleryAlice"
        restored = rpc(port, "gallery_entries", id=post_id, kind="comment", threadId=comment)
        # 回填必须遍历超过一层的历史父编号，不能以直接父项充当整个回复串的根。
        # 游标沿用恢复后的真实条目编号，迁移不应该重建身份或按新的顺序分配编号。
        assert restored["root"]["replyCount"] == 9
        previous = next(item for item in restored["entries"] if item["id"] == nested)
        assert previous["parentId"] == reply and previous["threadRootId"] == comment
        newer = rpc(port, "gallery_add_comment", alice, id=post_id, parentId=nested,
                    anonymous=True, body="回复迁移后的旧子楼层")
        assert newer["threadRootId"] == comment
        # 旧版复合楼层的新增回复挂到已迁移的根，且该串计数继续在事务内更新。
        tail = rpc(port, "gallery_entries", id=post_id, kind="comment", threadId=comment,
                   cursor=restored["nextCursor"])
        assert tail["root"]["replyCount"] == 10 and tail["entries"][-1]["parentId"] == nested
        assert tail["entries"][-1]["threadRootId"] == comment
        # 首次读取音频时尚无缓存。先放入已有文件，检查暂存写入的回滚边界。
        # 取消后同一个目标仍可重新下载，且只能在完整校验后替换。
        cancelled = directory / f"saved-{audio_path.name}"
        cancelled.write_bytes(b"existing")
        # 比对目录项，校验取消时临时文件也被回收。
        # 在调用探针之前记录基线，已有临时数据库和服务文件不应算作残留。
        # 前面的匿名谱面已初始化客户端配置目录，不会干扰本次差集。
        before = set(directory.iterdir())
        native_file(probe, port, "cancel-download", cancelled, audio["id"])
        assert cancelled.read_bytes() == b"existing"
        assert set(directory.iterdir()) == before
        # 用户选择的路径和可复用的缓存对象是两次独立的提交。
        # 仅断言目标没被覆盖，无法发现将中断前缀缓存给后续访问的错误。
        assert not (directory / "client-config/mmm/gallery-cache/objects-v1" / audio["sha256"]).exists()
        for asset, source in ((chart, chart_path), (audio, audio_path)):
            # 未登录的 C++ 探针将多片内容直接写盘，并和原始二进制对比。
            save_as = directory / f"saved-{source.name}"
            assert native_file(probe, port, "download", save_as, asset["id"])["downloaded"]
            assert save_as.read_bytes() == source.read_bytes()

        # 探针独立进程再次保存同一资产，命中只读取小型摘要，不访问对象后端。
        cache_root = directory / "client-config/mmm/gallery-cache/objects-v1"
        cache_file = cache_root / audio["sha256"]
        assert cache_file.read_bytes() == audio_path.read_bytes()
        destination = directory / "saved-again.ogg"
        reads_before = ObjectBackend.reads
        assert native_file(probe, port, "download", destination, audio["id"])["cached"]
        assert ObjectBackend.reads == reads_before
        assert destination.read_bytes() == audio_path.read_bytes()

        # 同长度损坏必须触发重下，不能从文件大小或修改时间认定完全一致。
        # 改动第一个字节。不要缩短文件，否则长度预检可能掩盖摘要比较的缺陷。
        damaged = bytearray(cache_file.read_bytes())
        damaged[0] ^= 0x80
        cache_file.write_bytes(damaged)
        # 稀疏冷文件模拟容量压力，测试盘不必真写入数百 MiB。
        oldest = cache_root / ("e" * 64)
        # 让真实缓存触达上限，随后再检验是否淘汰了最旧的哈希键。
        cap = 512 * 1024 * 1024
        with oldest.open("wb") as sparse:
            sparse.truncate(cap)
        os.utime(oldest, (1, 1))
        # 新进程既要恢复用户文件，又应以完整内容重新填充同一缓存键。
        repair = native_file(probe, port, "download", destination, audio["id"])
        assert repair["downloaded"] and not repair.get("cached")
        if backend_port:
            assert ObjectBackend.reads > reads_before
        assert destination.read_bytes() == audio_path.read_bytes()
        assert cache_file.read_bytes() == audio_path.read_bytes()
        # 只淘汰缓存中的旧键，用户另存的谱面保持可读。
        assert not oldest.exists()
        # 把同一目录的临时文件纳入容量统计，不能只算对外可读的对象。
        assert sum(x.stat().st_size for x in cache_root.iterdir()) <= cap
        assert (directory / f"saved-{chart_path.name}").read_bytes() == chart_path.read_bytes()

        # 改名后原作品保留发布署名，原有令牌仍可筛选和编辑旧条目。
        # 这些条目已在改名前写入数据库，不能通过发表新条目通过所有权测试。
        renamed = rpc(port, "change_username", bob, route="mmm-account",
                      username="gallery-bob-renamed")
        # 改名走账号端点，下面的读取和写入仍走展览端点以覆盖两套数据库。
        assert renamed["username"] == "gallery-bob-renamed"
        assert renamed["activityName"] == "GalleryBob"
        assert rpc(port, "public_creator", route="mmm-account",
                   creatorId=creator_id)["username"] == "gallery-bob-renamed"
        mine = rpc(port, "gallery_entries", bob, id=post_id,
                   kind="annotation", filter="mine")["entries"]
        # 我的批注需要在分页前按历史名筛选，旧署名依旧来自原条目。
        assert mine[0]["id"] == note and mine[0]["own"] and mine[0]["author"] == "GalleryBob"
        assert rpc(port, "gallery_edit_entry", bob, id=post_id, kind="annotation",
                   entryId=note, body="改名后仍可编辑")["updated"]
        # 实名楼层还可使用原署名找到账号头像，匿名开关也继续验证同一归属。
        # 用独立访客请求读图，防止带作者令牌的特例掩盖公开头像查询异常。
        assert rpc(port, "gallery_entry_avatar", id=post_id,
                   entryId=reply)["avatarLength"] == len(updated_avatar)
        # 在旧版数据库升级后再设置偏好，避免重建静默表时清掉测试数据。
        assert rpc(port, "gallery_set_mute", alice, id=post_id,
                   muteMask=5)["muteMask"] == 5
        # 对帖子和评论使用另一位作者，验证两种表的匿名更新都接受原来的署名。
        assert rpc(port, "change_username", alice, route="mmm-account",
                   username="gallery-alice-renamed")["username"] == "gallery-alice-renamed"
        # 静默偏好跟随稳定账号 ID，在创作者改名后继续保留。
        assert rpc(port, "gallery_get", alice, id=post_id)["post"]["muteMask"] == 5
        assert rpc(port, "gallery_set_mute", alice, id=post_id,
                   muteMask=0)["muteMask"] == 0
        assert rpc(port, "gallery_get", alice, id=post_id)["post"]["own"]
        # 主帖匿名更新也须匹配旧署名，只读取 own 标志不能覆盖写入条件。
        assert rpc(port, "gallery_set_anonymous", alice, id=post_id, target="post",
                   anonymous=False)["updated"]
        # 解除匿名后分别重新查询详情和目录，避免用缓存状态证明接口。
        public_post = rpc(port, "gallery_get", id=post_id)["post"]
        public_card = next(item for item in rpc(port, "gallery_list")["posts"]
                           if item["id"] == post_id)
        # 从帖子和列表进入的是同一创作者。无头像也应足以打开公开详情。
        # 与旧署名不同的是，详情链接始终读取账号当前名称。
        # 没有上传过头像的发布者同样有可打开的稳定身份。
        assert public_card["creatorId"] == public_post["creatorId"]
        assert public_post["author"] == "GalleryAlice"
        assert rpc(port, "public_creator", route="mmm-account",
                   creatorId=public_post["creatorId"])["username"] == "gallery-alice-renamed"
        assert rpc(port, "gallery_post_avatar", id=post_id)["avatarLength"] == 0
        assert rpc(port, "gallery_set_anonymous", bob, id=post_id, target="annotation",
                   entryId=note, anonymous=True)["updated"]
        with sqlite3.connect(directory / "accounts.db") as db:
            # SQLite 可在最高账号 ID 被管理员删除后复用该整数。
            # 明确开启级联，模拟真实账号库清理旧账号及其会话。
            db.execute("PRAGMA foreign_keys=ON")
            bob_id = db.execute(
                "SELECT id FROM account WHERE username=?", ("gallery-bob-renamed",)
            ).fetchone()[0]
            db.execute("DELETE FROM account WHERE id=?", (bob_id,))
        replacement = seed_account(directory, "GalleryReplacement", bob_avatar)
        with sqlite3.connect(directory / "accounts.db") as db:
            # 先验证构造了真实的编号复用，否则权限断言可能因夹具没有命中而虚过。
            replacement_id = db.execute(
                "SELECT id FROM account WHERE username=?", ("GalleryReplacement",)
            ).fetchone()[0]
        assert replacement_id == bob_id
        # 只有新令牌有效，旧账户会话不能因编号复用被复活。
        assert rpc(port, "gallery_list", bob)["error"] == "unauthorized"

        # 新账号是可登录查看者，业务拒绝来自旧署名归属，不是缺少或无效令牌。
        assert rpc(port, "profile", replacement, route="mmm-account")["username"] == "GalleryReplacement"
        entries = rpc(port, "gallery_entries", replacement, id=post_id,
                      kind="annotation", filter="all")["entries"]
        # 用仍存在的稳定条目 ID 查找原记录，避免把记录删除误判为隐藏了作者名。
        historical = next(item for item in entries if item["id"] == note)
        assert historical["anonymous"] and not historical["own"] and not historical["author"]
        # 编号复用也不应让公开讨论冒出作者操作；原署名快照继续照常显示。
        comments = rpc(port, "gallery_entries", replacement, id=post_id,
                       kind="comment", filter="all")["entries"]
        assert comments[1]["id"] == reply and comments[1]["author"] == "GalleryBob"
        assert not comments[1]["own"]
        # 新账号已有实际图像，旧实名楼层也不能展示这个不同署名的头像。
        assert "avatarDigest" not in comments[1]
        # 新账户复用了内部编号，但历史公开链接不能把访客导向该账户。
        # 旧评论仍然显示原署名，此处独立检查旧公开键已经失效。
        assert "creatorId" not in comments[1]
        assert rpc(port, "public_creator", route="mmm-account",
                   creatorId=creator_id)["error"] == "not_found"
        assert rpc(port, "gallery_entry_avatar", id=post_id,
                   entryId=reply)["error"] == "not_found"
        assert rpc(port, "gallery_entries", replacement, id=post_id,
                   kind="annotation", filter="mine")["entries"] == []
        # 匿名状态不能由同编号不同规范名的用户揭开。
        denied = rpc(port, "gallery_set_anonymous", replacement, id=post_id,
                     target="annotation", entryId=note, anonymous=False)
        assert denied["error"] == "not_found"
        # 被拒绝的修改不改变公开状态，访客仍只能收到匿名投影。
        historical = rpc(port, "gallery_entries", id=post_id, kind="annotation")["entries"][0]
        assert historical["id"] == note and historical["anonymous"] and not historical["author"]

    # 单独从线上回复串模式继续升到图片模式，确保不会尝试重复添加现有字段。
    # 切回旧版时尚未写入任何图片，已有楼层和修订仍由前文建立的两代进程持有。
    # 下一次打开只在真实 v4 元数据布局上创建附表，不能重新运行会覆盖历史的迁移。
    with sqlite3.connect(directory / "gallery.db") as db:
        assert db.execute("PRAGMA user_version").fetchone()[0] == 8
        drop_deletion_schema(db)
        db.executescript("""
            DROP TRIGGER gallery_notify_post_activity;
            DROP TRIGGER gallery_notify_reply;
            DROP TABLE gallery_notification;
            DROP TABLE gallery_mute;
            DROP TABLE gallery_reaction;
            DROP TABLE gallery_comment_image;
            PRAGMA user_version=4;
        """)
    png = base64.b64decode(bob_avatar)
    # 复用体积较小的真实 PNG 夹具，下载同时覆盖已发表摘要和分片读取。
    with service(executable, directory, backend_port) as port:
        image_root, emoji_body, images, point, gif, animation = verify_comment_images(
            port, probe, directory, alice, replacement, post_id, png)
    # 从真实 v7 表结构启动，验证新增序号从旧数据末尾继续，而非从一覆盖旧记录。
    with sqlite3.connect(directory / "gallery.db") as db:
        drop_deletion_schema(db)
        db.execute("PRAGMA user_version=7")
    with service(executable, directory, backend_port) as port:
        # 用全新服务和未登录的真实 C++ 探针读取附件，确认既不依赖草稿也不泄漏发帖人。
        # 主楼和回复走两个独立的投影分支，重启后两者都应保留原内容和排序。
        # 同一测试会分别使用文件后端和远端对象服务，保障密钥不会拼进可公开下载地址。
        thread = rpc(port, "gallery_entries", id=post_id, kind="comment", threadId=image_root)
        assert not thread["root"]["author"] and thread["root"]["images"] == images[:1]
        assert thread["entries"][0]["body"] == emoji_body
        assert thread["entries"][0]["images"] == images[1:]
        for index, image in enumerate(images):
            # 逐个独立验证摘要和对象正文。即使本地按内容摘要命中缓存，
            # 也必须先从有公开权限的图片清单读取该对象的授权信息。
            destination = directory / f"评论图片-{index}.png"
            assert native_file(probe, port, "download", destination, image["id"])["downloaded"]
            assert destination.read_bytes() == png
        # 不登录也可以读取已发表的匿名批注与动画。查询不能串到讨论或谱面附件。
        notes = rpc(port, "gallery_entries", id=post_id, kind="annotation")
        # 按编号读取新增批注，原有文字批注在同一次分页中继续可见。
        entry = next(row for row in notes["entries"] if row["id"] == point)
        assert entry["anonymous"] and not entry["author"]
        assert entry["body"] == emoji_body and entry["timeMs"] == 1600
        assert entry["images"] == [gif]
        destination = directory / "重启后批注.gif"
        assert native_file(probe, port, "download", destination, gif["id"])["downloaded"]
        # 比较编码字节可发现对象后端或公开接口偷偷替换为静态首帧。
        assert destination.read_bytes() == animation

        # 重启后向匿名子楼层回复一张 GIF，正文留空。这里使用新的上传键，
        # 批注的已发表对象不能直接用作评论草稿，即使二者的图像字节相同。
        # 放在读取旧回复串之后，以便通过原有顺序取得直接父楼层的稳定编号。
        parent = thread["entries"][0]
        draft = native_file(probe, port, "upload", destination, "comment_image", alice)["asset"]
        nested = rpc(port, "gallery_add_comment", alice, id=post_id,
                     parentId=parent["id"], images=[draft], anonymous=True)
        # 直接父层由另一账号发表，主楼属于本次回复者。若服务按主楼选择收件人，
        # 接收方将找不到本次通知，或错误地取到主楼的那张 PNG。
        inbox = rpc(port, "gallery_notifications", replacement, kind="reply")["notifications"]
        message = next(item for item in inbox if item["entryId"] == nested["id"])
        # 主楼只控制点击后的跳转位置。引用区必须保留父层的表情和两张图的顺序。
        # 仅比较图片摘要会漏掉串图错误，夹具里的三张 PNG 具有完全相同的内容。
        assert message["threadRootId"] == image_root and message["targetBody"] == emoji_body
        assert message["targetImages"] == images[1:]
        # 新回复无文字也要返回独立清单，保留下载大图需要的公开键。
        # 以此前批注的公开字段作为白名单，防止私有文件名经嵌套回复进入通知。
        # 复用上面已经核对过编码字节的文件，覆盖两种对象后端的完整上传流程。
        assert not message["body"]
        assert message["images"] == [{key: draft[key] for key in gif}]

        # 追加交替署名的主楼直到分页。旧主楼的回复、批注和新回复都不能占号。
        # 在所有通知断言之后写入，避免额外评论改变原有收件箱。
        for i in range(8):
            rpc(port, "gallery_add_comment", alice if i % 2 else replacement,
                id=post_id, body=f"主评论 {i}", anonymous=False)
        page = rpc(port, "gallery_entries", id=post_id, kind="comment", rootsOnly=True)
        more = rpc(port, "gallery_entries", id=post_id, kind="comment", rootsOnly=True,
                   cursor=page["nextCursor"])
        roots = page["entries"] + more["entries"]
        assert len(roots) > 8 and more["nextCursor"] is None
        assert [row["floor"] for row in roots] == list(range(1, len(roots) + 1))
        # 本人筛选跨过其他作者的主楼，展示顺序应当和未筛选页完全一致。
        mine = rpc(port, "gallery_entries", replacement, id=post_id, kind="comment",
                   rootsOnly=True, filter="mine")["entries"]
        assert [row["floor"] for row in mine][-4:] == [row["floor"] for row in roots[-8::2]]
        # 这组操作会新增主楼，放在楼层分页校验之后以免改变既有边界。
        # 此时原参与者已删除，需使用复用其数字编号的新账号及有效会话。
        verify_post_activity_and_mute(port, post_id, alice, replacement)
        verify_deletion(port, post_id, alice, replacement, note, image_root,
                        parent["id"], nested["id"], point)
        # 公共访问随事务立即失效，不能等到对象后端删除才拒绝旧链接。
        retired = [chart, audio, projection, legacy_cover, *images, gif, draft]
        for asset in retired:
            assert rpc(port, "gallery_asset_info", assetId=asset["id"])["error"] == "not_found"
    # 校验所有外键与实际关联记录，避免列表不可见但通知仍引用已撤下内容。
    with sqlite3.connect(directory / "gallery.db") as db:
        assert not db.execute("PRAGMA foreign_key_check").fetchall()
        for table in ("gallery_entry", "gallery_asset", "gallery_notification",
                      "gallery_comment_image", "gallery_reaction", "gallery_mute"):
            assert db.execute(f"SELECT count(*) FROM {table}").fetchone()[0] == 0
    # 重启使限频巡检立即执行，远端每轮只删少量对象，不能假定首轮全部回收。
    with service(executable, directory, backend_port) as port:
        assert not rpc(port, "gallery_list")["posts"]
        if backend_port:
            # 首轮后仍有待处理对象；后续重启覆盖远端限额和期刊跨进程恢复。
            # 不能仅凭 SQLite 行已删除推断对象服务也已清理。
            assert any("/assets/" + a["id"] not in ObjectBackend.objects for a in retired)
        else:
            assert all(not (directory / "assets" / a["id"]).exists() for a in retired)


    if backend_port:
        # 远端按每轮四个对象回收。夹具共九个对象，另留一轮给过期上传。
        for _ in range(3):
            with service(executable, directory, backend_port) as port:
                assert not rpc(port, "gallery_list")["posts"]
        # 检查每个传给后端的完整键，防止仅删除了谱面而未处理图片附件。
        assert all("/assets/" + a["id"] not in ObjectBackend.objects for a in retired)


if __name__ == "__main__":
    # 只在构建树输出本次夹具和文件，不改动预编译库或 LFS 测试资源。
    with tempfile.TemporaryDirectory(prefix="gallery-integration-", dir=sys.argv[3]) as directory:
        # HTTP 服务绑定回环并由内核选择端口，不向其它机器开放夹具。
        with ThreadingHTTPServer(("127.0.0.1", 0), ObjectBackend) as http:
            # 对象服务先于 MMM 启动且在两次进程间存活，模拟由运营者管理的独立后端。
            thread = threading.Thread(target=http.serve_forever, daemon=True)
            thread.start()
            try:
                root = Path(directory)
                # 本地和远端各使用独立数据库，覆盖两种单一后端配置和重启。
                for name, backend_port in (("local", None), ("remote", http.server_port)):
                    mode = root / name
                    mode.mkdir()
                    run(sys.argv[1], sys.argv[2], mode, backend_port)
            finally:
                # 两个后端验证共享一个退出清理路径，即使中间断言失败也释放监听线程。
                http.shutdown()
                thread.join(5)
