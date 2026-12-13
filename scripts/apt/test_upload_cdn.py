"""隔离模拟公开下载，验证暂时断流可恢复，内容或身份错误始终阻断签名。

不调用真实 R2 或读入发布机凭据。使用可关闭的内存流模拟 urllib，
让测试同时覆盖失败响应的清理和重试间的摘要隔离。
"""

import hashlib
import io
from http.client import IncompleteRead
import unittest
from unittest.mock import call, patch
from urllib.error import HTTPError, URLError

import upload_cdn as cdn


# /// @brief 在交付首块后中断，模拟实际发布日志中的正文读取超时。
class Interrupted(io.BytesIO):
    # /// @brief 数据已消耗时才抛出异常，以区分建连失败和摘要部分更新。
    def read(self, size):
        # 第一次返回非空内容；第二次模拟 TLS 连接在等待下一段数据时超时。
        if self.tell():
            raise TimeoutError
        return super().read(size)


# /// @brief 仅替换 HTTP 边界和等待，真实执行分块摘要、失败分类和重试逻辑。
class DownloadTest(unittest.TestCase):
    # 固定等长的错误正文能覆盖长度正确但内容被替换的场景。
    url = "https://example.invalid/pool/main/m/pkg.deb"
    body = b"debian package"
    checksum = hashlib.sha256(body).hexdigest()

    # /// @brief 每例隔离流和日志，避免失败分支真实等待或访问公网。
    def setUp(self):
        # 每个用例单独持有 mock，避免跨用例消费重试计数。
        self.fetch = self.enterContext(patch.object(cdn, "urlopen"))
        self.delay = self.enterContext(patch.object(cdn.time, "sleep"))
        # 诊断在父进程中通过 stderr 传递，必须包含可排查的进度。
        self.errors = self.enterContext(patch("sys.stderr", new_callable=io.StringIO))

    # /// @brief 统一使用可信归档的长度和摘要，不能让测试响应决定预期值。
    def verify(self):
        cdn.verify_public(self.url, self.checksum, len(self.body))

    # /// @brief 复现读到一部分后超时，下一次请求必须从空摘要开始。
    def test_mid_read_timeout(self):
        partial = Interrupted(self.body[:4])
        self.fetch.side_effect = [partial, io.BytesIO(self.body)]
        self.verify()
        # 失败的连接要在重试前关闭，避免重放历史包时耗尽文件描述符。
        self.assertTrue(partial.closed)
        self.assertEqual(self.fetch.call_count, 2)
        # 防止调用方重新引入过去的 60 秒超时。
        self.assertEqual(self.fetch.call_args.kwargs["timeout"], 300)
        self.assertIn("4/14 bytes", self.errors.getvalue())

    # /// @brief 边缘网关故障、提前 EOF 和建连超时均有恢复机会。
    def test_transient_failures(self):
        # 包装后的连接异常、读取时的直接异常和静默 EOF 是不同的恢复路径。
        for failure in (HTTPError(self.url, 503, "", {}, None), URLError(TimeoutError()),
                        IncompleteRead(b"deb"), io.BytesIO(b"deb"), ConnectionResetError()):
            with self.subTest(failure=failure):
                # 第二份响应提供完整正文，不能依赖错误响应的剩余数据。
                self.fetch.side_effect = [failure, io.BytesIO(self.body)]
                self.verify()

    # /// @brief 持续超时必须有界退出，并留下可定位的归档路径。
    def test_retry_budget(self):
        # 始终失败时也必须在最后一次请求后立即退出，不再退避。
        self.fetch.side_effect = TimeoutError
        with self.assertRaises(SystemExit):
            self.verify()
        self.assertEqual(self.fetch.call_count, 4)
        # 网络故障后逐步拉开请求间距，避免故障瞬间连续请求。
        self.assertEqual(self.delay.call_args_list, [call(2), call(4), call(8)])
        self.assertIn(self.url, self.errors.getvalue())

    # /// @brief 不用下一次成功掩盖错误正文、权限错误或非网络类配置错误。
    def test_permanent_errors(self):
        # 区分正确长度的错误内容、过长响应和服务器拒绝访问。
        for failure in (io.BytesIO(b"x" * len(self.body)), io.BytesIO(self.body + b"x"),
                        HTTPError(self.url, 403, "", {}, None), URLError("invalid protocol")):
            with self.subTest(failure=failure):
                # 放入一个可用的备用响应，若错误地重试会成功返回并导致断言失败。
                self.fetch.side_effect = [failure, io.BytesIO(self.body)]
                with self.assertRaises(SystemExit):
                    self.verify()
                self.delay.assert_not_called()


if __name__ == "__main__":
    unittest.main()
