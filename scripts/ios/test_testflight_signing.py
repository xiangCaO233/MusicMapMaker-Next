"""签名维护离线回归。使用临时目录和测试密钥，不修改开发机的钥匙串。"""

import base64
import contextlib
import datetime
import hashlib
from pathlib import Path
import plistlib
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

import testflight as tf
import testflight_signing as signing


# 测试中的 API 返回值和文件都由用例生成。
# 无论执行机器是否已经配置分发环境，都不应访问真实账号。
class SigningTest(unittest.TestCase):
    # 描述文件和证书不保证同时到期。采用固定的 UTC 基准，
    # 避免测试随着运行日期变化而悄悄失去边界覆盖。
    def test_deadline(self):
        now = datetime.datetime(2030, 1, 1)
        # 这里不需要真实证书。固定 checkend 结果可分别模拟证书先到期和描述文件先到期。
        with patch.object(signing, "tool"), patch.object(subprocess, "run") as check:
            for days, cert_due, expected in [(31, 0, False), (30, 0, True), (-1, 0, True), (40, 1, True)]:
                # 模拟 OpenSSL 检查返回值，文件则使用真实时间差。
                # 离线超过整个提前量后仍需允许自动恢复。
                check.return_value.returncode = cert_due
                profile = dict(ExpirationDate=now + datetime.timedelta(days=days), DeveloperCertificates=[b"x"])
                self.assertEqual(signing.renewal_due(profile, now), expected)
                # 同时核对传给 OpenSSL 的秒数，捕获按天数直接传参造成的错误。
                self.assertEqual(check.call_args.args[0][-1], "2592000")

    # 开发签名和企业签名都不能混入 App Store 分发流程。
    def test_rights(self):
        # 使用与团队号不同的应用前缀，兼容早期 Apple 开发者账号。
        ent = {"application-identifier": "prefix." + tf.BUNDLE, "get-task-allow": False,
               "beta-reports-active": True, "com.apple.developer.team-identifier": "team"}
        profile = dict(Platform=["iOS"], Entitlements=ent, TeamIdentifier=["team"],
                       ApplicationIdentifierPrefix=["prefix"], DeveloperCertificates=[b"test"],
                       ExpirationDate=datetime.datetime(2099, 1, 1))
        # security 返回的是大写 SHA-1 指纹和带引号名称，不能只验证字符串包含关系。
        identity = hashlib.sha1(b"test").hexdigest().upper() + ' "Apple Distribution: Example"'
        # 不允许在分发包上打开开发调试，即使其他授权字段看起来完全相同。
        rights = tf.signing_info(profile, identity, distribution=True)[-1]
        self.assertFalse(rights["get-task-allow"])
        self.assertTrue(rights["beta-reports-active"])
        # 逐个替换单一字段，避免坏样本因无关字段缺失而提前退出。
        # 企业标志和设备列表检查分别防止两种非商店描述文件混入。
        for change in (dict(ProvisionedDevices=[]), dict(ProvisionsAllDevices=True),
                       dict(Entitlements={**ent, "beta-reports-active": False}),
                       dict(Entitlements={**ent, "get-task-allow": True})):
            with self.assertRaises(SystemExit):
                tf.signing_info({**profile, **change}, identity, distribution=True)

    def test_interrupted_request(self):
        # 模拟 Apple 已经签发，但客户端尚未收到响应就断线。
        # 本机 OpenSSL 为测试 CSR 自签一张临时证书，验证恢复确实按公钥匹配。
        # 整个测试不加载工作流配置，也没有到 Apple 的 HTTP 通道。
        # 临期和新文件的结果分别固定为需要和无需续签，
        # 避免本机时间或测试证书的寿命影响故障位置。
        with tempfile.TemporaryDirectory() as tmp, patch.object(tf.asc, "verify_target"):
            directory = Path(tmp)
            key = directory / "key.pem"
            api = Mock()
            # 首次查询应返回目标应用，但没有与本机公钥匹配的团队证书。
            api.rows.side_effect = [[dict(id="app")], []]
            api.request.side_effect = TimeoutError
            password = b"ephemeral-test-only\n"
            # 写入响应丢失的这一轮必须直接退出，不能在失败处理里重发申请。
            with self.assertRaises(TimeoutError):
                signing.issue(api, directory, tf.BUNDLE, password)
            # CSR 是公开数据。将其作为文件交给 OpenSSL，口令走标准输入。
            # 即使这轮没有取得证书，暂存目录也只能保留加密后的密钥。
            self.assertTrue(key.read_bytes().startswith(b"-----BEGIN ENCRYPTED PRIVATE KEY"))
            csr = directory / "request.pem"
            csr.write_text(api.request.call_args.args[2]["attributes"]["csrContent"])
            # 使用真实的 DER 与 PEM 转换，覆盖摘要或换行格式不一致导致找不回证书的情况。
            der = signing.tool("openssl", "x509", "-req", "-in", csr, "-signkey", key,
                               "-passin", "stdin", "-outform", "DER", data=password)
            cert = dict(id="cert", attributes=dict(certificateContent=base64.b64encode(der)))
            # 模拟描述文件也已成功创建。只允许 GET 取详情，不得再次发送任一 POST。
            api = Mock()
            api.rows.side_effect = [[dict(id="app")], [cert], [dict(id="existing")]]
            # 接口详情里的 profileContent 是 Base64 文本，解码后的字节应原样保存。
            api.request.return_value = dict(data=dict(attributes=dict(
                profileState="ACTIVE", profileContent=base64.b64encode(b"profile"))))
            signing.issue(api, directory, tf.BUNDLE, password)
            # 只计发往资源详情的请求。分页查询由独立的 rows 替身提供。
            api.request.assert_called_once_with("profiles/existing")
            self.assertEqual((directory / signing.PROFILE).read_bytes(), b"profile")

    # 轮换完成前发现新证书私钥错配，原来的 current 必须仍然有效。
    def test_failed_switch(self):
        # 两轮文件保持同一团队，保证测试真的进入了身份匹配环节。
        profile = dict(TeamIdentifier=["team"], DeveloperCertificates=[b"cert"],
                       UUID="00000000-0000-0000-0000-000000000001")
        with tempfile.TemporaryDirectory() as tmp, patch.object(signing, "ROOT", Path(tmp).resolve()), \
                patch.object(signing, "decode", return_value=profile), patch.object(signing, "tool"), \
                patch.object(signing, "renewal_due", side_effect=[True, False]), \
                patch.object(signing, "issue"), patch.object(tf.asc, "Connect"), \
                patch.object(signing, "keychain", return_value=contextlib.nullcontext("wrong")):
            # 当前代用真实符号链接，避免 mock 掩盖错误的替换顺序。
            current = signing.ROOT / "current"
            (signing.ROOT / "old").mkdir()
            current.symlink_to("old")
            with self.assertRaises(SystemExit):
                # 模拟 identity 检查失败。替身在安装到用户目录之前终止。
                with signing.prepare(tf.BUNDLE, Mock(side_effect=SystemExit), "test"):
                    self.fail("错误身份不应进入归档阶段")
            # 校验链接最终指向磁盘上的旧目录，不能只检查旧目录仍存在。
            self.assertEqual(current.resolve(), signing.ROOT / "old")

    def test_maintenance(self):
        # 即使同时从命令行传入上传标志，也不能让周检意外触发外测。
        # 正常周检不分配编号、不归档、不调用上传器。
        # 沿用每周任务的真实参数组合，避免只测底层函数而忽略命令行分支。
        args = ["tf", "--build-dir", ".", "--runner-signing", "--check-signing"]
        # 清空环境后再调用入口，测试不借用 CI 注入的任何密文。
        with patch.object(sys, "platform", "darwin"), patch.object(sys, "argv", args), \
                patch.dict(tf.os.environ, {}, clear=True), patch.object(signing, "prepare") as prepare, \
                patch.object(tf, "archive") as archive, patch.object(tf, "upload") as upload:
            tf.main()
            # 仅断言没有上传不足以证明周检确实运行过。
            prepare.assert_called_once()
            # 冲突参数应在提交任何变更前拒绝。
            args.append("--upload")
            with self.assertRaises(SystemExit):
                tf.main()
            archive.assert_not_called()
            upload.assert_not_called()

    # 对照本地导出和真实上传的 Xcode 参数，禁止自动签名兜底。
    def test_manual_export(self):
        # 证书指纹和描述文件均为替身值，防止导出调用使用自动选择器。
        manual = dict(signingStyle="manual", signingCertificate="certificate",
                      provisioningProfiles={tf.BUNDLE: "profile"})
        for verify in (True, False):
            def inspect(argv, check):
                # 允许自动更新会重新引入云端分发权限依赖。
                self.assertNotIn("-allowProvisioningUpdates", argv)
                # 必须在 Xcode 返回前读取 plist，退出时临时目录会被自动清理。
                path = Path(argv[argv.index("-exportOptionsPlist") + 1])
                data = plistlib.loads(path.read_bytes())
                # 两种模式的签名身份相同，只有明确的上传请求允许提交。
                self.assertEqual(data["destination"], "export" if verify else "upload")
                for name, value in manual.items():
                    self.assertEqual(data[name], value)
                # 本地导出需要明确的文件产物，上传分支不要求保留本地 IPA。
                if verify:
                    (path.parent / "test.ipa").touch()
            # 隔离所有子进程并屏蔽模拟的成功提示，避免将其当成真实发布记录。
            with patch.object(subprocess, "run", side_effect=inspect), patch("builtins.print"):
                tf.upload("archive", "team", [], manual, verify)


if __name__ == "__main__":
    unittest.main()
