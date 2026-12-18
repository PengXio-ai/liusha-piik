import { preferences } from '@kit.ArkData';
import { common } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { BusinessError } from '@kit.BasicServicesKit';

const DOMAIN: number = 0x0000;
const TAG: string = 'PiikSettings';
const STORE: string = 'piik_settings';
const KEY_SITE: string = 'site';
const KEY_ROOM_MODE: string = 'roomMode';
/**
 * Whether the user has ever answered the destination question.
 *
 * Without it, "" is ambiguous: it means both "never chose" and "chose the
 * device-owned room". A brand-new install has to land on the public site so the
 * out-of-network path is discoverable, while a user who deliberately picked the
 * local room must keep it across upgrades. hasSync answers that directly.
 */
const KEY_SITE_CHOSEN: string = 'siteChosen';

/**
 * Whether the live throughput reading is shown.
 *
 * On by default: the reading costs one synchronous read a second (four atomics)
 * and answers the question a screen share is judged by — is the picture reaching
 * the other end, and how much is it costing. Users who want the bar to stay
 * silent can turn it off, and then the value is not even sampled.
 */
const KEY_SHOW_RATE: string = 'showRate';

/**
 * The user's appearance choice: follow the system, or pin light/dark.
 *
 * Defaults to following the system, which is what the start window already
 * declares (`startWindowColorModeType: FOLLOW_SYSTEM`) — the two have to agree,
 * or the launch would flash one scheme and settle into another.
 */
const KEY_THEME_MODE: string = 'themeMode';

/** Settings the user can change on-device; everything else lives in client.json. */
export class PiikSettings {
  /**
   * Where a fresh install connects.
   *
   * The public site needs no self-hosting and is reachable from any network,
   * which is what makes out-of-network sharing work on a phone. A room this
   * device hosts is only reachable on the same LAN, so it is the fallback, not
   * the default.
   */
  static readonly DEFAULT_SITE: string = 'https://demo.piik.tv';

  /**
   * Reads the site the App should connect to, or "" for the device-owned room.
   *
   * This is a separate store from client.json on purpose: that file is written
   * by the Go runtime with DisallowUnknownFields, so adding UI-only keys there
   * would make an older build reject the whole configuration.
   *
   * Three answers have to stay distinguishable, and only the middle one is a
   * real choice:
   *   never asked   -> DEFAULT_SITE, so a fresh install can share off-network
   *   chose ""      -> "", the device-owned room, preserved across upgrades
   *   chose a site  -> that site, but only if it is still a usable root
   *
   * The last case is why this validates instead of trusting the store. An empty
   * or malformed value is not distinguishable from "never asked" once it is on
   * disk, and handing it to the runtime silently starts the local room — which
   * looks exactly like the default site being ignored. Falling back here means
   * the default is used whenever a stored value cannot be honoured.
   */
  static readSite(context: common.UIAbilityContext): string {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      // An older build wrote "site" without "siteChosen", and it only ever
      // wrote it from the settings panel. Its presence therefore means the user
      // has answered, even though the flag that says so does not exist yet.
      // Without this check an upgrade would drag every user who had chosen the
      // local room onto a public site.
      if (!store.hasSync(KEY_SITE_CHOSEN) && !store.hasSync(KEY_SITE)) {
        return PiikSettings.DEFAULT_SITE;
      }
      const value = store.getSync(KEY_SITE, '') as string;
      const stored: string = typeof value === 'string' ? value.trim() : '';
      if (stored === '') {
        // Written by writeSite(""): the user picked the local room on purpose.
        return '';
      }
      if (!PiikSettings.usableSite(stored)) {
        hilog.warn(DOMAIN, TAG, 'stored site is unusable, using the default: %{public}s', stored);
        return PiikSettings.DEFAULT_SITE;
      }
      return stored;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'site preference unavailable: %{public}s', String(error));
      return PiikSettings.DEFAULT_SITE;
    }
  }

  /**
   * True when a value can be handed to the runtime as a site root.
   *
   * The runtime only accepts an HTTPS origin, so a value with a path, a query
   * or a fragment is rejected there with no way for the panel to explain why.
   * Checking here keeps that decision next to the value that caused it.
   */
  static usableSite(value: string): boolean {
    const trimmed: string = value.trim();
    if (!trimmed.startsWith('https://')) {
      return false;
    }
    const rest: string = trimmed.substring('https://'.length);
    const host: string = rest.endsWith('/') ? rest.substring(0, rest.length - 1) : rest;
    if (host === '') {
      return false;
    }
    return host.indexOf('/') < 0 && host.indexOf('?') < 0 && host.indexOf('#') < 0 &&
      host.indexOf('@') < 0 && host.indexOf(' ') < 0;
  }

  /** Persists the site, or clears it when given "". */
  static writeSite(context: common.UIAbilityContext, site: string): void {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      const normalized: string = site.trim();
      store.putSync(KEY_SITE, normalized);
      // Written even for "": picking the local room is an answer, and the next
      // launch must not read it as "never asked" and jump back to the site.
      store.putSync(KEY_SITE_CHOSEN, true);
      store.flush().catch((error: BusinessError): void => {
        hilog.warn(DOMAIN, TAG, 'flushing the site preference failed: %{public}s', error.message);
      });
      hilog.info(DOMAIN, TAG, 'site preference saved: %{public}s', normalized === '' ? '(local room)' : normalized);
    } catch (error) {
      hilog.error(DOMAIN, TAG, 'saving the site preference failed: %{public}s', String(error));
    }
  }

  /** "local" (LAN) or "link" (public tunnel) for the device-owned room. */
  static readRoomMode(context: common.UIAbilityContext): string {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      const value = store.getSync(KEY_ROOM_MODE, 'local') as string;
      return value === 'link' ? 'link' : 'local';
    } catch (error) {
      return 'local';
    }
  }

  static writeRoomMode(context: common.UIAbilityContext, mode: string): void {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      store.putSync(KEY_ROOM_MODE, mode === 'link' ? 'link' : 'local');
      store.flush().catch((error: BusinessError): void => {
        hilog.warn(DOMAIN, TAG, 'flushing the room mode failed: %{public}s', error.message);
      });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'saving the room mode failed: %{public}s', String(error));
    }
  }

  /** Default for the throughput reading; see KEY_SHOW_RATE. */
  static readonly DEFAULT_SHOW_RATE: boolean = true;

  /**
   * Reads the throughput-display switch.
   *
   * A missing key is the fresh-install case, which answers the default rather
   * than false: "never asked" and "asked for off" are different answers, and
   * only the second one should hide the reading. An unreadable store answers the
   * default too — a preferences failure must not silently change what the UI
   * shows on the next launch.
   */
  static readShowRate(context: common.UIAbilityContext): boolean {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      if (!store.hasSync(KEY_SHOW_RATE)) {
        return PiikSettings.DEFAULT_SHOW_RATE;
      }
      const value = store.getSync(KEY_SHOW_RATE, PiikSettings.DEFAULT_SHOW_RATE);
      return typeof value === 'boolean' ? value : PiikSettings.DEFAULT_SHOW_RATE;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'rate preference unavailable: %{public}s', String(error));
      return PiikSettings.DEFAULT_SHOW_RATE;
    }
  }

  static writeShowRate(context: common.UIAbilityContext, show: boolean): void {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      store.putSync(KEY_SHOW_RATE, show);
      store.flush().catch((error: BusinessError): void => {
        hilog.warn(DOMAIN, TAG, 'flushing the rate preference failed: %{public}s', error.message);
      });
      hilog.info(DOMAIN, TAG, 'rate display saved: %{public}s', String(show));
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'saving the rate preference failed: %{public}s', String(error));
    }
  }

  /** Follow the system unless the user pinned a scheme. */
  static readonly DEFAULT_THEME_MODE: string = 'system';

  /**
   * Reads the appearance choice.
   *
   * An unrecognised value falls back to "system" rather than to "dark": a
   * downgrade that finds a value written by a newer build must not pin the App
   * to a scheme the user never chose. Only the three documented strings are
   * honoured.
   */
  static readThemeMode(context: common.UIAbilityContext): string {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      if (!store.hasSync(KEY_THEME_MODE)) {
        return PiikSettings.DEFAULT_THEME_MODE;
      }
      const value = store.getSync(KEY_THEME_MODE, PiikSettings.DEFAULT_THEME_MODE) as string;
      if (value === 'light' || value === 'dark' || value === 'system') {
        return value;
      }
      return PiikSettings.DEFAULT_THEME_MODE;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'theme preference unavailable: %{public}s', String(error));
      return PiikSettings.DEFAULT_THEME_MODE;
    }
  }

  static writeThemeMode(context: common.UIAbilityContext, mode: string): void {
    try {
      const store = preferences.getPreferencesSync(context, { name: STORE });
      store.putSync(KEY_THEME_MODE, mode);
      store.flush().catch((error: BusinessError): void => {
        hilog.warn(DOMAIN, TAG, 'flushing the theme preference failed: %{public}s', error.message);
      });
      hilog.info(DOMAIN, TAG, 'theme mode saved: %{public}s', mode);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'saving the theme preference failed: %{public}s', String(error));
    }
  }
}