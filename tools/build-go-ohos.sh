#!/bin/sh
# 把上游 Piik 的 Go 运行时编成鸿蒙可加载的共享库（libpiik.so）。
#
# 为什么需要单独一步、且必须在「能跑 go 的机器」上执行：
#   本机（HarmonyOS 设备）实测拒绝执行任何非 OHOS 工具链产出的 arm64 ELF，
#   os/exec 与被 dlopen 的 .node 都会返回 EACCES —— 所以 go 编译器本身跑不起来。
#   这条限制不影响「编出来的 .so 在 App 里被加载」（hap 沙箱内的库不受此限），
#   只影响「在这台机器上运行构建工具」。详见 piik-port-status-v1.3.html 实测证据。
#
# 用法：
#   sh tools/build-go-ohos.sh                 # 用默认路径找 NDK
#   OHOS_NDK=/path/to/native sh tools/build-go-ohos.sh
#   GO=/usr/local/go/bin/go sh tools/build-go-ohos.sh
#
# 前置：
#   - Go >= 1.27.4（与 upstream 的 go.mod 一致）
#   - OpenHarmony NDK（含 llvm/bin/aarch64-unknown-linux-ohos-clang）
#   - upstream/piik-main 已存在（本脚本在它里面构建）
set -e

REPO=$(cd "$(dirname "$0")/.." && pwd)
SRC=${SRC:-$REPO/upstream/piik-main}
OUT=${OUT:-$REPO/piik-harmony/entry/libs/arm64-v8a}

GO=${GO:-$(command -v go || true)}
if [ -z "$GO" ]; then
    echo "找不到 go。用 GO=/path/to/go 指定。" >&2
    exit 1
fi

if [ ! -d "$SRC" ]; then
    echo "找不到上游源码：$SRC" >&2
    echo "先跑 tools/fetch-upstream.sh（走 gh-proxy 通道拉取）" >&2
    exit 1
fi

# NDK 探测顺序：显式变量 → 已知的 hmos-clt 安装位 → PATH 里的 clang
if [ -z "$OHOS_NDK" ]; then
    for candidate in \
        /data/service/hnp/hmos-clt.org/hmos-clt_1.0.0/sdk/default/openharmony/native \
        "$HOME/ohos-sdk/native" \
        "$HOME/HarmonyOS/Sdk/default/openharmony/native"
    do
        if [ -d "$candidate" ]; then
            OHOS_NDK=$candidate
            break
        fi
    done
fi

CC=$OHOS_NDK/llvm/bin/aarch64-unknown-linux-ohos-clang
if [ ! -x "$CC" ]; then
    echo "找不到 OHOS clang：$CC" >&2
    echo "用 OHOS_NDK=/path/to/openharmony/native 指定。" >&2
    exit 1
fi

echo "== 工具链 =="
"$GO" version
"$CC" --version | head -1

mkdir -p "$OUT"

echo
echo "== 交叉编译 libpiik.so =="
# 说明：
#   -buildmode=c-shared 产出 libpiik.so + libpiik.h；
#   -ldflags "-s -w" 去掉符号与调试信息（体积从 ~14MB 降到 ~10MB）；
#   CGO_ENABLED=1 是必须的：c-shared 依赖 cgo 桥，纯 Go 无法导出 C ABI。
cd "$SRC"
CGO_ENABLED=1 \
GOOS=linux \
GOARCH=arm64 \
GOFLAGS= \
"$GO" build \
    -buildmode=c-shared \
    -trimpath \
    -ldflags "-s -w -buildid=" \
    -o "$OUT/libpiik.so" \
    ./cmd/piik-ohos

echo
echo "== 产物 =="
ls -l "$OUT/libpiik.so"

if [ -x "$OHOS_NDK/llvm/bin/llvm-readelf" ]; then
    READELF=$OHOS_NDK/llvm/bin/llvm-readelf
    echo
    echo "== 段与解释器 =="
    "$READELF" -h "$OUT/libpiik.so" | grep -E "Class|Type|Machine"
    "$READELF" -d "$OUT/libpiik.so" | grep -E "SONAME|NEEDED" || true
    echo
    echo "== 导出符号（NAPI 侧要 dlsym 的四个）=="
    "$READELF" --dyn-syms "$OUT/libpiik.so" | grep -E "Piik(Start|Stop|URL|State|LastError)" || {
        echo "FAIL 没有找到 Piik* 导出符号，检查 cmd/piik-ohos 的 //export 注释" >&2
        exit 1
    }
fi

echo
echo "PASS libpiik.so 已就绪：$OUT/libpiik.so"
echo "下一步：构建 HAP（sh ~/.workbuddy/skills/harmony-cli-build/scripts/build.sh piik-harmony build）"
