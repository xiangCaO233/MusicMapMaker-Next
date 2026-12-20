"""在隔离的 Git 历史中验证网站公告基线，不调用模型或发布网站。"""

from pathlib import Path
import tempfile
import unittest

from release_changelog_base import git, release_base


# /// @brief 构造正式标签与版本提交分离的发布历史。
class ReleaseChangelogTest(unittest.TestCase):
    """使用真实 Git 解析合并和标签，避免用预设的提交顺序代替可达性。

    所有引用只存在于每例的临时仓库，不修改开发者分支或远端。
    """
    # /// @brief 初始化与当前发布流程无关的最小源码树。
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        git(self.root, 'init', '-qb', 'main')
        # 测试标签也要支持附注，不能依赖开发机的身份或签名交互。
        for option, value in [('user.name', 'Test'), ('user.email', 'test@example.invalid'),
                              ('commit.gpgSign', 'false'), ('tag.gpgSign', 'false')]:
            git(self.root, 'config', option, value)

    # /// @brief 用真实 APPVER 变更区分版本声明和普通修复。
    def record(self, subject, version=None):
        # 只有显式传入版本时才写文件，让无关修复不出现在 APPVER 历史中。
        if version:
            (self.root / 'CMakeLists.txt').write_text(f'set(APPVER "{version}")\n')
            git(self.root, 'add', 'CMakeLists.txt')
        # 空提交仍然参与 Git 可达性判断，不需要创建虚假的业务源码。
        git(self.root, 'commit', '--allow-empty', '-qm', subject)
        return git(self.root, 'rev-parse', 'HEAD')

    # /// @brief 补合并后仍使用原始发布提交，不能把主线同期修复归入已发布范围。
    def test_restored_release_tag(self):
        """复现旧 ci 在主线之外发布、后来补合并的历史。

        旧标签在合并的第二父链上，沿第一父链搜索会漏掉它。
        选择补合并提交作为起点又会吞掉标签与合并之间的修复。
        """
        self.record('上轮正式版', '0.6.7')
        git(self.root, 'tag', 'v0.6.7')
        git(self.root, 'checkout', '-qb', 'ci')
        published = self.record('独立版本提交', '0.6.8')
        # 附注标签自身有独立对象，输出必须是被引用的提交而非标签对象。
        git(self.root, 'tag', '-a', 'v0.6.8', '-m', '正式版')
        git(self.root, 'checkout', '-q', 'main')
        # 先在主线修复，再把旧发布 tag 合回，复现 #366 与 #394 的相对位置。
        fix = self.record('发布之后的修复')
        git(self.root, 'merge', '-q', '--no-ff', 'v0.6.8', '-m', '补回版本')
        # 无标签的中间版本不能覆盖上一次正式发布，即使它改过 APPVER。
        self.record('未发布的版本声明', '0.6.9')
        self.record('本次版本', '0.6.10')
        base = release_base(self.root, 'v0.6.10')
        self.assertEqual(base, published)
        commits = git(self.root, 'rev-list', base + '..HEAD').splitlines()
        self.assertIn(fix, commits)
        self.assertNotIn(published, commits)

    # /// @brief 排除热修复、候选、当前版本、未来版本和不可达分支。
    def test_stable_tags_only(self):
        """同时构造多个可能被误选的标签，确保数字排序优先于名称排序。

        在当前提交上打同版本标签模拟发布失败后的重跑。
        若选中该标签，公告范围将为空并阻止恢复发布。
        """
        old = self.record('旧版', '0.6.9')
        git(self.root, 'tag', 'v0.6.9')
        latest = self.record('上次发布', '0.6.10')
        git(self.root, 'tag', 'v0.6.10')
        # 旁支虽然有更高的正式版本号，但本次发布没有引入它的提交。
        git(self.root, 'checkout', '-qb', 'other')
        self.record('其他分支', '0.6.11')
        git(self.root, 'tag', 'v0.6.11')
        git(self.root, 'checkout', '-q', 'main')
        self.record('重跑已打标签的版本', '0.6.12')
        # 后缀不能截断再比较，否则候选标签会被误认为正式的 0.6.11。
        for tag in ('v0.6.10-hotfix.1', 'v0.6.11-rc.1', 'v0.6.12', 'v0.7.0'):
            git(self.root, 'tag', tag)
        self.assertEqual(release_base(self.root, 'v0.6.12'), latest)
        # 显式指定的历史版本优先于自动选择，不应受默认版本排序影响。
        self.assertEqual(release_base(self.root, 'v0.6.12', 'v0.6.9'), old)

    # /// @brief 旧仓库没有正式标签时可以回退，但不能凭空构造更早的版本。
    def test_legacy_version_history(self):
        # 首个版本没有上一版，必须拒绝将全部仓库历史交给模型。
        first = self.record('初始版本', '0.6.7')
        with self.assertRaisesRegex(ValueError, '找不到上一正式版'):
            release_base(self.root, 'v0.6.7')
        # 根提交也是合法起点，使用排他范围无需访问不存在的父提交。
        self.record('下一版', '0.6.8')
        self.assertEqual(release_base(self.root, 'v0.6.8'), first)

    # /// @brief 浅克隆中的可见提交不一定包含最近的发布边界。
    def test_shallow_history(self):
        self.record('上次发布', '0.6.7')
        git(self.root, 'tag', 'v0.6.7')
        self.record('新版本', '0.6.8')
        # 本地路径克隆会忽略 depth，使用文件协议实际截断历史。
        # 只需要提交图，裸仓库即可覆盖 Runner 历史不完整的条件。
        shallow = self.root / 'shallow'
        git(self.root, 'clone', '-q', '--bare', '--depth=1', self.root.as_uri(), str(shallow))
        with self.assertRaisesRegex(ValueError, '完整 Git 历史'):
            release_base(shallow, 'v0.6.8')


if __name__ == '__main__':
    unittest.main()
