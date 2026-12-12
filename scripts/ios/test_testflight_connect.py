"""外测编排离线回归。所有写入都发给内存替身，不访问账号或通知测试员。"""

import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

import testflight as tf
import testflight_connect as asc


# 只保留脚本实际用到的字段，便于发现对未请求的 Apple 关系数据的依赖。
# 构建号与 Apple 的资源 ID 使用不同值，防止把版本号当作资源路径。
VERSION = "0.6.7"
BUILD = {"id": "target", "attributes": dict(version="2", processingState="VALID", expired=False,
                                            usesNonExemptEncryption=False, buildAudienceType="APP_STORE_ELIGIBLE")}
GROUP = f"betaGroups/{asc.GROUP_ID}/relationships/builds"


class FakeApple:
    """按实际路径记录写请求，模拟响应已成功但服务器状态稍后才改变。"""

    # 有序响应覆盖同一构建从可送审到等待审核的转换。
    # 群组绑定和自动通知由独立接口确认，不能只根据审核状态推断。
    def __init__(self, *states):
        self.states = iter(states)
        self.writes = []
        self.member = False
        self.notifying = False
        self.localized = False
        self.pending = False

    def rows(self, path, filters=None):
        # 模拟已有人在审时，新包仍然可以上传并完成处理。
        # 查询当前构建必须带版本和平台，不能在未匹配到目标时使用历史包。
        if path == "builds":
            assert filters["preReleaseVersion.version"] == VERSION
            assert filters["preReleaseVersion.platform"] == "IOS"
            # 按审核状态过滤时模拟其他构建，不能把正在检查的目标误判为冲突。
            if "betaAppReviewSubmission.betaReviewState" in filters:
                return [{"id": "old"}] if self.pending else []
            assert filters["version"] == "2"
            return [BUILD]
        # 归属关系只返回资源标识，不包含关联构建的完整属性。
        if path == GROUP:
            return [{"id": "target"}] if self.member else []
        # 使用与 Apple 回读相同的语言标签，避免恢复时增加重复的本地化记录。
        if path == "builds/target/betaBuildLocalizations":
            return [{"attributes": dict(locale="zh-Hans", whatsNew="已填说明")}] if self.localized else []
        # 首次申请没有审核记录。若误把空列表当作已提交，测试会缺少对应写入。
        if path == "betaAppReviewSubmissions":
            return []
        raise AssertionError(path)

    def request(self, path, method="GET", data=None):
        # 查询只消费预先设置的状态序列。循环次数超出预期即失败，避免测试无限等待。
        if method == "GET":
            assert path == "builds/target/buildBetaDetail"
            return {"data": {"id": "detail", "attributes": dict(
                externalBuildState=next(self.states), autoNotifyEnabled=self.notifying)}}
        # 将方法与请求体一起保存，区分追加关系与替换整个群组。
        self.writes.append((path, method, data))
        # 群组回读和通知开关必须依赖实际写入参数，不能直接返回成功。
        if path == GROUP:
            self.member = data == [{"type": "builds", "id": "target"}]
        if path == "buildBetaDetails/detail":
            self.notifying = data["attributes"]["autoNotifyEnabled"]


class DistributionTest(unittest.TestCase):
    """测试只拦截时间和网络边界，保留真实状态判断与编号分配。"""

    # 自动编号要在全新目录、重复构建以及版本切换时都可预测。
    # 使用独立临时目录，防止测试机上存在历史归档导致结果变化。
    def test_number(self):
        # 部分上传尚未处理完，还有更大的未上传归档。其他版本不占用本版本号段。
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "App-0.6.6-9999.xcarchive").mkdir()
            self.assertEqual(asc.next_number(None, root, "App", VERSION), "1")
            api = Mock()
            # 先验证远端未完成上传，再验证已有本地归档和构建号上限。
            for local, expected in [(1, "9"), (10, "11")]:
                (root / f"App-{VERSION}-{local}.xcarchive").mkdir()
                # 同一 API 替身先返回可测试构建，再返回刚上传但尚未出现在列表的包。
                api.rows.side_effect = [[BUILD], [{"attributes": {"cfBundleVersion": "8"}}]]
                self.assertEqual(asc.next_number(api, root, "App", VERSION), expected)
            # 到达上限必须停止。回绕可能与已过期或本地已删除的构建号冲突。
            (root / f"App-{VERSION}-9999.xcarchive").mkdir()
            with self.assertRaises(SystemExit):
                asc.next_number(None, root, "App", VERSION)

    # 首尾两页都要参与编号，不能在读到非空第一页时就返回。
    def test_pages(self):
        # 分页只能使用同源地址，避免授权头被传给未知主机。
        api = Mock()
        api.request.side_effect = [{"data": [1], "links": {"next": asc.ROOT + "builds?page=2"}},
                                   {"data": [2], "links": {}}]
        self.assertEqual(list(asc.Connect.rows(api, "builds")), [1, 2])
        # 即使响应来自可信主机，也不能把下一页当作任意外部地址。
        api.request.side_effect = [{"data": [1], "links": {"next": "https://example.org/"}}]
        with self.assertRaises(SystemExit):
            list(asc.Connect.rows(api, "builds"))

    # 验证团队密钥对多个应用可用时，脚本仍只选择指定的外测组。
    def test_target(self):
        # 名称相同的内部组也不允许接收这条发布流水线的构建。
        api = Mock()
        api.request.return_value = {"data": {"attributes": {"bundleId": tf.BUNDLE}}}
        # 故意保留匹配的 ID，单独检验内部组保护条件。
        api.rows.return_value = [{"id": asc.GROUP_ID, "attributes": {"isInternalGroup": True}}]
        with self.assertRaises(SystemExit):
            asc.verify_target(api, tf.BUNDLE)

    # 从未配置的全新构建出发，检查写操作顺序与目标。
    # 群组关系建立后才能发起外测，送审成功后不再显式通知。
    def test_review(self):
        # 处理延迟和送审后的短暂旧状态都不能触发重复写入。
        ready = "READY_FOR_BETA_SUBMISSION"
        api = FakeApple("PROCESSING", ready, ready, ready, "WAITING_FOR_BETA_REVIEW")
        with patch("time.sleep"), patch("builtins.print"):
            asc.distribute(api, VERSION, "2")
        # 完整比对写清单，额外的合规答复或重复申请同样会触发失败。
        self.assertEqual([(p, m) for p, m, _ in api.writes], [
            ("betaBuildLocalizations", "POST"), ("buildBetaDetails/detail", "PATCH"),
            (GROUP, "POST"), ("betaAppReviewSubmissions", "POST")])
        # 验证审核与群组追加指向同一个真实构建 ID。
        self.assertEqual(api.writes[-1][2]["relationships"]["build"]["data"]["id"], "target")

    # Apple 可能允许同一营销版本的后续构建直接分发。
    # 这里模拟审批已经完成，但上次运行没有成功启动测试的场景。
    def test_approved(self):
        # 已经批准时跳过送审，仅启动一次测试。延迟回读不得重复通知。
        api = FakeApple("BETA_APPROVED", "READY_FOR_BETA_TESTING", "READY_FOR_BETA_TESTING", "IN_BETA_TESTING")
        with patch("time.sleep"), patch("builtins.print"):
            asc.distribute(api, VERSION, "2")
        # 只看通知请求次数，确保连续读到同一状态也只通知一次。
        self.assertEqual([p for p, _, _ in api.writes if p.startswith("buildBetaNotifications")],
                         ["buildBetaNotifications"])

    # 覆盖已送审和已开始测试两类可安全恢复的状态。
    # 这两个场景都不能把已有测试说明替换成模板。
    def test_resume(self):
        # 已有说明、关系和通知时，恢复操作应完全只读。
        for state in ("WAITING_FOR_BETA_REVIEW", "IN_BETA_TESTING"):
            api = FakeApple(state, state)
            # 仅保留服务器已确认的状态，不依赖上一次脚本执行的内存。
            api.notifying = api.localized = api.member = True
            with patch("builtins.print"):
                asc.distribute(api, VERSION, "2")
            self.assertEqual(api.writes, [])

    # 不同构建共享同一个审核名额，不允许替换或撤销旧构建。
    def test_conflict(self):
        # 上一构建仍在审核队列时，只允许补齐当前包的群组和资料。
        api = FakeApple("READY_FOR_BETA_SUBMISSION", "READY_FOR_BETA_SUBMISSION")
        api.pending = True
        with self.assertRaisesRegex(SystemExit, "已有构建在审"), patch("builtins.print"):
            asc.distribute(api, VERSION, "2")
        # 续办只需送审，不能因审核名额暂时占用而移除本次构建。
        self.assertTrue(api.member)
        self.assertFalse(any(p == "betaAppReviewSubmissions" for p, _, _ in api.writes))

    # 缺少合规信息与已答复为否必须区分，不能把两者都视为假值。
    # 用局部副本模拟字段缺失，避免污染其他测试的已答复构建。
    def test_compliance(self):
        # 只有明确授权的版本才可以补答，不允许在升级时继承旧答复。
        build = dict(BUILD, attributes=dict(BUILD["attributes"], usesNonExemptEncryption=None))
        api = FakeApple("IN_BETA_TESTING", "IN_BETA_TESTING")
        with patch.object(asc, "wait_for_build", return_value=build), patch.dict(os.environ, {}, clear=True), \
                patch("builtins.print"):
            os.environ["MMM_ASC_EXEMPT_VERSION"] = "0.6.6"
            with self.assertRaises(SystemExit):
                asc.distribute(api, VERSION, "2")
            self.assertEqual(api.writes, [])
            # 模拟管理员已对本版本确认豁免，检查请求正文而非只检查返回码。
            os.environ["MMM_ASC_EXEMPT_VERSION"] = VERSION
            # 同一版本的实现变化时，仍然要阻止沿用旧答复。
            # 使用独立摘要替身，不要求离线测试所在目录恰好是 Git 仓库。
            with patch.object(asc, "crypto_snapshot", return_value="known"):
                with self.assertRaisesRegex(SystemExit, "加密代码变化"):
                    asc.distribute(api, VERSION, "2")
                self.assertEqual(api.writes, [])
                os.environ["MMM_ASC_EXEMPT_FINGERPRINT"] = "known"
                asc.distribute(api, VERSION, "2")
            # 只更新加密布尔值，不能连带更改构建的到期时间。
            self.assertEqual(api.writes[0][2]["attributes"], {"usesNonExemptEncryption": False})

    # 从参数解析入口验证恢复路径，避免后续改动使其先执行普通归档。
    # 此处不读取真实私钥，甚至不要求本地存在 App 目录。
    def test_resume_cli(self):
        # 仅恢复时不要求本地仍有开发证书或已签名应用，更不能触发重新上传。
        argv = ["testflight", "--resume", "--build-dir", "."]
        with patch.object(sys, "argv", argv), patch.object(sys, "platform", "darwin"), \
                patch.object(tf, "archive") as archive, patch.object(tf, "upload") as upload, \
                patch.object(asc, "Connect"), patch.object(asc, "verify_target"), patch.object(asc, "distribute") as send:
            # 即使已有历史构建也不能从空输入推导恢复目标。
            with self.assertRaises(SystemExit):
                tf.main()
            # 沿用原命令补上构建号，验证只有精确指定的包可进入恢复流程。
            argv.extend(["--build-number", "2"])
            tf.main()
            # 分发必须使用用户输入的字符串，避免重新计算编号后误操作下一个包。
            # 两个副作用入口均需单独断言，防止用历史归档发起第二次上传。
            send.assert_called_once()
            self.assertEqual(send.call_args.args[-1], "2")
            archive.assert_not_called()
            upload.assert_not_called()
