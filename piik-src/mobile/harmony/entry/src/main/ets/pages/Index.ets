import { common } from '@kit.AbilityKit';
import { webview } from '@kit.ArkWeb';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { PiikBridge, PiikEventKind, PiikFailedPayload, PiikReadyPayload } from '../piik/PiikBridge';

const DOMAIN: number = 0x0000;
const TAG: string = 'PiikIndex';

/**
 * The Piik client is its own Web UI. This page only hosts ArkWeb and forwards the
 * runtime's lifecycle events; the room, invitations and the media pipeline all
 * live in the Go runtime behind libpiikhost.so.
 */
@Entry
@Component
struct Index {
  @State status: string = 'Starting Piik…';
  @State failed: boolean = false;
  @State entryUrl: string = '';
  private controller: webview.WebviewController = new webview.WebviewController();

  aboutToAppear(): void {
    PiikBridge.subscribe((kind: number, payload: string): void => {
      this.onPiikEvent(kind, payload);
    });
    const context = getContext(this) as common.UIAbilityContext;
    // Both directories are inside the HAP sandbox and are what the desktop App
    // calls its data and cache directories.
    const result: number = PiikBridge.start({
      dataDirectory: context.filesDir,
      temporaryDirectory: context.cacheDir
    });
    if (result !== 0) {
      this.failed = true;
      this.status = 'Piik rejected its start configuration.';
    }
  }

  aboutToDisappear(): void {
    PiikBridge.close();
  }

  private onPiikEvent(kind: number, payload: string): void {
    if (kind === PiikEventKind.READY) {
      const ready = JSON.parse(payload) as PiikReadyPayload;
      this.status = '';
      this.entryUrl = ready.entryUrl;
      return;
    }
    if (kind === PiikEventKind.FAILED) {
      const failure = JSON.parse(payload) as PiikFailedPayload;
      this.failed = true;
      this.status = failure.error;
      hilog.error(DOMAIN, TAG, 'runtime failed: %{public}s', failure.error);
      return;
    }
    if (kind === PiikEventKind.RUNTIME_STOPPED) {
      this.status = 'The room stopped. Reopen Piik to share again.';
    }
  }

  build() {
    Stack() {
      if (this.entryUrl !== '') {
        Web({ src: this.entryUrl, controller: this.controller })
          .javaScriptAccess(true)
          .domStorageAccess(true)
          .mixedMode(MixedMode.All)
          .onScreenCaptureRequest((event: OnScreenCaptureRequestEvent) => {
            // Browser fallback: when the Web UI uses getDisplayMedia instead of
            // the native capture path, ArkWeb can only capture with an explicit
            // native grant.
            event.handler.grant({ captureMode: webview.WebCaptureMode.HOME_SCREEN });
          })
          .onPermissionRequest((event: PermissionRequestEvent) => {
            // Commentary microphone and camera prompts from getUserMedia.
            event.request.grant(event.request.getAccessibleResource());
          })
          .width('100%')
          .height('100%')
      } else {
        Column({ space: 12 }) {
          Text('Piik')
            .fontSize(32)
            .fontWeight(FontWeight.Bold)
        }
        .justifyContent(FlexAlign.Center)
        .width('100%')
        .height('100%')

        Column() {
          Text(this.status)
            .fontSize(14)
            .fontColor('#B7C2CF')
            .textAlign(TextAlign.Center)
            .padding({ left: 32, right: 32, bottom: 40 })
            .width('100%')
            .align(Alignment.Bottom)
        }
        .justifyContent(FlexAlign.End)
        .width('100%')
        .height('100%')
      }
    }
    .backgroundColor('#0B0F14')
    .width('100%')
    .height('100%')
  }
}
