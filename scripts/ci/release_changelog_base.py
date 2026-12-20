"""选择正式版更新公告的排他起点，不修改仓库或查询移动中的分支。"""

import re
import subprocess
import sys


# /// @brief 只读取本次构建的源码仓，Git 失败时不能把错误当作没有标签。
def git(root, *args):
    return subprocess.check_output(['git', '-C', str(root), *args], encoding='utf-8').strip()


# /// @brief 返回上一次正式发布提交的完整 SHA，调用方使用它构造 base..HEAD。
def release_base(root, version, override=''):
    """发布 tag 可能是合并的第二父提交，不能只遍历第一父链。

    允许重跑已打 tag 的版本，但不能把本版或更高版本当作上一版。
    手动指定基线仍具有最高优先级，兼容历史发布的显式修正入口。
    """
    if override:
        # 先解引用为固定提交，避免引用名被当作范围表达式或命令选项。
        return git(root, 'rev-parse', '--verify', '--end-of-options', override + '^{commit}')

    # 缺失祖先会把上一次发布误判为不存在，不能用不完整的历史推导公告。
    if git(root, 'rev-parse', '--is-shallow-repository') == 'true':
        raise ValueError('正式版公告需要完整 Git 历史')
    if not re.fullmatch(r'v[0-9]+\.[0-9]+\.[0-9]+', version):
        raise ValueError('正式版公告需要三段版本号')
    current = tuple(map(int, version[1:].split('.')))
    previous = None
    # 只接受当前源码可达的正式标签。忽略热修复、候选版本和其他分支的标签。
    # 按数字比较避免 0.6.10 被排在 0.6.9 之前，也不依赖标签创建时间。
    for tag in git(root, 'tag', '--merged', 'HEAD', '--list', 'v*').splitlines():
        if not re.fullmatch(r'v[0-9]+\.[0-9]+\.[0-9]+', tag):
            continue
        number = tuple(map(int, tag[1:].split('.')))
        if number < current and (previous is None or number > previous[0]):
            previous = number, tag
    if previous:
        # 显式使用标签命名空间，轻量和附注标签都解析到提交本身。
        tag = previous[1]
        print(f'[website-release] 上一正式版标签: {tag}', file=sys.stderr)
        return git(root, 'rev-parse', '--verify', f'refs/tags/{tag}^{{commit}}')

    # 旧仓库可能尚未建立正式标签。仅此时才查看版本文件历史，
    # 跳过同版本的重复调整，避免把版本 PR 或格式化提交当成上次发布。
    print('[website-release] 未找到更早的正式标签，回退到 APPVER 历史', file=sys.stderr)
    for commit in git(root, 'log', '--format=%H', '-G', 'APPVER', '--', 'CMakeLists.txt').splitlines():
        text = git(root, 'show', f'{commit}:CMakeLists.txt')
        match = re.search(r'^\s*set\s*\(\s*APPVER\s+"v?([0-9]+\.[0-9]+\.[0-9]+)"', text, re.M)
        if match and tuple(map(int, match[1].split('.'))) < current:
            return commit
    # 从整个仓库起点生成会把往年改动一起交给模型，应由发布者明确基线。
    raise ValueError('找不到上一正式版，请检查标签或指定 MMM_VERSION_UPDATE_COMMIT')


if __name__ == '__main__':
    # 标准输出只提供 SHA，诊断走标准错误，避免污染 Bash 的命令替换。
    print(release_base(*sys.argv[1:]))
