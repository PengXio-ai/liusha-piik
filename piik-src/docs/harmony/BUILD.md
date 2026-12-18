# Building the HarmonyOS client

Three artifacts are involved:

| Artifact | Built from | Tool |
|---|---|---|
| Web UI (`internal/server/webassets/dist`) | `src/client` | Node 24 + Vite |
| `libpiikcore.so` | `mobile/harmonycore` | patched Go 1.27 + OHOS NDK clang |
| `libpiikhost.so` + `.hap` | `mobile/harmony` | DevEco Studio / hvigor |

## 1. Prerequisites

1. **DevEco Studio** with a HarmonyOS SDK that includes the **Native (NDK)** component.
   The NDK provides `native/llvm/bin/clang` and `native/sysroot`; without it no
   `c-shared` object can be produced. On this machine the expected location is
   `D:\HarmonyOS\sdk\20\native`.
2. **Node 24** (`node -v` must satisfy `>=24 <27`, see `package.json`).
3. **Go 1.27.4 with the TLSDESC fix.** A stock Go build produces a `c-shared` object
   that musl refuses to `dlopen` (see §2).
4. **hdc** for installing the HAP: `D:\HarmonyOS\sdk\20\toolchains\hdc.exe`. Add it to
   `PATH` or call it by full path.

## 2. The Go toolchain

`libpiikcore.so` must be loadable by HarmonyOS user space, which is musl-based. A stock
Go `-buildmode=c-shared` object uses the initial-exec TLS model and is rejected at
`dlopen` time:

```
initial-exec TLS resolves to dynamic definition
```

`tools/golang-tls-gd-1.27.4/` contains a reproducible fix (upstream PR #75048 applied
to Go 1.27.4) plus a one-command build script:

```bash
bash tools/golang-tls-gd-1.27.4/build.sh \
     /path/to/go1.27.4.src.tar.gz \
     /path/to/bootstrap-go        # any Go >= 1.22
```

The script produces a full Go SDK. On Windows build it with low parallelism if the page
file is tight (`GOFLAGS=-p=1 GOGC=30`); the reference build took about 12 minutes.

Verify the fix is in the toolchain:

```bash
<patched-go>/bin/go tool asm -h | grep -i tls     # -tls (auto, GD, IE)
```

### Keep the build cache private to this toolchain

Two Go 1.27.4 SDKs (the patched one and a stock one) report the same `go version`
but are different compilers. If they share a `GOCACHE`, `cmd/link` starts panicking on
arm64 targets:

```
panic: symbol "type:string" is not an interface
	cmd/link/internal/ld.(*deadcodePass).decodeIfaceMethod
```

This was reproduced with the **unmodified upstream** `cmd/piik-app` target, and it
disappears with a fresh cache, so it is a cache-identity problem rather than a code
problem. `scripts/build-harmony.mjs` therefore sets `GOCACHE` to
`build/harmony-gocache` (override with `PIIK_HARMONY_GOCACHE`). If you build by hand,
export a dedicated cache:

```bash
export GOCACHE=$(pwd)/build/harmony-gocache
```

## 3. Build

```bash
npm ci
npm run build:web                 # the Go runtime embeds these assets

# Linux SDK layout is the same, only the path changes
export PIIK_HARMONY_SDK="D:/HarmonyOS/sdk/20"
export PIIK_HARMONY_GO="D:/work/piik/tools/go-src/go"

node scripts/build-harmony.mjs
```

The script:

1. checks the NDK (`native/llvm/bin/clang`, `native/sysroot`) and the Go SDK;
2. builds the Web UI when `internal/server/webassets/dist/index.html` is missing;
3. builds `mobile/harmony/entry/libs/arm64-v8a/libpiikcore.so` with
   `GOOS=linux GOARCH=arm64 CGO_ENABLED=1 -buildmode=c-shared -tags harmony
   -trimpath`, using `-target=aarch64-linux-ohos --sysroot=...` and `-D__MUSL__`;
4. runs `tools/verify-elf-tls.py` on the object — **this is the gate**: it fails unless
   the object contains `R_AARCH64_TLSDESC` and no `DF_STATIC_TLS`/`R_AARCH64_TLS_TPREL64`;
5. runs `hvigorw assembleHap` and copies the HAP into `dist/harmony/`.

Useful flags: `--skip-web`, `--skip-so`, `--skip-hap`, `--release`.

### Why `GOOS=linux` and not `GOOS=openharmony`

The OpenHarmony Go fork (`openharmony-sig/ohos_golang_go`) carries `GOOS=openharmony`
only up to **go1.24.5**, and Piik requires **go1.27.4**; the dependency graph cannot be
walked back that far (`livekit/protocol`, `gopus`, `x/mod` and others all require
≥1.25/1.26). Building with `GOOS=linux` plus the OHOS NDK avoids the fork entirely, and
the TLSDESC fix above is what makes that object loadable.

## 4. Sign and install

The HAP must carry a signature. Either:

- open `mobile/harmony` in DevEco Studio once, let it generate the hvigor wrapper and
  the debug signing profile (`Project Structure > Signing Configs > Automatically
  generate signature`), then build from the IDE or re-run the script; or
- sign with the CLI (`hap-sign-tool.jar` from the SDK) using the existing debug
  material in `~/.ohos/config/`.

Install and follow the log:

```bash
hdc list targets
hdc install -r dist/harmony/entry-default-signed.hap
hdc shell aa start -a EntryAbility -b app.piik.client
hdc hilog | grep -E "PiikHost|PiikCapture|PiikAudio"
```

## 5. Known build-time unknowns

These are the parts that could not be exercised without the NDK, a device and DevEco
Studio. Each is listed with its fallback in `POC.md`:

- `OH_AudioCapturer_Callbacks.onRead` returning `OH_AudioData_Callback_Result` requires a
  recent API level; on older SDKs the callback returns `void`.
- `OH_AudioStreamBuilder_SetCapturerInfo` argument count differs across API levels.
- `hvigorw` and the signing profile are generated by DevEco Studio, not by this repo.
- `compatibleSdkVersion`/`targetSdkVersion` in `build-profile.json5` are pinned to
  `6.0.0(20)` to match the installed SDK; the IDE rewrites them if it disagrees.
