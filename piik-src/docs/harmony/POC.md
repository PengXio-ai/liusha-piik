# On-device verification plan

Everything that could be proven without the NDK, a device or an IDE has been proven.
This file lists what is left, in the order it should be checked, with the pass criteria
and the fallback for each.

## Already established (no device needed)

| # | Claim | Evidence |
|---|---|---|
| 1 | Piik's client runtime is platform-agnostic above `bridge.Platform` | `mobile/bridge` compiled unmodified for `linux/arm64`; `mobile/harmonycore` implements the interface and 18 unit tests pass |
| 2 | The Go toolchain emits the general-dynamic TLS model | `go tool asm -h` shows `-tls (auto, GD, IE)`; a `-tls=GD` build makes the internal linker refuse `R_ARM64_TLS_GD`, proving the assembler really emits that relocation; the default build does not |
| 3 | `c-shared` builds route through the external linker with `-tls=GD` | `go build -n -buildmode=c-shared` for `linux/arm64`: **848** assembly invocations carry `-tls=GD`, and the link step uses `-extld=<clang>` |
| 4 | The Web UI is ready to embed | `npm run build:web` produced `internal/server/webassets/dist/index.html` |
| 5 | Whole repository still compiles for the target | `GOOS=linux GOARCH=arm64 go build ./...` exits 0 |

## POC-A — the object loads (blocked on the NDK)

```bash
PIIK_HARMONY_SDK="D:/HarmonyOS/sdk/20" PIIK_HARMONY_GO="D:/work/piik/tools/go-src/go" \
  node scripts/build-harmony.mjs --skip-hap
```

**Pass:** the script prints `verdict: TLSDESC model present, no static TLS flag` and
`libpiikcore.so` exists.

**Manual double-check** (any ELF reader):

```bash
readelf -d libpiikcore.so | grep -E "FLAGS|NEEDED"     # no DF_STATIC_TLS
readelf -r libpiikcore.so | grep -c TLSDESC            # > 0
```

**Then load it on the device** before touching the UI: `libpiikhost.so` is loaded by
ArkTS, but a `dlopen` of `libpiikcore.so` alone is the cheapest failure signal.

```bash
hdc file send libpiikcore.so /data/local/tmp/libpiikcore.so
hdc shell "cd /data/local/tmp && ./libpiikcore.so"    # a Go c-shared .so cannot exec
```

A c-shared object is not executable, so use a six-line probe HAP instead: an ArkTS page
that imports `libpiikhost.so` (which depends on `libpiikcore.so`) and logs the return of
`state()`. A `state()` of `0` means both objects loaded and the Go runtime started.

**If it fails:**

- `dlopen failed: cannot locate symbol` → a `NEEDED` entry does not exist on the device:
  check `readelf -d` for `libnative_avscreen_capture.so`/`libohaudio.so`; those belong to
  `libpiikhost.so`, not to the Go object. If the Go object asks for `libpthread.so.0`
  instead of `libc.so`, the sysroot is a glibc one.
- `initial-exec TLS resolves to dynamic definition` → the toolchain did not carry the
  TLSDESC fix; rebuild it with `tools/golang-tls-gd-1.27.4/build.sh`.
- `symbol not found: __register_atfork` / `__libc_start_main` → glibc-only symbols leaked
  in; verify `-D__MUSL__` and the sysroot path.
- Undefined `napi_*` → `libpiikhost.so` was linked without `libace_napi.z.so`.

## POC-B — capture produces H.264 (blocked on a device)

Start the app, wait for the Piik UI, press share, accept the privacy dialog.

**Pass:**

- `hdc hilog | grep PiikCapture` shows `screen capture started`.
- The guest browser shows a live picture within ~2 s.
- `hdc hilog | grep PiikAudio` shows the microphone started when commentary is enabled.

**Watch for these, in order of likelihood:**

| Symptom | Likely cause | Next step |
|---|---|---|
| `OH_AVScreenCapture_Init failed code=…` | encoded mode rejects the audio config | set `micCapInfo.audioSource`/`innerCapInfo.audioSource` to `OH_SOURCE_INVALID` in `screen_capture.cpp`; audio is captured separately anyway |
| `StartScreenCapture failed code=201` (`OPERATE_NOT_PERMIT`) | third-party HAP is not allowed to record, or consent was dismissed | confirm the privacy dialog appeared; if it never appears, the build lacks a required capability — see `docs/harmony/ARCHITECTURE.md` and the device's capture policy |
| Picture arrives then freezes | no parameter sets on recovery frames | the data callback already prepends `CODEC_DATA` buffers; if the encoder never sends them, parse SPS/PPS from the first IDR and cache it |
| Green or torn frames after a lost packet | `keyframe` control hint is ignored (no platform API) | confirm the encoder's natural IDR interval is short enough; otherwise restart capture on hint |
| Audio is silent | `OH_AudioCapturer` failed or permission denied | `hdc shell "atm permission list"`; check `ohos.permission.MICROPHONE` is declared (it is, in `module.json5`) and granted at runtime |

## POC-C — ArkWeb hosts the UI and WebRTC works (blocked on a device)

**Pass:**

- The launcher page renders inside the app window.
- The guest side (another browser) receives video.
- `piik.trustedUrl` returns `true` for the local origin and `false` for an unrelated URL.

**If the page is blank:**

1. `http://127.0.0.1:<port>` is cleartext. Confirm `network_config.json` is applied —
   `module.json5` references it as `ohos.network.config`; if the page fails with
   `ERR_CLEARTEXT_NOT_PERMITTED`, that metadata name is the first suspect.
2. ArkWeb may refuse `WebRTC` without a permission handler; `Index.ets` grants
   `onPermissionRequest` and `onScreenCaptureRequest` already.
3. Verify the port range: the loopback control server binds 127.0.0.1:39721–39730
   (`internal/app/loopback`); the entry URL carries it in `?piik-client-port=`.

**Fallback if ArkWeb cannot do WebRTC**: the local server also serves the viewer page, so
the guest side still works; only the host preview would be degraded. Do not lower this to
"blocked" before checking whether the *guest* works — the two sides are independent.

## POC-D — a full room (blocked on a device)

1. Start Piik, choose **Local**, note the invitation URL.
2. Open it from another machine on the same LAN and accept the self-signed certificate.
3. Share the screen, move a window, watch the guest side.

**Pass:** the guest sees live motion, the share stops cleanly from both ends, and
`hdc hilog` shows no capture restart loop.

**Known limitation:** there is no `cloudflared` port for HarmonyOS, so
`bridge.Start` is called with an empty tunnel executable and only **Local** (LAN) mode is
offered. For invitations over the internet, point the client at a self-hosted Piik site
(site mode) instead.

## Functional gaps in this revision

| Gap | Effect | Path forward |
|---|---|---|
| System audio | The UI does not offer "share system audio" (`systemAudio: false`) | decode AAC via `OH_AudioCodec`, or switch to `OH_ORIGINAL_STREAM` and own the encoder |
| `bitrate` / `active` control hints | Adaptive bitrate does not reach the encoder | restart capture with the new bitrate, or move to an owned `OH_VideoEncoder` |
| `keyframe` hint | A viewer's key-frame request is not answered early | restart capture, or throttle IDR interval via the encoder |
| Public invitation | LAN only | self-hosted Piik site, or a tunnel binary if a HarmonyOS port appears |
| Sources other than the whole screen | `OH_CAPTURE_SPECIFIED_WINDOW` is not wired into the source picker | map `ListSources` to mission ids and set `captureMode` |
| Background continuation | Not enabled | `backgroundTaskManager.startBackgroundRunning` with `DATA_TRANSFER` plus a notification |

## Log landmarks

```
PiikHost     PiikEvent / native module registration failures
PiikCapture  OH_AVScreenCapture lifecycle
PiikAudio    OH_AudioCapturer lifecycle
PiikIndex    runtime failed: <error>          (ArkTS side)
```
