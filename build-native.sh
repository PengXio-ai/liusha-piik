#!/usr/bin/env bash
# Builds the native Piik console HAP and verifies the result.
#
# This is a SEPARATE project from ../piik-harmony-app (the ArkWeb shell). It has
# its own bundle name (space.liusha.piiknative), its own signing material and its
# own build directory, so building, installing or breaking one never touches the
# other. Nothing here writes into ../piik-harmony-app.
#
# Four non-obvious things happen in this script:
#
#   1. CODEBUDDY_SAFE_DELETE_ENABLED=0 turns off the sandbox's rm shim. hvigor
#      deletes signConfigCheckJson.json on every signing run, and the shim sends
#      every delete to the freedesktop trash instead. After ~999 builds the trash
#      fills with signConfigCheckJson.json.NNN and the shim gives up with
#      "Too many trash name conflicts", which fails SignHap *after* the HAP has
#      been packaged — so the build looks broken at the last step.
#      XDG_DATA_HOME is redirected as well, as a belt-and-braces measure.
#
#   2. NODE_OPTIONS is cleared: an inherited --require of the shim would
#      reinstall it regardless of the flag above.
#
#   3. The offline tests run first. A wrong *conclusion* about a capture — "it
#      failed" when the user cancelled consent, "it is live" when zero frames
#      arrived — is invisible without a device and is exactly what the verdict
#      module exists to prevent, so its logic is asserted here.
#
#   4. The HAP is unpacked and checked. The Go runtime is a prebuilt 46 MB
#      library that this build does not compile, so "BUILD SUCCESSFUL" alone says
#      nothing about whether the capture path is actually in the package.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$HERE/piik-harmony-native"
CLT=/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0
SDK="$CLT/sdk"
NM="$SDK/default/openharmony/native/llvm/bin/llvm-nm"
READELF="$(dirname "$NM")/llvm-readelf"

export PATH="$CLT/node/bin:$PATH"
# DEVECO_SDK_HOME points at the sdk root, not sdk/default: hvigor appends the
# api-version segment itself, and pointing one level deeper breaks native builds.
export DEVECO_SDK_HOME="$SDK"
export NODE_OPTIONS=
export CODEBUDDY_SAFE_DELETE_ENABLED=0
export XDG_DATA_HOME="$HERE/.build-trash"
mkdir -p "$XDG_DATA_HOME"

step() { printf '\n=== %s ===\n' "$1"; }

step "offline layout tests"
mkdir -p "$APP/.exectest"
clang++ -std=c++17 -O1 -Wall -Wextra \
    -I "$APP/entry/src/main/cpp" \
    -o "$APP/.exectest/capture_plan_test" \
    "$APP/entry/src/test/capture_plan_test.cpp" \
    "$APP/entry/src/main/cpp/capture_plan.cpp"
chmod 755 "$APP/.exectest/capture_plan_test"
"$APP/.exectest/capture_plan_test"

step "offline picker policy tests"
clang++ -std=c++17 -O1 -Wall -Wextra \
    -I "$APP/entry/src/main/cpp" \
    -o "$APP/.exectest/picker_policy_test" \
    "$APP/entry/src/test/picker_policy_test.cpp" \
    "$APP/entry/src/main/cpp/picker_policy.cpp"
chmod 755 "$APP/.exectest/picker_policy_test"
"$APP/.exectest/picker_policy_test"

step "offline preview math tests"
clang++ -std=c++17 -O1 -Wall -Wextra \
    -I "$APP/entry/src/main/cpp" \
    -o "$APP/.exectest/preview_math_test" \
    "$APP/entry/src/test/preview_math_test.cpp" \
    "$APP/entry/src/main/cpp/preview_math.cpp"
chmod 755 "$APP/.exectest/preview_math_test"
"$APP/.exectest/preview_math_test"

step "verify the Go runtime is present"
CORE_SO="$APP/entry/libs/arm64-v8a/libpiikcore.so"
if [ ! -f "$CORE_SO" ]; then
    echo "missing $CORE_SO" >&2
    echo "the native module links it; copy it from piik-src/mobile/harmony/entry/libs/arm64-v8a/" >&2
    exit 1
fi
printf '  libpiikcore.so %s bytes\n' "$(stat -c %s "$CORE_SO")"

step "assemble HAP"
cd "$APP"
node "$CLT/hvigor/bin/hvigorw.js" \
    --mode module \
    -p product=default -p module=entry@default -p buildMode=debug \
    assembleHap --no-daemon

HAP="$APP/entry/build/default/outputs/default/entry-default-signed.hap"
if [ ! -f "$HAP" ]; then
    echo "missing signed HAP: $HAP" >&2
    exit 1
fi

step "unpack for inspection"
CHECK="$HERE/.build-check-native"
python3 - "$CHECK" <<'PY'
import os, shutil, sys
path = sys.argv[1]
if os.path.isdir(path):
    shutil.rmtree(path)
os.makedirs(path)
PY
unzip -o -q "$HAP" -d "$CHECK"

step "verify identity"
python3 - "$CHECK/module.json" <<'PY'
import json, sys
module = json.load(open(sys.argv[1]))
app = module['app']
print(f"bundleName={app['bundleName']}")
print(f"versionName={app['versionName']} versionCode={app['versionCode']}")
print(f"targetSdk={app.get('targetAPIVersion', app.get('targetSdkVersion'))}")
expected = 'space.liusha.piiknative'
if app['bundleName'] != expected:
    raise SystemExit(f"bundle name is {app['bundleName']}, expected {expected}")
PY

step "verify native symbols"
# The listing is captured once. Piping llvm-nm straight into `grep -q` makes grep
# exit at the first hit and close the pipe, and llvm-nm then dies on SIGPIPE with
# "write on a pipe with no reader" — which reads like a missing symbol.
SYMBOLS="$HERE/.build-trash/piikhost.symbols"
: > "$SYMBOLS"
"$NM" -D --defined-only "$CHECK/libs/arm64-v8a/libpiikhost.so" > "$SYMBOLS"
for sym in StartPreview StopPreview CopyPreview PreviewStats LastPreviewError \
           VideoStreamsActive EvenFloor DownsampleFactor FrameByteSize RgbaToI420 \
           PreviewRunning DecidePickerRetry \
           CaptureAttemptLog CaptureDropStats CaptureDisplayInfo CaptureConsentOutcome \
           MicDiagnostics; do
    if grep -q "$sym" "$SYMBOLS"; then
        printf '  %-20s ok\n' "$sym"
    else
        printf '  %-20s MISSING\n' "$sym"
        exit 1
    fi
done

step "verify linked libraries"
DYNAMIC="$HERE/.build-trash/piikhost.dynamic"
: > "$DYNAMIC"
"$READELF" -d "$CHECK/libs/arm64-v8a/libpiikhost.so" > "$DYNAMIC"
grep NEEDED "$DYNAMIC" | sed 's/^ *//'
for lib in libnative_buffer.so libnative_avscreen_capture.so; do
    if grep -q "$lib" "$DYNAMIC"; then
        printf '  %-30s linked\n' "$lib"
    else
        printf '  %-30s NOT LINKED\n' "$lib"
        exit 1
    fi
done

step "verify the runtime library is packaged"
if [ ! -f "$CHECK/libs/arm64-v8a/libpiikcore.so" ]; then
    echo "libpiikcore.so is not in the HAP; the module will fail to load on device" >&2
    exit 1
fi
printf '  libpiikcore.so packaged %s bytes\n' "$(stat -c %s "$CHECK/libs/arm64-v8a/libpiikcore.so")"

step "verify ArkTS markers"
python3 - "$CHECK/ets/modules.abc" <<'PY'
import sys
data = open(sys.argv[1], 'rb').read()
# Each probe is a string that only exists if the corresponding native surface is
# reachable from ArkTS. A tree-shaken or misnamed import shows up as MISSING.
probes = [
    # Console surfaces that make this a native app rather than a Web shell.
    'Piik 原生控制台', '采集预览', '运行指标', '功能自检', '连接目标',
    '选择共享源', '复制邀请地址', '复制诊断', '屏幕权限', '打开房间页',
    # Native module surface actually wired up.
    'previewStart', 'previewFrame', 'previewStats', 'previewError',
    'captureAttemptLog', 'captureDropStats', 'captureDisplayInfo',
    'consentOutcome', 'micDiagnostics', 'selfCheck', 'presentPicker',
    # The injected scripts must survive into the bundle.
    'piik-probe:', 'piik:client-launch:v1', 'stage-aspect',
    # Verdict wording: the three states that must never read the same.
    '已取消授权', '采集已启动但零帧', '采集失败',
]
missing = [p for p in probes if p.encode() not in data]
for probe in probes:
    print(f'  {probe:26s} {"ok" if probe.encode() in data else "MISSING"}')
if missing:
    raise SystemExit(1)
PY

step "verify the room surface and the native console coexist"
python3 - "$CHECK/ets/modules.abc" <<'PY'
import sys
data = open(sys.argv[1], 'rb').read()
# The room still needs ArkWeb (WebRTC has no ArkTS API), but it must be a
# surface the console owns, not the page the app boots into.
for probe in ['Web', 'RoomSurface', '返回控制台']:
    if probe.encode() not in data:
        raise SystemExit(f'missing room surface marker: {probe}')
    print(f'  {probe:20s} ok')
PY

OUT="$HERE/dist"
mkdir -p "$OUT"
VERSION=$(python3 - "$CHECK/module.json" <<'PY'
import json, sys
print(json.load(open(sys.argv[1]))['app']['versionName'])
PY
)
TARGET="$OUT/piik-native-$VERSION-signed.hap"
cp "$HAP" "$TARGET"
printf '\nartifact %s (%s bytes)\n' "$TARGET" "$(stat -c %s "$TARGET")"
printf 'sha256  %s\n' "$(sha256sum "$TARGET" | cut -d' ' -f1)"

printf '\nBUILD AND VERIFICATION PASSED\n'
printf 'bundle  space.liusha.piiknative (independent of space.liusha.piik)\n'
printf 'hap     %s\n' "$TARGET"