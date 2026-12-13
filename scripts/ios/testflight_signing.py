"""自托管 Mac 的分发身份。只有轮换时才向 Apple 申请证书，不修改其他应用的签名材料。"""

import base64
import contextlib
import datetime
from pathlib import Path
import plistlib
import secrets
import shlex
import subprocess
import tempfile
import uuid

import testflight_connect as asc

# 目录位于检出树之外，Runner 用户独占。当前代由一个符号链接决定，
# 不能先替换证书再替换描述文件，否则掉电后会留下无效组合。
ROOT = Path.home() / ".config/mmm-testflight/distribution"
PROFILE = "appstore.mobileprovision"
# 到达边界即申请，给周检因 Runner 离线而推迟留出余量。
WINDOW = datetime.timedelta(days=30)


def tool(*args, data=None):
    """所有工具都不经过 shell。密码只通过标准输入传给 OpenSSL。"""
    # CalledProcessError 可能携带临时钥匙串参数，调用者只报告工具名和退出码。
    # 无输入的命令也关闭标准输入，禁止在 Runner 中退回交互式密码提示。
    return subprocess.check_output(args, input=data or b"")


def decode(directory):
    """仅解码 Runner 上的描述文件，不能用文件修改时间推算失效时间。"""
    # security 从固定文件读取原始 CMS，不从工作流输出或参数恢复授权内容。
    return plistlib.loads(tool("security", "cms", "-D", "-i", directory / PROFILE))


def renewal_due(profile, now):
    """取证书和描述文件中更早的截止时间，同时覆盖离线数周后补跑。"""
    # App Store 描述文件只绑定一张分发证书，不能猜测多张证书中实际使用的身份。
    cert, = profile["DeveloperCertificates"]
    # checkend 按证书的 notAfter 和当前时钟比较，不解析受系统语言影响的日期字符串。
    # 损坏的证书不应触发新申请，因此先单独验证 DER 能否解析。
    tool("openssl", "x509", "-inform", "DER", "-noout", data=cert)
    # 证书期限与配置文件的 UTC 日期独立。证书提前到期也必须触发轮换。
    expiry = subprocess.run(["openssl", "x509", "-inform", "DER", "-noout",
                             "-checkend", str(int(WINDOW.total_seconds()))],
                            input=cert, stdout=subprocess.DEVNULL)
    asc.check(expiry.returncode in (0, 1), "无法检查证书有效期")
    return expiry.returncode == 1 or profile["ExpirationDate"] <= now + WINDOW


def issue(api, directory, bundle, password):
    """按上一代 UUID 固定暂存目录。失败恢复时使用同一私钥，先回读再申请。"""
    # 写入团队证书之前先核对应用和外测组，避免密钥配置串到其他团队。
    asc.verify_target(api, bundle)
    app, = api.rows("bundleIds", {"identifier": bundle})
    directory.mkdir(mode=0o700, exist_ok=True)
    key = directory / "key.pem"
    # 私钥仅在本机生成，落盘前加密。申请失败不能删除私钥，否则无法认领已签发证书。
    if not key.exists():
        # 只原子接收完整生成的密钥。若生成命令中断，旧的暂存文件可以覆写。
        staged = directory / "staged.pem"
        tool("openssl", "genrsa", "-aes256", "-passout", "stdin", "-out", staged, "2048",
             data=password)
        staged.replace(key)
    # 使用公钥而非证书的有效期或显示名称辨认同一次申请。
    public = tool("openssl", "pkey", "-in", key, "-passin", "stdin", "-pubout", data=password)

    # 证书 POST 若在响应途中断开，下次通过公钥精确找回，不能按名称猜测最新一张。
    # 不撤销旧证书，团队超过名额时保留现场，由管理员决定如何处理。
    def matches(cert):
        # 只读取公开证书，私钥和解锁口令不会作为 API 请求内容。
        der = base64.b64decode(cert["attributes"]["certificateContent"], validate=True)
        return tool("openssl", "x509", "-inform", "DER", "-pubkey", "-noout", data=der) == public

    cert = next((c for c in api.rows("certificates", {"certificateType": "DISTRIBUTION"})
                 if matches(c)), None)
    if not cert:
        # 仅提交带有本机公钥的 PKCS#10 请求，证书类型固定为 Apple Distribution。
        csr = tool("openssl", "req", "-new", "-sha256", "-key", key, "-passin", "stdin",
                   "-subj", "/CN=MMM TestFlight Distribution", data=password)
        cert = api.request("certificates", "POST", dict(type="certificates", attributes=dict(
            certificateType="DISTRIBUTION", csrContent=csr.decode("ascii"))))["data"]
        asc.check(matches(cert), "Apple 返回的证书与本机私钥不匹配")

    # 描述文件同样先查后建，名称包含本次证书 ID，不能与现有开发文件混用。
    name = "MMM TestFlight Runner " + cert["id"]
    rows = list(api.rows("profiles", {"name": name, "profileType": "IOS_APP_STORE"}))
    # 列表页不保证含完整 CMS，恢复分支须按资源 ID 再读详情。
    # 接口按证书 ID 派生的名称过滤。多条匹配属于状态冲突，禁止自动挑选。
    if rows:
        row, = rows
        attrs = api.request("profiles/" + row["id"])["data"]["attributes"]
    else:
        # 限定单一 Bundle ID 和证书，不请求企业或特定设备的安装权限。
        links = dict(bundleId=dict(data=dict(type="bundleIds", id=app["id"])),
                     certificates=dict(data=[dict(type="certificates", id=cert["id"])]))
        attrs = api.request("profiles", "POST", dict(type="profiles", relationships=links,
                            attributes=dict(name=name, profileType="IOS_APP_STORE")))["data"]["attributes"]
    # 仅写入暂存代。有效期、团队、应用和私钥还要交给本机签名校验。
    asc.check(attrs["profileState"] == "ACTIVE", "分发描述文件不可用")
    (directory / PROFILE).write_bytes(base64.b64decode(attrs["profileContent"], validate=True))


@contextlib.contextmanager
def keychain(directory, cert, password):
    """短时导入私钥。只把临时钥匙串加入搜索列表，结束时恢复原顺序。"""
    # 只读现有登录钥匙串的路径，不尝试解锁或调整其中任何密钥的访问权限。
    # 路径可能包含空格，按 security 输出的引号拆分后再传入独立参数。
    original = shlex.split(tool("security", "list-keychains", "-d", "user").decode())
    asc.check(original, "不能确定 macOS 钥匙串搜索列表")
    # 每次在系统私有临时目录下创建新身份，不能复用上次导出留下的钥匙串。
    with tempfile.TemporaryDirectory() as tmp:
        kc = Path(tmp) / "mmm.keychain-db"
        p12 = Path(tmp) / "signing.p12"
        # 中间包与钥匙串各使用本次随机值，持久口令不会出现在命令行或子进程环境。
        token = secrets.token_hex(32)
        pin = secrets.token_hex(32)
        # OpenSSL 会校验证书与私钥是否成对。错误口令或错配应在接触钥匙串前失败。
        pem = tool("openssl", "x509", "-inform", "DER", data=cert)
        (Path(tmp) / "cert.pem").write_bytes(pem)
        # macOS security import 需要兼容旧版 PKCS#12 的编码，临时目录仅当前用户可读。
        tool("openssl", "pkcs12", "-export", "-legacy", "-in", Path(tmp) / "cert.pem",
             "-inkey", directory / "key.pem", "-passin", "stdin", "-passout", "pass:" + pin,
             "-out", p12, data=password)
        tool("security", "create-keychain", "-p", token, kc)
        try:
            # 强制终止或宿主休眠时不能依靠 finally，另设自动锁定上限。
            tool("security", "set-keychain-settings", "-lut", "1800", kc)
            tool("security", "unlock-keychain", "-p", token, kc)
            tool("security", "import", p12, "-k", kc, "-P", pin, "-T", "/usr/bin/codesign")
            # 导入成功即清除传输副本，不等 Apple 网络请求完成。
            p12.unlink()
            # 分区授权只作用于新建的空钥匙串，不能对 login.keychain-db 批量改 ACL。
            tool("security", "set-key-partition-list", "-S", "apple-tool:,apple:,codesign:",
                 "-s", "-k", token, kc)
            # 导出阶段由 Xcode 子进程重新查找身份，搜索列表必须持续到导出结束。
            tool("security", "list-keychains", "-d", "user", "-s", kc, *original)
            yield tool("security", "find-identity", "-v", "-p", "codesigning", kc).decode()
        finally:
            # 导出失败也须清理，避免后续普通编译找到一把仍可用的分发私钥。
            try:
                tool("security", "delete-keychain", kc)
            finally:
                # 删除失败时也不能让后续桌面任务继承这次的搜索顺序。
                tool("security", "list-keychains", "-d", "user", "-s", *original)


@contextlib.contextmanager
def prepare(bundle, signing_info, password):
    """每周和发布前共用。首次部署须有受信任的基线，目录消失不能自动创建新身份。"""
    asc.check(password and "\n" not in password, "缺少有效的 MMM_IOS_SIGNING_PASSWORD")
    # OpenSSL 从标准输入读取一行。口令由受保护环境提供，不是用户登录密码。
    secret = password.encode() + b"\n"
    current = ROOT / "current"
    asc.check(current.is_symlink(), "请先在 Mac 安装 MMM 分发身份")
    # 当前代路径来自首次部署或本脚本创建的相对链接，不由工作流输入指定。
    directory = current.resolve(strict=True)
    # 检查现有私钥口令，防止误配置时用新口令签发下一代而无法回退。
    asc.check(directory.parent == ROOT, "签名目录不在受控路径内")
    tool("openssl", "pkey", "-in", directory / "key.pem", "-passin", "stdin", "-noout", data=secret)
    profile = decode(directory)
    now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
    # 只在有效期窗口内调用写接口。周检与发布工作流共享同一并发组。
    renew = renewal_due(profile, now)
    if renew:
        # 失效后仍可从现有 CMS 读取原团队，不能把换密钥等同于换开发者账号。
        previous_team = profile["TeamIdentifier"]
        # 按上一代 UUID 隔离重试的暂存材料，避免把历史密钥当作新申请的密钥。
        directory = ROOT / ("after-" + str(uuid.UUID(profile["UUID"])))
        issue(asc.Connect(), directory, bundle, secret)
        # 申请接口的响应不能直接作为生产身份，还要按实际描述文件回读验证。
        profile = decode(directory)
        asc.check(profile["TeamIdentifier"] == previous_team and not renewal_due(profile, now),
                  "新签名身份团队不符或即将过期")
    # 每次检查都实际导入，验证解密和证书链。只允许描述文件指定的苹果分发身份。
    cert, = profile["DeveloperCertificates"]
    with keychain(directory, cert, secret) as identities:
        # 与真实归档共用授权检查，不允许周检接受实际发布无法采用的身份。
        signing_info(profile, identities, distribution=True)
        # Xcode 按 UUID 查找分发描述文件。已安装的同名文件不得被隐式覆盖。
        folder = Path.home() / "Library/Developer/Xcode/UserData/Provisioning Profiles"
        folder.mkdir(parents=True, exist_ok=True)
        target = folder / (str(uuid.UUID(profile["UUID"])).upper() + ".mobileprovision")
        raw = (directory / PROFILE).read_bytes()
        # 首次安装借助同目录原子替换，防止任务中断留下残缺 CMS。
        if not target.exists():
            # 临时文件不使用描述文件后缀，避免被 Xcode 当成第二份同名配置。
            staged = target.with_suffix(".mmm-tmp")
            staged.write_bytes(raw)
            staged.replace(target)
        asc.check(target.read_bytes() == raw, "已安装的同 UUID 描述文件内容不符")
        if renew:
            # 保留上一代以便回退。新代安装并通过身份检查后，才原子切换入口。
            link = ROOT / ".next"
            link.unlink(missing_ok=True)
            link.symlink_to(directory.name)
            link.replace(current)
        # 周检日志仅输出截止时间，不包含证书主体、团队账号或任何私钥信息。
        print("MMM 分发身份检查通过，描述文件到期时间", profile["ExpirationDate"], "UTC")
        # 上层退出签名区后再访问外测状态，Apple 处理期间不持有签名身份。
        yield directory / PROFILE
