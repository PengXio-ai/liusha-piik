import { AbilityConstant, UIAbility, Want } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import { PiikBridge } from '../piik/PiikBridge';

const DOMAIN: number = 0x0000;
const TAG: string = 'PiikEntry';

export default class EntryAbility extends UIAbility {
  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(DOMAIN, TAG, 'Piik ability created');
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/Index', (error) => {
      if (error.code) {
        hilog.error(DOMAIN, TAG, 'loadContent failed: %{public}s', JSON.stringify(error));
        return;
      }
      // The room is driven from a desktop-sized window; let the Web UI use the
      // whole surface instead of the default phone-shaped stage.
      windowStage.getMainWindow((windowError, mainWindow) => {
        if (windowError.code) {
          return;
        }
        mainWindow.setWindowLayoutFullScreen(true);
      });
    });
  }

  onWindowStageDestroy(): void {
    // Capture and the room runtime must not outlive the page.
    PiikBridge.close();
  }

  onDestroy(): void {
    PiikBridge.close();
  }
}
