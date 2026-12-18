# Go 1.27.4 + musl dlopen 修复（上游 PR #75048 移植）

目的：让 Go 编译出的 `-buildmode=c-shared` `.so` 能在**非 glibc**（musl，如鸿蒙 HarmonyOS）系统上被 `dlopen` 加载。

## 为什么需要这个

Go 主线在 c-shared 模式下对 goroutine 指针 `g` 使用 **initial-exec (IE) TLS**，并给 `.so` 打 `STATIC_TLS` 标志。鸿蒙 libc 是 musl 系，严格拒绝为 `dlopen` 进来的库解析 IE 模型 TLS，加载时报：

```
Error relocating libxxx.so: initial-exec TLS resolves to dynamic definition
```

Go 官方至今未修：上游 PR [#75048](https://github.com/golang/go/pull/75048)
（`cmd/link,runtime: fix c-shared dlopen on non-glibc systems`，45 files +1248/−134）
**状态 open**（最后更新 2026-11-06），未进入任何发行版，包括 1.27.4
（实测 `go tool link -h` / `go tool compile -h` 均无 `-tls`）。

OpenHarmony SIG 分叉 `openharmony-sig/ohos_golang_go` 已实现同类修复，但**仅到 go1.24.5 且仅 arm64**，
无法用于要求 go ≥1.27 的项目（如 Piik：依赖 `livekit/protocol`，无 1.24 兼容版本）。
因此本补丁把该能力移植到 Go 1.27.4。

## 内容

| 文件 | 说明 |
|---|---|
| `0001-upstream-pr75048.diff` | 上游 PR 原始补丁，对 Go 1.27.4 可应用（仅 `runtime/cgo/callbacks.go` 一处 hunk 因上下文差异失败） |
| `build.sh` | 一键复现：解包 → 打补丁 → 幂等补上 callbacks.go → 重建工具链 |

## 用法

```bash
# Windows（Git Bash）
bash build.sh /path/to/go1.27.4.src.tar.gz /path/to/bootstrap-go
# 例：bash build.sh ./go1.27.4.src.tar.gz "D:\work\piik\tools\go1274\go"
```

产物：`work/go`（完整 GOROOT，含 `bin/go.exe`）。

> 低内存机器务必保留 `GOFLAGS=-p=1 GOGC=30`：默认并行会因提交内存不足报
> `out of memory allocating heap arena map`。

## 已验证（本机实测，2026-11-14）

- 补丁应用于 Go 1.27.4 源码：除 `runtime/cgo/callbacks.go` 一处需手工追加（build.sh 已内置）外全部干净应用。
- 工具链重建成功：`go version` → `go1.27.4 windows/amd64`。
- `go tool compile -h`、`go tool asm -h` 均出现 `-tls string (auto, GD, IE)`。
- `go build -n -buildmode=c-shared` 交叉编译 linux/arm64：**86 处汇编调用全部带 `-tls=GD`**
  （`cmd/go/internal/work/init.go` 对 linux/android/freebsd 的 c-shared/c-archive 自动强制 GD）。
- Piik 全仓 `GOOS=linux GOARCH=arm64 CGO_ENABLED=0 go build ./...` → 成功（EXIT=0）。

## 尚未验证（需华为 NDK + 真机）

- 实际产出 `.so` 并用 `readelf -d`（应无 `STATIC_TLS`）/ `readelf -r`（应为 `R_AARCH64_TLSDESC`）核验。
- 在鸿蒙 arm64 真机上 `dlopen` 加载并稳定运行。
- 已知边界：本补丁的 GD 指令生成仅对 **arm64 / amd64 / riscv64** 生效；arm32 有已知的运行时初始化崩溃（#19938），不适用。

## 回归注意

- 该补丁改变 reloc 常量顺序（`objabi/reloctype.go` 中插入新常量），`reloctype_string.go` 已随补丁重新生成；
  与其他 Go 补丁叠加时需重新生成。
- 升级 Go 版本时必须重新移植：先看上游 PR 是否已合并，已合并则直接删掉本补丁。
