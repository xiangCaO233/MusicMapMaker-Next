#!/usr/bin/env python3
"""在回环启动真实服务及 TLS SMTP 夹具，覆盖持久化账户和写谱周报。"""

# 整个用例通过真实进程边界验证 WebSocket、SMTP 和 SQLite。
# 服务器子进程读取临时配置、证书和数据库，夹具不会接触用户配置或中继凭据。
# 单次用例顺序覆盖一次注册、一周活动、在线备份和重启后登录。
# 服务端时间仍取真实时钟，测试通过构造过去的样本避免依赖运行当天是周几。

import base64
import binascii
import email
import email.header
import hashlib
import json
import os
import queue
import random
import re
import socketserver
import sqlite3
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

from websockets.sync.client import connect


class SignupMailbox(socketserver.StreamRequestHandler):
    """只实现生产 libcurl 投递所需的 SMTP 子集，邮件保存在测试进程内。"""

    def handle(self):
        """接收完整 TLS 邮件并保留原始编码给验证步骤。"""
        # 保留 SMTP 欢迎应答，这是 libcurl 进入命令阶段的依据。
        # 夹具没有认证流程，生产发送端仍必须完成 TLS 协议与证书校验。
        self.wfile.write(b"220 localhost SMTP test\r\n")
        while line := self.rfile.readline():
            command = line.split(maxsplit=1)[0].upper()
            if command == b"DATA":
                # 此应答允许 libcurl 开始载入正文。发送 250 会结束请求而漏掉数据。
                self.wfile.write(b"354 End data with <CRLF>.<CRLF>\r\n")
                body = bytearray()
                # SMTP 以单独的点行结束。读取其他行不做文本解码，以便验证 MIME。
                while chunk := self.rfile.readline():
                    if chunk == b".\r\n":
                        break
                    body.extend(chunk)
                # 把协议原文交给测试线程，邮件头折行和 MIME 编码由真实发送端决定。
                # 邮件只放在进程内队列，验证码不会进入服务日志或测试目录。
                self.server.messages.put(bytes(body))
            elif command == b"QUIT":
                # 结束会话而非整个接收服务，下一条挑战可建立新连接。
                self.wfile.write(b"221 Bye\r\n")
                return
            self.wfile.write(b"250 OK\r\n")


class MailServer(socketserver.ThreadingTCPServer):
    """由系统分配空闲端口，在 TCP 连接接受后立即执行隐式 TLS。"""

    # 错误路径可能留下一条已握手但未提交 DATA 的连接，不让它阻碍夹具退出。
    daemon_threads = True

    def __init__(self, certificate, key):
        # 内核分配端口，避免并行 CTest 之间争用固定端口。
        # 监听地址始终是回环，环境中的代理设置也不能把测试邮件送出本机。
        super().__init__(("127.0.0.1", 0), SignupMailbox)
        self.messages = queue.Queue()
        # 证书由主函数为本次运行生成，只有该夹具持有对应私钥。
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.load_cert_chain(certificate, key)

    def get_request(self):
        """接收 TCP 连接，并在工作线程创建前验证 TLS 握手。"""
        connection, address = super().get_request()
        # 在 TLS 包装前设定超时，空闲首连不会阻塞 SMTP 监听循环。
        connection.settimeout(6)
        try:
            return self.context.wrap_socket(connection, server_side=True), address
        except BaseException:
            # 包装失败时套接字还没有交给请求处理器，由这里负责释放。
            connection.close()
            raise

    def code(self, subject):
        """解析真实 SMTP 消息，验证两个 MIME 候选使用同一个验证码。"""
        message = email.message_from_bytes(self.messages.get(timeout=15))
        # 夹具标题使用中文，既检查启动时读到了正确模板，也能发现邮件头编码失败。
        # 标题有意保持为一个编码词，对应下方重启前后的两个固定标题。
        raw, encoding = email.header.decode_header(message["Subject"])[0]
        assert raw.decode(encoding) == subject, message["Subject"]
        # 纯文本放在首位，支持 HTML 的客户端可选择后面的验证码卡片。
        assert message.get_content_type() == "multipart/alternative"
        plain, html = message.get_payload()
        assert [part.get_content_type() for part in (plain, html)] == ["text/plain", "text/html"]
        content = plain.get_payload(decode=True).decode("utf-8")
        # 同一条消息含两个占位符，用反向引用核对两次都替换成同一个验证码。
        # 完整匹配意味着多余占位符、错行或乱码都会导致失败。
        match = re.fullmatch(r"验证码 <&> (\d{6})。\n供核对：\1。", content)
        assert match, content
        # HTML 必须转义运维模板，且大字号里的六个字符保持连续以便复制。
        markup = html.get_payload(decode=True).decode("utf-8")
        assert "验证码 &lt;&amp;&gt;" in markup and "{{code}}" not in markup
        assert f">{match.group(1)}</td>" in markup and f"供核对：{match.group(1)}。" in markup
        return match.group(1)


class Service:
    """逐次启动同一数据库的服务器，保留进程日志作为测试失败证据。"""

    def __init__(self, executable, root, mailbox, probe):
        # 实例跨重启保留路径，只有 process 代表当前运行代次。
        # 外部可执行程序从 CMake 获取，不在测试中自行重建一份实现。
        self.executable = executable
        self.root = root
        self.mailbox = mailbox
        self.probe = probe
        self.process = None

    def start(self, subject):
        """使用冷加载配置启动并从进程日志读取实际端口。"""
        config = self.root / "config.json"
        # 每次启动覆写配置，数据库仍指向同一个文件。
        # WSS 和 SMTP 都信任本次运行创建的证书，校验路径与正常客户端一致。
        # 使用零端口避免配置撞上本机已在运行的协作服务。
        config.write_text(json.dumps({
            "port": 0,
            "bindAddress": "127.0.0.1",
            "enableTls": True,
            "certificatePemFile": str(self.root / "certificate.pem"),
            "keyPemFile": str(self.root / "key.pem"),
            "accounts": {
                "database": str(self.root / "accounts.sqlite3"),
                "mail": {"subject": subject, "body": "验证码 <&> {{code}}。\n供核对：{{code}}。"},
            },
        }), encoding="utf-8")
        environment = {
            # 保留进程运行所需环境，覆盖所有会决定实际邮件目标和凭据的字段。
            # 明确指定自签信任根，避免会话依赖机器的系统证书集。
            **os.environ,
            "HOME": str(self.root),
            "XDG_STATE_HOME": str(self.root),
            "EMAIL": "smtp",
            "EMAIL_NOREPLY": "signup@example.test",
            "EMAIL_SMTP_HOST": "localhost",
            "EMAIL_SMTP_PORT": str(self.mailbox.server_address[1]),
            "EMAIL_SMTP_ENABLE_IMPLICIT_TLS": "true",
            "EMAIL_SMTP_USERNAME": "",
            "EMAIL_SMTP_PASSWORD": "",
            "SSL_CERT_FILE": str(self.root / "certificate.pem"),
        }
        self.process = subprocess.Popen([self.executable, "--config", str(config)],
                                        cwd=self.root, env=environment,
                                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                        text=True)
        # 合并标准输出和标准错误后只需一个读取者，可保留初始化错误的原始顺序。
        started = queue.Queue()

        def collect_port():
            """消费服务日志，始终允许超时结束故障测试。"""
            for line in self.process.stdout:
                # 持续消费输出有助于排查 TLS 或数据库初始化失败，也防止管道填满。
                # 只有实际绑定成功的日志才发布端口，启动失败会由等待超时显式暴露。
                print(line, end="")
                match = re.search(r"listening on port (\d+)", line)
                if match:
                    # 匹配的是运行时绑定结果，不从静态配置推断随机端口。
                    started.put(int(match.group(1)))

        self.log_reader = threading.Thread(target=collect_port, daemon=True)
        # 后台线程不能成为又一个退出依赖；下方 stop 仍会主动回收并关闭管道。
        self.log_reader.start()
        self.port = started.get(timeout=10)
        # 此处已经确认服务已完成 TLS 和 SQLite 初始化，可立即发送请求。

    def stop(self):
        """请求有序关闭，释放进程及日志管道后才能复用数据库。"""
        if self.process is None:
            return
        # 正常回归先走 SIGTERM，让服务收尾 WAL 和监听句柄。
        self.process.terminate()
        try:
            self.process.wait(timeout=18)
        except subprocess.TimeoutExpired:
            # 进程无法优雅退出也不能遗留到下一次测试，超时作为测试失败上报。
            self.process.kill()
            self.process.wait()
            raise
        finally:
            # 先等待日志读者读到 EOF，再关闭它所借用的输出管道。
            self.log_reader.join(timeout=2)
            self.process.stdout.close()
            self.process = None

    def connect_account(self):
        """建立保留证书校验的账户 WSS，头像分片复用同一连接。"""
        trust = ssl.create_default_context(cafile=self.root / "certificate.pem")
        # 本地证书 SAN 绑定 localhost。留着验证可以发现错误的私钥、证书或 TLS 回退。
        # 禁用代理，避免测试环境里的全局代理截获回环地址。
        # 客户端与服务都使用本次证书；上传与下载均覆盖原生 TLS server 路径。
        return connect(f"wss://localhost:{self.port}/mmm-account", ssl=trust,
                       open_timeout=5, close_timeout=1, proxy=None)

    def exchange(self, socket, operation, **fields):
        """在连接上只有一次在途请求，完成后可安全发送下一分片。"""
        # 避免并发请求造成响应配对不确定，每个分片都等服务端确认后继续。
        # 与 C++ 客户端一样发送原始 UTF-8，帧大小按传输字节检验。
        socket.send(json.dumps({"version": 1, "type": operation, **fields}, ensure_ascii=False))
        reply = json.loads(socket.recv(timeout=16))
        # 业务错误同样必须给出账户协议版本，不能误读成旧协作协议的错误应答。
        assert reply.get("version") == 1, reply
        return reply

    def request(self, operation, **fields):
        """普通业务重建 WebSocket，覆盖会话跨连接使用。"""
        # 非头像请求故意不复用连接，验证设备令牌独立于 WebSocket 生命周期。
        with self.connect_account() as socket:
            return self.exchange(socket, operation, **fields)

    def native_request(self, description, **fields):
        """通过生产 C++ WSS 客户端核对同一个账户响应。"""
        if self.probe:
            # 同一响应通过生产 C++ 客户端复查，避免仅以 Python WebSocket 可以连接为准。
            # 会话传给探针 stdin，命令行不携带凭据。
            subprocess.run([self.probe, "EditorActivityClientProbe", str(self.port),
                            str(self.root / "certificate.pem"), description],
                           # 头像缓存只在同一夹具内共享，不接触用户的配置目录。
                           env=dict(os.environ, MMM_CONFIG_ROOT=str(self.root / "client-config")),
                           input=json.dumps(fields), text=True, check=True, timeout=25)


def dict_without_server_clock(report):
    """保留完整报告字段，仅去掉每次拉取时随服务端变化的 UTC 秒。"""
    return {key: value for key, value in report.items() if key != "serverNow"}


def run(service):
    """验证邮件、注册竞争、登录吊销和跨平台秒级合并。"""
    service.start("注册测试")
    # 首个标题故意与重启后的标题不同，用实际 MIME 验证冷加载的进程边界。
    # 两个地址都能申请尚未被验证的同一个用户名；只有第一个验证成功。
    signup = service.request("register", username="Race_Writer", email="race@example.test")
    # 请求成功只代表中继接受投递；验证码必须从真实生成的邮件中恢复。
    assert "challenge" in signup, signup
    code = service.mailbox.code("注册测试")
    rival = service.request("register", username="Race_Writer", email="rival@example.test")
    # 两个申请相互独立。地址不同使它们不共享单地址的发送冷却。
    assert "challenge" in rival, rival
    rival_code = service.mailbox.code("注册测试")
    # 先故意提交与真实验证码不同的值，再提交正确值。
    # 这同时检查错误码和未耗尽尝试次数时的恢复路径。
    incorrect = "000000" if code != "000000" else "111111"
    assert service.request("verify", challenge=signup["challenge"],
                           code=incorrect)["error"] == "invalid_code"
    # 兼容旧客户端的 register 字段仍须设置新密码，省略标记不能降级注册。
    assert service.request("verify", challenge=signup["challenge"],
                           code=code)["error"] == "invalid_password"
    assert service.request("verify", challenge=signup["challenge"], code=code,
                           password="2345")["username"] == "Race_Writer"
    # 此时第一个已验证账户占用用户名。第二个申请即使持有正确验证码也不能覆盖。
    assert service.request("verify", challenge=rival["challenge"],
                           code=rival_code, password="3456")["error"] == "account_unavailable"
    assert service.request("verify", challenge=signup["challenge"],
                           code=code)["error"] == "invalid_code"
    # 已消费挑战不得再次签发会话。后续注册也不能重复占用该用户名。
    assert service.request("register", username="Race_Writer",
                           email="next@example.test")["error"] == "account_unavailable"
    # 登录按原拼写查找，可用另一个邮箱注册只差大小写的名称。
    # 在变体注册前后各验证一次：空名字或另一个账号都不能接受原密码。
    assert service.request("login", username="race_writer",
                           password="2345")["error"] == "invalid_credentials"
    variant = service.request("register", username="race_writer", email="variant@example.test")
    variant_code = service.mailbox.code("注册测试")
    assert service.request("verify", challenge=variant["challenge"], code=variant_code,
                           password="4567")["username"] == "race_writer"
    assert service.request("login", username="race_writer",
                           password="2345")["error"] == "invalid_credentials"
    for name, password in (("Race_Writer", "2345"), ("race_writer", "4567")):
        # 两种拼写登录后均返回本账号的名称和独立的创作时间归属。
        # 注册应答正常仍可能遗漏登录或统计查找中的大小写折叠。
        logged_in = service.request("login", username=name, password=password)
        assert logged_in["username"] == name and logged_in["activityName"] == name
    # 创建一个真实旧账户状态。无密码账户只有从早期数据库迁移才会出现。
    database = service.root / "accounts.sqlite3"
    with sqlite3.connect(database) as legacy:
        # 不通过注册请求绕过密码约束，此行只作为历史数据库迁移夹具。
        legacy.execute("INSERT INTO account(username,email) VALUES(?,?)",
                       ("writer_1", "Writer@example.test"))
    # 邮件域名允许大小写不同，本地部分须匹配注册时的写法。
    # 分开传错邮箱和用户名，确保两个字段的大小写要求分别生效。
    assert service.request("login", username="writer_1",
                           email="writer@example.test")["error"] == "account_unavailable"
    assert service.request("login", username="Writer_1",
                           email="Writer@EXAMPLE.TEST")["error"] == "account_unavailable"
    old_login = service.request("login", username="writer_1", email="Writer@EXAMPLE.TEST")
    # 用兼容会话积累活动，迁移后可以精确对账。
    old_code = service.mailbox.code("注册测试")
    token = service.request("verify", challenge=old_login["challenge"], code=old_code)["token"]
    # 匹配原地址的第二次请求仍受刚发邮件的冷却时间约束。
    assert service.request("login", username="writer_1",
                           email="Writer@EXAMPLE.TEST")["error"] == "mail_rate_limited"

    # 取过去的分钟边界，构造跨本地日边界和跨平台重叠。回放同帧验证幂等。
    midnight = (int(time.time()) // 60 - 10) * 60 + 9
    days = [midnight + (index - 1) * 86400 for index in range(8)]
    # 把日界刻意置于某分钟内部，确保数据库按秒裁剪而非将桶整体归到一天。
    # 先验证认证边界，再写入同一账号的时间。
    assert service.request("activity_week", dayBoundaries=days)["error"] == "unauthorized"
    service.native_request("unauthorized", type="activity_week", dayBoundaries=days)
    for platform, start, end in [
        ("Linux", midnight - 9, midnight + 10),
        ("Linux", midnight - 9, midnight + 10),
        ("Windows", midnight + 2, midnight + 12),
    ]:
        # 重放同平台时段不增加该平台时长；不同平台的重叠只影响各自分列。
        assert service.request("record_activity", token=token, platform=platform,
                               start=start, end=end)["recorded"]
    assert service.request("record_activity", token=token, platform="Linux",
                           start=midnight - 180, end=midnight)["error"] == "invalid_interval"
    # 上报长度异常后仍应能读取此前合法数据，失败路径没有写入部分区间。
    summary = service.request("activity_week", token=token, dayBoundaries=days)
    # 两段共覆盖 21 个不同的秒，首日 9 秒、次日 12 秒。
    # 日均按查询的七天计算，而不是只除以有活动记录的两天。
    assert summary["days"] == [9, 12, 0, 0, 0, 0, 0], summary
    assert summary["totalSeconds"] == 21 and summary["dailyAverageSeconds"] == 3
    assert summary["mostActiveDay"] == 1
    # 每个平台保留自己的活动秒，因此平台合计允许超过去重后的总计。
    assert summary["platformSeconds"] == {"Linux": 19, "Windows": 10, "macOS": 0,
                                         "Android": 0, "iOS": 0}
    assert summary["milestones"] == {"firstActiveAt": midnight - 9, "platformCount": 2}
    # 里程碑应与实际首次写入的秒和平台个数一致，不能让重传制造额外里程碑。
    service.native_request("summary", type="activity_week", token=token, dayBoundaries=days)

    # 用一长一短的当地日验证年度查询按真实日界分桶，且跨平台时间仍只计一次。
    # 窗口以测试数据中的午夜开始最后一天，检查同一分钟被切进相邻两个格。
    # 长日抵消短日的总长度，末端仍是当前日期附近，符合服务端的一年查询范围。
    lengths = [86400] * 365
    lengths[90], lengths[280] = 23 * 3600, 25 * 3600
    calendar = {"start": midnight - sum(lengths[:-1]), "dayLengths": lengths}
    assert service.request("activity_calendar", **calendar)["error"] == "unauthorized"
    heatmap = service.request("activity_calendar", token=token, **calendar)
    assert heatmap["days"] == [0] * 363 + [9, 12], heatmap
    # 缺少末日长度不会被默认为 24 小时，否则缺字段也会得到有效空格。
    invalid = {**calendar, "dayLengths": lengths[:-1]}
    assert service.request("activity_calendar", token=token,
                           **invalid)["error"] == "invalid_calendar"

    # SQLite 在线备份必须包含仍在 WAL 的活动，不要求同时复制 WAL 或 SHM 文件。
    with sqlite3.connect(database) as origin, sqlite3.connect(service.root / "backup.sqlite3") as backup:
        # 源连接保持在线。备份用 SQLite 快照 API 读取一致状态，无需锁住网络服务。
        # 完整性与活动行数同时检查，避免把结构完好但缺少最新数据的文件当成成功。
        origin.backup(backup)
        assert backup.execute("PRAGMA integrity_check").fetchone() == ("ok",)
        assert backup.execute("SELECT count(*) FROM activity").fetchone() == (2,)

    # 重启必须保留会话、账户与周数据；新模板只对重启后的邮件生效。
    service.stop()
    # 服务退出后才修改夹具发送时间，避免人工调整与处理线程竞争。
    with sqlite3.connect(database) as preparation:
        # 仅将已存在的无密码账户、其会话和活动放入模拟的历史数据库。
        preparation.execute("PRAGMA foreign_keys=ON")
        preparation.execute("DELETE FROM account WHERE username IN ('Race_Writer','race_writer')")
        # 模拟已经度过发送冷却期，避免在自动回归中等满一分钟。
        preparation.execute("UPDATE mail_attempt SET sent_at=sent_at-61")
        # 将只包含旧版业务数据的库还原为 v1 布局。重启须在原文件上执行增量迁移。
        # 保留现场账户、会话和活动，降级只撤去当前变更新增的列及索引。
        remove_creator_interaction_schema(preparation)
        preparation.executescript("""
            ALTER TABLE account DROP COLUMN password_hash;
            ALTER TABLE account DROP COLUMN avatar_base64;
            ALTER TABLE account DROP COLUMN avatar_placement;
            ALTER TABLE account DROP COLUMN avatar_circular;
            ALTER TABLE challenge DROP COLUMN password_required;
            ALTER TABLE challenge DROP COLUMN password_reset;
            ALTER TABLE activity_milestones DROP COLUMN total_seconds;
            DROP INDEX session_expires;
            DROP TABLE account_username_history;
            PRAGMA user_version=1;
        """)
    service.start("重启后模板")
    # 持久化会话在进程切换后仍有效；主动退出后同一凭据必须失效。
    after_restart = service.request("activity_week", token=token, dayBoundaries=days)
    # 服务端时钟在重启后变化；历史和本周聚合必须保持完全一致。
    assert dict_without_server_clock(after_restart) == dict_without_server_clock(summary)
    assert service.request("logout", token=token)["revoked"]
    # 显式吊销必须立即跨连接生效，不能只让当前 WebSocket 无效。
    assert service.request("activity_week", token=token,
                           dayBoundaries=days)["error"] == "unauthorized"
    signin = service.request("login", username="writer_1", email="Writer@EXAMPLE.TEST",
                             passwordRequired=True)
    # 登录复用已验证账户和现有周报，邮件必须使用刚加载的新模板。
    assert "challenge" in signin, signin
    signin_code = service.mailbox.code("重启后模板")
    # 显式升级挑战同样不能通过省略 verify 的密码字段完成。
    assert service.request("verify", challenge=signin["challenge"],
                           code=signin_code)["error"] == "invalid_password"
    next_token = service.request("verify", challenge=signin["challenge"],
                                 code=signin_code, password="1111")["token"]
    assert next_token != token
    # 新会话仅改变授权令牌，不能重新创建空账户或清除历史统计。
    refreshed = service.request("activity_week", token=next_token, dayBoundaries=days)
    assert dict_without_server_clock(refreshed) == dict_without_server_clock(summary)
    # 已设密码的账户不再接受旧版邮箱登录，原活动仍归属于同一个账户主键。
    assert service.request("login", username="writer_1",
                           email="Writer@example.test")["error"] == "account_unavailable"
    # 切换登录方式后仍须使用原用户名拼写，创作统计仍从原账号读取。
    assert service.request("login", username="Writer_1",
                           password="1111")["error"] == "invalid_credentials"
    password_login = service.request("login", username="writer_1", password="1111")
    assert password_login["username"] == "writer_1"
    refreshed = service.request("activity_week", token=password_login["token"], dayBoundaries=days)
    assert dict_without_server_clock(refreshed) == dict_without_server_clock(summary)
    restarted = service.request("register", username="Other_writer", email="other@example.test")
    # 用独立账户测试挑战拒绝上限，避免前一账户的已有状态干扰结果。
    assert "challenge" in restarted, restarted
    correct = service.mailbox.code("重启后模板")
    # 使用已知不同的值，避免随机验证码恰好等于固定错误示例导致偶发失败。
    wrong = "000000" if correct != "000000" else "111111"
    for _ in range(5):
        assert service.request("verify", challenge=restarted["challenge"],
                               code=wrong)["error"] == "invalid_code"
    # 防止单个挑战在达到猜测次数上限后继续使用。
    assert service.request("verify", challenge=restarted["challenge"],
                           code=correct)["error"] == "invalid_code"


def sample_avatar(width=128, height=128):
    """生成可重复的合法 PNG，足以覆盖超过旧账户控制帧上限的头像上传。"""
    def chunk(kind, data):
        # PNG 的 CRC 覆盖块类型与数据，长度使用网络字节序和实际数据字节数。
        return (struct.pack(">I", len(data)) + kind + data
                + struct.pack(">I", binascii.crc32(kind + data)))

    # 伪随机数仅用于夹具像素，验收不依赖主机字体或外部网络。
    rng = random.Random(0)
    # 固定随机纹理不易压缩，确保头像确实达到多 KB，同时不会超过测试设定的尺寸。
    pixels = b"".join(b"\x00" + rng.randbytes(width * 4) for _ in range(height))
    # 8 位 RGBA 和无交错为普通客户端上传格式，行首零对应 PNG None 滤波。
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    image = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr)
    image += chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b"")
    return base64.b64encode(image).decode("ascii")


def run_passwords(service):
    """验证新注册必须有密码，并检查头像和密码跨进程持久化。"""
    name = "谱师甲"
    address = "artist@example.test"
    # 新版显式要求密码。三枚多字节字符仍短于四位，不能按 UTF-8 字节错当合格。
    signup = service.request("register", username=name, email=address,
                             passwordRequired=True)
    challenge = signup["challenge"]
    code = service.mailbox.code("重启后模板")
    assert service.request("verify", challenge=challenge, code=code)["error"] == "invalid_password"
    assert service.request("verify", challenge=challenge, code=code,
                           password="一二三")["error"] == "invalid_password"
    # 补上密码仍可兑换同一封验证码，确认失败分支不会把有效挑战提前消费。
    # 四个数字已经满足下限，不需要混入字母、标点等字符。
    created = service.request("verify", challenge=challenge, code=code, password="1234")
    assert created["username"] == name
    token = created["token"]
    # 无会话读取资料必须被拒绝，防止邮箱或头像通过公开目录暴露。
    assert service.request("profile")["error"] == "unauthorized"
    assert service.request("profile", token=token)["avatarBase64"] == ""
    assert service.request("login", username=name,
                           password="0000")["error"] == "invalid_credentials"

    # 拒绝错误格式、超宽合法 PNG 和意外省略字段，随后保存较大的合法文件。
    assert service.request("set_avatar", token=token)["error"] == "invalid_avatar"
    for bad in ("AAAA", sample_avatar(257, 1)):
        assert service.request("set_avatar", token=token,
                               avatarBase64=bad)["error"] == "invalid_avatar"
    # 生成跨越多个 TLS 记录大小的头像，确保单帧方案的发送失败能在回归中重现。
    avatar = sample_avatar()
    page_size = 8192
    assert len(avatar) > 16384
    # 真实账户服务先在同一连接拼接 Base64，完整写入后才返回资料。
    with service.connect_account() as socket:
        for offset in range(0, len(avatar), page_size):
            portion = avatar[offset:offset + page_size]
            uploaded = service.exchange(socket, "set_avatar", token=token,
                                        offset=offset, total=len(avatar), avatarBase64=portion)
            expected_offset = offset + len(portion)
            # 分片应答只给下一偏移，协议不会把未提交内容误报为当前头像。
            if expected_offset < len(avatar):
                assert uploaded == {"version": 1, "nextOffset": expected_offset}
            if offset == 0:
                # 临时内容不能提前发布或被复用连接接管，续传只能在原来一条 WSS 上完成。
                assert service.request("profile", token=token)["avatarBase64"] == ""
                # 使用同一个合法令牌但另开连接，证明会话验证不足以恢复旧缓冲。
                wrong_socket = service.request("set_avatar", token=token, offset=page_size,
                                               total=len(avatar),
                                               avatarBase64=avatar[page_size:2 * page_size])
                assert wrong_socket["error"] == "invalid_avatar"
    # 头像更新和查询使用同样的第一页结构。摘要覆盖完整 Base64 文本。
    # 独立计算整图哈希，可检测以单个分片误作整图标识的实现。
    avatar_hash = hashlib.sha256(avatar.encode("ascii")).hexdigest()
    assert uploaded == {"version": 1, "username": name, "email": address,
                        "activityName": name,
                        "avatarBase64": avatar[:page_size], "avatarLength": len(avatar),
                        "avatarDigest": avatar_hash, "avatarPlacement": 0,
                        "avatarCircular": False}
    # 校验数据库内容。口令只保存可版本化哈希，头像按协议所发的 Base64 文本保存。
    with sqlite3.connect(service.root / "accounts.sqlite3") as connection:
        # 外部查询连接和服务并行，验证字段已提交而不是只更新了内存对象。
        saved, image = connection.execute(
            "SELECT password_hash,avatar_base64 FROM account WHERE username=?", (name,)
        ).fetchone()
        assert re.fullmatch(r"pbkdf2-sha256:600000:[0-9a-f]{96}", saved)
        assert image == avatar

    service.stop()
    service.start("密码重启测试")
    # 登录重新取得设备会话，旧活动与新头像仍通过同一账户返回。
    auth = service.request("login", username=name, password="1234")
    assert auth["username"] == name and auth["token"] != token
    with service.connect_account() as socket:
        # 重启后首次从 SQLite 读取，避免本次进程通过缓存掩盖写入问题。
        new_profile = service.exchange(socket, "profile", token=auth["token"])
        assert new_profile == uploaded
        received = new_profile["avatarBase64"]
        # 每页固定上限，确保服务端不向 WSS 发送超出单记录边界的响应。
        while len(received) < len(avatar):
            chunk = service.exchange(socket, "get_avatar", token=auth["token"],
                                     offset=len(received), avatarDigest=avatar_hash)
            # 下载的同一个快照必须保留总大小与摘要，直到下一页拼接完毕。
            assert chunk["avatarLength"] == len(avatar) and chunk["avatarDigest"] == avatar_hash
            assert 0 < len(chunk["avatarBase64"]) <= page_size
            received += chunk["avatarBase64"]
        assert received == avatar
    # 通过生产 C++ 客户端再上传一张超出 TLS 单记录容量的头像。
    # 测试探针必须完成客户端多帧上传和读取，返回与原始 PNG 一致的 Base64。
    native_avatar = sample_avatar(112, 112)
    if service.probe:
        service.native_request("avatar", type="set_avatar", token=auth["token"],
                               avatarBase64=native_avatar)
        # 私人资料读取可以省略整张图，保留用户名和当前头像摘要。
        header = service.request("profile", token=auth["token"], deferAvatar=True)
        assert header["avatarDeferred"] and header["avatarBase64"] == ""
        assert header["avatarLength"] == len(native_avatar)
        service.native_request("avatar", type="profile", token=auth["token"],
                               expectedAvatarBase64=native_avatar)
        # 人工移除缓存，客户端应能从偏移零重新取回并交付资料。
        cache = service.root / "client-config/mmm/gallery-cache/objects-v1"
        (cache / ("avatar-" + header["avatarDigest"])).unlink()
        service.native_request("avatar", type="profile", token=auth["token"],
                               expectedAvatarBase64=native_avatar)
    # 原生客户端使用另一条已认证连接替换同一个账户的完整头像。
    # 清理后旧快照的读取必须失败，从任一客户端修改都遵守相同的数据边界。
    # 空串清除头像，与省略字段时请求失败区分。
    assert service.request("set_avatar", token=auth["token"],
                           avatarBase64="")["avatarBase64"] == ""
    # 清理后的头像已不是原快照，不能继续读取其上一版本的剩余分片。
    assert service.request("get_avatar", token=auth["token"], offset=page_size,
                           avatarDigest=avatar_hash)["error"] == "avatar_changed"
    # 成功登录也占额度，确保同一名字超过五次后不再消耗计算资源。
    # 本轮进程已登录一次，后面四次可以验证，第六次必须被额度拒绝。
    for _ in range(4):
        assert service.request("login", username=name,
                               password="0000")["error"] == "invalid_credentials"
    assert service.request("login", username=name,
                           password="0000")["error"] == "login_rate_limited"


def run_password_recovery(service):
    """使用真实 SMTP 邮件验证找回，区分短码用途、过期及授权边界。"""
    # 使用独立账户，避免既有登录限流用例影响旧密码和新密码的比较。
    # 第二个账户用于验证找回只影响目标账户的设备会话。
    name = "recovery_writer"
    address = "recovery@example.test"
    signup = service.request("register", username=name, email=address)
    # 上一轮密码回归已冷加载新主题，此处仍从同一个真实收件箱取注册短码。
    signup_code = service.mailbox.code("密码重启测试")
    # 注册验证码不能改作密码重置，即使客户端知道其完整明文。
    assert service.request("verify_password_reset", challenge=signup["challenge"],
                           code=signup_code, password="4521")["error"] == "invalid_code"
    signed_up = service.request("verify", challenge=signup["challenge"],
                                code=signup_code, password="1200")
    assert signed_up["username"] == name
    # 注册和普通登录各产生一份独立设备会话，重置需要同时吊销两份。
    one_token = signed_up["token"]
    two_token = service.request("login", username=name, password="1200")["token"]
    other_token = service.request("login", username="writer_1", password="1111")["token"]

    # 在独立的夹具数据库上模拟已过冷却时间，并从实际 v2 布局升级。
    # 停止服务后修改表定义，保留被重置账户的两个 session 和另一个账户。
    service.stop()
    database = service.root / "accounts.sqlite3"
    with sqlite3.connect(database) as preparation:
        preparation.execute("UPDATE mail_attempt SET sent_at=sent_at-61 WHERE email=?", (address,))
        remove_creator_interaction_schema(preparation)
        preparation.executescript("""
            ALTER TABLE account DROP COLUMN avatar_placement;
            ALTER TABLE account DROP COLUMN avatar_circular;
            ALTER TABLE challenge DROP COLUMN password_reset;
            ALTER TABLE activity_milestones DROP COLUMN total_seconds;
            DROP TABLE account_username_history;
            PRAGMA user_version=2;
        """)
    service.start("密码恢复夹具")
    # 增列和历史统计回填都不能破坏旧令牌。重启后仍应解析为同一账户。
    assert service.request("profile", token=one_token)["username"] == name
    assert service.request("profile", token=two_token)["username"] == name
    with sqlite3.connect(database) as check:
        assert check.execute("PRAGMA user_version").fetchone() == (11,)

    # 两类邮箱公开回复形状一致；未知邮箱不会收到邮件或产生可兑换记录。
    missing = "not-registered@example.test"
    unknown = service.request("reset_password", email=missing)
    requested = service.request("reset_password", email=address)
    # 若未知回复缺少字段，调用方就能直接辨别邮箱是否绑定。
    assert set(unknown) == set(requested) == {"version", "challenge", "expiresInSeconds"}
    assert unknown["expiresInSeconds"] == requested["expiresInSeconds"] == 600
    assert len(unknown["challenge"]) == len(requested["challenge"]) == 32
    assert service.request("reset_password", email=missing)["error"] == "mail_rate_limited"
    assert service.request("reset_password", email=address)["error"] == "mail_rate_limited"
    # 收件箱下一封应属于可验证账号。若错误投递了未知地址，则下面的兑换会失败。
    code = service.mailbox.code("密码恢复夹具")
    # 核验通过前先验证公开请求不会自行改变旧密码或授权状态。
    # 将实际邮件与独立随机挑战配对，短码单独无法完成写入。
    challenge = requested["challenge"]
    assert service.request("verify_password_reset", challenge=unknown["challenge"],
                           code=code, password="4321")["error"] == "invalid_code"
    # 即使真实短码和挑战都齐备，重置挑战也不能兑换正常登录令牌。
    assert service.request("verify", challenge=challenge, code=code,
                           password="4321")["error"] == "invalid_code"
    # 密码格式错误后仍可兑换同一挑战，无需重新发信。
    assert service.request("verify_password_reset", challenge=challenge,
                           code=code, password="123")["error"] == "invalid_password"
    wrong_code = ("0" if code[0] != "0" else "1") + code[1:]
    assert service.request("verify_password_reset", challenge=challenge,
                           code=wrong_code, password="4321")["error"] == "invalid_code"
    # 在验证成功前保持正常账户和旧会话有效，发码请求本身不会锁定账号。
    assert service.request("profile", token=one_token)["username"] == name
    # 确认成功响应的完整字段集合，避免意外发出可登录的令牌。
    result = service.request("verify_password_reset", challenge=challenge,
                             code=code, password="4321")
    assert result == {"version": 1, "passwordReset": True, "username": name}
    assert service.request("verify_password_reset", challenge=challenge,
                           code=code, password="4123")["error"] == "invalid_code"
    for obsolete in (one_token, two_token):
        assert service.request("profile", token=obsolete)["error"] == "unauthorized"
    # 全局清空会话会使其它账户失去授权，这里使用另一账号的真实令牌确认作用域。
    assert service.request("profile", token=other_token)["username"] == "writer_1"
    # 只通过正常密码登录获得新令牌，同时拒绝旧密码。
    assert service.request("login", username=name, password="1200")["error"] == "invalid_credentials"
    signed_in = service.request("login", username=name, password="4321")
    assert service.request("profile", token=signed_in["token"])["username"] == name

    # 用独立夹具数据库验证到期行为，无需实际等待十分钟。
    # 取得另一封真实邮件，防止上一个已兑换挑战掩盖有效期判定。
    with sqlite3.connect(database) as expiry:
        expiry.execute("UPDATE mail_attempt SET sent_at=sent_at-61 WHERE email=?", (address,))
    expired = service.request("reset_password", email=address)
    expired_code = service.mailbox.code("密码恢复夹具")
    with sqlite3.connect(database) as expiry:
        # SMTP 收件后的服务端挑战已持久化，测试只移动该挑战的有效期。
        expiry.execute("UPDATE challenge SET expires=0 WHERE email=? AND password_reset=1", (address,))
    assert service.request("verify_password_reset", challenge=expired["challenge"],
                           code=expired_code, password="1024")["error"] == "invalid_code"
    # 即使邮箱确实收到过短码，过期失败也不能注销此前成功登录的设备。
    assert service.request("profile", token=signed_in["token"])["username"] == name



def run_password_change(service):
    """验证已登录修改的密码、两台设备会话失效和其他账号隔离。"""
    # 使用专门注册的账户，避免密码尝试额度和其他用例交叉影响。
    username, address = "change_writer", "change@example.test"
    # 简单的四位密码是有效输入，长度策略与注册一致。
    old, replacement = "5641", "2197"
    signup = service.request("register", username=username, email=address)
    # 此处沿用上一个用例启动的 SMTP 夹具，旧密码方式期间无需验证码。
    code = service.mailbox.code("密码恢复夹具")
    first = service.request("verify", challenge=signup["challenge"],
                            code=code, password=old)["token"]
    # 第二个令牌模拟另一台设备，验证需撤销整个账户而非当前令牌。
    second = service.request("login", username=username, password=old)["token"]
    other = service.request("login", username="writer_1", password="1111")["token"]
    # 旧密码不能在无令牌的入口直接修改账户。
    assert service.request("change_password", currentPassword=old,
                           password=replacement)["error"] == "unauthorized"
    # 错误旧密码保持新旧摘要及会话不变，随后继续使用原令牌。
    assert service.request("change_password", token=first, currentPassword="0000",
                           password=replacement)["error"] == "invalid_current_password"
    assert service.request("profile", token=first)["username"] == username
    assert service.request("change_password", token=first, currentPassword=old,
                           password="123")["error"] == "invalid_password"

    # 旧密码方式完成后，此前尚未过期的找回邮件也不能再次兑换。
    # 手动推进夹具数据库中的发信时间，不依赖分钟级等待。
    with sqlite3.connect(service.root / "accounts.sqlite3") as database:
        database.execute("UPDATE mail_attempt SET sent_at=sent_at-61 WHERE email=?", (address,))
    recovery = service.request("reset_password", email=address)["challenge"]
    recovery_code = service.mailbox.code("密码恢复夹具")
    # 请求携带的用户名不能覆盖令牌绑定的身份。另一账号的会话继续有效。
    changed = service.request("change_password", token=first, currentPassword=old,
                              password=replacement, username="writer_1")
    # 应答只确认结果，仍需走普通登录才可获得新的会话凭据。
    assert changed == {"version": 1, "passwordReset": True, "username": username}
    assert service.request("verify_password_reset", challenge=recovery, code=recovery_code,
                           password="4971")["error"] == "invalid_code"
    # 旧客户端用任一设备会话重新请求资料都应被拒绝。
    for token in (first, second):
        assert service.request("profile", token=token)["error"] == "unauthorized"
    # 同时确认其他账号的作用域，防止误把所有在线会话一并清空。
    assert service.request("profile", token=other)["username"] == "writer_1"
    assert service.request("login", username=username, password=old)["error"] == "invalid_credentials"
    # 只有新密码可用，且能取得原账号的资料。
    fresh = service.request("login", username=username, password=replacement)["token"]
    assert service.request("profile", token=fresh)["username"] == username


def run_offline_creation(service):
    """模拟远端已有统计，验证补传以实际时间并集更新本周和历史总量。"""
    token = service.request("login", username="recovery_writer", password="4321")["token"]
    now = int(time.time())
    # 现有与近期补传时段都在固定周内，历史补传明确位于周之前。
    days = [now - 6 * 86400 + offset * 86400 for offset in range(8)]
    # 先制造一段远端已有的时间。后面补传需要与其重叠，不能直接加合计。
    assert service.request("record_activity", token=token, platform="Windows",
                           start=now - 200, end=now - 170)["recorded"]
    baseline = service.request("activity_week", token=token, dayBoundaries=days)
    assert baseline["totalSeconds"] == baseline["lifetimeSeconds"] == 30
    assert baseline["serverNow"] >= now
    old = now - 80 * 86400
    # 一个时段跨平台与已有记录重叠，另一个超出了旧协议的 31 天窗口。
    pending = [
        {"platform": "Linux", "start": now - 190, "end": now - 160},
        {"platform": "iOS", "start": old, "end": old + 25},
    ]
    # 报文有一项非法时不得写入此前合法的区间，避免客户端确认状态分裂。
    invalid = pending + [{"platform": "Linux", "start": now + 30, "end": now + 40}]
    assert service.request("record_activity_batch", token=token,
                           intervals=invalid)["error"] == "invalid_interval"
    # 从独立 WebSocket 读回统计，检查前面的合法记录没有被部分提交。
    assert service.request("activity_week", token=token,
                           dayBoundaries=days)["lifetimeSeconds"] == 30
    # 模拟确认丢失，原样重发同一批。历史 25 秒不属于本周，但应进入总累计。
    for _ in range(2):
        assert service.request("record_activity_batch", token=token,
                               intervals=pending)["recorded"]
    # 两次提交都可获确认，但合计不能把第二次确认解释为新的创作时间。
    merged = service.request("activity_week", token=token, dayBoundaries=days)
    assert merged["totalSeconds"] == 40
    assert merged["lifetimeSeconds"] == 65
    # 平台维度保留自己的秒数；周与历史总量对跨平台重叠去重。
    assert merged["platformSeconds"]["Windows"] == merged["platformSeconds"]["Linux"] == 30
    assert merged["platformSeconds"]["iOS"] == 0
    # 迟到记录比原来的首次创作早，里程碑也必须在同一事务中修正。
    assert merged["milestones"]["firstActiveAt"] == old


def run_sliding_session_and_avatar_display(service):
    """不改操作系统时钟，以数据库到期点模拟续期、到期和跨设备外观。"""
    username, password = "recovery_writer", "4321"
    # 重用之前完整注册并找回过密码的账户，覆盖旧库迁移后的会话路径。
    # 两个令牌来自独立登录，不能用一个令牌模拟另一设备的设置保留。
    first, second = (service.request("login", username=username, password=password)["token"]
                     for _ in range(2))
    database = service.root / "accounts.sqlite3"
    # 存储层只保留摘要，从令牌算出同一标识，才能准确修改单一设备的夹具行。
    first_digest = hashlib.sha256(first.encode()).hexdigest()
    now = int(time.time())
    idle_limit = 30 * 86400
    days = [now - 6 * 86400 + offset * 86400 for offset in range(8)]

    # 只修改第一个设备的过期时间；第二个设备留作独立会话和持久化验证。
    with sqlite3.connect(database) as connection:
        connection.execute("UPDATE session SET expires=? WHERE digest=?",
                           (now + 30, first_digest))
    # 新进程恢复时实际调用 profile，隐含参数不应要求改用新版请求名。
    profile = service.request("profile", token=first)
    # 未设置过外观的账号在任一设备上都应采用隐藏、矩形。
    assert profile["avatarPlacement"] == 0 and profile["avatarCircular"] is False
    with sqlite3.connect(database) as connection:
        expires, = connection.execute("SELECT expires FROM session WHERE digest=?",
                                      (first_digest,)).fetchone()
        assert now + idle_limit <= expires <= int(time.time()) + idle_limit
        # 在下一个认证请求前移回临近到期，避免启动续期掩盖运行期续期的回归。
        connection.execute("UPDATE session SET expires=? WHERE digest=?",
                           (now + 30, first_digest))
    # 常规创作统计请求代表运行期后台心跳，不依赖用户再次输入密码。
    week = service.request("activity_week", token=first, dayBoundaries=days)
    with sqlite3.connect(database) as connection:
        expires, = connection.execute("SELECT expires FROM session WHERE digest=?",
                                      (first_digest,)).fetchone()
        # 使用和续期同一请求回传的服务端时钟，避免在整秒边界产生偶发差异。
        assert week["serverNow"] + idle_limit == expires

    # 匿名不能写偏好。合法会话也不能持久化空变更或非协议值。
    assert service.request("set_avatar_display", avatarPlacement=4)["error"] == "unauthorized"
    for invalid in ({}, {"avatarPlacement": 5}, {"avatarCircular": "false"}):
        assert service.request("set_avatar_display", token=first, **invalid)["error"] == "invalid_avatar"
    # 变化确认和远程读取都用同一个位置编号，避免枚举序号在协议中漂移。
    assert service.request("set_avatar_display", token=first, avatarPlacement=4)["avatarPlacement"] == 4
    # 另一设备仅修改形状，必须保留先前的布局；轮询也应返回完整外观。
    updated = service.request("set_avatar_display", token=second, avatarCircular=True)
    assert updated["avatarPlacement"] == 4 and updated["avatarCircular"] is True
    week = service.request("activity_week", token=first, dayBoundaries=days)
    assert week["avatarPlacement"] == 4 and week["avatarCircular"] is True
    # 客户端可主动保存隐藏和矩形；零与 false 都是有效值。
    hidden = service.request("set_avatar_display", token=first, avatarPlacement=0, avatarCircular=False)
    assert hidden["avatarPlacement"] == 0 and hidden["avatarCircular"] is False
    service.request("set_avatar_display", token=first, avatarPlacement=2, avatarCircular=True)
    other = service.request("login", username="writer_1", password="1111")["token"]
    # 同一服务上的另一个创作者看不到前者选择的形状及位置。
    other_profile = service.request("profile", token=other)
    assert other_profile["avatarPlacement"] == 0 and other_profile["avatarCircular"] is False

    # 正好到期时拒绝续期。在服务重启后，未过期的另一个令牌仍可使用。
    with sqlite3.connect(database) as connection:
        connection.execute("UPDATE session SET expires=? WHERE digest=?",
                           (int(time.time()), first_digest))
    assert service.request("profile", token=first)["error"] == "unauthorized"
    service.stop()
    service.start("创作者会话回归")
    profile = service.request("profile", token=second)
    assert profile["username"] == username and profile["avatarPlacement"] == 2
    assert profile["avatarCircular"] is True
    assert service.request("profile", token=first)["error"] == "unauthorized"
    # 显式退出撤销设备凭据，与正常关闭客户端后继续有效的语义不同。
    # 旧协作测试保持独立，账户请求只能在专用路径上使用。
    service.request("logout", token=second)
    assert service.request("profile", token=second)["error"] == "unauthorized"


def remove_creator_interaction_schema(database):
    """真实撤去好友和云设置表，使历史升级用例覆盖建表而非仅调整版本号。"""
    database.execute("DROP TABLE creator_room_invite")
    database.execute("DROP TABLE creator_cloud_settings")
    database.execute("DROP TABLE creator_friend")
    database.execute("DROP TABLE creator_presence")
    database.execute("DROP INDEX session_by_account")


def restore_v6_username_schema(database):
    """将两张用户名表恢复为 v6 的查重规则，保留真实会话和活动记录。

    仅修改版本号无法覆盖约束迁移。夹具实际将比较规则恢复为 NOCASE，
    并保留密码、头像和账号编号，以便升级前签发的令牌仍可读取原账号。
    """
    # 临时表只在此连接存活；替换旧表时暂停级联，保留账号和曾用名主键。
    # 返回后由调用方提交，确保服务启动时读到的版本与表结构一致。
    database.execute("PRAGMA foreign_keys=OFF")
    database.execute("BEGIN")
    # 恢复的 v6 库尚无好友及在线状态，下一次启动必须重新建表。
    remove_creator_interaction_schema(database)
    # v6 没有公开 ID。移除索引和写入触发器后，才能恢复原列集。
    database.execute("DROP TRIGGER account_assign_creator_id")
    database.execute("DROP INDEX account_creator_id")
    database.execute("ALTER TABLE account DROP COLUMN creator_id")
    for table in ("account", "account_username_history"):
        # 复用列和约束定义，只逆转用户名规则，邮箱的唯一性仍使用 NOCASE。
        schema = database.execute("SELECT sql FROM sqlite_schema WHERE name=?", (table,)).fetchone()[0]
        assert "COLLATE BINARY" in schema
        database.execute(f"CREATE TEMP TABLE saved_username_rows AS SELECT * FROM {table}")
        database.execute(f"DROP TABLE {table}")
        database.execute(schema.replace("COLLATE BINARY", "COLLATE NOCASE"))
        database.execute(f"INSERT INTO {table} SELECT * FROM saved_username_rows")
        database.execute("DROP TABLE saved_username_rows")
    # 恢复按账号及插入顺序读取历史用户名的索引，使测试从完整的 v6 布局开始。
    database.execute("CREATE INDEX account_username_history_owner "
                     "ON account_username_history(account_id,id)")
    database.execute("PRAGMA user_version=6")
    assert not database.execute("PRAGMA foreign_key_check").fetchall()


def run_username_change(service):
    """在已有账号、创作时间和两个有效令牌上验证改名及重启恢复。

    回归使用测试进程维护的账号库。两个独立登录代表一直保有令牌的两台设备，
    最后重新签发令牌验证新设备取得的固定名与旧设备一致。
    """
    current = "recovery_writer"
    password = "4321"
    first = service.request("login", username=current, password=password)["token"]
    second = service.request("login", username=current, password=password)["token"]
    now = int(time.time())
    days = [now - 6 * 86400 + index * 86400 for index in range(8)]
    # 账号来自此前的找回和离线统计用例，有实际待保留的数据和原始凭据。
    before = service.request("activity_week", token=first, dayBoundaries=days)
    assert before["lifetimeSeconds"] == 65

    # 无令牌、非法名字以及已占用用户名都不能修改现有账户。
    assert service.request("change_username", username="new_writer")["error"] == "unauthorized"
    assert service.request("change_username", token=first,
                           username=" new_writer")["error"] == "invalid_username"
    assert service.request("change_username", token=first,
                           username="writer_1")["error"] == "username_unavailable"

    # 先产生旧版服务已经改过名的账户，升级必须保留其历史归属。
    # 使用旧版可以保存的小写名称，再用正常改名请求验证仅改变大小写。
    initial_name = "new_writer"
    assert service.request("change_username", token=first,
                           username=initial_name)["activityName"] == current
    service.stop()
    path = service.root / "accounts.sqlite3"
    with sqlite3.connect(path) as database:
        restore_v6_username_schema(database)
        # 用全大写查询验证旧规则生效，升级后改按历史主键比对整行。
        account = database.execute("SELECT * FROM account WHERE username='NEW_WRITER'").fetchone()
        history = database.execute("SELECT * FROM account_username_history WHERE account_id=?",
                                   (account[0],)).fetchall()
        # 按摘要排序，迁移是否保留设备令牌和到期时间可逐行核对。
        session_query = "SELECT * FROM session WHERE account_id=? ORDER BY digest"
        sessions = database.execute(session_query, (account[0],)).fetchall()
    service.start("用户名迁移测试")
    with sqlite3.connect(path) as database:
        # 校验真实主键、表行和关联约束，账号历史仍指向同一个账户。
        # 独立的展览库也保存账号编号，仅比对显示名无法覆盖这一关联。
        # 在发出资料请求之前检查，避免客户端续期改变现场后再判断迁移结果。
        assert database.execute("PRAGMA user_version").fetchone() == (11,)
        assert not database.execute("PRAGMA foreign_key_check").fetchall()
        upgraded = database.execute("SELECT * FROM account WHERE id=?", (account[0],)).fetchone()
        assert upgraded[:-1] == account and len(upgraded[-1]) == 32
        assert database.execute("SELECT * FROM account_username_history WHERE account_id=?",
                                (account[0],)).fetchall() == history
        assert database.execute(session_query, (account[0],)).fetchall() == sessions
        # 至少包含本轮登录的两个设备，避免对比因夹具为空而形同虚设。
        assert len(sessions) >= 2

    # 使用迁移前签发的令牌，只改变当前用户名的大小写。
    # 第二台设备使用另一有效令牌查询，覆盖先前登录后刷新资料的路径。
    new_name = "New_Writer"
    changed = service.request("change_username", token=first, username=new_name)
    assert changed == {"version": 1, "username": new_name, "activityName": current}
    profile = service.request("profile", token=second)
    assert profile["username"] == new_name and profile["activityName"] == current
    # 忽略运行耗时造成的 serverNow 变化，检查已聚合的统计内容。
    assert dict_without_server_clock(
        service.request("activity_week", token=second, dayBoundaries=days)
    ) == dict_without_server_clock(before)

    # 旧名既不能继续登录，也不能被另一账号抢占，避免原批次同步给新账号。
    assert service.request("login", username=current,
                           password=password)["error"] == "invalid_credentials"
    assert service.request("register", username=current,
                           email="alias-rival@example.test")["error"] == "account_unavailable"
    other = service.request("login", username="writer_1", password="1111")["token"]
    # 活跃账户也不能利用自己的有效令牌接管别人已经改掉的名称。
    assert service.request("change_username", token=other,
                           username=current)["error"] == "username_unavailable"
    # 迁移前与迁移后保存的曾用名均须继续阻止其他账号占用相同拼写。
    assert service.request("change_username", token=other,
                           username=initial_name)["error"] == "username_unavailable"
    # 当前名和历史名的大小写变体可归另一账户，固定统计名仍独立。
    # 两次改名分别覆盖当前名字和历史名字的比较规则。
    for name in ("NEW_WRITER", "Recovery_Writer"):
        changed_other = service.request("change_username", token=other, username=name)
        assert changed_other["username"] == name and changed_other["activityName"] == "writer_1"

    service.stop()
    service.start("用户名恢复测试")
    # 实际磁盘重启后，保留原始拼写并用相同规则认证。
    # 单独验证旧名无法继续认证，曾用名仍由上述归属与查重断言覆盖。
    assert service.request("login", username=initial_name,
                           password=password)["error"] == "invalid_credentials"
    fresh = service.request("login", username=new_name, password=password)
    assert fresh["username"] == new_name and fresh["activityName"] == current
    # 账号可以改回自己的旧名。再改名后，固定名仍然来自第一次改名。
    # 包含非 ASCII 名称，确认 Unicode 原样存储。
    for name in (current, "谱师乙"):
        # 两次请求沿用最早的令牌，覆盖已有多条历史记录时的固定名选择。
        updated = service.request("change_username", token=first, username=name)
        assert updated["username"] == name and updated["activityName"] == current


def run_creator_contacts(service):
    """从两个账号、三个设备核对关注方向、邀请交接和上线状态。

    第一个账号用于操作当前工程，另一个账号同时在两台设备登录。
    邀请只绑定账号，在线则由还在发送心跳的有效会话决定。
    所有关系修改都通过真实账户协议，避免测试绕开公开标识的鉴权。
    """
    # 两个目标来自前面已经通过改名和密码恢复校验的账号。
    # 重新登录取得有效设备，避免复用在密码变更时撤销的旧令牌。
    applicant = service.request("login", username="谱师乙", password="4321")["token"]
    peer = service.request("login", username="Recovery_Writer", password="1111")["token"]
    other_device = service.request("login", username="Recovery_Writer", password="1111")["token"]
    assert service.request("creator_contacts")["error"] == "unauthorized"

    # 搜索复用当前用户名的比较规则。陌生人即使有近期心跳也不返回在线信息。
    assert service.request("creator_contacts", token=peer)["contacts"] == []
    target = service.request("creator_find", token=applicant, username="Recovery_Writer")
    sender = service.request("creator_find", token=peer, username="谱师乙")
    assert target["state"] == sender["state"] == "none"
    assert not target["online"]
    assert service.request("creator_find", token=applicant,
                           username="recovery_writer")["error"] == "not_found"

    # 以下写入只使用不随改名变化的公开编号。客户端不传发起人的身份，
    # 否则构造反向请求可能在没有第二个登录设备参与时得到互关权限。
    peer_id, applicant_id = target["creatorId"], sender["creatorId"]

    def follow(token, creator, desired=True):
        """发送绝对目标，重复点击与网络重试都不能反转当前状态。"""
        return service.request("creator_set_follow", token=token, creatorId=creator,
                               following=desired)

    def contacts(token):
        """读完整的本页快照，同时为对应设备建立有效心跳。"""
        return service.request("creator_contacts", token=token)["contacts"]

    def invite_from(token, creator):
        """直接调用服务端，测试不依赖客户端是否绘制邀请按钮。"""
        return service.request("creator_invite_room", token=token, creatorId=creator,
                               projectName="Test project")

    # 拒绝未认证的写入，也不能通过公开资料页的自身编号关注自己。
    # 布尔值必须严格检查，省略参数或把字符串当成布尔值都可能误取消。
    assert service.request("creator_set_follow", creatorId=peer_id,
                           following=True)["error"] == "unauthorized"
    assert follow(applicant, applicant_id)["error"] == "not_found"
    assert follow(applicant, peer_id, "false")["error"] == "invalid_follow"
    assert service.request("creator_set_follow", token=applicant,
                           creatorId=peer_id)["error"] == "invalid_follow"

    # 先让两端都在线。接下来的拒绝只能由关系方向决定，
    # 不能因为其中一端从未写过心跳而碰巧通过测试。
    assert not contacts(applicant)
    assert invite_from(applicant, peer_id)["error"] == "friend_unavailable"
    # 写入回执直接驱动资料页按钮，必须与随后读取的关注列表完全一致。
    # 同向重试应当继续返回单向关注，不能把自己当成回关者。
    one = follow(applicant, peer_id)
    # 单个联系人的响应外层带有协议版本，列表只在数组外提供一次版本号。
    # 精确比较公开字段可以发现意外带出的账户编号、令牌或其他私有信息。
    listed = {key: one[key] for key in ("creatorId", "username", "state", "online")}
    assert one["state"] == "following" and one["online"]
    # 在已有关系上重试无效写入，确保校验发生在改动数据之前。
    # 空表上的错误响应不足以证明服务没有把缺少的字段解释为取消。
    assert service.request("creator_set_follow", token=applicant,
                           creatorId=peer_id)["error"] == "invalid_follow"
    assert contacts(applicant) == [listed]
    # 即使服务端已经提交过同一方向，也必须允许客户端安全重放。
    assert follow(applicant, peer_id) == one
    assert contacts(applicant) == [listed]
    assert service.request("creator_find", token=applicant, username="Recovery_Writer") == one
    # 对方收到的是关注而非申请。其列表应保持为空，精确查找仍按未关注处理，
    # 尤其不能借本人刚写过的心跳反向推断在线状态。
    assert not contacts(peer)
    assert service.request("creator_find", token=peer, username="谱师乙") == sender
    assert invite_from(applicant, peer_id)["error"] == "friend_unavailable"
    assert invite_from(peer, applicant_id)["error"] == "friend_unavailable"
    # 没有主动关注的一方提交取消时，不能删除另一方已有的单向意愿。
    assert follow(peer, applicant_id, False)["state"] == "none"
    assert contacts(applicant) == [listed]

    # 仅反方向的主动关注才建立互关。这一状态也兼容旧版已接受的好友行。
    # 重复设置互关的一端不能降低对方权限或写出第二条记录。
    assert follow(peer, applicant_id)["state"] == "mutual"
    assert follow(applicant, peer_id)["state"] == "mutual"
    for token, expected in ((peer, applicant_id), (applicant, peer_id)):
        rows = contacts(token)
        assert len(rows) == 1 and rows[0]["state"] == "mutual"
        assert rows[0]["creatorId"] == expected and rows[0]["online"]
    # 游标从上一页末项之后开始。不应从反向索引再次读到同一个账号。
    assert service.request("creator_contacts", token=applicant, after=peer_id)["contacts"] == []

    # 已经弹出邀请时由接收方取消关注。旧弹窗即使来不及撤下，
    # 也不能继续接受或者在恢复互关后重新交接同一邀请。
    stale = invite_from(applicant, peer_id)["inviteId"]
    assert follow(peer, applicant_id, False)["state"] == "none"
    assert contacts(applicant) == [listed] and not contacts(peer)
    assert follow(peer, applicant_id)["state"] == "mutual"
    assert service.request("creator_respond_room_invite", token=peer,
                           inviteId=stale, accept=True)["error"] == "not_found"

    # 模拟房主已经收到同意，但尚未把房间号写回服务的时间段。
    # 由原发起人取消关注，覆盖配对记录的另一端和另一种降级方向。
    stale = invite_from(applicant, peer_id)["inviteId"]
    assert service.request("creator_respond_room_invite", token=peer,
                           inviteId=stale, accept=True)["updated"]
    removed = follow(applicant, peer_id, False)
    assert removed["state"] == "none" and not removed["online"]
    assert not contacts(applicant) and contacts(peer)[0]["state"] == "following"
    assert service.request("creator_publish_invite_room", token=applicant,
                           inviteId=stale, roomId="ROOM123456")["error"] == "not_found"
    # 服务端清理需要覆盖双方视图。不能只靠隐藏申请按钮实现失效。
    for token in (applicant, peer):
        assert not service.request("creator_room_invites", token=token)["invitations"]
    # 最后一个方向取消后恢复完全陌生。重新关注的顺序与第一次相反，
    # 避免把内部编号较小的一方错误当作固定发起者。
    assert follow(peer, applicant_id, False)["state"] == "none"
    assert not contacts(peer)
    assert follow(peer, applicant_id)["state"] == "following"
    assert follow(applicant, peer_id)["state"] == "mutual"

    # 协作凭据只在明确接受及实际开房后分阶段交接，从未公开给陌生人。
    invite = service.request("creator_invite_room", token=applicant,
                             creatorId=peer_id, projectName="Test project")["inviteId"]
    # 房间凭据不能出现在待接受的任何一方快照。双方即使互关，
    # 也必须让受邀者先明确选择接受，不能直接启动房间交接。
    sender_row = service.request("creator_room_invites", token=applicant)["invitations"][0]
    incoming_row = service.request("creator_room_invites", token=peer)["invitations"][0]
    # 同一个邀请在两端展示不同的对方资料，交接时依靠编号对应，
    # 不使用当前用户名或列表中的次序来猜测受邀对象。
    assert sender_row["inviteId"] == incoming_row["inviteId"] == invite
    assert sender_row["username"] == "Recovery_Writer"
    assert incoming_row["username"] == "谱师乙"
    assert sender_row["outgoing"] and not incoming_row["outgoing"]
    assert "inviteKey" not in sender_row and "inviteKey" not in incoming_row
    # 互关只允许发起邀请，不允许越过对方确认直接进入工程。
    # 检查发送者既不能代为接受，也不能在等待期间抢先发布地址。
    assert service.request("creator_respond_room_invite", token=applicant,
                           inviteId=invite, accept=True)["error"] == "not_found"
    assert service.request("creator_publish_invite_room", token=applicant,
                           inviteId=invite, roomId="ROOM123456")["error"] == "not_found"
    assert service.request("creator_respond_room_invite", token=peer,
                           inviteId=invite, accept=True)["updated"]
    assert service.request("creator_publish_invite_room", token=peer,
                           inviteId=invite, roomId="ROOM123456")["error"] == "not_found"
    # 接受后先向房主交付建房凭据。被邀请方此时尚无确定的房号，
    # 提前交付可能让旧的客户端拿着新凭据进入前一次房间。
    accepted = service.request("creator_room_invites", token=applicant)["invitations"][0]
    assert len(accepted["inviteKey"]) == 64 and "roomId" not in accepted
    assert "inviteKey" not in service.request("creator_room_invites",
                                              token=peer)["invitations"][0]
    assert service.request("creator_publish_invite_room", token=applicant,
                           inviteId=invite, roomId="ROOM123456")["updated"]
    # 正式房号只允许绑定一次，检查两个设备看到的是同一份交接材料。
    # 在下一次心跳之前也不能通过重复提交悄悄重定向房间。
    ready = service.request("creator_room_invites", token=peer)["invitations"][0]
    assert ready["roomId"] == "ROOM123456" and ready["inviteKey"] == accepted["inviteKey"]
    assert service.request("creator_publish_invite_room", token=applicant,
                           inviteId=invite, roomId="ROOM123457")["error"] == "not_found"

    # 消息正文从未交给账号服务。其它账号使用相同摘要也不能替原署名授权。
    # 互关时双方都知道公开编号，私聊署名仍必须与签发令牌的主体相符。
    # 先让对方提交相同摘要，再让真正署名者提交，排除以先到者为准的实现。
    fingerprint = "1" * 64
    candidate = {"fingerprint": fingerprint, "username": "谱师乙"}
    assert service.request("creator_attest_chat", fingerprints=[fingerprint])["error"] == "unauthorized"
    assert service.request("creator_attest_chat", token=peer, creatorId=applicant_id,
                           fingerprints=[fingerprint])["updated"]
    assert service.request("creator_chat_authors", messages=[candidate])["authors"] == [None]
    assert service.request("creator_attest_chat", token=applicant,
                           fingerprints=[fingerprint])["updated"]
    # 批量解析必须按原下标返回。即使用户名相同，未确认的摘要也要留空。
    # 公开署名仅返回展示身份，不应把请求者与作者之间的关注方向附在结果里。
    authors = service.request("creator_chat_authors", messages=[
        candidate, {**candidate, "fingerprint": "2" * 64}
    ])["authors"]
    assert set(authors[0]) == {"creatorId", "username", "avatarDigest"}
    assert authors[0]["creatorId"] == applicant_id and authors[1] is None

    # 房号已就绪但访客还没读取时也可能解除互关。
    # 服务不能抹掉已交付的密钥，但必须停止向后来轮询的设备分发该密钥。
    # 这里验证未进入房间的交接，不改变已经进行中的协作会话。
    assert follow(peer, applicant_id, False)["state"] == "none"
    assert not service.request("creator_room_invites", token=other_device)["invitations"]
    # 恢复互关并从另一个设备登录态发起邀请，验证授权与账号绑定。
    # 前面的房主在此轮成为收件人，避免单向测试掩盖排序端点错误。
    assert follow(other_device, applicant_id)["state"] == "mutual"
    # 原设备恢复的互关可由同一账户的另一设备使用。
    # 一旦解除过互关，重新建立时必须创建新的编号，避免复用失效邀请。
    reverse = invite_from(other_device, applicant_id)["inviteId"]
    assert reverse != invite
    assert service.request("creator_respond_room_invite", token=applicant,
                           inviteId=reverse, accept=False)["updated"]
    # 被拒绝不会导致自动取消关注，双方依旧具备下一次邀请的关系条件。
    assert contacts(applicant)[0]["state"] == "mutual"

    # 在第三台设备上主动拉取关注列表，确保它确实已经有独立心跳。
    # 一个设备退出后仍能看到另一设备在线；最后一份会话撤销后立即生效。
    # 此时双方仍互关，邀请失败应当来自在线检查，不能顺带删除关注关系。
    assert service.request("creator_contacts", token=other_device)["contacts"][0]["online"]
    # 退出只让当前设备的心跳失效，不能把整个账号标记为离线。
    # 不等在线窗口自然过期，立即查询以测试撤销令牌与心跳的关联。
    assert service.request("logout", token=peer)["revoked"]
    assert service.request("creator_contacts", token=applicant)["contacts"][0]["online"]
    assert service.request("logout", token=other_device)["revoked"]
    # 检查完整关系而非仅检查一个布尔值，区分离线和被移除。
    # 同时核对搜索投影，防止资料卡与列表在最后设备离线后给出矛盾状态。
    offline = contacts(applicant)[0]
    assert not offline["online"] and offline["state"] == "mutual"
    assert service.request("creator_find", token=applicant,
                           username="Recovery_Writer") == dict(offline, version=1)
    assert service.request("creator_invite_room", token=applicant,
                           creatorId=peer_id, projectName="Test project")["error"] == "friend_unavailable"


def run_cloud_creator_settings(service):
    """模拟两台设备从一个旧版本确认，验证过期操作与未授权读取。"""
    owner = service.request("login", username="谱师乙", password="4321")["token"]
    device = service.request("login", username="谱师乙", password="4321")["token"]
    other = service.request("login", username="Recovery_Writer", password="1111")["token"]
    assert service.request("creator_settings_meta")["error"] == "unauthorized"
    first = service.request("creator_settings_meta", token=owner)
    assert first == {"version": 1, "revision": 0, "updatedAt": 0}
    assert service.request("creator_settings_get", token=owner,
                           revision=0)["error"] == "settings_missing"

    # 内容超过普通账户帧大小，覆盖写入与回读的独立大小限制。
    settings = {"reverseScroll": False, "palette": "測" * 3000}
    create = service.request("creator_settings_put", token=owner,
                             revision=0, settings=settings)
    assert create["revision"] == 1 and create["updatedAt"] > 0
    assert service.request("creator_settings_meta", token=device) == create
    assert service.request("creator_settings_get", token=device,
                           revision=1)["settings"] == settings
    assert service.request("creator_settings_get", token=other,
                           revision=1)["error"] == "settings_missing"

    # 第二台设备提交后，第一台设备先前确认过的上传和下载都必须重新确认。
    next_settings = {"reverseScroll": True}
    latest = service.request("creator_settings_put", token=device,
                             revision=1, settings=next_settings)
    assert latest["revision"] == 2 and latest["updatedAt"] >= create["updatedAt"]
    assert service.request("creator_settings_put", token=owner, revision=1,
                           settings=settings)["error"] == "settings_changed"
    assert service.request("creator_settings_get", token=owner,
                           revision=1)["error"] == "settings_changed"
    assert service.request("creator_settings_put", token=owner, revision=2,
                           settings="invalid")["error"] == "invalid_settings"
    # 重启后从真实数据库恢复，而不是从服务进程内存继续返回最近写入。
    service.stop()
    service.start("同步设置恢复")
    assert service.request("creator_settings_get", token=owner,
                           revision=2)["settings"] == next_settings


def main():
    """用临时证书和零端口运行，不依赖外部 SMTP 或创建真实用户。"""
    executable = str(Path(sys.argv[1]).resolve())
    probe = str(Path(sys.argv[2]).resolve()) if len(sys.argv) > 2 else None
    openssl = sys.argv[3] if len(sys.argv) > 3 else "openssl"
    # 命令和程序路径从 CTest 传入，也可手动在带依赖的开发环境运行。
    with tempfile.TemporaryDirectory(prefix="mmm-activity-") as directory:
        # 证书、日志、SQLite 文件及备份都只存在于本次临时目录。
        # 证书包含 DNS SAN，避免测试仅碰巧通过传统 CN 回退。
        root = Path(directory)
        certificate = root / "certificate.pem"
        key = root / "key.pem"
        subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                        "-keyout", key, "-out", certificate, "-days", "1",
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"],
                       check=True, capture_output=True)
        # 密钥没有交互口令，服务需无人值守启动；临时目录限制本机其他用户读取。
        with MailServer(certificate, key) as mailbox:
            # 邮件中继先于服务准备好，服务退出时仍保留中继以便完成尾部投递。
            worker = threading.Thread(target=mailbox.serve_forever, daemon=True)
            # 生命周期由主线程控制，网络处理线程不决定何时结束测试进程。
            worker.start()
            service = Service(executable, root, mailbox, probe)
            try:
                # 异常继续由 CTest 报告，这里只负责保证夹具清理。
                run(service)
                run_passwords(service)
                run_password_recovery(service)
                run_password_change(service)
                run_offline_creation(service)
                run_sliding_session_and_avatar_display(service)
                run_username_change(service)
                run_creator_contacts(service)
                run_cloud_creator_settings(service)
            finally:
                # 无论哪个断言失败都关闭两套服务，避免影响下一次用例。
                service.stop()
                mailbox.shutdown()


if __name__ == "__main__":
    main()
