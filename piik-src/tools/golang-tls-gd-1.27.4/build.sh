#!/usr/bin/env bash
# 在 Go 1.27.4 源码上复现「musl dlopen 修复」(上游 PR #75048)
# 用法: bash build.sh /path/to/go1.27.4.src.tar.gz /path/to/bootstrap-go
set -euo pipefail
SRC_TAR="${1:?需要 go1.27.4.src.tar.gz}"
BOOT="${2:?需要 bootstrap Go 目录(>=1.22)}"
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="${WORK:-$HERE/work}"

rm -rf "$WORK"; mkdir -p "$WORK"
tar -xzf "$SRC_TAR" -C "$WORK"
cd "$WORK/go"

# 1) 上游补丁（callbacks.go 的 hunk 会失败，下一步手工补）
patch -p1 --forward < "$HERE/0001-upstream-pr75048.diff" || true

# 2) 1.27.4 的 callbacks.go 末尾没有 _cgo_getstackbound 上下文，改为幂等追加
CB=src/runtime/cgo/callbacks.go
if ! grep -q x_cgo_isglibc "$CB"; then
  cat >> "$CB" <<'EOF'


// x_cgo_isglibc is set to 1 during _cgo_init if running on glibc.
// Used to determine if .init_array argc/argv are reliable.
// See go.dev/issue/13492.

//go:cgo_import_static x_cgo_isglibc
//go:linkname x_cgo_isglibc x_cgo_isglibc
//go:linkname _cgo_isglibc _cgo_isglibc
var x_cgo_isglibc byte
var _cgo_isglibc = &x_cgo_isglibc
EOF
fi

# 3) 重建工具链（Windows 用 make.bat；Linux/macOS 用 make.bash）
cd src
export GOROOT_BOOTSTRAP="$BOOT"
export GOFLAGS="${GOFLAGS:--p=1}"
export GOGC="${GOGC:-30}"
if [ -f make.bat ]; then cmd //c make.bat; else ./make.bash; fi
echo "完成: $WORK/go"
