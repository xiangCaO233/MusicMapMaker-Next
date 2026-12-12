# iOS TestFlight

日常分发使用 GitHub Actions 的 **iOS TestFlight** 手动工作流。它和网站、GitHub Release、热修复及 `ci` 分支独立。工作流合入默认分支后可在 Actions 打开。首次操作建议先只归档，再用 Xcode Organizer 验证 Apple 账号和分发权限。

## 首次准备

1. 在 [App Store Connect](https://appstoreconnect.apple.com/apps) 确认有 iOS 应用记录，Bundle ID 为 `top.xiang233.musicmapmaker-next`。如果需要新建，先核对开发者团队和现有 macOS 应用记录。上传需要有效的 Apple Developer Program 团队及相应权限。
2. 使用自托管 Apple Silicon Mac，准备 Xcode 26 或更高版本、iOS 26 或更高版本 SDK、CMake 3.31+、Ninja、Python 3、Git LFS、递归子模块及 NAS 资源访问权限。给全源码构建、ThinLTO 对象和 dSYM 留足磁盘空间。
3. 在运行账号的钥匙串安装 Apple Development 身份和私钥，将对应的 iOS 开发描述文件保存为 `~/.config/mmm-testflight/development.mobileprovision`。也可在 GitHub 环境 `ios-testflight` 的变量 `MMM_IOS_PROFILE` 中指定其他绝对路径。首次签名可能需要在 Mac 本机允许钥匙串访问。无图形会话时若出现 `errSecInternalComponent`，先在已登录的 Mac 终端执行下方归档命令确认钥匙串可用。
4. 在 Xcode 中登录具有分发权限的团队账号。需要无人值守认证时，在同一环境中同时配置 `MMM_ASC_KEY_PATH`、`MMM_ASC_KEY_ID` 和 `MMM_ASC_ISSUER_ID`。第一项为 Mac 上团队 API 私钥的绝对路径，后两项分别是 Key ID 和 Issuer ID。私钥文件放在仓库和工作目录外，仅授权运行账号读取。API 密钥不替代本地开发签名。
5. 建议在 GitHub 的 `ios-testflight` 环境限制仅 `main` 可部署，并按需设置审批人。开发归档会包含设备描述文件，保留在受控的 Mac 上。

## 手动运行

在 Actions 选择 **iOS TestFlight → Run workflow**，分支选 `main`。营销版本沿用根工程的 `APPVER`。填入该版本尚未使用的递增构建号，范围为 1 到 9999。

- 默认只归档，结果位于 Mac 的 `~/build_mmm_testflight/MusicMapMaker-Next-<版本>-<构建号>.xcarchive`。双击归档后可在 Xcode Organizer 选择 **Distribute App → App Store Connect**。需要公开链接时避免选择仅限内部测试的分发方式。
- 勾选上传时，脚本会在同一次运行中请求 Xcode 自动分发签名并上传符号和构建。该操作需要团队提供相应的分发证书和描述文件，或允许 Xcode 自动管理。不会提交 App Store 正式版，也不会自行创建公开链接。App Store Connect 已配置的自动分发组仍按其规则运行。
- 同名归档不会被覆盖。上传失败后先查 Apple 的构建记录，未收到时可以用 Organizer 重试已有归档。重新运行工作流时选用新构建号。升级 Xcode 后如果构建目录身份检查失败，应先保存历史归档，再更换构建目录。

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

示例构建号仅适用于从未使用过 1 的版本。要直接上传，在首次执行归档命令时追加 `--upload`。本地使用 API 时在当前终端导出同名的三项环境变量。可单独运行 `python3 "$PWD/scripts/ios/test_testflight.py"` 检查参数和上传保护，测试不访问 Apple。

## 对外发链接

1. 在 App Store Connect 打开应用的 **TestFlight**，等构建处理完成。按实际情况填写出口合规、测试说明、反馈邮箱及审核所需的联系方式和测试账号。
2. 首次先创建内部测试组，再在「外部测试」旁点加号建组，添加可外测的构建，填写测试重点并提交 TestFlight 审核。首次提交需要完整审核。若未选择自动通知，通过后手动开始测试。
3. 在该外部组的「测试员」页选「创建公开链接」。可以允许所有人，也可以限定设备和系统版本、设置名额。确认后复制 Apple 生成的链接发给测试者。测试者安装 TestFlight 后在设备上打开链接。只邀请指定人员时使用邮件邀请。
4. 新构建加入同一个组，可以沿用原链接。停止招募可在公开链接管理中停用链接。公开链接可被转发，分享前检查人数限制和准入条件。

Apple 文档提供[上传构建](https://developer.apple.com/help/app-store-connect/manage-builds/upload-builds/)和[邀请外部测试员](https://developer.apple.com/help/app-store-connect/test-a-beta-version/invite-external-testers/)的完整步骤。
