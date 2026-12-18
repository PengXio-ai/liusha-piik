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
}

export interface PiikReadyPayload {
  url: string;
  entryUrl: string;
}

export interface PiikFailedPayload {
  error: string;
}

export interface PiikMicrophonesPayload {
  token: number;
}

export type PiikHandler = (kind: number, payload: string) => void;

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

  private static dispatch(kind: number, payload: string): void {
    if (kind === PiikEventKind.REQUEST_MICROPHONES) {
      PiikBridge.answerMicrophones(payload);
    }
    const handler = PiikBridge.handler;
    if (handler !== null) {
      handler(kind, payload);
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
