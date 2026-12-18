#!/bin/sh
# 版本单一真源校验（S5-T02）
#
# 4 处常量必须一致，任何一处漂移都会让「装的到底是哪版」无法确认：
#   1. entry/src/main/ets/pages/Index.ets   APP_VERSION
#   2. entry/src/main/cpp/napi_init.cpp     kVersion
#   3. AppScope/app.json5                   versionName
#   4. 已出包 HAP 内的 module.json          versionName
#
# 用法：sh tools/check-version.sh [HAP 路径]
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
APP="$ROOT/piik-harmony"
HAP="${1:-$APP/entry/build/default/outputs/default/entry-default-signed.hap}"

ETS_V=$(sed -n "s/.*const APP_VERSION: string = '\([0-9.]*\)'.*/\1/p" "$APP/entry/src/main/ets/pages/Index.ets" | head -1)
CPP_V=$(sed -n 's/.*kVersion = "\([0-9.]*\)".*/\1/p' "$APP/entry/src/main/cpp/napi_init.cpp" | head -1)
APP_V=$(sed -n 's/.*"versionName": "\([0-9.]*\)".*/\1/p' "$APP/AppScope/app.json5" | head -1)

printf '%-28s %s\n' 'Index.ets APP_VERSION' "$ETS_V"
printf '%-28s %s\n' 'napi_init.cpp kVersion' "$CPP_V"
printf '%-28s %s\n' 'app.json5 versionName' "$APP_V"

if [ -z "$ETS_V" ] || [ "$ETS_V" != "$CPP_V" ] || [ "$ETS_V" != "$APP_V" ]; then
    echo "FAIL 三处源码版本不一致"
    exit 1
fi

if [ -f "$HAP" ]; then
    HAP_V=$(python3 - "$HAP" <<'PY'
import json, sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    m = json.loads(z.read('module.json'))
print(m.get('app', {}).get('versionName', ''))
PY
)
    printf '%-28s %s\n' 'HAP module.json' "$HAP_V"
    if [ "$HAP_V" != "$ETS_V" ]; then
        echo "FAIL HAP 版本 $HAP_V != 源码 $ETS_V（需要重新构建）"
        exit 1
    fi
    # 原生 .so 里必须能找到同一串（说明 kVersion 真的进包了）
    N=$(python3 - "$HAP" "$ETS_V" <<'PY'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    data = z.read('libs/arm64-v8a/libentry.so')
print(data.count(sys.argv[2].encode()))
PY
)
    printf '%-28s %s\n' 'libentry.so 命中次数' "$N"
    if [ "$N" -lt 1 ]; then
        echo "FAIL libentry.so 里找不到版本串"
        exit 1
    fi
else
    echo "（未出包，跳过 HAP 校验）"
fi

echo "PASS 版本一致 = $ETS_V"
