"""只验证发布决策和 Xcode 参数，不访问钥匙串、Apple 服务和真实设备。"""

import datetime
import hashlib
import plistlib
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

import testflight as tf


class TestFlightTest(unittest.TestCase):
    """用合成的证书和工具响应验证与宿主无关的约束。"""

    # 与手动工作流的输入范围保持一致。这里也覆盖没有经过 Actions 的本地入口。
    def test_number(self):
        # 构建号参与文件名，不能把路径、浮点数或零交给归档阶段。
        for number in ("", "0", "001", "1.0", "10000", "../1"):
            with self.subTest(number=number), self.assertRaises(SystemExit):
                tf.build_number(number)
        # 合法的上界必须保留原字符串，避免 plist 写出整数类型。
        self.assertEqual(tf.build_number("9999"), "9999")

    # 合成身份只用于匹配指纹，无需在本机导入证书或信任测试根。
    def test_signing(self):
        # 允许应用前缀和团队号不同；同一描述文件也可以授权多张证书。
        # 第一张证书在本机没有私钥，不应选择它或回退到任意开发身份。
        identity = hashlib.sha1(b"second").hexdigest().upper() + ' "Apple Development: Test"'
        ent = {"application-identifier": "prefix." + tf.BUNDLE, "get-task-allow": True,
               "com.apple.developer.team-identifier": "team"}
        profile = dict(Platform=["iOS"], Entitlements=ent, TeamIdentifier=["team"],
                       ApplicationIdentifierPrefix=["prefix"], DeveloperCertificates=[b"first", b"second"],
                       ExpirationDate=datetime.datetime(2099, 1, 1))
        # 签名用的钥匙串组按应用前缀展开，不应该被替换成团队编号。
        team, _, _, rights = tf.signing_info(profile, identity)
        self.assertEqual(team, "team")
        self.assertEqual(rights["keychain-access-groups"], [ent["application-identifier"]])
        # 分别验证文件失效、无私钥、通配符以及拿错分发文件的情况。
        # 任何一种都应在调用 codesign 之前停止。
        for change in (dict(ExpirationDate=datetime.datetime(2000, 1, 1)),
                       dict(DeveloperCertificates=[]),
                       dict(Entitlements={**ent, "application-identifier": "prefix.*"}),
                       dict(Entitlements={**ent, "get-task-allow": False})):
            with self.subTest(fields=list(change)), self.assertRaises(SystemExit):
                tf.signing_info({**profile, **change}, identity)

    # 模拟 Xcode 的真机工具输出，确保归档声明能被 App Store Connect 识别。
    def test_device_capabilities(self):
        # 只有已验证的平台和架构才能写入该声明，不能靠元数据把模拟器包伪装成真机包。
        responses = ["  platform IOS\n  sdk 26.1", "arm64", "26.1",
                     "Xcode 26.1\nBuild version 17B55", "23B77", "25B78"]
        with patch.object(tf, "read", side_effect=responses):
            info = tf.device_metadata("binary")
        # Apple 校验的是设备能力数组，单独写归档的 Architectures 字段仍会被拒绝。
        self.assertEqual(info["UIRequiredDeviceCapabilities"], ["arm64"])

    def test_simulator(self):
        # 模拟器和设备同为 arm64 时应先检查实际链接平台。
        # 模拟 vtool 原始输出的尾部，避免平台判断只检查 IOS 子串。
        with patch.object(tf, "read", return_value="  platform IOSSIMULATOR"):
            with self.assertRaises(SystemExit):
                tf.device_metadata("binary")

    # 保留发布时对 ThinLTO 符号丢失的独立拒绝条件。
    def test_symbols(self):
        # UUID 对得上也可能是没有调试节的空文件，此时不能分发。
        # 只替换文件是否存在和系统工具输出，保留真实的判断逻辑。
        with patch.object(Path, "is_file", return_value=True):
            for uuid, size in (("wrong", 83), ("same", 0)):
                # 两次 UUID 查询之后才读取节表，实际代码允许在首次不匹配时提前终止。
                output = ["UUID: same", "UUID: " + uuid, f"Section __debug_info: {size}"]
                with patch.object(tf, "read", side_effect=output), self.assertRaises(SystemExit):
                    tf.verify_symbols("app", Path("symbols"))

    # 覆盖命令行到导出函数的边界，不能仅验证 argparse 默认值。
    def test_opt_in(self):
        # 默认必须停在归档。显式上传才允许构造 Xcode 的网络请求。
        # 完整替换当前环境，不能在测试时意外读取执行者的 API 配置。
        # 仅用本文件满足路径存在条件，签名部分由测试替身截断。
        # 参数列表在上下文中就地变更，下一次解析仍使用同一份基础参数。
        args = ["testflight", "--build-dir", ".", "--profile", __file__, "--build-number", "5"]
        with patch.object(sys, "platform", "darwin"), patch.dict(tf.os.environ, {}, clear=True), \
                patch.object(tf, "archive", return_value=("archive", "team")), \
                patch.object(tf, "upload") as upload, patch.object(sys, "argv", args):
            tf.main()
            upload.assert_not_called()
            args.append("--upload")
            # 提供了部分字段属于配置错误，不得隐式切回本机 Apple 账号。
            tf.os.environ["MMM_ASC_KEY_ID"] = "test"
            with self.assertRaises(SystemExit):
                tf.main()
            upload.assert_not_called()
            # 清空字段才代表用户明确选择 Xcode 本机登录方式。
            tf.os.environ.clear()
            tf.main()
            upload.assert_called_once_with("archive", "team", [])

    def test_export_options(self):
        # 在临时目录被清理前读取传给 Xcode 的实际 plist。
        # 不接受仅靠开关名称推断能否外测，也不能让工具改写用户选择的构建号。
        # 必须要求子进程返回成功，上传被拒绝时工作流才能呈现失败。
        def inspect(command, check):
            self.assertTrue(check)
            self.assertEqual(command[:2], ["xcodebuild", "-exportArchive"])
            # 临时文件路径不固定，通过参数位置获取，避免依赖系统临时目录布局。
            data = plistlib.loads(Path(command[command.index("-exportOptionsPlist") + 1]).read_bytes())
            self.assertEqual(data["method"], "app-store-connect")
            self.assertEqual(data["destination"], "upload")
            self.assertFalse(data["testFlightInternalTestingOnly"])
            self.assertFalse(data["manageAppVersionAndBuildNumber"])
            # 归档保留符号与向 Apple 上传符号是两个步骤，需要分别验证。
            self.assertTrue(data["uploadSymbols"])

        # 阻断子进程和成功提示，保证离线测试不会被误读成真实的上传结果。
        with patch.object(tf.subprocess, "run", side_effect=inspect) as run, patch("builtins.print"):
            tf.upload("archive", "team", [])
            # 上传失败后的恢复由使用者确认，不允许对同一构建号循环提交。
            run.assert_called_once()


if __name__ == "__main__":
    unittest.main()
