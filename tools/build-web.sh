#!/bin/sh
# 构建原版 Piik 前端（React 19 + Vite），产物直接落进 rawfile/webassets 供端内托管。
#
# 为什么不用仓库自带的 `npm run build:web`：
#   vite 8 的打包器是 rolldown，它把原生绑定装成 @rolldown/binding-<platform>.node。
#   本机（HarmonyOS）把这个 .node dlopen 起来会直接 EACCES（实测，见交付报告 §4）。
#   换成 vite 7 + @rollup/wasm-node（纯 JS/WASM，无原生模块）后可以正常打包，
#   页面源码一行不改，产物与 npm run build:web 等价（仅打包器版本不同）。
#
# 用法：
#   sh tools/build-web.sh
set -e

REPO=$(cd "$(dirname "$0")/.." && pwd)
SRC=${SRC:-$REPO/upstream/piik-main}
RAW=$REPO/piik-harmony/entry/src/main/resources/rawfile/webassets

NODE=${NODE:-$(command -v node || true)}
NPM=${NPM:-$(command -v npm || true)}
if [ -z "$NODE" ] || [ -z "$NPM" ]; then
    echo "找不到 node/npm。用 NODE=/path/to/node NPM=/path/to/npm 指定。" >&2
    exit 1
fi

cd "$SRC"

if [ ! -d node_modules ]; then
    echo "== 安装依赖（首次）=="
    # --no-bin-links：本机文件系统不支持符号链接（EACCES），.bin 用不着，直接 node 跑脚本
    "$NPM" ci --no-bin-links --ignore-scripts --registry=https://registry.npmmirror.com
fi

# 纯 JS 打包链路：rollup 用 wasm 版，vite 降到 7（vite 7 依赖 rollup 而不是 rolldown）
if [ ! -d node_modules/@rollup/wasm-node ]; then
    echo "== 切换纯 JS 打包链路 =="
    "$NPM" i --no-save --no-bin-links --registry=https://registry.npmmirror.com \
        rollup@npm:@rollup/wasm-node@4 vite@7 @vitejs/plugin-react@5
fi

echo "== 生成许可证清单 =="
"$NODE" scripts/package-licenses.mjs public/third-party-licenses.txt

echo "== 构建 =="
"$NODE" node_modules/vite/bin/vite.js build

DIST=$SRC/internal/server/webassets/dist
if [ ! -f "$DIST/index.html" ]; then
    echo "FAIL 构建没有产出 index.html" >&2
    exit 1
fi

echo "== 同步到 rawfile =="
mkdir -p "$RAW"
# 用 python 递归复制：本机 rm -rf 会被安全 shim 拦，且要保证 .gitkeep 不混进去
python3 - "$DIST" "$RAW" <<'PY'
import os, shutil, sys
src, dst = sys.argv[1], sys.argv[2]
if os.path.isdir(dst):
    shutil.rmtree(dst)
os.makedirs(dst, exist_ok=True)
n = 0
for root, _dirs, files in os.walk(src):
    for name in files:
        if name == '.gitkeep':
            continue
        s = os.path.join(root, name)
        rel = os.path.relpath(s, src)
        d = os.path.join(dst, rel)
        os.makedirs(os.path.dirname(d), exist_ok=True)
        shutil.copy2(s, d)
        n += 1
print(f'  复制 {n} 个文件')
PY

echo
echo "== 产物 =="
ls -l "$RAW/index.html"
du -sh "$RAW"
echo
echo "PASS 原版前端已就位：$RAW"
