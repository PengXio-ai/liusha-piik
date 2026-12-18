# HarmonyOS client

The HarmonyOS shell for Piik. Read `docs/harmony/ARCHITECTURE.md` first, then
`docs/harmony/BUILD.md` and `docs/harmony/POC.md`.

| Path | Contents |
|---|---|
| `entry/src/main/ets/pages/Index.ets` | ArkWeb host page; loads the Piik Web UI and shows failures |
| `entry/src/main/ets/piik/PiikBridge.ets` | ArkTS face of the native module; event kinds, `start/close/state` |
| `entry/src/main/cpp/napi_init.cpp` | NAPI module, emit trampoline, capture dispatch |
| `entry/src/main/cpp/screen_capture.cpp` | `OH_AVScreenCapture` in encoded H.264 mode |
| `entry/src/main/cpp/capture_plan.cpp` | Capture start-up decisions (candidate order, display selection, frame gating, diagnostic strings); no device headers, covered by `entry/src/test/capture_plan_test.cpp` |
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

## Capture diagnostics (this revision)

The capture start is now a state machine that reports a conclusion at every step.
Nothing here is a new bridge event: the event kinds 1-14 are frozen, and the page
reads these through appended exports during its existing one-second poll.

| Export | Answers |
|---|---|
| `captureAttemptLog` | which audio candidates were tried, refused (with code) or accepted, and which one took effect |
| `captureDropStats` | session state (`started-silent` ≠ `failed`) plus the drop classes: before announce / waiting key frame / picker hold / buffer overflow / forwarded after timeout |
| `captureDisplayInfo` | the display the frame size was derived from, and the size written into the capture configuration |
| `consentOutcome` | granted / user cancelled / platform denied — a cancellation is not a failure |
| `micDiagnostics` | microphone stage, permission state, platform code, callback count |

The full lines are in the settings panel; the status strip only carries the
conclusion. `entry/src/test/capture_plan_test.cpp` asserts the conclusions that
used to be drawn wrongly, and `piik/build-piik.sh` runs it before `assembleHap`.

### Two questions only a device can answer

1. **Does the platform accept legal audio enumerations only (D2)?** The candidate
   ladder now starts with `OH_MIC` + `OH_ALL_PLAYBACK` and the microphone
   explicitly disabled, and keeps the `OH_SOURCE_INVALID` pair as the last
   fallback, because the on-device probe in this repository found that `Init`
   validates the audio block. Confirm on the target device: `captureAttemptLog`
   must show the first candidate as `accepted` and the initialised mode as
   encoded H.264. If `Init` accepts the invalid pair first, the ladder order is
   still correct but the reason for it is wrong, and D2 should be re-documented.
2. **Does the capture display have to follow the default display (D3)?** The id
   from `OH_NativeDisplayManager_GetDefaultDisplayId` is now written into the
   capture configuration instead of a hard-coded `0`. On a single-display device
   the two are identical, so this only proves itself on a 2in1 with an external
   screen: start a share there and check `captureDisplayInfo` — `display` must
   equal the id of the display the panel size came from, and the shared picture
   must match that display.

Neither answer can be produced without hardware: there is no connected device in
this environment, and `devecocli` exits on every subcommand on this platform.
