#!/bin/sh
# 通过 gh-proxy 通道拉取上游 Piik 源码（TNTcraftHIM/Piik），并记录来源。
#
# 为什么走 gh-proxy：直连 github.com 在本机网络下不稳定（clone 常中断），
# gh-proxy 对 raw / archive / api 三条路径都可用，实测 archive 下载 7.5MB 用 85s。
#
# 用法：
#   sh tools/fetch-upstream.sh              # 拉 main 到 upstream/piik-main
#   REF=v1.2.3 sh tools/fetch-upstream.sh   # 拉指定 tag/分支
#   MIRROR=https://ghfast.top sh tools/fetch-upstream.sh
set -e

REPO=$(cd "$(dirname "$0")/.." && pwd)
REF=${REF:-main}
MIRROR=${MIRROR:-https://gh-proxy.com}
GH="https://github.com/TNTcraftHIM/Piik"
DEST=$REPO/upstream/piik-main
TMP=${TMPDIR:-/data/storage/el2/base/cache/pk}/piik-$REF.tar.gz

mkdir -p "$(dirname "$TMP")"

echo "== 通道 =="
echo "mirror=$MIRROR  ref=$REF"

# 三个备用通道，谁先通就用谁；都不通就直连（有时反而是通的）。
try() {
    url=$1
    code=$(curl -sSL -o "$TMP" -w '%{http_code}' --max-time 600 "$url" || echo 000)
    [ "$code" = "200" ] && [ -s "$TMP" ]
}

ok=0
for base in "$MIRROR" https://ghfast.top https://ghproxy.net ""; do
    if [ -z "$base" ]; then
        url="$GH/archive/refs/heads/$REF.tar.gz"
    else
        url="$base/$GH/archive/refs/heads/$REF.tar.gz"
    fi
    printf '  %-70s ' "$url"
    if try "$url"; then
        echo "OK $(wc -c < "$TMP")B"
        ok=1
        break
    fi
    echo FAIL
done

if [ "$ok" != "1" ]; then
    echo "所有通道都失败。检查网络，或换 MIRROR= 再试。" >&2
    exit 1
fi

echo
echo "== 校验 =="
sha256sum "$TMP"

echo
echo "== 解压到 $DEST =="
# 保留 dist 产物以外的全部源码；node_modules/build 不属于源码，上游 tarball 里也没有。
rm -rf "$DEST.tmp"
mkdir -p "$DEST.tmp"
tar xzf "$TMP" -C "$DEST.tmp" --strip-components=1
rm -rf "$DEST"
mv "$DEST.tmp" "$DEST"
echo "  文件数 $(find "$DEST" -type f | wc -l)"

echo
echo "== 记录来源 =="
cat > "$REPO/upstream/SOURCE.md" <<EOF
# 上游来源

- 仓库：$GH
- 分支/标签：$REF
- 通道：gh-proxy 系列（默认 $MIRROR）
- 压缩包 SHA-256：$(sha256sum "$TMP" | cut -d' ' -f1)
- 抓取时间：$(date '+%Y-%m-%d %H:%M:%S %z')
- 许可证：MIT（见 upstream/piik-main/LICENSE）

## 本仓对上游做的唯一增量

- \`cmd/piik-ohos/main.go\`：c-shared 导出（PiikStart/PiikStop/PiikURL/PiikState/PiikLastError）。
  internal/ 下的服务端、房间、路由、SFU、信令一行未改。

## 复现前端产物

原版前端必须自己构建（仓库只提交 .gitkeep，不提交 dist）：

    npm ci --no-bin-links
    node scripts/package-licenses.mjs public/third-party-licenses.txt
    node node_modules/vite/bin/vite.js build

注意：vite 8 走 rolldown，其原生绑定在鸿蒙设备上无法加载（EACCES），
所以在设备上构建时改用 \`tools/build-web.sh\`（vite 7 + @rollup/wasm-node）。
EOF
echo "  写入 upstream/SOURCE.md"
