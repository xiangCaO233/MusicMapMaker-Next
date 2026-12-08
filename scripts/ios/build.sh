#!/usr/bin/env bash
# iOS 原生源码构建入口。模拟器和真机使用不同 SDK、依赖产物及构建树。
# 项目依赖使用 SOURCES_BUILD，MoltenVK 从固定上游源码构建并交给 FindVulkan。
# 只产出构建结果。模拟器安装和真机签名由调用方在构建成功后执行。
#
# 真机的 arm64 与 Apple Silicon 模拟器的 arm64 使用不同 Mach-O 平台，
# 两者不能按 CPU 架构互相复用。Xcode 自身及 Apple 系统框架由宿主提供。
# MMM 的第三方源码来自递归子模块。MoltenVK 和它的依赖由上游构建入口准备，
# 生成的 Vulkan 库只供同一个 MMM 构建目录使用，不发布至预编译仓库布局。
#
# 常用调用：
#   scripts/ios/build.sh --target simulator
#   scripts/ios/build.sh --target device --configure-only
# 可通过 --build-dir 把验证产物放到工作区之外。删除这个独立构建目录后，
# 下次运行会重新准备 MoltenVK。同一进程正常返回前不能重用它的 CMake 输出。
set -euo pipefail

# --help 与参数校验可在非 macOS 主机运行，便于自动化发现入口及诊断参数。
# --configure-only 同样需要 MoltenVK，因为 FindVulkan 在生成构建图前检查头和库。
# 应用编译模式和 MoltenVK 的 Release 包配置相互独立，后者不改变 SDK 或部署目标。
showUsage() {
    cat <<'EOF'
Usage: scripts/ios/build.sh [options]

Build MMM and its dependencies from source with the active Xcode.

  --target <simulator|device>  Default: simulator
  --arch <arm64|x86_64>        Default: host architecture for simulator, arm64 for device
  --deployment-target <ver>    Minimum iOS version. Default: 17.0
  --build-type <type>          Debug, Release, RelWithDebInfo, or MinSizeRel
                               Default: RelWithDebInfo
  --build-dir <path>           Default: build_ios_<sdk>_<arch>
  --source-dir <path>          MMM source checkout. Default: script's checkout
  --jobs <count>               Default: 75% of host logical CPU count
  --configure-only             Build MoltenVK and configure MMM, then stop
  -h, --help                   Show this help

Requires Xcode with the selected SDK and initialized recursive Git submodules.
Relative build directories are resolved from the MMM source checkout.
EOF
}

# 所有错误由当前步骤立即传播，避免把配置失败显示为产生了应用。
# 工具原有的诊断仍留在标准错误流。这里补充的是脚本自身能确定的前置条件。
fail() {
    printf 'error: %s\n' "$*" >&2
    exit 1
}

# 默认工作区由脚本位置确定，入口也可驱动单独的检出目录。
# 从独立目录运行时，--source-dir 只指定输入源码。
# --build-dir 的默认值在解析 SDK 与架构后生成，独立检出的产物无需写进 CI 目录。
scriptDir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
sourceDir="$scriptDir/../.."
target=simulator
arch=""
deploymentTarget=17.0
buildType=RelWithDebInfo
buildDir=""
jobs=""
configureOnly=0

# 先验证全部参数再探测 SDK、建立目录或拉取依赖。
# 选项值只作为独立参数传给 CMake 与 Xcode，避免路径中的空格改变参数边界。
# 缺省架构只由平台分支决定，不影响对显式架构的校验。
while (( $# )); do
    case "$1" in
        -h|--help) showUsage; exit 0 ;;
        --configure-only) configureOnly=1; shift; continue ;;
        --target|--arch|--deployment-target|--build-type|--build-dir|--source-dir|--jobs)
            (( $# >= 2 )) && [[ -n "$2" && "$2" != --* ]] || fail "$1 requires a value"
            case "$1" in
                --target) target="$2" ;;
                --arch) arch="$2" ;;
                --deployment-target) deploymentTarget="$2" ;;
                --build-type) buildType="$2" ;;
                --build-dir) buildDir="$2" ;;
                --source-dir) sourceDir="$2" ;;
                --jobs) jobs="$2" ;;
            esac
            shift 2
            ;;
        *) fail "unknown option: $1" ;;
    esac
done

# 上游依赖和 MoltenVK 使用相同 SDK。真机与模拟器分别使用各自的 XCFramework 切片。
# 每次只编译一个目标架构，验证机器无需额外编译另一个宿主架构的静态库。
# device 可在 Apple Silicon 或 Intel Mac 上交叉编译，但目标始终为 arm64。
case "$target" in
    simulator)
        sdk=iphonesimulator
        arch="${arch:-$(uname -m)}"
        slice="ios-$arch-simulator"
        ;;
    device)
        sdk=iphoneos
        arch="${arch:-arm64}"
        slice=ios-arm64
        [[ "$arch" == arm64 ]] || fail 'iOS device builds require arm64'
        ;;
    *) fail "unknown iOS target: $target" ;;
esac
# 部署目标是系统版本字符串，由当前 SDK 在配置阶段执行进一步兼容性检查。
# 构建配置和并行度在此处限定格式，避免进入上游工具的不同子命令或选项。
[[ "$arch" == arm64 || "$arch" == x86_64 ]] || fail "unsupported architecture: $arch"
[[ "$deploymentTarget" =~ ^[0-9]+(\.[0-9]+){0,2}$ ]] || fail "invalid deployment target: $deploymentTarget"
case "$buildType" in
    Debug|Release|RelWithDebInfo|MinSizeRel) ;;
    *) fail "invalid CMake build type: $buildType" ;;
esac
[[ -z "$jobs" || "$jobs" =~ ^[1-9][0-9]*$ ]] || fail "invalid job count: $jobs"

# SDK 路径与编译器统一由当前 Xcode 提供，适用于 DEVELOPER_DIR 覆盖。
# 保留同一 Xcode 下的 Objective-C(++) 编译器，供平台入口和 C++ 桥接代码使用。
# CMake、Ninja 和 Python 是宿主工具，最终目标仍由 CMake 的 iOS sysroot 指定。
# iOS 模拟器运行时独立于 SDK。此处只检查构建所需的 SDK，无需先启动模拟器。
[[ "$(uname -s)" == Darwin ]] || fail 'iOS builds require macOS and Xcode'
for tool in cmake git ninja python3 xcodebuild xcrun; do
    command -v "$tool" >/dev/null || fail "required command not found: $tool"
done
sdkPath="$(xcrun --sdk "$sdk" --show-sdk-path)"
sdkVersion="$(xcrun --sdk "$sdk" --show-sdk-version)"
xcodeVersion="$(xcodebuild -version)"
# AppleClang 路径随 Xcode 选择变化，直接写入 CMake 以排除 PATH 上同名工具。
cc="$(xcrun --sdk "$sdk" --find clang)"
cxx="$(xcrun --sdk "$sdk" --find clang++)"

# MoltenVK 依赖、打包与 MMM 构建都使用相同的并行度。
# 默认留出部分宿主核给模拟器和系统进程，小型机器至少保留一个构建任务。
if [[ -z "$jobs" ]]; then
    jobs=$(( $(sysctl -n hw.logicalcpu) * 3 / 4 ))
    (( jobs > 0 )) || jobs=1
fi

# 确认真实项目来源，并给缺少源码的检出提供直接诊断。
# 用 Git 检查子模块初始化，这样即使某个空目录还在，也会提示真正的获取命令。
# 拿锁之前完成源码校验，调用失败时不会留下无法构建的目标目录。
sourceDir="$(cd "$sourceDir" && pwd -P)"
[[ -f "$sourceDir/CMakeLists.txt" && -d "$sourceDir/Modules/Main" ]] ||
    fail "not an MMM source checkout: $sourceDir"
cd "$sourceDir"
submodules="$(git submodule status --recursive)"
# 只有未初始化状态会阻断本地开发构建，已经检出的本地依赖改动由工作区持有者管理。
if grep -q '^-' <<<"$submodules"; then
    fail 'source dependencies are missing; run git submodule update --init --recursive'
fi

# 绝对路径用于 CMake 和上游 Xcode 工程，且禁止复用其他 ABI 的缓存。
# -j 能把一个构建拆成多任务，因此只在单个目标目录上互斥，其他 SDK 仍可并行。
# 当前工作区、架构及 Xcode 信息一起记录，用于在运行旧 CMake 缓存前辨别环境。
buildDir="${buildDir:-build_ios_${sdk}_${arch}}"
[[ "$buildDir" == /* ]] || buildDir="$sourceDir/$buildDir"
mkdir -p "$buildDir"
buildDir="$(cd "$buildDir" && pwd -P)"
[[ "$buildDir" != "$sourceDir" ]] || fail 'use an out-of-tree build directory'
identity="$sourceDir | $sdk | $arch | $deploymentTarget | $sdkPath | $sdkVersion | $xcodeVersion"
identityFile="$buildDir/.mmm-ios-build"
lock="$buildDir/.mmm-ios-build.lock"
# mkdir 在同一目录下是原子的，异常退出也不会误允许第二个进程覆盖构建文件。
# 正常退出和终止信号共用空目录清理，无需递归清除用户指定的构建目录。
# 若宿主崩溃留下锁目录，须先确认构建进程已消失才能移除该空目录。
mkdir "$lock" || fail "build directory is locked: $buildDir"
trap 'rmdir "$lock"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
if [[ -f "$identityFile" ]]; then
    [[ "$(<"$identityFile")" == "$identity" ]] ||
        fail "use a separate build directory for this source checkout, SDK, architecture, deployment target, or Xcode"
else
    # 已有 CMakeCache 的目录可能是当前 macOS Runner 的增量树，必须在更改前拒绝。
    [[ ! -e "$buildDir/CMakeCache.txt" ]] || fail "build directory has an existing CMake cache from a different entry point"
    printf '%s\n' "$identity" >"$identityFile"
fi

# MoltenVK 不在 MMM 的子模块中，由仓库公布的 v1.4.2 源码提交固定版本。
# 独立检出属于当前目标的输出目录，避免修改 MMM 源码树和系统 Vulkan 安装。
# 标签用于定向获取，提交 ID 用于拒绝指向其他版本的已有检出或远端标签偏移。
# 依赖版本由该版本的 fetchDependencies 固定，随后使用同一 SDK 从源码编译。
# 不在已有检出上强制 checkout，防止意外覆盖该目录里的诊断改动。
moltenvkDir="$buildDir/_deps/MoltenVK"
revision=db66022459ffb663aa2b50f6b018bc2e124f5edf
if [[ ! -d "$moltenvkDir/.git" ]]; then
    git clone --depth 1 --branch v1.4.2 https://github.com/KhronosGroup/MoltenVK.git "$moltenvkDir"
fi
[[ "$(git -C "$moltenvkDir" rev-parse HEAD)" == "$revision" ]] ||
    fail "unexpected MoltenVK commit in $moltenvkDir"

# 只有经过完整源码构建和目标切片校验的包才写入标记。
# 调用中断后没有标记，重试会重新执行上游构建而非消费半成品。
# 这里构建静态 MoltenVK，避免把桌面的 ICD 路径硬编码进 iOS 目标。
# 直接指定 SDK，静态库构建不依赖 Xcode 注册或启动模拟器设备。
# 构建阶段关闭 MoltenVK 的签名。应用在后续注册设备、选团队后再签名。
# DerivedData 也放在这个构建目录内，避免与宿主用户的 Xcode 项目共享中间文件。
package="$moltenvkDir/Package/Release/MoltenVK"
archive="$package/static/MoltenVK.xcframework/$slice/libMoltenVK.a"
built="$buildDir/_deps/moltenvk-built-$revision"
if [[ ! -f "$built" || ! -s "$archive" || ! -f "$package/include/vulkan/vulkan.h" ]]; then
    # 可探测到 SDK 并不代表 Xcode 的首次启动组件已经安装。
    if ! xcodebuild -checkFirstLaunchStatus; then
        fail 'finish Xcode first launch with sudo xcodebuild -runFirstLaunch'
    fi
    # 先取源码，再让上游的 ExternalDependencies 工程产出打包需要的 XCFramework。
    # 两次 Xcode 构建显式共享架构和部署下限，保证成品可以链接到指定的 iOS 版本。
    # 子进程的工作目录仅供上游脚本查找 External 和 Xcode 工程。
    # 父进程仍在 MMM 根目录，后续的配置日志和相对路径具有统一基准。
    (
        cd "$moltenvkDir"
        ./fetchDependencies --none
        xcodeOptions=(build -quiet -sdk "$sdk" -configuration Release
                      -derivedDataPath "$buildDir/_deps/MoltenVKDerivedData"
                      -jobs "$jobs" CODE_SIGNING_ALLOWED=NO ONLY_ACTIVE_ARCH=NO
                      "ARCHS=$arch" "IPHONEOS_DEPLOYMENT_TARGET=$deploymentTarget")
        xcodebuild "${xcodeOptions[@]}" -project ExternalDependencies.xcodeproj \
            -scheme ExternalDependencies-iOS
        xcodebuild "${xcodeOptions[@]}" -project MoltenVKPackaging.xcodeproj \
            -scheme 'MoltenVK Package (iOS only)'
    )
    [[ -s "$archive" && -f "$package/include/vulkan/vulkan.h" ]] ||
        fail 'MoltenVK build did not produce the expected iOS package'
    # 产物不足说明上游未生成所需切片，不能把宿主架构误当作 iOS 真机库。
    xcrun lipo "$archive" -verify_arch "$arch"
    touch "$built"
fi
# 复用包也检查目标架构，覆盖产物文件被移走后手动替换的情况。
xcrun lipo "$archive" -verify_arch "$arch"

# 明确使用目标 SDK 和源码模式。Vulkan 的头和静态库来自上一步，
# 避免 FindVulkan 找到宿主 macOS SDK 中的 Vulkan 动态库。
# 静态链接偏好会传到音频引擎等子项目，不改变主程序的应用束形态。
# 关闭 CTest 可执行文件与宿主配置同步，避免在 Mac 的现有 MMM 配置上写入资源。
# iOS 首次移植构建以可调试的编译产物为基线，不加载其他平台的 PGO 数据。
cmake -S "$sourceDir" -B "$buildDir" -G Ninja \
    -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT="$sdkPath" \
    -DCMAKE_OSX_ARCHITECTURES="$arch" -DCMAKE_OSX_DEPLOYMENT_TARGET="$deploymentTarget" \
    -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$cxx" \
    -DCMAKE_OBJC_COMPILER="$cc" -DCMAKE_OBJCXX_COMPILER="$cxx" \
    -DCMAKE_BUILD_TYPE="$buildType" -DPROJECT_LINKAGE=static -DSOURCES_BUILD=ON \
    -DBUILD_TESTING=OFF -DMMM_SYNC_TRANSLATIONS_AND_DEFAULT_SKIN=OFF \
    -DMMM_PGO_USE=OFF -DMMM_PGO_INSTRUMENT=OFF \
    -DVulkan_LIBRARY="$archive" -DVulkan_INCLUDE_DIR="$package/include"

# 默认只构建应用目标，配置验证可停在生成构建图之后。
# 以 CMake 的实际返回状态结束，配置或构建失败时保留错误发生点和构建目录。
if (( ! configureOnly )); then
    cmake --build "$buildDir" --target MusicMapMaker-Next --parallel "$jobs"
fi
