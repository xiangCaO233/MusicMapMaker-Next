# iOS TestFlight

在 GitHub Actions 选择 **iOS TestFlight → Run workflow → main**，将 `mode` 设为 `external`，即可为本次选定的 `main` 提交构建 iOS 并交给 `MMM Beta`。默认的 `archive` 归档并在本机试导出 IPA，不上传。

TestFlight 仅支持独立手动调度。推送 `ci`、手动完整构建、PR、网站发布和热修复均不会启动它。如需分发已通过完整 CI 的代码，启动前请核对 `main` 仍指向已验证的提交。此流程不会提交 App Store 正式审核、修改公开链接或增删测试员。

## Mac Runner 工作区

macOS 桌面构建、TestFlight 和签名维护共用 `$GITHUB_WORKSPACE` 根目录，各任务在同一 Runner 上串行检出指定提交。三者都保留 `clean: false`，签名维护也不启用稀疏检出。桌面构建使用 `$GITHUB_WORKSPACE/build_ci_macos_arm64`，iOS 构建和归档使用 `$HOME/build_mmm_testflight`。

从独立检出迁移时，先确认 Runner 空闲且旧检出没有独有改动。若 `.mmm-ios-build` 和 `CMakeCache.txt` 指向旧的 `ios-source`，请保留历史 `.xcarchive` 和同一工具链的 `_deps`，清理旧的 iOS 构建中间文件及路径标记，再移除旧检出。下一次手动构建会按共享源码路径重新配置。

## 首次准备

1. 在 [App Store Connect](https://appstoreconnect.apple.com/apps) 确认有 iOS 应用记录，Bundle ID 为 `top.xiang233.musicmapmaker-next`。如果需要新建，先核对开发者团队和现有 macOS 应用记录。上传需要有效的 Apple Developer Program 团队及相应权限。
2. 使用自托管 Apple Silicon Mac，准备 Xcode 26 或更高版本、iOS 26 或更高版本 SDK、CMake 3.31+、Ninja、Python 3、Git LFS、递归子模块及 NAS 资源访问权限。给全源码构建、ThinLTO 对象和 dSYM 留足磁盘空间。
3. 在 Mac Runner 的 `~/.config/mmm-testflight/distribution` 保留首代分发身份。目录权限为 700，`current` 是指向同级子目录的相对符号链接。子目录包含以随机口令加密的 RSA 私钥 `key.pem` 和由该密钥对应证书签发的 MMM App Store 描述文件 `appstore.mobileprovision`。使用 Homebrew OpenSSL。证书签发需要团队有空余名额。初装或丢失材料时需管理员重新建立受信任的首代。
4. GitHub 环境 `ios-testflight` 只允许 `main` 分支部署。将上述口令配置为环境密文 `MMM_IOS_SIGNING_PASSWORD`。更新此密文前应同步重新加密现有私钥。不要在工作目录、命令行或日志中保存口令和私钥。
5. 在同一环境配置团队密钥的 `MMM_ASC_KEY_PATH`、`MMM_ASC_KEY_ID` 和 `MMM_ASC_ISSUER_ID`。第一项是 Mac 上 API 私钥的绝对路径，文件权限为 600。该密钥需要能够管理该应用的 TestFlight、分发证书和 App Store 描述文件。
6. 在 Apple 维护外测资料和 `MMM Beta` 群组。脚本会核对 Bundle ID 和群组 ID，重建群组后要复核目标。Runner 必须在线，归档和导出使用临时钥匙串和明确的本机分发身份，不需要个人 Xcode 会话或登录钥匙串。
7. 默认由管理员在 Apple 后台答复出口合规。仅在确认适用豁免后，才将 `MMM_ASC_EXEMPT_VERSION` 设为已确认的营销版本，将 `MMM_ASC_EXEMPT_FINGERPRINT` 设为以下命令输出的摘要。版本或匹配到的客户端加密源文件变更时不会沿用答复。摘要只作为变更提醒，不能识别所有依赖和分发地区的变化。更换加密库、用途或分发范围前应撤下授权并重新核对。已提交的答复不会被脚本覆盖。

```bash
PYTHONPATH="$PWD/scripts/ios" python3 -B -c 'import testflight_connect as asc; print(asc.crypto_snapshot())'
```

## 签名维护

`iOS Signing Maintenance` 每周一北京时间 10:17 调度，也可在 main 单独手动运行。它只检查和维护签名身份，不构建应用、不上传、不送审。每次归档前重复检查。续办现有构建不打开分发钥匙串。

证书或描述文件剩余有效期不超过 30 天（含已过期）时，Runner 在 Mac 生成下一把加密私钥，向 Apple 申请新证书和描述文件。验证团队、应用、权限和私钥匹配后切换 `current`，不撤销旧证书。若请求中断，保留 `after-<旧描述文件 UUID>` 供下次按公钥找回证书，切勿手工删除或重复申请。Apple 配额不足、协议待确认、API 密钥失效或材料损坏时请处理任务报错，再重跑维护任务。

## 单独运行和恢复

按本次操作选择 `mode`。

| mode | 行为 |
| --- | --- |
| `archive`（默认） | 在 Mac 的 `~/build_mmm_testflight` 中生成分发归档，按本地归档编号。临时导出 IPA 校验后清除，不上传。 |
| `upload` | 归档并上传带符号的构建，外测由管理员管理。 |
| `external` | 归档、上传，等待 Apple 处理，补齐简体中文测试说明、启用自动通知、追加到已有外测组并按状态送审或启动测试。 |
| `resume` | 必须填写 `build_number`，为当前 APPVER 下已经上传的构建续办外测，跳过编译、签名和上传。 |

上传时留空 `build_number` 会取当前 iOS 营销版本在 Apple 已有构建、上传记录和本机归档中的最大编号加一。营销版本来自根工程 `APPVER`。编号范围为 1 到 9999，不回绕，不覆盖历史归档。手动上传期间不要同时从 Organizer 上传相同版本。

如果同一版本已有构建在审，Apple 可能暂时不允许提交下一份构建。先核实 Apple 已经收到新包，等待前一份审核结束后使用 `resume`。缺少合规信息时，在 TestFlight 的对应构建旁点「管理」，按实际情况补答，再用 `resume`。避免直接重跑整条上传任务导致产生新构建。工作流确认已送审后即可结束，获批时间由 Apple 决定。

## Mac 本地运行

在仓库根目录执行，先完成递归子模块初始化。打包前检查发布用的签名输入，勿将私钥和描述文件提交到仓库。

```bash
git lfs pull --include="packaging/ios/Assets.xcassets/**,assets/skins/mmm-default/resources/font/NotoSansMonoCJKsc-Regular.otf" --exclude=""
bash "$PWD/scripts/ios/build.sh" --target device --build-type RelWithDebInfo \
  --build-dir "$HOME/build_mmm_testflight_local"
python3 "$PWD/scripts/ios/testflight.py" \
  --build-dir "$HOME/build_mmm_testflight_local" \
  --profile "$HOME/.config/mmm-testflight/development.mobileprovision" \
  --build-number 1
```

示例构建号仅适用于从未使用过 1 的版本。要直接上传，在首次执行归档命令时追加 `--upload`。本地使用 API 时在当前终端导出同名的三项环境变量。外测追加 `--upload --external`。可运行 `python3 -B -m unittest discover -s "$PWD/scripts/ios" -p 'test_*.py'` 离线验证编号、上传和外测保护。

## 对外发链接

1. 在 App Store Connect 打开应用的 **TestFlight**，等构建处理完成。按实际情况填写出口合规、测试说明、反馈邮箱及审核所需的联系方式和测试账号。
2. 首次先创建内部测试组，再在「外部测试」旁点加号建组，添加可外测的构建，填写测试重点并提交 TestFlight 审核。首次提交需要完整审核。若未选择自动通知，通过后手动开始测试。
3. 在该外部组的「测试员」页选「创建公开链接」。可以允许所有人，也可以限定设备和系统版本、设置名额。确认后复制 Apple 生成的链接发给测试者。测试者安装 TestFlight 后在设备上打开链接。只邀请指定人员时使用邮件邀请。
4. 新构建加入同一个组，可以沿用原链接。停止招募可在公开链接管理中停用链接。公开链接可被转发，分享前检查人数限制和准入条件。

Apple 文档提供[上传构建](https://developer.apple.com/help/app-store-connect/manage-builds/upload-builds/)和[邀请外部测试员](https://developer.apple.com/help/app-store-connect/test-a-beta-version/invite-external-testers/)的完整步骤。
