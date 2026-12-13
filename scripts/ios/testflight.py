#!/usr/bin/env python3
"""将 Ninja 构建的 iOS 真机应用归档，显式选择上传时交给 Xcode 分发签名。"""

import argparse
import contextlib
import datetime
import hashlib
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

import testflight_connect as asc
import testflight_signing as signing

# 身份与 Modules/Main 中的设备目标一致。不能根据输入路径推断并签署其他应用。
# 包名只决定归档目录名，签名授权以描述文件里的应用标识为准。
APP = "MusicMapMaker-Next"
BUNDLE = "top.xiang233.musicmapmaker-next"


# 所有参数独立传递，不把证书名称、工作目录或外部输入拼成 shell。
# 工具失败直接中止，不能继续拿上一次归档执行上传。
def read(*args):
    """读取工具的单行或多行文本输出，保留原始错误通道。"""
    return subprocess.check_output(args, text=True).strip()


def require(condition, reason):
    """校验输入或工具结果，诊断不包含描述文件正文和凭据。"""
    if not condition:
        sys.exit(reason)


def build_number(value):
    """采用最多四位的正整数，同一营销版本的每次上传必须递增。"""
    # 保留字符串类型写入 CFBundleVersion；营销版本独立继承自 CMake。
    # 仅手动指定时经过该入口；自动模式分别合并本机归档和 Apple 记录。
    require(re.fullmatch(r"[1-9][0-9]{0,3}", value), "构建号应为 1 到 9999 的整数")
    return value


def signing_info(profile, identities, distribution=False):
    """校验指定用途的描述文件，并且只选用该文件实际授权的钥匙串身份。"""
    # 本地开发与 Runner 分发身份严格分开。拒绝其他应用和通配符，
    # 防止多团队机器上按名称选择证书时，恰好选到另一个账号。
    ent = profile["Entitlements"]
    team = ent["com.apple.developer.team-identifier"]
    # 老账号的应用前缀可能与团队编号不同，两者需要分别验证。
    app_id = ent["application-identifier"]
    require("iOS" in profile["Platform"] and ent.get("get-task-allow") is (not distribution),
            "iOS 描述文件与签名用途不匹配")
    if distribution:
        # Ad Hoc 和企业分发同样关闭调试权限，但不能用于 TestFlight。
        require(ent.get("beta-reports-active") is True and "ProvisionedDevices" not in profile
                and not profile.get("ProvisionsAllDevices"), "需要 App Store 分发描述文件")
    require(team in profile["TeamIdentifier"] and
            any(app_id == prefix + "." + BUNDLE for prefix in profile["ApplicationIdentifierPrefix"]),
            "描述文件的团队或应用标识不匹配")
    # plist 的日期是 UTC，不能用本地时区比较有效期。
    now = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)
    require(profile["ExpirationDate"] > now, "签名描述文件已过期")

    # SHA-1 仅用于匹配 security 返回的证书指纹，签名算法由 codesign 选择。
    # 开发文件可以包含多张证书，只有本机具备私钥的合法身份才会列出。
    kind = "Apple Distribution" if distribution else "Apple Development"
    for certificate in profile["DeveloperCertificates"]:
        fingerprint = hashlib.sha1(certificate).hexdigest().upper()
        match = re.search(r'\b' + fingerprint + rf'\s+"({kind}:[^"]+)"', identities)
        if match:
            # 不直接复制描述文件中的授权上限，尤其不能带入通配钥匙串组。
            # 分发身份显式关闭调试，仅保留该应用本身和外测签名所需的授权。
            rights = {"application-identifier": app_id,
                      "com.apple.developer.team-identifier": team,
                      "get-task-allow": not distribution, "keychain-access-groups": [app_id]}
            if distribution:
                rights["beta-reports-active"] = True
            return team, fingerprint, match[1], rights
    sys.exit(f"钥匙串缺少与描述文件匹配的 {kind} 证书和私钥")


def device_metadata(binary):
    """以 Mach-O 平台校验输入，用当前构建 SDK 补齐 Ninja 缺少的 Xcode 元数据。"""
    # Apple Silicon 模拟器同样使用 arm64，单独校验 CPU 架构无法阻止误传。
    load = read("xcrun", "vtool", "-show-build", binary)
    require(re.search(r"(?m)^\s*platform\s+IOS\s*$", load)
            and read("xcrun", "lipo", "-archs", binary) == "arm64",
            "需要 iPhoneOS arm64 真机应用")
    # 从链接结果和选定工具链分别取值。切换 Xcode 后旧的增量包不能直接分发。
    sdk = read("xcrun", "--sdk", "iphoneos", "--show-sdk-version")
    require(re.search(r"(?m)^\s*sdk\s+" + re.escape(sdk) + r"\s*$", load),
            "真机包和当前 Xcode SDK 不一致，请重新构建")
    # 营销版本由根工程管理，不能通过修改 SDK 或版本字符串冒充另一套构建。
    version = read("xcodebuild", "-version").splitlines()
    # DTXcode 按主、次、修订版本编码。缺失的修订位补零，
    # DTXcodeBuild 则保留工具链构建标识，不能与 SDK 的构建标识混为一谈。
    parts = [int(x) for x in version[0].split()[1].split(".")]
    major, minor, patch = (parts + [0, 0])[:3]
    require(major >= 26 and int(sdk.split(".")[0]) >= 26, "需要 Xcode 26 和 iOS 26 SDK 或更新版本")
    sdk_build = read("xcrun", "--sdk", "iphoneos", "--show-sdk-build-version")
    # 真机包只有 arm64 切片。App Store Connect 从应用的 Info.plist 读取硬件要求，
    # 归档清单的 Architectures 不能替代该声明。仅在平台与架构校验通过后写入。
    return dict(CFBundleSupportedPlatforms=["iPhoneOS"], CFBundleInfoDictionaryVersion="6.0",
                UIRequiredDeviceCapabilities=["arm64"],
                DTPlatformName="iphoneos", DTPlatformVersion=sdk, DTPlatformBuild=sdk_build,
                DTSDKName="iphoneos" + sdk, DTSDKBuild=sdk_build, DTCompiler="com.apple.compilers.llvm.clang.1_0",
                DTXcode=f"{major:02d}{minor}{patch}", DTXcodeBuild=version[1].split()[-1],
                BuildMachineOSBuild=read("sw_vers", "-buildVersion"))


def verify_symbols(binary, symbols):
    """符号包必须对应同一可执行文件，并且确实包含编译单元。"""
    # UUID 在链接时生成，后续执行 strip 和重新签名都不应该改变它。
    # 对具体的 DWARF 文件检查，防止把归档路径中的字符串误认为符号标识。
    dwarf = symbols / "Contents/Resources/DWARF" / APP
    require(dwarf.is_file(), "dSYM 中没有应用的 DWARF 文件")
    uuid = read("xcrun", "dwarfdump", "--uuid", binary).split()[1]
    require(read("xcrun", "dwarfdump", "--uuid", dwarf).split()[1] == uuid,
            "dSYM 与真机应用不匹配")
    # ThinLTO 对象被提前删除时，空 dSYM 仍可能具有完全正确的 UUID。
    # 只读取节表大小，避免把整个大型调试信息展开到 Python 进程。
    sections = read("xcrun", "size", "-m", dwarf)
    require(re.search(r"Section __debug_info:\s+[1-9]", sections), "dSYM 不含调试信息")


def archive(args):
    """只改动归档副本，保留原始应用、已安装设备和前次成功产物。"""
    source = args.build_dir / "bin" / (APP + ".app")
    # 严格校验源目录的固定布局。即使归档名称相同，macOS 包的可执行文件也位于 Contents。
    info = plistlib.loads((source / "Info.plist").read_bytes())
    require(info["CFBundleIdentifier"] == BUNDLE and info["CFBundleExecutable"] == APP,
            "应用标识或可执行文件不匹配")
    # 冷启动的图标和中文字体来自 LFS，指针文本不应出现在安装包中。
    require((source / "Assets.car").is_file() and
            (source / "NotoSansMonoCJKsc-Regular.otf").stat().st_size > 1024,
            "缺少应用图标或启动字体，请检查 Git LFS")
    # 先验证平台，再操作签名材料。模拟器应用绝不能进入开发钥匙串授权流程。
    info.update(device_metadata(source / APP))
    # 版本还会参与目标路径计算，只接受仓库使用的三段式数值。
    # 归档按营销版本分组，升级版本后可以重新使用短构建号。
    version = info["CFBundleShortVersionString"]
    require(re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version), "请检查项目版本")
    # 即使 Mac 还保留上一次增量包，也不能给错误的营销版本分配构建号。
    require(version == args.version, "应用版本与 APPVER 不一致，请重新构建")
    # 持有工作流互斥锁直至送审结束，防止两次调度并行申请同一号码。
    # 构建号只写到归档副本，不回写源码，也不修改桌面构建的版本。
    if not args.build_number:
        args.build_number = asc.next_number(args.api, args.build_dir, APP, version)
    info["CFBundleVersion"] = args.build_number
    print(f"TestFlight {version} ({args.build_number})", flush=True)
    dest = args.build_dir / f"{APP}-{version}-{args.build_number}.xcarchive"
    require(not dest.exists(), "同一构建号的归档已存在，请检查后选择新的构建号")

    # 描述文件只解码到内存。签名时嵌入的原件必须与匹配证书的那一份一致。
    # 从同一份快照完成解码和嵌入，防止签名过程中用户在磁盘上更新了描述文件。
    # security cms 从标准输入接收原始 CMS 数据，不把解码结果写入持久缓存。
    raw_profile = args.profile.read_bytes()
    profile = plistlib.loads(subprocess.check_output(["security", "cms", "-D"], input=raw_profile))
    identities = read("security", "find-identity", "-v", "-p", "codesigning")
    team, cert, name, rights = signing_info(profile, identities, args.runner_signing)
    # 导出时固定与归档相同的证书和描述文件，杜绝 Xcode 重新选择云签名。
    if args.runner_signing:
        args.manual = dict(signingStyle="manual", signingCertificate=cert,
                           provisioningProfiles={BUNDLE: profile["UUID"]})
    # dSYM 的 UUID 必须与应用匹配，不能因增量构建残留而误上传旧符号。
    symbols = source.with_suffix(".app.dSYM")
    # 不在发布脚本内重新生成符号。此时最终可执行文件已经过 strip，
    # 缺失的调试映射只能通过重新链接并执行构建阶段的后处理恢复。
    if symbols.is_dir():
        verify_symbols(source / APP, symbols)
    else:
        # 历史真机包可供开发者在本地验证签名，自动上传则必须能还原崩溃堆栈。
        require(not args.upload, "上传要求带 dSYM 的 RelWithDebInfo 真机包")
        print("此归档缺少 dSYM，仅适合本地检查。")

    # 在同一文件系统暂存，完成签名验证后才以最终名称交给 Organizer。
    # 临时目录由当前调用独占，失败不清空用户选择的构建目录。
    with tempfile.TemporaryDirectory(dir=args.build_dir) as tmp:
        stage = Path(tmp) / "stage.xcarchive"
        relative = Path("Applications") / source.name
        app = stage / "Products" / relative
        # CMake 的构建目录可能还要用于调试安装，不能就地改写它的版本和签名。
        # Xcode 根据固定的目录关系定位产品和符号，dSYM 必须与 Products 同级。
        shutil.copytree(source, app)
        if symbols.is_dir():
            shutil.copytree(symbols, stage / "dSYMs" / symbols.name)
        # 图标、字体及清单一起受代码签名保护，签名后不能再修改任何包内资源。
        (app / "Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_BINARY))
        (app / "embedded.mobileprovision").write_bytes(raw_profile)
        entitlements = Path(tmp) / "entitlements.plist"
        entitlements.write_bytes(plistlib.dumps(rights))
        # MMM 使用静态依赖，只有应用本体需要重签。新增嵌套代码时应另行逐项签名。
        subprocess.run(["codesign", "--force", "--sign", cert, "--entitlements", entitlements,
                        "--generate-entitlement-der", app], check=True)
        # 返回成功只表示签署命令结束，在归档对外可见前再验证实际落盘的资源封印。
        subprocess.run(["codesign", "--verify", "--deep", "--strict", app], check=True)

        # ApplicationPath 相对 Products，便于整个归档移动到另一台 Mac 后继续导出。
        props = dict(ApplicationPath=str(relative), Architectures=["arm64"], SigningIdentity=name,
                     Team=team, CFBundleIdentifier=BUNDLE, CFBundleShortVersionString=version,
                     CFBundleVersion=args.build_number)
        manifest = dict(ArchiveVersion=2, ApplicationProperties=props, Name=APP, SchemeName=APP,
                        CreationDate=datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None))
        (stage / "Info.plist").write_bytes(plistlib.dumps(manifest))
        stage.rename(dest)
    print(f"归档已生成 {dest}", flush=True)
    return dest, team


def upload(path, team, credentials, manual=None, verify_only=False):
    """仅上传构建，外测在确认上传成功后单独处理。"""
    # 不让 Xcode 隐式修改用户指定的构建号；允许外测但不自动发送邀请。
    # Runner 提交时只使用团队 API 密钥。仅本地历史入口允许 Xcode 个人账号。
    # automatic 允许 Xcode 把开发签名替换成与应用团队一致的分发签名。
    # 只有 destination 为 upload 才联机提交，不能把本地导出成功视为已上传。
    options = dict(method="app-store-connect", destination="upload", signingStyle="automatic",
                   teamID=team, manageAppVersionAndBuildNumber=False,
                   testFlightInternalTestingOnly=False, uploadSymbols=True)
    # 自动签名仅供历史开发入口使用，不能用于团队密钥的分发。
    if manual:
        # 校验模式走相同的 App Store 导出路径，但只在临时目录中生成 IPA。
        options.update(manual)
        if verify_only:
            options["destination"] = "export"
    # 在运行 Xcode 之前拒绝缺少本地导出配置的校验，避免误传归档。
    require(not verify_only or manual, "本地校验要求指定分发身份")
    with tempfile.TemporaryDirectory() as tmp:
        # 导出日志和选项只服务本次提交，原归档在上传失败后仍留在构建目录内。
        # 没有通过命令行传入密钥内容，Xcode 自行读取宿主保管的文件。
        plist = Path(tmp) / "ExportOptions.plist"
        plist.write_bytes(plistlib.dumps(options))
        # Xcode 对手动签名不得自动申请或更新任何描述文件。
        updates = [] if manual else ["-allowProvisioningUpdates"]
        subprocess.run(["xcodebuild", "-exportArchive", "-archivePath", path,
                        "-exportPath", tmp, "-exportOptionsPlist", plist,
                        *updates, *credentials], check=True)
        if verify_only:
            # 不能只检查退出码，空输出目录也应视为验证失败。
            require(any(Path(tmp).glob("*.ipa")), "未导出 IPA")
            print("本地 App Store IPA 导出通过，未上传。")
            return
    # Apple 的异步处理和 Beta 审核不会在 xcodebuild 退出时同步完成。
    # 不根据进程退出码推断测试组已有可下载构建。
    print("Xcode 上传已完成，请在 App Store Connect 检查处理和审核状态。")


def main():
    """本地和手动工作流共用入口，本地开发归档不访问 App Store Connect。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True, help="真机构建目录")
    parser.add_argument("--runner-signing", action="store_true", help="使用 Runner 分发证书")
    parser.add_argument("--check-signing", action="store_true", help="只检查和续签，不归档或上传")
    parser.add_argument("--profile", type=Path, help="签名用开发描述文件，恢复外测无需提供")
    parser.add_argument("--build-number", type=build_number, help="留空自动递增")
    parser.add_argument("--external", action="store_true", help="上传后分发给 MMM Beta")
    parser.add_argument("--resume", action="store_true", help="仅处理已上传的指定构建")
    parser.add_argument("--upload", action="store_true", help="使用 Xcode 自动分发签名并上传")
    args = parser.parse_args()
    # 给任何子进程派发环境前移除持久解锁口令。续办已有构建不需要它。
    password = os.environ.pop("MMM_IOS_SIGNING_PASSWORD", "")
    # 周检与人工调度即便误拼参数也不能从检查路径进入上传分支。
    require(not args.check_signing or (args.runner_signing and not args.upload and
            not args.external and not args.resume), "续签检查不能同时发布")
    require(sys.platform == "darwin", "需要在装有 Xcode 的 Mac 上归档")
    # 在任何外部工具启动前固定路径。构建目录的软链接可能指向另一块磁盘。
    args.build_dir = args.build_dir.resolve()
    # 版本以本次检出的仓库为准，续传时也不能猜测最新上传的是哪一版。
    root = Path(__file__).resolve().parents[2]
    match = re.search(r'(?m)^set\(APPVER "([0-9]+\.[0-9]+\.[0-9]+)"\)$',
                      (root / "CMakeLists.txt").read_text(encoding="utf-8"))
    require(match, "请检查根工程的 APPVER")
    args.version = match[1]
    args.api = None
    if args.resume:
        # 恢复路径绝不重新签名或上传，也不使用另一次调度传入的最新构建号。
        require(args.build_number and not args.upload and not args.external, "恢复外测必须单独指定原构建号")
        # 恢复也要重新检查群组和包名，防止两次运行之间团队配置发生变化。
        api = asc.Connect()
        asc.verify_target(api, BUNDLE)
        asc.distribute(api, args.version, args.build_number)
        return
    require(not args.external or args.upload, "外测须同时显式启用上传")
    require(args.runner_signing or (args.profile and args.profile.is_file()), "找不到签名描述文件")
    credentials = []
    if args.upload or (args.runner_signing and not args.check_signing):
        # Runner 验证本地导出时传入同一团队密钥，避免 Xcode 偷用已登录的个人账号。
        # 自动编号和外测才需要在导出前向 Apple 查询版本，检查模式不调用导出器。
        # 密钥不会出现在归档的元数据中，也不由 Python 解析或复制。
        # 三个字段要么全部给出，要么全部留空。部分配置不能静默回退到个人账号。
        key, kid, issuer = [os.getenv("MMM_ASC_" + k) for k in ("KEY_PATH", "KEY_ID", "ISSUER_ID")]
        # 自动编号不可只看本地归档，其他开发者也可能用 Organizer 上传。
        # 只有指定构建号且无需外测的旧用法可以不配置 API 密钥。
        if args.upload and (args.external or not args.build_number):
            args.api = asc.Connect()
            asc.verify_target(args.api, BUNDLE)
        if args.runner_signing or key or kid or issuer:
            require(key and kid and issuer and Path(key).is_file(), "App Store Connect API 密钥配置不完整")
            credentials = ["-authenticationKeyPath", key, "-authenticationKeyID", kid,
                           "-authenticationKeyIssuerID", issuer]
    # 本机开发入口仍使用显式传入的描述文件，不启动证书轮换。
    # 只在检查和导出期间开放临时钥匙串；Apple 异步处理及审核无需签名私钥。
    context = (signing.prepare(BUNDLE, signing_info, password) if args.runner_signing
               else contextlib.nullcontext(args.profile))
    with context as args.profile:
        # 周检只验证分发身份，禁止通过归档的副作用递增编号。
        if args.check_signing:
            return
        path, team = archive(args)
        if args.runner_signing:
            # 下方入口复用同一份导出配置，归档模式只改变导出目的地。
            upload(path, team, credentials, args.manual, verify_only=not args.upload)
        elif args.upload:
            upload(path, team, credentials)
    # 只有 Xcode 成功退出才可启动分组。单独上传仍由管理员决定测试范围。
    if args.external:
        asc.distribute(args.api, args.version, args.build_number)


if __name__ == "__main__":
    # 工具的标准错误保留在终端。不要打印 Python 异常中的整条签名命令。
    # 失败向上游返回非零，让手动发布任务停在实际失败的环节。
    try:
        main()
    except (OSError, subprocess.CalledProcessError, plistlib.InvalidFileException, KeyError) as error:
        sys.exit(f"{error.cmd[0]} 执行失败，退出码 {error.returncode}" if isinstance(error, subprocess.CalledProcessError) else str(error))
