# Piik on HarmonyOS — architecture

Piik's client is deliberately thin at the edges and thick in the middle. The desktop
App is a Go process that opens the system browser; the Android App is a Java shell
around the same Go runtime. HarmonyOS follows the Android shape: a native shell owns
capture and the visible UI, while Go owns the room, the media routes and the control
surface.

Nothing in `internal/` changed for this port. Everything new lives in
`mobile/harmonycore` (Go) and `mobile/harmony` (native + ArkTS).

```
┌──────────────────────────────────────────────────────────────┐
│ ArkTS page  mobile/harmony/.../pages/Index.ets               │
│   ArkWeb  ── loads the Piik Web UI (piik-client=1 fragment)   │
└───────────────┬──────────────────────────────────────────────┘
                │ subscribe / start / close / trustedUrl
┌───────────────▼──────────────────────────────────────────────┐
│ libpiikhost.so   mobile/harmony/.../cpp/napi_init.cpp        │
│   • NAPI module (nm_modname = "piikhost")                    │
│   • platform half of bridge.Platform                         │
│   • OH_AVScreenCapture (H.264) + OH_AudioCapturer (PCM)      │
└───────────────┬──────────────────────────────────────────────┘
                │ Piik* exports  ▲  emit trampoline (kind, JSON)
┌───────────────▼──────────────────────────────────────────────┐
│ libpiikcore.so   mobile/harmonycore (Go, -buildmode=c-shared)│
│   Core: lifecycle, frame ingress, PCM re-chunking            │
│   hostPlatform: bridge.Platform → JSON events                │
└───────────────┬──────────────────────────────────────────────┘
                │ bridge.Start / bridge.Platform
┌───────────────▼──────────────────────────────────────────────┐
│ mobile/bridge  (unchanged, shared with Android)               │
│   room · native session · mixer · media routes · loopback     │
└───────────────┬──────────────────────────────────────────────┘
                │
┌───────────────▼──────────────────────────────────────────────┐
│ internal/server + internal/app/loopback  (unchanged)          │
│   HTTP + WebSocket + SFU + SQLite · /health · /control        │
└──────────────────────────────────────────────────────────────┘
```

## Why c-shared and a hand-written NAPI module

Android uses `gomobile`/`gobind`, which generates a Java binding. There is no
equivalent generator for ArkTS, so the HarmonyOS build exports plain C symbols from a
Go `-buildmode=c-shared` object and a small C++ NAPI module adapts them.

That choice also fixes the runtime model: with `gomobile` the Go runtime lives in the
app process; here it lives in a `dlopen`ed shared object in the same process. The
`bridge` package does not care — it only needs a `bridge.Platform` implementation.

`mobile/harmonycore` is a `main` package because c-shared requires one; `main()` is
never called.

## Event contract

`mobile/harmonycore/events.go` is the ABI. Native capture work never crosses into
ArkTS: `libpiikhost.so` acts on kinds 1–7 itself and only forwards lifecycle events.
Renumbering is a breaking change; append only.

| kind | name | emitted by | payload | handled by |
|---|---|---|---|---|
| 1 | StartVideo | Go | `{id, configuration}` | native → `OH_AVScreenCapture` |
| 2 | PreparationDone | Go | `{id}` | native (no work) |
| 3 | StartAudio | Go | `{id, sampleRate, channels, frameBytes}` | native → retires the stream (unsupported) |
| 4 | StartMicrophone | Go | `{id, deviceId}` | native → `OH_AudioCapturer` |
| 5 | RequestMicrophones | Go | `{token}` | ArkTS answers via `microphonesResult` |
| 6 | Control | Go | `{id, command, layer, value}` | native (logged and ignored) |
| 7 | Stop | Go | `{id}` | native stops both capturers |
| 8 | SiteAccessChanged | Go | `{}` | ArkTS |
| 9 | RuntimeStopped | Go | `{reason}` | ArkTS |
| 10 | Ready | Go | `{url, entryUrl}` | ArkTS loads `entryUrl` into ArkWeb |
| 11 | Failed | Go | `{error}` | ArkTS shows the failure |
| 12 | Closed | Go | `{}` | ArkTS |

`Microphones` is the only **synchronous** platform call. It emits kind 5 and blocks
for an answer, which is why `Core.Start` runs the runtime on its own goroutine: the
ArkTS thread that would answer must not be blocked inside `PiikStart`.

## Audio: why the PCM re-chunker exists

`bridge.Runtime.Audio` requires exactly `nativeaudio.FrameBytes` (3840 bytes, 20 ms at
48 kHz stereo). `OH_AudioCapturer` hands over whatever buffer size it likes, so
`mobile/harmonycore/pcm.go` re-cuts the stream, bounds the backlog at 160 ms and drops
the oldest audio when the room cannot keep up. This is covered by unit tests in
`pcm_test.go`.

## Capture: encoded, not raw

`OH_AVScreenCapture` has one `dataType` for both streams. `OH_ENCODED_STREAM` gives
Annex-B H.264 straight from the system encoder (no encoder code to write, hardware
acceleration for free) but turns audio into AAC, which the shared path cannot use.
`OH_ORIGINAL_STREAM` would give PCM but requires us to build the whole
RGBA → NV12 → encoder pipeline ourselves.

This port takes `OH_ENCODED_STREAM` and captures the commentary microphone separately
with `OH_AudioCapturer`. Consequences:

- Screen video: hardware H.264, exactly what the shared path wants.
- Commentary microphone: 48 kHz stereo S16LE PCM, exactly what the shared path wants.
- System audio: **not supported in this version.** The capability catalog therefore
  reports `"systemAudio": false`, so the UI does not offer it.

Adding system audio later means decoding AAC with `OH_AudioCodec` (or switching to
`OH_ORIGINAL_STREAM` and writing an encoder). Both are follow-ups, not blockers.

## Differences from the Android client

| Concern | Android | HarmonyOS |
|---|---|---|
| Visible UI | system browser via `ACTION_VIEW` | ArkWeb inside the HAP |
| Go entry | `gomobile` AAR + generated Java binding | `libpiikcore.so` + hand-written NAPI |
| Screen capture | `MediaProjection` + `MediaCodec` | `OH_AVScreenCapture` (encoded H.264) |
| Commentary mic | recorded in the projection service | `OH_AudioCapturer` (MIC) |
| System audio | playback capture | not supported (see above) |
| Public invitation | bundled `cloudflared` | none: LAN Local mode or a self-hosted Piik site |
| Capture consent | `ACTION_VIEW` consent activity | system privacy dialog from `StartScreenCapture` |

## What did not need changing

- `src/client` (React UI, 245 files): the App/browser split is a **runtime
  negotiation**. The runtime appends `piik-client=1` to the entry URL fragment and the
  UI probes the loopback `/health` capability bits. As long as the bridge reports the
  same capabilities, the frontend is untouched.
- `internal/app/nativecapture` and its desktop `PackagedExecutable` platform switch:
  that is the **subprocess** capture path used by the desktop App. The mobile path uses
  `bridge`, which supplies frames in-process. No platform whitelist patch is needed.
- `internal/app/launcher`, `loopback`, `server`, `nativecontrol`, `nativehost`: reused
  as-is.
