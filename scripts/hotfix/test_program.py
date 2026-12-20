"""验证跨平台热修复聚合身份与下载清单，不加载真实程序或 SDK。"""

import json
import hashlib
import importlib.util
import os
import shutil
import zipfile
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from prepare_program import prepare, program_changelog, validate
from publish_assets import validate_bundle
from validate_base import git


# /// @brief 模拟四平台完整构建后的固定布局。
class ProgramHotfixTest(unittest.TestCase):
    """制品内容为可识别文本，校验和仍按完整正文计算。

    测试不声称这些字节可执行，只验证发布身份与校验闭包。
    构建记录绑定提交和修订号，覆盖读取旧聚合产物的错误。
    正式版本保持相同，只有修订号递增，符合客户端比较契约。
    """
    # /// @brief 为每个平台创建主包、更新器和旧程序清单。
    def setUp(self):
        """同一个临时目录内隔离模拟的源码、聚合制品和线上入口。

        真实发布在读取线上清单后才能确定公告起点，夹具也从磁盘读取。
        各测试可独立推进分支、变更候选或破坏上一轮发布的身份。
        """
        # 只替换网络边界。请求、Git 范围、清单写入和服务器验证走实际发布实现。
        # 测试环境不能借用 Runner 密钥或把临时仓库内容发往真实服务。
        env = patch.dict(os.environ, DEEPSEEK_APIKEY='mock-secret', DEEPSEEK_MODEL='mock-model')
        env.start()
        self.addCleanup(env.stop)
        network = patch('urllib.request.urlopen')
        self.http = network.start()
        self.addCleanup(network.stop)
        self.respond('- 修复在画布上拖动时位置偏移的问题。')
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.release = self.root / 'release'
        for directory, files in (
            ('windows-msvc-clang', ('MusicMapMaker-Next.exe', 'MusicMapMaker-Updater.exe')),
            ('linux-gcc14', ('MusicMapMaker-Next', 'MusicMapMaker-Updater')),
            ('macos-arm64', ('MusicMapMaker-Next.app.zip', 'MusicMapMaker-Updater'))):
            (self.release / directory).mkdir(parents=True)
            for filename in files:
                (self.release / directory / filename).write_text(directory + filename)
        # 独立仓库中的构建身份也用于公告范围，不能借用开发者正在编辑的分支。
        git(self.root, 'init', '-q', '-b', 'hotfix')
        git(self.root, 'config', 'user.name', 'Test')
        git(self.root, 'config', 'user.email', 'test@example.invalid')
        # 本地签名策略不属于被测逻辑，避免开发机启用自动签名时触发交互。
        git(self.root, 'config', 'commit.gpgSign', 'false')
        git(self.root, 'config', 'tag.gpgSign', 'false')
        self.record('fix(editor): 正式版已有的修复')
        git(self.root, 'tag', 'v0.6.5')
        self.record('ci(hotfix): 声明维护基线')
        self.commit = self.record('fix(canvas): 修复拖动偏移')
        (self.release / 'hotfix-build.json').write_text(json.dumps({'commit': self.commit, 'hotfix_revision': 1}))
        # 用真实 ZIP/ELF 头经过生产校验器，不把任意文本当作有效 APK。
        # 夹具来源与修订分别记录，确保桌面通过不能掩盖安卓仍为旧版。
        android = self.release / 'android-arm64'
        android.mkdir()
        self.apk = android / 'MusicMapMaker-Next-0.6.5-hotfix.1-android-arm64.apk'
        with zipfile.ZipFile(self.apk, 'w') as archive:
            archive.writestr('lib/arm64-v8a/libmain.so', b'\x7fELF' + bytes(14) + (183).to_bytes(2, 'little'))
        self.android_record = dict(source=self.commit, variant='release', abi='arm64-v8a',
                                   versionName='0.6.5-hotfix.1', baseVersion='0.6.5', hotfix_revision=1,
                                   bytes=self.apk.stat().st_size, sha256=hashlib.sha256(self.apk.read_bytes()).hexdigest())
        (android / 'build-info.json').write_text(json.dumps(self.android_record))
        self.live = self.root / 'live'
        self.baseline = self.live / 'download/check/check.json'
        self.baseline.parent.mkdir(parents=True)
        self.baseline.write_text(json.dumps({'version': 'v0.6.5',
                                  'platforms': {p: {} for p in ('windows', 'linux', 'macos', 'android')}}))
        # 暂存目录开始不存在，覆盖真实首次候选创建流程。
        self.stage = self.root / 'stage'

    # /// @brief 只模拟非流式响应，模型正文刻意区别于提交标题。
    def respond(self, text, reason='stop'):
        # 推理内容永远不属于公告，用独立标记覆盖误读字段的回归。
        message = dict(content=text, reasoning_content='不应展示的分析')
        payload = dict(choices=[dict(message=message, finish_reason=reason)])
        self.http.return_value.__enter__.return_value.read.return_value = json.dumps(payload).encode()

    # /// @brief 提取实际发送的模型输入，检查用户记录与系统约束各自的边界。
    def prompt(self):
        request = self.http.call_args.args[0]
        # 密钥只能出现在请求头，不能被拼入用户上下文或输出文件。
        # 不只检查模型返回值，也核实正式发布和热修复共用的入口与认证格式。
        self.assertEqual(request.full_url, 'https://api.deepseek.com/chat/completions')
        self.assertEqual(request.get_header('Authorization'), 'Bearer mock-secret')
        self.assertNotIn(b'mock-secret', request.data)
        payload = json.loads(request.data)
        self.assertEqual(payload['model'], 'mock-model')
        # 非流式响应才能一次性判断结束原因，异常截断另有反例覆盖。
        self.assertFalse(payload['stream'])
        system, user = payload['messages']
        self.assertEqual((system['role'], user['role']), ('system', 'user'))
        self.assertIn('热修复公告', system['content'])
        return user['content']

    # /// @brief 用空提交模拟变更历史，不把测试的制品文件加入仓库。
    def record(self, subject):
        git(self.root, 'commit', '--allow-empty', '-qm', subject)
        return git(self.root, 'rev-parse', 'HEAD')

    # /// @brief 候选使用固定的聚合提交，即使测试期间分支继续推进也不能漂移。
    def prepare(self, base='v0.6.5', revision=1):
        return prepare(self.release, self.baseline, base, revision, self.commit, self.stage, root=self.root)

    # /// @brief 正常候选必须包含七个可校验制品及更高修订身份。
    def test_program_manifest(self):
        document, plan = self.prepare()
        self.assertEqual(document['version'], 'v0.6.5')
        # 正式版本不变但修订提升，符合客户端同版本更新契约。
        self.assertEqual(document['hotfix_revision'], 1)
        self.assertEqual(len(plan['uploads']), 7)
        # 从写出的清单读取客户端实际消费的字段，不能只检查函数返回的内存对象。
        published = json.loads((self.stage / 'program.json').read_text())
        # 首次发布从正式 tag 之后开始，保留原始提交供模型判断是否与用户相关。
        self.http.assert_called_once()
        prompt = self.prompt()
        self.assertNotIn('正式版已有的修复', prompt)
        self.assertIn('声明维护基线', prompt)
        self.assertIn('修复拖动偏移', prompt)
        self.assertEqual(published['changelog'].strip(),
                         '# Changelog\n\n## v0.6.5-hotfix.1\n\n- 修复在画布上拖动时位置偏移的问题。')
        # 读回实际发布入口及公告，防止候选正确却被送到资产清单。
        (candidate, _, path), = validate_bundle(self.stage, self.live)
        self.assertEqual(path, 'download/check/check.json')
        self.assertEqual(candidate['changelog'], published['changelog'])

    # /// @brief 暂存后用旧版公告替换新公告，服务器不能放行。
    def test_reject_old_announcement(self):
        """验证器没有 Git 历史或模型密钥，仍可核对公告的版本身份。

        所有平台的文件和摘要保持有效，确保失败来自公告本身。
        """
        candidate, _ = self.prepare()
        # 模拟旧脚本只添加修订编号的输出，不能再次出现空的热修复说明。
        candidate['changelog'] = 'Hotfix 1\n\n# Changelog'
        (self.stage / 'program.json').write_text(json.dumps(candidate))
        with self.assertRaisesRegex(ValueError, 'changelog'):
            validate_bundle(self.stage, self.live)
        # 服务器只验证暂存结果，重试发布也不应再次生成不同的正文。
        self.http.assert_called_once()

    # /// @brief 跳号、合并和构建期间的新提交不改变本次公告的两端。
    def test_incremental_changelog(self):
        """从实际首轮候选取出上次发布的提交，不创建第二个热修复标签。

        人工修订号可以跳过失败的构建，因此不能用修订号减一找标签。
        合并后又推进分支，用不同的文字标明已发布和未发布的边界。
        """
        old = json.loads(self.baseline.read_text())
        history = '## v0.6.5 - 2026-10-01\n\n![图](old.png)\n'
        old['changelog'] = '# Changelog\n\n' + history
        self.baseline.write_text(json.dumps(old))
        first, _ = self.prepare()
        # 真实使用已验证候选的 hotfix_commit，即使软件源标签尚未创建也能继续。
        git(self.root, 'checkout', '-qb', 'fix/offset')
        self.record('fix(audio): 校准播放位置\n\n修正播放起点的舍入误差。')
        git(self.root, 'checkout', '-q', 'hotfix')
        self.record('fix(ci): 调整发布镜像')
        git(self.root, 'merge', '-q', '--no-ff', 'fix/offset', '-m', '合并修复')
        self.record('fix(audio): 校准播放位置 (#123)')
        target = self.record('fix(ui): 显示 ![预览](test.png)')
        self.record('fix(editor): 下一次才发布')
        # 上一轮公告由程序原样保留，模型仅收到本次的完整 Git 数据。
        # 模型可能在合法列表外增加围栏或在条目间留空，正文仍应正确提取。
        self.respond('```markdown\n- 修正播放起点的偏差。\n\n- 修复预览图显示。\n```')
        result = program_changelog(self.root, first, 'v0.6.5', 4, target)
        prompt = self.prompt()
        self.assertIn(f'{self.commit}..{target}', prompt)
        # 第二父链提供提交正文，不能只枚举维护分支的合并标题。
        self.assertIn('修正播放起点的舍入误差', prompt)
        self.assertIn('合并修复', prompt)
        self.assertIn('调整发布镜像', prompt)
        self.assertIn('![预览](test.png)', prompt)
        # 既不重复上一次区间的终点，也不能引入构建完成之后的新提交。
        for excluded in ('修复拖动偏移', '下一次才发布', 'old.png', '画布上拖动'):
            self.assertNotIn(excluded, prompt)
        expected = ('# Changelog\n\n## v0.6.5-hotfix.4\n\n- 修正播放起点的偏差。\n'
                    '- 修复预览图显示。\n\n## v0.6.5-hotfix.1\n\n- 修复在画布上拖动时位置偏移的问题。\n\n')
        self.assertEqual(result, expected + history)

    # /// @brief 有效制品也不能携带不完整或越权重写历史的模型输出。
    def test_reject_incomplete_changelog(self):
        """候选未生成成功时，旧清单必须保持原值。

        覆盖看似合规的截断列表、空正文及带有外部图片的回复。
        不能把服务器临时错误降级成沿用上次公告的成功发布。
        """
        old = self.baseline.read_bytes()
        for body, reason in (('- 半条', 'length'), (' ', 'stop'), (None, 'stop'),
                             ('## 另一版本', 'stop'), ('- ![图](remote.png)', 'stop')):
            self.respond(body, reason)
            with self.subTest(body=body), self.assertRaisesRegex(ValueError, 'DeepSeek'):
                self.prepare()
            self.assertFalse((self.stage / 'program.json').exists())
            self.assertEqual(self.baseline.read_bytes(), old)

    # /// @brief 模型未配置时不发出匿名请求，也不将原始提交标题作为公告。
    def test_missing_credentials(self):
        # 显式清空两个兼容名称，避免测试受到外部环境的影响。
        with patch.dict(os.environ, DEEPSEEK_APIKEY='', DEEPSEEK_API_KEY=''):
            with self.assertRaisesRegex(ValueError, 'DEEPSEEK_APIKEY'):
                self.prepare()
        self.http.assert_not_called()
        self.assertFalse((self.stage / 'program.json').exists())

    # /// @brief 同一份源代码重新打包不应再次列出已有修复。
    def test_repack_keeps_legacy_changelog(self):
        first, _ = self.prepare()
        # 历史清单可能未使用一级标题，不能丢掉原有正文。
        for title in ('', '# Changelog\n\n'):
            # 旧发布器在正式版总标题之前插入裸修订号，需要保留编号并避免重复总标题。
            first['changelog'] = f'Hotfix 1\n\n{title}旧公告'
            notes = program_changelog(self.root, first, 'v0.6.5', 2, self.commit)
            self.assertEqual(notes.count('# Changelog'), 1)
            self.assertTrue(notes.endswith('Hotfix 1\n\n旧公告'))
            self.assertIn('没有新增修复条目', notes)
            self.assertNotIn('修复拖动偏移', notes)
        # 只有第一份候选需要模型。相同 SHA 重新打包没有可供分析的新增提交。
        self.http.assert_called_once()

    # /// @brief 同基线的线上身份丢失或指向另一条分支时拒绝生成错位公告。
    def test_reject_unrelated_changelog_base(self):
        first, _ = self.prepare()
        # 同源的旁支提交确实存在，单靠 rev-parse 成功不足以证明它曾在维护线上。
        git(self.root, 'checkout', '-qb', 'other', 'v0.6.5')
        sibling = self.record('fix(audio): 未发布的另一分支')
        for previous in (None, 'HEAD', 'b' * 40, sibling):
            # 不允许用不断移动的引用或找不到的提交退回到正式版重新枚举。
            first['hotfix_commit'] = previous
            with self.subTest(previous=previous), self.assertRaisesRegex(ValueError, 'changelog baseline'):
                program_changelog(self.root, first, 'v0.6.5', 2, self.commit)

    # /// @brief 原版本客户端不理解修订号，不能向 0.6.2 推送同版本程序更新。
    def test_old_client_release_rejected(self):
        # 0.6.2 到 0.6.3 仍由普通版本更新完成，不能绕过。
        with self.assertRaisesRegex(ValueError, 'v0.6.3'):
            self.prepare(base='v0.6.2')

    # /// @brief 构建提交或修订号不同不能仅通过改清单完成发布。
    def test_stale_build_rejected(self):
        # 修订变了但记录没变，说明正在消费上一轮构建集合。
        with self.assertRaisesRegex(ValueError, 'provenance'):
            self.prepare(revision=2)

    # /// @brief 任意平台更新器缺失都会阻断整个发布。
    def test_missing_updater_rejected(self):
        # 缺失在发布候选阶段暴露，不等用户下载后才报安装错误。
        (self.release / 'macos-arm64/MusicMapMaker-Updater').unlink()
        with self.assertRaisesRegex(ValueError, 'missing release binary'):
            self.prepare()
        # 尚未收齐制品时不能提前调用付费接口。
        self.http.assert_not_called()

    # /// @brief 普通版本升级遗留的旧基线修订不阻止新正式版本的第一轮热修复。
    def test_old_release_revision_ignored(self):
        # 网站普通发布器保留未知字段，新协议必须自行判断扩展字段的作用域。
        old = json.loads(self.baseline.read_text())
        old.update(hotfix_base_tag='v0.6.2', hotfix_revision=99)
        # 遗留字段数值很大，新版本修订一仍应通过作用域判定。
        # 当前正式 version 保持 v0.6.5，只有旧扩展身份属于另一基线。
        self.baseline.write_text(json.dumps(old))
        self.prepare()
        validate(self.stage, self.live)

    # /// @brief 同基线同修订不能重复发布，防止相同身份对应两份程序。
    def test_same_revision_rejected(self):
        # 构建记录本身正确，拒绝来自线上已经存在的相同修订身份。
        old = json.loads(self.baseline.read_text())
        old.update(hotfix_base_tag='v0.6.5', hotfix_revision=1)
        self.baseline.write_text(json.dumps(old))
        with self.assertRaisesRegex(ValueError, 'non-increasing'):
            self.prepare()


    def test_android_is_required(self):
        """@brief 缺少 APK 必须阻断整个程序热修复，不回退成三平台发布。

        桌面主程序和更新器均保留有效夹具，因此错误只来自安卓闭包。
        不能靠缺少无关桌面文件让这个必要平台测试碰巧失败。
        """
        self.apk.unlink()
        # 记录仍然存在，拒绝必须来自实际安装包缺失，而非其他旧前提。
        with self.assertRaisesRegex(ValueError, 'APK'):
            self.prepare()

    def test_android_source_and_revision(self):
        """@brief 桌面来源正确时，安卓旧提交或旧修订也必须分别阻断。

        每个反例重新复制原记录，避免先前损坏掩盖当前字段的检查。
        APK 大小和摘要保持原值，源码与修订必须作为独立身份核验。
        """
        for key, value in (('source', 'b' * 40), ('hotfix_revision', 0), ('hotfix_revision', 2)):
            record = dict(self.android_record)
            record[key] = value
            (self.apk.parent / 'build-info.json').write_text(json.dumps(record))
            # 不改变 APK 字节，让拒绝明确对应本次变更的来源或修订字段。
            with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                self.prepare()

    def test_android_platform_cannot_be_omitted(self):
        """@brief 全局修订不能升高而遗漏线上 Android 节点。

        当前普通版本已经发布安卓，热修复不能缩小其既有平台集合。
        缺平台必须明确失败，不能静默把全局修订只应用到桌面。
        """
        old = json.loads(self.baseline.read_text())
        del old['platforms']['android']
        self.baseline.write_text(json.dumps(old))
        with self.assertRaisesRegex(ValueError, 'requires Android'):
            self.prepare()

    def test_server_revalidates_apk(self):
        """@brief 暂存后的安装包或元数据变化必须在服务器切清单前拒绝。

        校验分别破坏来源记录与正文，证明两种独立输入都被复核。
        先恢复记录再破坏 APK，避免第二个断言仍然只命中来源错误。
        """
        document, _ = self.prepare()
        staged = self.stage / document['platforms']['android']['url'].lstrip('/')
        record_path = staged.parent / 'build-info.json'
        record = json.loads(record_path.read_text())
        record['source'] = 'c' * 40
        record_path.write_text(json.dumps(record))
        # 元数据不计作可执行制品，但仍需参与来源闭包的服务器复核。
        with self.assertRaisesRegex(ValueError, 'source'):
            validate(self.stage, self.live)
        record_path.write_text(json.dumps(self.android_record))
        staged.write_bytes(staged.read_bytes() + b'changed')
        with self.assertRaisesRegex(ValueError, 'checksum'):
            validate(self.stage, self.live)

    def test_server_adjacent_validator(self):
        """@brief 实际服务器工具布局同样复用 APK 核验，不依赖源码树存在。

        tools 只复制发布命令实际传输的文件，不能借本仓目录满足依赖。
        验证调用真实动态载入入口，覆盖邻接文件路径的部署契约。
        """
        self.prepare()
        tools = self.root / 'tools'
        tools.mkdir()
        source = Path(__file__).resolve().parent
        for name in ('prepare_program.py', 'prepare_assets.py'):
            shutil.copyfile(source / name, tools / name)
        shutil.copyfile(source.parent / 'ci/android-release.py', tools / 'android-release.py')
        # 动态模块采用独立名称，邻接路径必须从这份真实暂存脚本计算。
        spec = importlib.util.spec_from_file_location('staged_program_validator', tools / 'prepare_program.py')
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        module.validate(self.stage, self.live)


if __name__ == '__main__':
    unittest.main()
