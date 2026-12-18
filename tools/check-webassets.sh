#!/bin/sh
# 原版前端产物一致性校验（v1.3 新增）。
#
# 为什么单独一步：这里托管的是「上游构建产物」，不是本仓源码。
# 一旦 rawfile 里的 webassets 与 upstream/piik-main 下的 dist 出现分歧，
# 用户看到的页面就不是原版了，而这种漂移不会在编译期暴露。
#
# 校验三层：
#   1) rawfile/webassets 与 upstream dist 逐文件 sha256 相同（数量、相对路径、内容）
#   2) 出包 HAP 里的 resources/rawfile/webassets 与 rawfile 源逐字节相同
#   3) libentry.so 里能找到 dlsym 需要的符号名（libpiik.so / PiikStart / PiikStop / PiikURL）
#
# 用法：sh tools/check-webassets.sh
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
RAW=$ROOT/piik-harmony/entry/src/main/resources/rawfile/webassets
DIST=$ROOT/upstream/piik-main/internal/server/webassets/dist
HAP=$ROOT/piik-harmony/entry/build/default/outputs/default/entry-default-signed.hap

if [ ! -d "$DIST" ]; then
    echo "FAIL 找不到上游产物 $DIST" >&2
    echo "先跑 tools/build-web.sh（会用 vite7 + wasm rollup 重新产出）" >&2
    exit 1
fi

exec python3 - "$RAW" "$DIST" "$HAP" "$ROOT/piik-harmony/entry/build/default/intermediates/libs/default/arm64-v8a/libentry.so" <<'PY'
import hashlib, os, sys, zipfile

raw, dist, hap, so = sys.argv[1:5]
fail = 0


def walk(root):
    out = {}
    for base, _dirs, files in os.walk(root):
        for name in files:
            if name == '.gitkeep':
                continue
            full = os.path.join(base, name)
            rel = os.path.relpath(full, root).replace(os.sep, '/')
            out[rel] = full
    return out


r, d = walk(raw), walk(dist)

missing = sorted(set(d) - set(r))
extra = sorted(set(r) - set(d))
for rel in missing:
    print(f'FAIL {rel} 在 rawfile 里缺失（上游有）')
    fail += 1
for rel in extra:
    print(f'FAIL {rel} 是 rawfile 独有（上游没有，可能是旧版本残留）')
    fail += 1

same = 0
for rel in sorted(set(r) & set(d)):
    a = hashlib.sha256(open(r[rel], 'rb').read()).hexdigest()
    b = hashlib.sha256(open(d[rel], 'rb').read()).hexdigest()
    if a != b:
        print(f'FAIL {rel} 内容不一致（rawfile 与上游产物不同）')
        fail += 1
    else:
        same += 1
print(f'PASS 与上游产物一致 {same} 个文件' if fail == 0 else f'     {same} 个文件一致')

# ---- 出包校验 ----
if os.path.exists(hap):
    with zipfile.ZipFile(hap) as z:
        names = set(z.namelist())
        packed = 0
        for rel, full in sorted(r.items()):
            entry = 'resources/rawfile/webassets/' + rel
            if entry not in names:
                print(f'FAIL {rel} 不在 HAP 里（需重新构建）')
                fail += 1
                continue
            if z.read(entry) != open(full, 'rb').read():
                print(f'FAIL {rel} 包内内容与 rawfile 不一致')
                fail += 1
            else:
                packed += 1
    print(f'PASS HAP 内 {packed} 个 webassets 与源一致')
else:
    print('SKIP HAP 不存在，跳过出包比对')

# ---- 原生桥符号 ----
if os.path.exists(so):
    blob = open(so, 'rb').read()
    for sym in (b'libpiik.so', b'PiikStart', b'PiikStop', b'PiikURL', b'PiikState'):
        if sym not in blob:
            print(f'FAIL libentry.so 里找不到 {sym.decode()}')
            fail += 1
    else:
        print('PASS libentry.so 含 Go 宿主所需的 dlsym 符号名')
else:
    print(f'SKIP 找不到 {so}，跳过符号检查')

sys.exit(1 if fail else 0)
PY

echo "PASS webassets 三层校验通过"
