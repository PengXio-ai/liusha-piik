# HarmonyOS client

The HarmonyOS shell for Piik. Read `docs/harmony/ARCHITECTURE.md` first, then
`docs/harmony/BUILD.md` and `docs/harmony/POC.md`.

| Path | Contents |
|---|---|
| `entry/src/main/ets/pages/Index.ets` | ArkWeb host page; loads the Piik Web UI and shows failures |
| `entry/src/main/ets/piik/PiikBridge.ets` | ArkTS face of the native module; event kinds, `start/close/state` |
| `entry/src/main/cpp/napi_init.cpp` | NAPI module, emit trampoline, capture dispatch |
| `entry/src/main/cpp/screen_capture.cpp` | `OH_AVScreenCapture` in encoded H.264 mode |
| `entry/src/main/cpp/audio_capture.cpp` | `OH_AudioCapturer` for the commentary microphone |
| `entry/src/main/cpp/json_field.cpp` | Flat JSON reader for the Go event payloads |
| `entry/libs/arm64-v8a/libpiikcore.so` | Go runtime, produced by `scripts/build-harmony.mjs` |

`libpiikcore.so` is a build artifact and is not committed. `libpiikhost.so` is
compiled from `entry/src/main/cpp` by hvigor through CMake.

## Quick start

```bash
npm ci && npm run build:web
PIIK_HARMONY_SDK="D:/HarmonyOS/sdk/20" \
PIIK_HARMONY_GO="D:/work/piik/tools/go-src/go" \
  node scripts/build-harmony.mjs
```

Without the NDK the script stops at the `libpiikcore.so` step and says exactly what
is missing. Without `hvigorw` it still produces and verifies the `.so`.

## Status

Proven in this repository: the Go runtime, its tests, the Web UI build, and that the
toolchain emits the general-dynamic TLS model that musl needs.

Not yet exercised: the HAP build, signing, installation, `dlopen` on a device, and
`OH_AVScreenCapture` consent. `docs/harmony/POC.md` lists each with a pass criterion
and a fallback.
