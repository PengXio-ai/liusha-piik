#!/bin/sh
# rawfile 重建校验（S5-T03）
#
# 出过的坑：改了 rawfile/session.html 但 hvigor 判定 UP-TO-DATE，
# 装上的还是旧页面，现场表现为「代码明明改了，真机还是老行为」。
# 这里做两层校验：
#   1. 源文件 mtime 晚于 HAP mtime → 必须重新构建，直接 FAIL
#   2. HAP 里必须能读到与源文件逐字节相同的内容（递归，含 share/ 子目录）
#
# 用法：sh tools/check-rawfile.sh [HAP 路径]
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
RAW="$ROOT/piik-harmony/entry/src/main/resources/rawfile"
HAP="${1:-$ROOT/piik-harmony/entry/build/default/outputs/default/entry-default-signed.hap}"

if [ ! -f "$HAP" ]; then
    echo "FAIL HAP 不存在：$HAP"
    exit 1
fi

NEWER=$(find "$RAW" -type f -newer "$HAP" | head -20)
if [ -n "$NEWER" ]; then
    echo "FAIL 以下 rawfile 比 HAP 新，必须重新构建："
    echo "$NEWER" | sed 's/^/  - /'
    exit 1
fi

python3 - "$RAW" "$HAP" <<'PY'
import os, sys, zipfile

raw, hap = sys.argv[1], sys.argv[2]
# 递归收集：share/ 子目录下的分享页也必须校验，只扫顶层会漏掉 v1.2 新增的页面
need = {}
for root, _dirs, files in os.walk(raw):
    for name in sorted(files):
        if not name.endswith(('.js', '.html')):
            continue
        full = os.path.join(root, name)
        rel = os.path.relpath(full, raw).replace(os.sep, '/')
        need[rel] = open(full, 'rb').read()

fail = 0
with zipfile.ZipFile(hap) as z:
    names = set(z.namelist())
    for rel, data in sorted(need.items()):
        entry = 'resources/rawfile/' + rel
        if entry not in names:
            print('FAIL %s 不在 HAP 里' % rel)
            fail += 1
            continue
        packed = z.read(entry)
        same = packed == data
        print('%s %-24s 源 %6dB 包内 %6dB%s' % (
            'PASS' if same else 'FAIL', rel, len(data), len(packed),
            '' if same else '  <- 内容不一致，需重新构建'))
        if not same:
            fail += 1
sys.exit(1 if fail else 0)
PY

echo "PASS rawfile 与出包内容一致"
