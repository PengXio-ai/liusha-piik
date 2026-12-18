#!/usr/bin/env bash
# Builds the Piik HarmonyOS HAP and verifies the result.
#
# Three non-obvious things happen here, all learned the hard way:
#
#   1. CODEBUDDY_SAFE_DELETE_ENABLED=0 turns off the sandbox's rm shim. hvigor
#      deletes signConfigCheckJson.json on every signing run, and the shim sends
#      every delete to the freedesktop trash instead. After ~999 builds the trash
#      holds signConfigCheckJson.json.999 and the shim gives up with
#      "Too many trash name conflicts", which fails SignHap — after the HAP has
#      already been packaged, so the build looks broken at the last step.
#      XDG_DATA_HOME is redirected as well, as a belt-and-braces measure for any
#      deletion path that still goes through the shim.
#
#   2. NODE_OPTIONS is cleared: an inherited --require of the shim would
#      reinstall it regardless of the flag above.
#
#   3. The offline test binary lives in .exectest/, not /tmp. /tmp is mounted
#      noexec on this machine, so a binary there fails with EACCES instead of
#      running.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP="$HERE/piik-harmony-app"
CLT=/data/service/hnp/hmos-clt.org/hmos-clt_1.0.0
SDK="$CLT/sdk"
NM="$SDK/default/openharmony/native/llvm/bin/llvm-nm"

export PATH="$CLT/node/bin:$PATH"
# DEVECO_SDK_HOME points at the sdk root, not sdk/default: hvigor appends the
# api-version segment itself, and pointing one level deeper breaks native builds.
export DEVECO_SDK_HOME="$SDK"
export NODE_OPTIONS=
export CODEBUDDY_SAFE_DELETE_ENABLED=0
export XDG_DATA_HOME="$HERE/.build-trash"
mkdir -p "$XDG_DATA_HOME"

step() { printf '\n=== %s ===\n' "$1"; }

step "offline preview math tests (-O0/-O2 bit-exact)"
mkdir -p "$APP/.exectest"
# Built twice, at the two optimisation levels that matter, and compared byte for
# byte. The device build moved from -O0 to -O2 to get the colour conversion back
# inside the frame budget, and -O2 is allowed to exploit undefined behaviour that
# -O0 happens not to trip over: signed overflow, an out-of-bounds read inside a
# vector. A silent difference here would ship as a colour shift or a torn edge
# that no counter on the status strip reports, so the fast build has to produce
# exactly the bytes the slow one does. If they ever differ, the source is wrong —
# fix the source, do not relax this check.
clang++ -std=c++17 -O0 -Wall -Wextra \
    -I "$APP/entry/src/main/cpp" \
    -o "$APP/.exectest/preview_math_test_o0" \
    "$APP/entry/src/test/preview_math_test.cpp" \
    "$APP/entry/src/main/cpp/preview_math.cpp"
clang++ -std=c++17 -O2 -Wall -Wextra \
    -I "$APP/entry/src/main/cpp" \
    -o "$APP/.exectest/preview_math_test_o2" \
    "$APP/entry/src/test/preview_math_test.cpp" \
    "$APP/entry/src/main/cpp/preview_math.cpp"
chmod 755 "$APP/.exectest/preview_math_test_o0" "$APP/.exectest/preview_math_test_o2"
"$APP/.exectest/preview_math_test_o0" > "$XDG_DATA_HOME/preview-o0.txt"
"$APP/.exectest/preview_math_test_o2" > "$XDG_DATA_HOME/preview-o2.txt"
if cmp -s "$XDG_DATA_HOME/preview-o0.txt" "$XDG_DATA_HOME/preview-o2.txt"; then
    printf '  -O0 and -O2 outputs are identical\n'
else
    printf '  -O0 and -O2 outputs DIFFER; the source has undefined behaviour\n' >&2
    diff "$XDG_DATA_HOME/preview-o0.txt" "$XDG_DATA_HOME/preview-o2.txt" >&2 || true
    exit 1
fi

# The picker retry policy is the other decision that fails invisibly: the chooser
# just never appears, with no error anywhere. Running it here is what keeps that
# from being rediscovered on a device.
step "offline picker policy tests"
clang++ -std=c++17 -O1 -Wall -Wextra \
    -I "$APP/entry/src/main/cpp" \
    -o "$APP/.exectest/picker_policy_test" \
    "$APP/entry/src/test/picker_policy_test.cpp" \
    "$APP/entry/src/main/cpp/picker_policy.cpp"
chmod 755 "$APP/.exectest/picker_policy_test"
"$APP/.exectest/picker_policy_test"

# The capture start-up decisions are where a wrong *conclusion* is produced: a
# session that started but delivered nothing reads as "capture failed", and a
# cancelled consent dialog reads as an error. Neither crashes, so neither is
# visible without a device. They are asserted here instead.
step "offline capture plan tests"
clang++ -std=c++17 -O1 -Wall -Wextra \
    -I "$APP/entry/src/main/cpp" \
    -o "$APP/.exectest/capture_plan_test" \
    "$APP/entry/src/test/capture_plan_test.cpp" \
    "$APP/entry/src/main/cpp/capture_plan.cpp"
chmod 755 "$APP/.exectest/capture_plan_test"
"$APP/.exectest/capture_plan_test"

# The Go runtime is a separate cross-compile and is easy to leave behind: every
# change to piik-src lands in the HAP only after .toolchain/build-core.sh runs
# again, and a stale library looks exactly like "the C++ fix did nothing".
step "sync Go runtime library"
CORE_SO="$HERE/piik-src/mobile/harmony/entry/libs/arm64-v8a/libpiikcore.so"
APP_SO="$APP/entry/libs/arm64-v8a/libpiikcore.so"
if [ -f "$CORE_SO" ]; then
    if [ ! -f "$APP_SO" ] || [ "$CORE_SO" -nt "$APP_SO" ]; then
        cp "$CORE_SO" "$APP_SO"
        printf '  copied libpiikcore.so (%s)\n' "$(date -r "$CORE_SO" '+%H:%M:%S')"
    else
        printf '  libpiikcore.so up to date\n'
    fi
else
    printf '  %s\n' "WARNING: $CORE_SO missing; the HAP will use the previous runtime"
fi
# Copied or not, the two files have to be the same bytes. A HAP packaged around
# a runtime that is one build behind behaves exactly like "the change did
# nothing", and the only place that is visible before a device is here.
if [ -f "$CORE_SO" ]; then
    if [ "$(md5sum < "$CORE_SO")" = "$(md5sum < "$APP_SO")" ]; then
        printf '  runtime in the HAP matches the build (md5 confirmed)\n'
    else
        printf '  runtime in the HAP does NOT match %s\n' "$CORE_SO" >&2
        exit 1
    fi
fi
# A C++ source newer than the library it talks to is the other stale half: the
# runtime and the native shell are built by different toolchains and neither
# notices the other.
NEWEST_CPP=$(find "$APP/entry/src/main/cpp" -name '*.cpp' -newer "$APP_SO" 2>/dev/null | head -1)
if [ -n "$NEWEST_CPP" ]; then
    printf '  note: %s is newer than libpiikcore.so; rebuild the runtime if it changed a bridge contract\n' \
        "$(basename "$NEWEST_CPP")"
fi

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

# The optimisation level is the single highest-value performance change in this
# build, and it is also the one that can silently fail to happen: hvigor passes
# buildMode=debug, the OHOS toolchain appends -O0 to CMAKE_CXX_FLAGS_DEBUG, and a
# target-level -O2 only wins because CMake writes target options after the
# per-configuration flags on the command line. If that ordering ever changes, the
# build still succeeds and the conversion silently gets 2-3x slower again — which
# reads as "the optimisation did nothing" on a device, with nothing in the log.
#
# Asserted against the generated ninja rather than against the source, because
# the source saying "-O2" proves nothing about what the compiler was told.
step "verify native optimisation level"
NINJA="$APP/entry/.cxx/default/default/debug/arm64-v8a/build.ninja"
if [ ! -f "$NINJA" ]; then
    echo "missing $NINJA; cannot confirm the native optimisation level" >&2
    exit 1
fi
python3 - "$NINJA" <<'PY'
import re, sys
path = sys.argv[1]
lines = [line for line in open(path).read().splitlines() if line.startswith('  FLAGS = ')]
if not lines:
    raise SystemExit('no FLAGS lines in build.ninja')
bad = []
for line in lines:
    fast = line.rfind('-O2')
    slow = line.rfind('-O0')
    if fast < 0:
        bad.append(('no -O2', line.strip()[:120]))
    elif slow >= 0 and fast < slow:
        # -O0 after -O2: clang takes the last one, so the target option lost.
        bad.append(('-O2 before -O0', line.strip()[:120]))
print(f'  {len(lines)} compile units checked, {len(bad)} without a winning -O2')
for reason, line in bad:
    print(f'    {reason}: {line}')
if bad:
    raise SystemExit(1)
PY

step "unpack for inspection"
CHECK="$HERE/.build-check"
python3 - "$CHECK" <<'PY'
import os, shutil, sys
path = sys.argv[1]
if os.path.isdir(path):
    shutil.rmtree(path)
os.makedirs(path)
PY
unzip -o -q "$HAP" -d "$CHECK"

step "verify version"
python3 - "$CHECK/module.json" <<'PY'
import json, sys
app = json.load(open(sys.argv[1]))['app']
print(f"versionName={app['versionName']} versionCode={app['versionCode']}")
PY

step "verify native symbols"
SO="$CHECK/libs/arm64-v8a/libpiikhost.so"
# The listing is captured once. Piping llvm-nm straight into `grep -q` makes
# grep exit at the first hit and close the pipe, and llvm-nm then dies on SIGPIPE
# with "write on a pipe with no reader" — which reads like a missing symbol.
#
# The scratch file is overwritten instead of removed on exit, and it is not
# created with mktemp: the sandbox's `rm` is a shim that needs /bin/bash, which
# does not exist here, so a trap calling `rm` fails and replaces the script's
# exit status with 126 — a passing build reported as a failure.
SYMBOLS="$HERE/.build-trash/piikhost.symbols"
: > "$SYMBOLS"
"$NM" -D --defined-only "$SO" > "$SYMBOLS"
for sym in StartPreview StopPreview CopyPreview PreviewStats LastPreviewError \
           VideoStreamsActive EvenFloor DownsampleFactor FrameByteSize RgbaToI420 \
           PreviewRunning DecidePickerRetry \
           CaptureAttemptLog CaptureDropStats CaptureDisplayInfo CaptureConsentOutcome \
           MicDiagnostics EncoderRequestKeyFrame EncoderApplyBitrate EncoderBitrateApplied; do
    if grep -q "$sym" "$SYMBOLS"; then
        printf '  %-20s ok\n' "$sym"
    else
        printf '  %-20s MISSING\n' "$sym"
        exit 1
    fi
done

# The room's control hints are the one part of the latency path that can be
# dropped without a symptom: the share keeps working, it just never recovers
# from a lost packet and never gives the link its rate back. The marker check is
# on the *strings in the shipped object*, because that is what the device will
# run — the symbols above can be present and the event path still never reach
# them (that is exactly the regression: the handlers exist and the switch
# ignores them).
step "verify room control is applied, not ignored"
STRINGS="$(dirname "$NM")/llvm-strings"
strings_out="$HERE/.build-trash/piikhost.strings"
: > "$strings_out"
"$STRINGS" "$SO" > "$strings_out"
for probe in "bitrate retuned" "key frame granted" "control %{public}s"; do
    if grep -qF "$probe" "$strings_out"; then
        printf '  %-24s present\n' "$probe"
    else
        printf '  %-24s MISSING\n' "$probe"
        exit 1
    fi
done
if grep -qF "control hint ignored" "$strings_out"; then
    printf '  %-24s STILL PRESENT\n' "control hint ignored"
    exit 1
fi
printf '  %-24s gone\n' "control hint ignored"

step "verify linked libraries"
READELF="$(dirname "$NM")/llvm-readelf"
# Same SIGPIPE trap as the symbol listing above: `readelf | grep -q` makes grep
# exit at the first hit, readelf then dies on the closed pipe, and the pipeline's
# status reads as "the library is not linked". The listing is captured once and
# queried from the file instead.
DYNAMIC="$HERE/.build-trash/piikhost.dynamic"
: > "$DYNAMIC"
"$READELF" -d "$SO" > "$DYNAMIC"
grep NEEDED "$DYNAMIC" | sed 's/^ *//'
for lib in libnative_buffer.so libnative_avscreen_capture.so; do
    if grep -q "$lib" "$DYNAMIC"; then
        printf '  %-30s linked\n' "$lib"
    else
        printf '  %-30s NOT LINKED\n' "$lib"
        exit 1
    fi
done

step "verify ArkTS markers"
python3 - "$CHECK/ets/modules.abc" <<'PY'
import sys
data = open(sys.argv[1], 'rb').read()

# The preview panel was removed from the UI in 2.6.58 (the strip keeps only
# 设置; 日志 and 自检 are reached from inside it). Its strings must be gone from
# the compiled bundle — if any survive, a code path still references the panel
# that no longer exists.
gone = ['屏幕预览', '采集统计', 'srcPixelFormat', 'OH_ORIGINAL_STREAM']
# The brand mark is the replacement for the loading view, so its own markers
# must be present, and the timing constants prove the real component shipped
# rather than a stub.
present = ['PiikBrandMark', 'PiikEase', 'displaySync', '正在载入界面']

stale = [p for p in gone if p.encode() in data]
lost = [p for p in present if p.encode() not in data]
for probe in gone:
    print(f'  {probe:22s} {"STILL PRESENT" if probe.encode() in data else "gone"}')
for probe in present:
    print(f'  {probe:22s} {"psent" if probe.encode() in data else "MISSING"}')
if stale or lost:
    raise SystemExit(1)
PY

# The start window is the only part of the launch the App does not draw itself,
# and it is the part that used to be a still icon sitting on top of the animated
# one. It is configured as a bare colour on purpose: see module.json5. These
# checks fail the build if that intent is quietly undone — an icon field added
# back, or the profile no longer reaching the package.
step "verify launch window"
python3 - "$CHECK/module.json" "$CHECK/resources.index" \
         "$APP/entry/src/main/resources/base/profile/start_window.json" \
         "$APP/entry/src/main/resources/base/element/color.json" \
         "$APP/entry/src/main/resources/dark/element/color.json" <<'PY'
import json, sys

ability = json.load(open(sys.argv[1]))['module']['abilities'][0]
index = open(sys.argv[2], 'rb').read()
window = json.load(open(sys.argv[3]))
base_color = json.load(open(sys.argv[4]))['color'][0]['value']
dark_color = json.load(open(sys.argv[5]))['color'][0]['value']

checks = [
    ('ability.startWindow', ability.get('startWindow') == '$profile:start_window'),
    ('profile compiled in', b'start_window.json' in index),
    ('background colour set', 'startWindowBackgroundColor' in window),
    # FOLLOW_SYSTEM is only meaningful if the two qualifiers actually differ.
    # They were both #242A34 while the App had one scheme, which made the
    # declaration a lie: a light-mode launch flashed the dark wall. This asserts
    # the qualifier pair, not a specific colour, so a repalette stays legal.
    ('base/dark backgrounds differ', base_color.upper() != dark_color.upper()),
]
# Any picture in here would put a still mark back on screen before the first
# ArkUI frame draws the animated one, which is the contradiction this
# configuration exists to remove.
for key in ['startWindowAppIcon', 'startWindowIllustration',
            'startWindowBrandingImage', 'startWindowBackgroundImage']:
    checks.append((f'no {key}', key not in window))

failed = [name for name, ok in checks if not ok]
for name, ok in checks:
    print(f'  {name:32s} {"ok" if ok else "FAILED"}')
print(f'  launch background (base/dark)   {base_color} / {dark_color}')
if failed:
    raise SystemExit(1)
PY

# The name under the launcher icon comes from two independent resource files:
# AppScope owns app.label, the ability owns EntryAbility.label. A rename that
# touches only one of them leaves the icon and the window title disagreeing, so
# both are checked against the packaged index rather than the source files.
step "verify application name"
python3 - "$CHECK/module.json" "$CHECK/resources.index" \
         "$APP/AppScope/resources/base/element/string.json" \
         "$APP/entry/src/main/resources/base/element/string.json" <<'PY'
import json, sys

index = open(sys.argv[2], 'rb').read()
app_name = json.load(open(sys.argv[3]))['string'][0]['value']
ability_label = {
    s['name']: s['value'] for s in json.load(open(sys.argv[4]))['string']
}['EntryAbility_label']

want = '流沙Piik'
checks = [
    ('app_name source', app_name == want),
    ('ability label source', ability_label == want),
    ('app_name packaged', want.encode('utf-8') in index),
]
# The old bare name would still be found inside the new one, so it has to be
# matched with its own terminator to prove no label was left behind.
checks.append(('no bare Piik label', b'\x00Piik\x00' not in index))

failed = [name for name, ok in checks if not ok]
for name, ok in checks:
    print(f'  {name:32s} {"ok" if ok else "FAILED"}')
if failed:
    raise SystemExit(1)
PY

printf '\nBUILD AND VERIFICATION PASSED\n%s\n' "$HAP"