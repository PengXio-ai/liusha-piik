export const subscribe: (callback: (kind: number, payload: string) => void) => void;
export const start: (configuration: string) => number;
export const close: () => number;
export const state: () => number;
export const trustedUrl: (url: string) => boolean;
export const microphonesResult: (token: number, payload: string) => number;
export const audioFrameBytes: () => number;
export const lastCaptureError: () => string;
export const captureStats: () => string;
export const startVideo: (id: number, configuration: string) => number;
export const stopStream: (id: number) => void;
export const pickerPending: () => boolean;
export const presentPicker: () => number;
export const logFile: () => string;
export const logSize: () => number;
export const logTail: (maxBytes: number) => string;
export const site: () => string;
export const selfCheck: () => number;

// Local screen preview. A separate OH_AVScreenCapture session in
// OH_ORIGINAL_STREAM mode, used to prove on-device that the platform really
// hands over pixels. It cannot run while a sharing stream owns the session.
export interface PiikPreviewFrame {
  width: number;
  height: number;
  bytes: number;
  data: ArrayBuffer;
}

// 0 started, -2 refused because sharing owns the capture session, -1 failed.
export const previewStart: (frameWidth: number, previewWidth: number) => number;
export const previewStop: () => void;
// null until the first frame arrives, so the page keeps the previous image.
export const previewFrame: () => PiikPreviewFrame | null;
export const previewStats: () => string;
export const previewError: () => string;
export const previewBlocked: () => boolean;
// False once a share has taken the capture session: the page uses this to stop
// rendering a frozen frame and say the preview was taken over.
export const previewRunning: () => boolean;

// ---------------------------------------------------------------------------
// Capture diagnostics. Pull-only: the page already polls once a second, and a
// snapshot read keeps the event ABI (kinds 1-14) untouched. Every one of these
// returns a single line, already bounded in length; "" means the native module
// could not answer (see PiikBridge for the fallback).
// ---------------------------------------------------------------------------

// Every audio candidate attempt of the last start, in order, with the effective
// one marked: "attempts=2 eff=inner-only | 1:mic-and-inner/init=refused(2)
// 2:inner-only/start=accepted(0)*". Ends with "stopped=consent" when the ladder
// stopped because the user cancelled or the platform refused authorisation.
export const captureAttemptLog: () => string;
// Frame drop accounting: "state=started-silent frames=0 first=pending
// beforeAnnounce=12 waitingKeyFrame=7 pickerHold=0 overflow=0 fwdTimeout=0
// dropEvents=19".
export const captureDropStats: () => string;
// The display the frame size was derived from and the size written into the
// capture configuration: "display=0 panel=2560x1600 frame=1280x720 source=panel".
export const captureDisplayInfo: () => string;
// The authorisation outcome: "consent=canceled terminal=yes reason=user-canceled".
export const consentOutcome: () => string;
// The microphone stage: "mic=started-silent stage=started code=0
// permission=granted callbacks=0".
export const micDiagnostics: () => string;
// systemAudioState reports the playback-capture route: "state=started ..." or
// "" when the shell never asked for it.
export const systemAudioState: () => string;

// Live throughput, for the status strip and the settings card.
//
// A snapshot of differences rather than counters: the native side keeps the
// previous sample and answers in kbit/s and fps, so the page does no arithmetic
// over values that may reset when the encoder is rebuilt.
//
// fpsX10 is tenths of a frame per second, so the value survives both the C
// formatting layer and the JSON round trip without a locale-dependent decimal
// separator.
export interface PiikRateSnapshot {
  // False when nothing is being encoded (idle, or the stream has ended).
  active: boolean;
  kbps: number;
  fpsX10: number;
  // Cumulative for the session, so "sent so far" needs no page-side clock.
  bytes: number;
  elapsedMs: number;
  // Content rectangle → encoder size. A shared window is smaller than the panel.
  srcW: number;
  srcH: number;
  encW: number;
  encH: number;
  // Frames discarded before the encoder saw them (picker hold, waiting for an
  // IDR). Non-zero here with a low fps is a capture-side problem, not a link.
  dropped: number;
}
export const captureRate: () => string;