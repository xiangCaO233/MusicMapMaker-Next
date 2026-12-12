# iOS TestFlight

在 GitHub Actions 选择 **iOS TestFlight → Run workflow → main**，将 `mode` 设为 `external`，即可为本次选定的 `main` 提交构建 iOS 并交给 `MMM Beta`。默认的 `archive` 只归档，不上传。

TestFlight 仅支持独立手动调度。推送 `ci`、手动完整构建、PR、网站发布和热修复均不会启动它。如需分发已通过完整 CI 的代码，启动前请核对 `main` 仍指向已验证的提交。此流程不会提交 App Store 正式审核、修改公开链接或增删测试员。

## 首次准备

1. 在 [App Store Connect](https://appstoreconnect.apple.com/apps) 确认有 iOS 应用记录，Bundle ID 为 `top.xiang233.musicmapmaker-next`。如果需要新建，先核对开发者团队和现有 macOS 应用记录。上传需要有效的 Apple Developer Program 团队及相应权限。
2. 使用自托管 Apple Silicon Mac，准备 Xcode 26 或更高版本、iOS 26 或更高版本 SDK、CMake 3.31+、Ninja、Python 3、Git LFS、递归子模块及 NAS 资源访问权限。给全源码构建、ThinLTO 对象和 dSYM 留足磁盘空间。
3. 在运行账号的钥匙串安装 Apple Development 身份和私钥，将对应的 iOS 开发描述文件保存为 `~/.config/mmm-testflight/development.mobileprovision`。也可在 GitHub 环境 `ios-testflight` 的变量 `MMM_IOS_PROFILE` 中指定其他绝对路径。首次签名可能需要在 Mac 本机允许钥匙串访问。无图形会话时若出现 `errSecInternalComponent`，先在已登录的 Mac 终端执行下方归档命令确认钥匙串可用。
4. 为自动编号上传和外测准备具有 App 管理权限的 App Store Connect 团队密钥，在同一环境中同时配置 `MMM_ASC_KEY_PATH`、`MMM_ASC_KEY_ID` 和 `MMM_ASC_ISSUER_ID`。第一项为 Mac 上团队 API 私钥的绝对路径，后两项分别是 Key ID 和 Issuer ID。私钥文件放在仓库和工作目录外，仅授权运行账号读取。API 密钥不替代本地开发签名。
5. 建议在 GitHub 的 `ios-testflight` 环境限制仅 `main` 可部署，并按需设置审批人。开发归档会包含设备描述文件，保留在受控的 Mac 上。
6. 在 Apple 维护外测资料和 `MMM Beta` 群组。脚本会核对 Bundle ID 和群组 ID，重建群组后要复核目标。Mac 需保持 Runner 所在桌面会话的登录钥匙串可用。
7. 默认由管理员在 Apple 后台答复出口合规。仅在确认适用豁免后，才将 `MMM_ASC_EXEMPT_VERSION` 设为已确认的营销版本，将 `MMM_ASC_EXEMPT_FINGERPRINT` 设为以下命令输出的摘要。版本或匹配到的客户端加密源文件变更时不会沿用答复。摘要只作为变更提醒，不能识别所有依赖和分发地区的变化。更换加密库、用途或分发范围前应撤下授权并重新核对。已提交的答复不会被脚本覆盖。

```bash
PYTHONPATH="$PWD/scripts/ios" python3 -B -c 'import testflight_connect as asc; print(asc.crypto_snapshot())'
```

## 单独运行和恢复

按本次操作选择 `mode`。

| mode | 行为 |
| --- | --- |
| `archive`（默认） | 仅在 Mac 的 `~/build_mmm_testflight` 中生成开发归档，离线按本地归档编号。 |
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
