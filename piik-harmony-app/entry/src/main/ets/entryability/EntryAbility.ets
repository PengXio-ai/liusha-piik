import { AbilityConstant, Configuration, ConfigurationConstant, UIAbility, Want } from '@kit.AbilityKit';
import { deviceInfo } from '@kit.BasicServicesKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { window } from '@kit.ArkUI';
import { PiikBridge } from '../piik/PiikBridge';
import { DARK_PALETTE, LIGHT_PALETTE, PiikPalette, PiikScheme, PiikThemeMode,
  resolveScheme } from '../piik/PiikPalette';
import { PiikSettings } from '../piik/PiikSettings';

const DOMAIN: number = 0x0000;
const TAG: string = 'PiikEntry';

/**
 * Set by the page once it is attached, so the ability can hand it a scheme
 * change.
 *
 * The system's colour change arrives at the *ability* (`onConfigurationUpdate`)
 * and nowhere else; the page has no subscription of its own. Rather than polling
 * the configuration once a second from the page — a read that would have to run
 * forever to notice a change that happens twice a day — the ability pushes. A
 * module-level callback is enough because there is exactly one page and one
 * ability per process here.
 */
let schemeListener: ((dark: boolean) => void) | null = null;

/** Called by the page on attach; `null` on detach so a dead page is not called. */
export function setSchemeListener(listener: ((dark: boolean) => void) | null): void {
  schemeListener = listener;
}

export default class EntryAbility extends UIAbility {
  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    hilog.info(DOMAIN, TAG, 'Piik ability created');
  }

  /**
   * Forwards the system's light/dark answer to the page.
   *
   * Only the colour mode is interesting: language, density and layout direction
   * also arrive here and none of them needs a repaint from this App.
   */
  onConfigurationUpdate(newConfig: Configuration): void {
    const dark: boolean = newConfig.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    hilog.info(DOMAIN, TAG, 'configuration updated: colorMode=%{public}d', newConfig.colorMode);
    if (schemeListener !== null) {
      schemeListener(dark);
    }
  }

  /**
   * The window colour for the scheme in force at launch.
   *
   * Read here rather than in the page because the window is painted before the
   * page exists: a light scheme that only reached the window after `loadContent`
   * would flash the dark background for the length of a page build.
   */
  private launchPalette(): PiikPalette {
    let dark: boolean = true;
    try {
      dark = this.context.config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'launch colour mode unreadable: %{public}s', String(error));
    }
    const mode: string = PiikSettings.readThemeMode(this.context);
    const scheme: PiikScheme = resolveScheme(mode as PiikThemeMode, dark);
    return scheme === PiikScheme.LIGHT ? LIGHT_PALETTE : DARK_PALETTE;
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    windowStage.loadContent('pages/Index', (error) => {
      if (error.code) {
        hilog.error(DOMAIN, TAG, 'loadContent failed: %{public}s', JSON.stringify(error));
        return;
      }
      windowStage.getMainWindow((windowError, mainWindow) => {
        if (windowError.code) {
          hilog.error(DOMAIN, TAG, 'main window unavailable: %{public}s', JSON.stringify(windowError));
          return;
        }
        this.prepareWindow(mainWindow).catch((error: Object): void => {
          hilog.warn(DOMAIN, TAG, 'window preparation rejected: %{public}s', String(error));
        });
      });
    });
  }

  /**
   * The App owns the whole surface: ArkWeb needs every pixel for the room and the
   * Web UI paints its own chrome. Two details matter for the reported black bar:
   *
   *   1. the window background must match the UI instead of staying default;
   *   2. the system bars must be transparent, or the reserved band is filled
   *      with the bar's own colour on top of the page.
   *
   * The page then reserves the navigation-bar height itself (see Index.ets), so
   * the status strip is never covered and nothing is left unpainted.
   */
  private async prepareWindow(mainWindow: window.Window): Promise<void> {
    const pal: PiikPalette = this.launchPalette();
    // The SDK marks this call as able to throw on some device types, so a
    // failure here must not abort the full-screen setup below.
    if (canIUse('SystemCapability.WindowManager.WindowManager.Core')) {
      try {
        // The window background is what shows through any band the page does
        // not paint, so it must match the UI instead of staying the default;
        // a mismatch there is what the reported bottom "black bar" was.
        mainWindow.setWindowBackgroundColor(pal.WALL);
      } catch (error) {
        hilog.warn(DOMAIN, TAG, 'window background rejected: %{public}s', String(error));
      }
    }
    try {
      await mainWindow.setWindowLayoutFullScreen(true);
      // 2in1 (PC) windows have no system status/navigation bar to recolour and
      // the SDK reports the API as unavailable there; the call is skipped rather
      // than allowed to reject the whole chain.
      if (deviceInfo.deviceType !== '2in1') {
        if (canIUse('SystemCapability.WindowManager.WindowManager.Core')) {
          // The glyphs follow the scheme, not a constant. Transparent bars show
          // the page behind them, so light glyphs on a light page disappear —
          // this is the pair that has to be right, and it was previously pinned
          // to the dark value.
          await mainWindow.setWindowSystemBarProperties({
            statusBarColor: '#00000000',
            statusBarContentColor: pal.INK,
            navigationBarColor: '#00000000',
            navigationBarContentColor: pal.INK,
          });
        }
      }
      hilog.info(DOMAIN, TAG, 'window prepared: full screen, transparent bars, wall %{public}s', pal.WALL);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'window preparation failed: %{public}s', String(error));
    }
  }

  onWindowStageDestroy(): void {
    // Capture and the room runtime must not outlive the page.
    PiikBridge.close();
  }

  onDestroy(): void {
    PiikBridge.close();
  }
}