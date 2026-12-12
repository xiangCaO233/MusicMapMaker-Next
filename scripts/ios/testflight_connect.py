"""针对 MMM 的 App Store Connect 客户端。只处理 iOS 构建和已有的外测群组。"""

import base64
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode
from urllib.request import build_opener, HTTPRedirectHandler, Request

# 固定应用和外测组。即使密钥可访问其他项目，也不接受工作流传入任意发布目标。
# 群组重建时必须重新核对标识，不能把同名内部组当作外部组。
APP_ID = "6846509764"
GROUP_ID = "33c39836-3fd8-4e03-93ea-88f1e66ca104"
ROOT = "https://api.appstoreconnect.apple.com/v1/"
NOTES = "欢迎随意体验谱面编辑、播放和导出功能。有问题或建议，随时可以通过 TestFlight 反馈。"

# 使用 Xcode 自带的 CryptoKit，避免在持有密钥的 Runner 上临时安装第三方包。
# Apple JWT 使用定长 r || s 签名，不能直接拼接 openssl 默认的 DER 输出。
# 源码不插入任何密钥内容。待签名消息从标准输入读取，返回值只有原始签名。
SIGN = """
import CryptoKit
import Foundation
let path = ProcessInfo.processInfo.environment["MMM_ASC_KEY_PATH"]!
let pem = try String(contentsOfFile: path, encoding: .utf8)
let key = try P256.Signing.PrivateKey(pemRepresentation: pem)
let message = FileHandle.standardInput.readDataToEndOfFile()
FileHandle.standardOutput.write(try key.signature(for: message).rawRepresentation)
"""


def check(ok, reason):
    """仅使用不含凭据和网络响应正文的错误提示。"""
    if not ok:
        sys.exit(reason)


def encode(raw):
    """JWT 各段都使用不带补位符的 URL 安全编码。"""
    return base64.urlsafe_b64encode(raw).rstrip(b"=")


class NoRedirect(HTTPRedirectHandler):
    """阻止标准库携带认证头跟随重定向，分页也只接受 Apple 原站。"""

    # 默认实现会复制请求头。即使来自有效的 Apple HTTPS 响应，
    # 也不能让重定向目标决定持有者令牌的接收方。
    def redirect_request(self, *args):
        return None


class Connect:
    """每次运行只在内存中复用一个短期团队令牌。"""

    def __init__(self):
        # 所有私钥都在检出目录之外。拒绝不完整配置和意外开放的文件权限。
        path = Path(os.getenv("MMM_ASC_KEY_PATH", ""))
        self.kid = os.getenv("MMM_ASC_KEY_ID")
        self.issuer = os.getenv("MMM_ASC_ISSUER_ID")
        check(self.kid and self.issuer and path.is_absolute() and path.is_file(),
              "请配置 MMM_ASC_KEY_PATH、MMM_ASC_KEY_ID 和 MMM_ASC_ISSUER_ID")
        check(not path.stat().st_mode & 0o077, "请将团队私钥文件权限设为 600")
        # 令牌首次使用时才签发。避免本地归档或单元测试触发钥匙串与外部工具。
        self.refresh_at = 0
        self.http = build_opener(NoRedirect)

    def token(self):
        """Apple 可能处理较久，令牌在到期前刷新，绝不落盘。"""
        now = int(time.time())
        if now >= self.refresh_at:
            # 令牌只在上传查询、状态回读和群组操作间复用，签名失败不退回个人账号。
            header = dict(alg="ES256", kid=self.kid, typ="JWT")
            claims = dict(iss=self.issuer, iat=now, exp=now + 900, aud="appstoreconnect-v1")
            msg = b".".join(encode(json.dumps(obj).encode()) for obj in (header, claims))
            # 私钥只交给当前机器的 Swift 工具，标准错误不进入公开日志。
            # 签名长度不匹配时不能把带有工具提示的输出拼入 Authorization。
            proc = subprocess.run(["xcrun", "swift", "-e", SIGN], input=msg,
                                  capture_output=True, timeout=90)
            check(proc.returncode == 0 and len(proc.stdout) == 64, "CryptoKit 签名失败，请检查团队密钥")
            self.jwt = (msg + b"." + encode(proc.stdout)).decode()
            self.refresh_at = now + 780
        return self.jwt

    def request(self, path, method="GET", data=None):
        """写请求失败时不自动重放。恢复入口先读回服务器状态再决定下一步。"""
        # 首次请求由固定资源路径组成，翻页则使用服务器提供的完整地址。
        # 结尾的斜杠使域名前缀相似的其他主机无法通过检查。
        url = path if path.startswith("https://") else ROOT + path
        check(url.startswith(ROOT), "拒绝非 Apple 的分页地址")
        body = None if data is None else json.dumps({"data": data}).encode()
        # 处理构建期间偶发的网络失败只重试只读请求。不能把查询失败当成空库。
        for attempt in range(3):
            # 每次重试都重新检查有效期，避免退避刚好跨过令牌寿命。
            req = Request(url, data=body, method=method, headers={
                "Authorization": "Bearer " + self.token(), "Content-Type": "application/json"})
            try:
                with self.http.open(req, timeout=40) as response:
                    # 添加群组关系成功时返回 204，只有查询必须带 data。
                    return json.loads(response.read() or b"{}")
            except (HTTPError, URLError, TimeoutError) as error:
                # Apple 返回的详细信息可能包含团队资料。保留 HTTP 状态和错误码供定位。
                status = getattr(error, "code", 0)
                if method != "GET" or attempt == 2 or status not in (0, 429, 500, 502, 503, 504):
                    code = ""
                    if isinstance(error, HTTPError):
                        match = re.search(rb'"code"\s*:\s*"([A-Z0-9_.-]+)"', error.read(4096))
                        code = match[1].decode() if match else ""
                    sys.exit(f"App Store Connect {method} {url.split('?')[0]} 失败 {status} {code}")
                # 等待仅发生在命令行发布阶段，绝不阻塞编辑器。
                time.sleep(3 * (attempt + 1))

    def rows(self, path, filters=None):
        """逐页遍历，不能假设最新上传的记录一定具有最大的构建号。"""
        query = {f"filter[{k}]": v for k, v in (filters or {}).items()}
        link = path + "?" + urlencode(query)
        while link:
            result = self.request(link)
            # 缺少 data 或 links 表示响应格式有误，宁可停止也不能少算一页。
            yield from result["data"]
            link = result["links"].get("next")
            # 绝对地址在下一次请求发送令牌之前再次校验。
            check(not link or link.startswith(ROOT), "异常的 Apple 分页地址")


def verify_target(api, bundle):
    """在签名上传前确认团队、应用和外测群组均匹配。"""
    app = api.request(f"apps/{APP_ID}")["data"]
    check(app["attributes"]["bundleId"] == bundle, "Apple 应用标识与构建目标不符")
    groups = api.rows("betaGroups", {"app": APP_ID, "name": "MMM Beta"})
    # 防止同名群组或删除后重建的群组接收本次构建。
    check(any(g["id"] == GROUP_ID and g["attributes"]["isInternalGroup"] is False
              for g in groups), "未找到已授权的 MMM Beta 外测群组")


def builds(api, version, number=None, pending=False):
    """同时限定平台、营销版本和应用，排除同团队的其他构建。"""
    filters = {"app": APP_ID, "preReleaseVersion.platform": "IOS",
               "preReleaseVersion.version": version}
    if number is not None:
        filters["version"] = number
    # 由服务端过滤在审状态，避免逐个读取历史构建造成请求放大。
    # 这里使用审核记录的枚举名，和 buildBetaDetail 的外测状态名不同。
    if pending:
        filters["betaAppReviewSubmission.betaReviewState"] = "WAITING_FOR_REVIEW,IN_REVIEW"
    return api.rows("builds", filters)


def next_number(api, directory, app, version):
    """按当前营销版本递增，保留手工上传和本机未上传归档占用的构建号。"""
    # 离线归档只避开本机已有文件。需要上传时还要考虑 Apple 正在处理的记录。
    # 精确匹配版本前缀，避免相近的补丁版本占用同一号段。
    prefix = f"{app}-{version}-"
    # 仅根据当前输出目录的归档名判断占用，不打开归档中的签名材料。
    # 归档失败时的暂存目录没有最终文件名，因此不会人为增加序号。
    values = [p.stem[len(prefix):] for p in directory.glob(prefix + "*.xcarchive")]
    if api:
        values.extend(b["attributes"]["version"] for b in builds(api, version))
        # buildUploads 比 builds 更早可见，失败的上传也保守地跳过该号码。
        filters = {"platform": "IOS", "cfBundleShortVersionString": version}
        values.extend(u["attributes"]["cfBundleVersion"]
                      for u in api.rows(f"apps/{APP_ID}/buildUploads", filters))
    # 无法理解三段式等外部编号时停止，禁止回绕或静默把未知格式视为零。
    check(all(re.fullmatch(r"[1-9][0-9]{0,3}", v) for v in values), "已有构建号不符合 1 到 9999 约定")
    number = max(map(int, values), default=0) + 1
    check(number <= 9999, "本版本构建号已耗尽，请更新 APPVER")
    return str(number)


def wait_for_build(api, version, number):
    """轮询精确构建，不拿最新一条代替本次刚上传但尚未可见的包。"""
    # 从 Xcode 返回后开始计时。网络在传输成功后仍可能暂时查不到构建。
    # 单调时钟避免宿主自动校时导致错误超时或一直占用原生 Runner。
    deadline = time.monotonic() + 1800
    while time.monotonic() < deadline:
        rows = list(builds(api, version, number))
        check(len(rows) <= 1, "同版本和构建号返回了多个结果")
        if rows:
            attrs = rows[0]["attributes"]
            check(attrs["version"] == number and not attrs["expired"], "构建号不匹配或构建已过期")
            state = attrs["processingState"]
            # 只有允许 App Store 分发的包才能交给外部测试员。
            # 内部专用包不能在此处转换受众，必须使用正确导出选项重新打包。
            if state == "VALID":
                check(attrs["buildAudienceType"] == "APP_STORE_ELIGIBLE", "构建仅限内部测试")
                return rows[0]
            # 无效和处理失败的构建不能靠循环重试变成可用包。
            check(state == "PROCESSING", f"Apple 处理失败 {state}")
        time.sleep(30)
    sys.exit("等待 Apple 处理超时，请核对上传记录后按原构建号恢复外测")


def configure_beta(api, build_id, detail):
    """补齐测试说明、自动通知和群组关系。恢复时保留管理员已填写的内容。"""
    build = {"type": "builds", "id": build_id}
    relation = {"build": {"data": build}}
    # 未填写测试说明时沿用首版文案。不要覆盖其他语言或本次专用的测试说明。
    locales = api.rows(f"builds/{build_id}/betaBuildLocalizations")
    zh = next((row for row in locales if row["attributes"]["locale"].lower() == "zh-hans"), None)
    # 新建时通过关系指定归属；已存在的空白翻译必须按本地化记录 ID 补齐。
    if not zh:
        api.request("betaBuildLocalizations", "POST",
                    dict(type="betaBuildLocalizations", relationships=relation,
                         attributes=dict(locale="zh-Hans", whatsNew=NOTES)))
    elif not (zh["attributes"].get("whatsNew") or "").strip():
        api.request("betaBuildLocalizations/" + zh["id"], "PATCH",
                    dict(type="betaBuildLocalizations", id=zh["id"], attributes=dict(whatsNew=NOTES)))
    # 在提交审核之前开启自动通知。不会创建公开链接，也不会修改测试员名单。
    if not detail["attributes"]["autoNotifyEnabled"]:
        api.request("buildBetaDetails/" + detail["id"], "PATCH",
                    dict(type="buildBetaDetails", id=detail["id"], attributes=dict(autoNotifyEnabled=True)))
    path = f"betaGroups/{GROUP_ID}/relationships/builds"
    # 只追加一个构建，不能用替换列表的方式把旧版本或仍在审核的版本移出群组。
    if not any(row["id"] == build_id for row in api.rows(path)):
        api.request(path, "POST", [build])
        # 关系接口写入成功时没有正文，需回读实际绑定，不能只检查 HTTP 状态。
        check(any(row["id"] == build_id for row in api.rows(path)), "Apple 尚未确认群组关系，请稍后恢复")
    return relation


def crypto_snapshot():
    """按提交中客户端直接使用加解密接口的源码对象计算复核标记。"""
    # 仅对仓库中维护的客户端实现做变更提醒，服务端不随 IPA 分发。
    # 新增其他加密库和调整分发地区仍需人工复核，不能靠关键词推导法律结论。
    pattern = "mbedtls_(gcm|aes|cipher|chachapoly|rsa|ecdh|ecp|pk)_|EVP_(Encrypt|Decrypt)|CCCrypt|CryptoKit"
    root = Path(__file__).resolve().parents[2]
    # 从 Git 对象读取，避免换行设置或文件时间戳造成不同 Runner 的摘要漂移。
    # 未命中或无有效提交时由 git 返回失败，不能授权空集合。
    names = subprocess.check_output(["git", "grep", "-IlzE", pattern, "HEAD", "--", "Modules",
                                     ":!Modules/Network/CollaborationServer/**"], cwd=root)
    paths = [entry.split(b":", 1)[1] for entry in names.rstrip(b"\0").split(b"\0")]
    entries = subprocess.check_output(["git", "ls-tree", "-z", "HEAD", "--", *paths], cwd=root)
    check(entries, "无法确定客户端加密实现")
    return hashlib.sha256(entries).hexdigest()


def distribute(api, version, number):
    """将可用包交给 MMM Beta，区分上传、送审和实际可测三种结果。"""
    print(f"正在查询 iOS {version} ({number})，若中断可用此构建号恢复外测", flush=True)
    build = wait_for_build(api, version, number)
    bid = build["id"]
    # 仅限管理员核对过的营销版本，且不覆盖 Apple 已有的任何答复。
    # 加密方式或分发范围有变化时需要撤销环境中的授权，改由管理员重新判断。
    if build["attributes"].get("usesNonExemptEncryption") is None:
        check(os.getenv("MMM_ASC_EXEMPT_VERSION") == version,
              "请在 Apple 后台确认本版本出口合规，再按原构建号恢复外测")
        # 版本不变也可能更换加密实现。摘要变化时只能手动回答，
        # 不允许脚本自行更新 GitHub 上的授权基线。
        check(os.getenv("MMM_ASC_EXEMPT_FINGERPRINT") == crypto_snapshot(),
              "客户端加密代码变化，请复核本次构建的出口合规")
        api.request("builds/" + bid, "PATCH",
                    dict(type="builds", id=bid, attributes=dict(usesNonExemptEncryption=False)))

    path = f"builds/{bid}/buildBetaDetail"
    # 合规答复和处理状态异步生效。等待有上限，不在 Runner 上等待人工审核。
    for _ in range(12):
        detail = api.request(path)["data"]
        state = detail["attributes"]["externalBuildState"]
        if state not in ("PROCESSING", "MISSING_EXPORT_COMPLIANCE"):
            break
        time.sleep(10)
    # 内部可测不代表外部可测。明确列举可继续的状态，未知值和拒审都停止。
    # 外部审核者的人工决定不在这里重试，避免对已拒绝的包重新发起请求。
    pending = {"WAITING_FOR_BETA_REVIEW", "IN_BETA_REVIEW"}
    ready = {"READY_FOR_BETA_TESTING", "BETA_APPROVED"}
    allowed = pending | ready | {"READY_FOR_BETA_SUBMISSION", "IN_BETA_TESTING"}
    check(state in allowed, f"外测受阻 {state}，请在 Apple 后台处理后按原号恢复")
    relation = configure_beta(api, bid, detail)
    # 添加到群组时 Apple 可能已经推进状态，不根据关联前的快照重复提交。
    # 已批准的旧构建恢复时，若当时未开启自动通知，显式启动测试。
    # 写入和读取之间可能存在延迟。每次运行最多各执行一次送审与通知，
    # 后续只轮询详情，直至观察到已在审或可测试的确定状态。
    submitted = notified = False
    for _ in range(12):
        attrs = api.request(path)["data"]["attributes"]
        state = attrs["externalBuildState"]
        check(state in allowed, f"外测状态异常 {state}")
        if state in pending or state == "IN_BETA_TESTING":
            # 即使已在审核队列，也要确认获批后的通知开关在服务器端生效。
            check(attrs["autoNotifyEnabled"], "自动通知尚未生效，请按原构建号恢复")
            print("MMM Beta", "正在测试" if state == "IN_BETA_TESTING" else "已送审，等待 Apple 审核", state)
            return
        if state == "READY_FOR_BETA_SUBMISSION" and not submitted:
            # 同一个营销版本只能有一个在审构建，保留之前的审核，不撤回也不替换。
            # 已有提交记录时即使状态回读滞后也不重复创建。
            submissions = api.rows("betaAppReviewSubmissions", {"build": bid})
            submitted = True
            if not list(submissions):
                # 审核冲突时保留上传结果和关系。完成首审后可按原号恢复，
                # 不能取消已发起的人工审核，也不另外分配构建号。
                # 此查询和创建审核间仍可能有管理员手工送审，冲突由 Apple 仲裁。
                check(not list(builds(api, version, pending=True)),
                      "同版本已有构建在审，待审核结束后请按本次构建号恢复外测")
                api.request("betaAppReviewSubmissions", "POST",
                            dict(type="betaAppReviewSubmissions", relationships=relation))
        elif state in ready and not notified:
            # 仅对获准但尚未开始的构建补发，不向正在测试的用户重复通知。
            notified = True
            api.request("buildBetaNotifications", "POST",
                        dict(type="buildBetaNotifications", relationships=relation))
        time.sleep(10)
    sys.exit("未确认外测状态，请在 Apple 后台核对后按原构建号恢复")
