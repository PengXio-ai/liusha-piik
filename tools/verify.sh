#!/bin/sh
# Piik 鸿蒙端一键验证（L0 全部判据 + 出包 + 产物校验）
#
# 为什么要有这个：装机成本是 0.5~1 人日/轮，任何能在本机判定的东西都不该拖到真机。
# 本脚本覆盖 v2 §10.1 的 L0-1/L0-2/L0-3、v1.2 新增的分享页与 WS 协议层，
# v1.3 原版前端产物一致性，以及 S5-T02/T03 的产物一致性。
#
# 用法：sh tools/verify.sh [--skip-build]
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
APP="$ROOT/piik-harmony"
NODE=${NODE:-/data/storage/el1/bundle/libs/arm64/node/bin/node}
CLANGXX=${CLANGXX:-/data/service/hnp/bin/clang++}
# 沙箱里 /tmp 是 noexec，必须放到可执行目录
BIN=${BIN:-/data/storage/el2/base/cache/pk}
BUILD_SH="$HOME/.workbuddy/skills/harmony-cli-build/scripts/build.sh"

mkdir -p "$BIN"
FAIL=0
step() { printf '\n\033[1m== %s ==\033[0m\n' "$1"; }
bad() { FAIL=1; printf 'FAIL %s\n' "$1"; }
run_ok() {
    if "$@" > "$BIN/.step.log" 2>&1; then
        tail -1 "$BIN/.step.log"
    else
        tail -20 "$BIN/.step.log"
        bad "$1"
    fi
}

step "1/9 JS 语法"
for f in piik-net.js piik-runtime.js piik-shim.js; do
    if "$NODE" --check "$APP/entry/src/main/resources/rawfile/$f"; then
        echo "PASS $f"
    else
        bad "$f 语法错误"
    fi
done

step "2/9 分享页内联脚本 + 路由一致性"
"$NODE" "$ROOT/tools/check-pages.cjs" | tail -3 || bad "check-pages 未通过"

step "3/9 WS 协议层（握手 SHA-1 / 组帧）"
"$NODE" "$ROOT/tools/check-ws.cjs" | tail -3 || bad "check-ws 未通过"

step "4/9 基址改写单测（L0-1）"
"$NODE" "$ROOT/tools/test-net.cjs" | tail -3 || bad "test-net 未通过"

step "5/9 缩放 + 颜色转换单测（L0-2 / L0-3 / v1.2 JPEG 通道）"
if "$CLANGXX" -O2 -std=c++17 "$ROOT/tools/scaler_test.cpp" \
    "$APP/entry/src/main/cpp/piik_scaler.cpp" -o "$BIN/scaler_test"; then
    "$BIN/scaler_test" | tail -6 || bad "scaler_test 未通过"
else
    bad "缩放单测编译失败"
fi

if [ "$1" != "--skip-build" ]; then
    step "6/9 构建 HAP"
    if sh "$BUILD_SH" "$APP" build 2>&1 | tail -3; then
        echo "PASS 构建"
    else
        bad "构建失败"
    fi
else
    step "6/9 构建（跳过）"
fi

step "7/9 版本单一真源（S5-T02）"
sh "$ROOT/tools/check-version.sh" || bad "版本不一致"

step "8/9 rawfile 重建校验（S5-T03）"
sh "$ROOT/tools/check-rawfile.sh" || bad "rawfile 与出包不一致"

step "9/9 原版前端产物一致性（v1.3）"
sh "$ROOT/tools/check-webassets.sh" || bad "webassets 与上游产物不一致"

printf '\n'
if [ "$FAIL" -eq 0 ]; then
    echo "=== 全部通过 ==="
else
    echo "=== 存在失败项，见上 ==="
    exit 1
fi
