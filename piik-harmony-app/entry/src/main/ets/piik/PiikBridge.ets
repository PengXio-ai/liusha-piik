import piik from 'libpiikhost.so';
import { hilog } from '@kit.PerformanceAnalysisKit';

/**
 * Event kinds. This table mirrors mobile/harmonycore/events.go and is the ABI of
 * the native bridge: never renumber, only append.
 */
export class PiikEventKind {
  static readonly START_VIDEO: number = 1;
  static readonly PREPARATION_DONE: number = 2;
  static readonly START_AUDIO: number = 3;
  static readonly START_MICROPHONE: number = 4;
  static readonly REQUEST_MICROPHONES: number = 5;
  static readonly CONTROL: number = 6;
  static readonly STOP: number = 7;
  static readonly SITE_ACCESS_CHANGED: number = 8;
  static readonly RUNTIME_STOPPED: number = 9;
  static readonly READY: number = 10;
  static readonly FAILED: number = 11;
  static readonly CLOSED: number = 12;
  static readonly LOG: number = 13;
  /** Reply to PiikBridge.selfCheck(); see PiikCheckReport. */
  static readonly SELF_CHECK: number = 14;
}

/** One line of the functional self-check. */
export interface PiikCheckItem {
  name: string;
  /** "pass" | "fail" | "warn" | "skip" */
  status: string;
  detail: string;
}

/** The payload of the SELF_CHECK event (mobile/harmonycore/selfcheck.go). */
export interface PiikCheckReport {
  at: string;
  state: string;
  items: PiikCheckItem[];
  pass: number;
  fail: number;
  warn: number;
}

export interface PiikReadyPayload {
  url: string;
  entryUrl: string;
  /** Interface invitations point at; empty means loopback only. */
  lanAddress: string;
}

export interface PiikLogPayload {
  level: string;
  message: string;
  time: string;
  attrs?: Record<string, Object>;
}

export interface PiikFailedPayload {
  error: string;
}

export interface PiikMicrophonesPayload {
  token: number;
}

/**
 * The live throughput reading (cpp/types/libpiikhost/index.d.ts).
 *
 * `bytes` and `elapsedMs` are cumulative for the session; `kbps` and `fpsX10`
 * are a rate over the window since the previous sample, computed natively.
 */
export interface PiikRateSnapshot {
  active: boolean;
  kbps: number;
  /** Tenths of a frame per second, so the value survives a JSON round trip. */
  fpsX10: number;
  bytes: number;
  elapsedMs: number;
  /** Content rectangle being encoded (a shared window is smaller than the panel). */
  srcW: number;
  srcH: number;
  /** The size the encoder was planned for. */
  encW: number;
  encH: number;
  /** Frames discarded before the encoder saw them. */
  dropped: number;
}

export interface PiikStartVideoPayload {
  id: number;
  configuration: string;
}

export interface PiikStopPayload {
  id: number;
}

export type PiikHandler = (kind: number, payload: string) => void;

/**
 * One downsampled preview frame, copied out of the native buffer.
 *
 * `data` is a fresh ArrayBuffer per call rather than a view into shared storage:
 * the native worker keeps writing while ArkTS turns the last frame into a
 * PixelMap, and aliasing would tear the image mid-frame.
 */
export interface PiikPreviewFrame {
  width: number;
  height: number;
  bytes: number;
  data: ArrayBuffer;
}

/**
 * PiikBridge is the ArkTS face of libpiikhost.so.
 *
 * Capture control never crosses this class: the native module starts and stops
 * OH_AVScreenCapture itself when the Go runtime asks. Only lifecycle events and
 * the microphone handshake reach ArkTS.
 */
export class PiikBridge {
  private static handler: PiikHandler | null = null;

  /** Installs the single event handler and the native emit trampoline. */
  static subscribe(handler: PiikHandler): void {
    PiikBridge.handler = handler;
    piik.subscribe((kind: number, payload: string) => {
      PiikBridge.dispatch(kind, payload);
    });
  }

  /**
   * Starts the in-process runtime. Returns 0 when the configuration was
   * accepted; the outcome arrives as READY or FAILED.
   */
  static start(configuration: PiikConfiguration): number {
    return piik.start(JSON.stringify(configuration));
  }

  /** Stops every capture and retires the runtime. */
  static close(): number {
    return piik.close();
  }

  /** 0 idle, 1 starting, 2 running, 3 failed, 4 closed. */
  static state(): number {
    return piik.state();
  }

  /** Gates ArkWeb navigation to the local origin and approved sites. */
  static trustedUrl(url: string): boolean {
    return piik.trustedUrl(url);
  }

  /** Answers a REQUEST_MICROPHONES event with a nativecapture.Microphone list. */
  static microphonesResult(token: number, devices: PiikMicrophone[]): number {
    return piik.microphonesResult(token, JSON.stringify(devices));
  }

  /** Fixed PCM frame size in bytes (20 ms at 48 kHz stereo). */
  static audioFrameBytes(): number {
    return piik.audioFrameBytes();
  }

  /**
   * One-line cause of the last native capture failure ("init/no-audio: 2"), or
   * an empty string after a successful start. Shown by the page because a retry
   * costs a full reinstall.
   */
  static lastCaptureError(): string {
    try {
      return piik.lastCaptureError();
    } catch (error) {
      return '';
    }
  }

  /** "started frames=12 first=310ms" | "failed attempts=3" | "idle". */
  static captureStats(): string {
    try {
      return piik.captureStats();
    } catch (error) {
      return '';
    }
  }

  /**
   * The live throughput reading, or null when the module cannot answer.
   *
   * Native keeps the previous sample and answers in kbit/s and tenths of fps, so
   * this is a pure decode: no page-side clock, and a restart of the encoder
   * cannot produce a negative rate from counters that went backwards. The
   * values are clamped rather than trusted — a malformed line from a failed
   * build must show "—", not a nonsense number in the status strip.
   */
  static captureRate(): PiikRateSnapshot | null {
    try {
      const text: string = piik.captureRate();
      if (text === '') {
        return null;
      }
      const raw: PiikRateSnapshot = JSON.parse(text) as PiikRateSnapshot;
      const kbps: number = Math.max(0, Math.min(1000000, raw.kbps));
      const fpsX10: number = Math.max(0, Math.min(1000, raw.fpsX10));
      return {
        active: raw.active === true,
        kbps: kbps,
        fpsX10: fpsX10,
        bytes: Math.max(0, raw.bytes),
        elapsedMs: Math.max(0, raw.elapsedMs),
        srcW: Math.max(0, raw.srcW),
        srcH: Math.max(0, raw.srcH),
        encW: Math.max(0, raw.encW),
        encH: Math.max(0, raw.encH),
        dropped: Math.max(0, raw.dropped)
      };
    } catch (error) {
      return null;
    }
  }

  /** True while a running capture still waits for the user's source choice. */
  static pickerPending(): boolean {
    try {
      return piik.pickerPending();
    } catch (error) {
      return false;
    }
  }

  /**
   * Asks the platform to show its source chooser. Must run on the ArkTS thread:
   * the chooser belongs to the ability, and a request from a recorder callback
   * thread shows nothing and reports no error. Returns 0 when accepted.
   */
  static presentPicker(): number {
    try {
      return piik.presentPicker();
    } catch (error) {
      return -1;
    }
  }

  /** Absolute path of client.log, or "" when the file could not be opened. */
  static logFile(): string {
    try {
      return piik.logFile();
    } catch (error) {
      return '';
    }
  }

  /**
   * Length of client.log in bytes, or 0 when it does not exist yet. Reported
   * separately from logTail so the panel can distinguish "not created" from
   * "created and empty" — the two states need different wording, and the old
   * size probe (a zero-length tail read) always answered 0 for both.
   */
  static logSize(): number {
    try {
      return piik.logSize();
    } catch (error) {
      return 0;
    }
  }

  /**
   * Reads up to maxBytes from the end of client.log. The native side copies into
   * a buffer it owns, so this never hands ArkTS a raw pointer.
   */
  static logTail(maxBytes: number): string {
    try {
      return piik.logTail(maxBytes);
    } catch (error) {
      return '';
    }
  }

  /** The site the runtime connected to, or "" for a device-owned room. */
  static site(): string {
    try {
      return piik.site();
    } catch (error) {
      return '';
    }
  }

  /**
   * Starts the functional self-check. The report arrives as a SELF_CHECK event,
   * so the calling thread is never blocked: one probe waits for the microphone
   * handshake that only this thread can answer.
   */
  static selfCheck(): number {
    try {
      return piik.selfCheck();
    } catch (error) {
      hilog.error(0x0000, 'PiikBridge', 'selfCheck failed: %{public}s', String(error));
      return 0;
    }
  }

  /**
   * Starts the local screen preview: a second OH_AVScreenCapture session in
   * OH_ORIGINAL_STREAM mode that hands over raw pixels instead of H.264.
   *
   * Returns 0 started, -2 refused because a sharing stream already owns the
   * capture session, -1 failed. The refusal is not an error worth retrying —
   * OH_AVScreenCapture allows one session per process, so the user has to stop
   * sharing first.
   */
  static previewStart(frameWidth: number, previewWidth: number): number {
    try {
      return piik.previewStart(frameWidth, previewWidth);
    } catch (error) {
      hilog.error(0x0000, 'PiikBridge', 'previewStart failed: %{public}s', String(error));
      return -1;
    }
  }

  /** Stops the preview and releases the capture session. */
  static previewStop(): void {
    try {
      piik.previewStop();
    } catch (error) {
      hilog.error(0x0000, 'PiikBridge', 'previewStop failed: %{public}s', String(error));
    }
  }

  /**
   * The newest downsampled RGBA frame, or null before the first one arrives.
   * Null means "keep showing what you have" rather than "the preview is dead":
   * the panel would otherwise flash black between frames.
   */
  static previewFrame(): PiikPreviewFrame | null {
    try {
      return piik.previewFrame();
    } catch (error) {
      return null;
    }
  }

  /** "stage 2560x1600->780x487 frames=42 fps=14.7 first=210ms layout=rgba". */
  static previewStats(): string {
    try {
      return piik.previewStats();
    } catch (error) {
      return '';
    }
  }

  /** The step that failed, or "" — always paired with previewStats on screen. */
  static previewError(): string {
    try {
      return piik.previewError();
    } catch (error) {
      return '';
    }
  }

  /** True while a sharing stream owns the capture session. */
  static previewBlocked(): boolean {
    try {
      return piik.previewBlocked();
    } catch (error) {
      return false;
    }
  }

  /**
   * True while preview frames are still being produced.
   *
   * Starting a share stops the preview, because the platform gives one useful
   * capture session per process. The page polls this to notice the handover
   * instead of drawing the last frame forever.
   */
  static previewRunning(): boolean {
    try {
      return piik.previewRunning();
    } catch (error) {
      return false;
    }
  }

  /**
   * Capture diagnostics, appended exports rather than new event kinds: the event
   * numbering is a cross-language contract, and these are pull-only snapshots
   * that the page's existing one-second poll already asks for.
   *
   * Every wrapper falls back to an empty string, like the ones above: the native
   * module may not be loaded yet when the first poll runs, and a throw here would
   * break the caller's timer.
   */

  /**
   * The audio candidate ladder of the last start, effective candidate marked:
   * "attempts=2 eff=inner-only | 1:mic-and-inner/init=refused(2)
   * 2:inner-only/start=accepted(0)*".
   */
  static captureAttemptLog(): string {
    try {
      return piik.captureAttemptLog();
    } catch (error) {
      return '';
    }
  }

  /**
   * Frame-drop accounting: "state=started-silent frames=0 first=pending
   * beforeAnnounce=12 ...". The state term distinguishes "established but
   * nothing arrived" from "never established".
   */
  static captureDropStats(): string {
    try {
      return piik.captureDropStats();
    } catch (error) {
      return '';
    }
  }

  /** "display=0 panel=2560x1600 frame=1280x720 source=panel". */
  static captureDisplayInfo(): string {
    try {
      return piik.captureDisplayInfo();
    } catch (error) {
      return '';
    }
  }

  /** "consent=canceled terminal=yes reason=user-canceled". */
  static consentOutcome(): string {
    try {
      return piik.consentOutcome();
    } catch (error) {
      return '';
    }
  }

  /** "mic=started-silent stage=started code=0 permission=granted callbacks=0". */
  static micDiagnostics(): string {
    try {
      return piik.micDiagnostics();
    } catch (error) {
      return '';
    }
  }

  private static dispatch(kind: number, payload: string): void {
    if (kind === PiikEventKind.REQUEST_MICROPHONES) {
      PiikBridge.answerMicrophones(payload);
    }
    // Screen capture is started and stopped from here, not inside the native
    // module: the platform ties its consent UI to the ability, so the call has to
    // run on the ArkTS thread that owns the page.
    if (kind === PiikEventKind.START_VIDEO) {
      PiikBridge.startVideo(payload);
    }
    if (kind === PiikEventKind.STOP) {
      PiikBridge.stopStream(payload);
    }
    const handler = PiikBridge.handler;
    if (handler !== null) {
      handler(kind, payload);
    }
  }

  private static startVideo(payload: string): void {
    try {
      const request = JSON.parse(payload) as PiikStartVideoPayload;
      const result: number = piik.startVideo(request.id, request.configuration);
      hilog.info(0x0000, 'PiikBridge', 'startVideo id=%{public}d result=%{public}d', request.id, result);
    } catch (error) {
      hilog.error(0x0000, 'PiikBridge', 'startVideo failed: %{public}s', String(error));
    }
  }

  private static stopStream(payload: string): void {
    try {
      const request = JSON.parse(payload) as PiikStopPayload;
      piik.stopStream(request.id);
    } catch (error) {
      hilog.error(0x0000, 'PiikBridge', 'stopStream failed: %{public}s', String(error));
    }
  }

  /**
   * The platform capturer always records the active input device, so the list is
   * a single entry that satisfies nativecapture.ValidDeviceID. A future revision
   * can enumerate routings through OH_AudioManager.
   */
  private static answerMicrophones(payload: string): void {
    try {
      const request = JSON.parse(payload) as PiikMicrophonesPayload;
      const devices: PiikMicrophone[] = [{ id: 'builtin', label: 'Built-in microphone' }];
      PiikBridge.microphonesResult(request.token, devices);
    } catch (error) {
      hilog.error(0x0000, 'PiikBridge', 'microphone request is invalid: %{public}s', String(error));
    }
  }
}

export interface PiikConfiguration {
  lanAddress?: string;
  /** HTTPS site to connect to on start; empty keeps the device-owned room. */
  site?: string;
  /** "local" (LAN) or "link" (public tunnel) for a device-owned room. */
  roomMode?: string;
  dataDirectory: string;
  temporaryDirectory: string;
  tunnelExecutable?: string;
  activationURL?: string;
  codecCapabilities?: string;
}

export interface PiikMicrophone {
  id: string;
  label: string;
}
