import { abilityAccessCtrl, common, ConfigurationConstant, Permissions, wantAgent } from '@kit.AbilityKit';
import { bundleManager } from '@kit.AbilityKit';
import { backgroundTaskManager } from '@kit.BackgroundTasksKit';
import { webview } from '@kit.ArkWeb';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { uiMaterial, window } from '@kit.ArkUI';
import { BusinessError, deviceInfo, pasteboard } from '@kit.BasicServicesKit';
// Standardised privacy consent. Ships with the system on HarmonyOS 5+, and
// throws 1006700003 on a build with no hosted privacy statement — handled in
// ensurePrivacyConsent().
import { privacyManager } from '@kit.AppGalleryKit';
import { PiikBridge, PiikCheckItem, PiikCheckReport, PiikEventKind, PiikFailedPayload, PiikLogPayload, PiikRateSnapshot, PiikReadyPayload } from '../piik/PiikBridge';
import { PiikSettings } from '../piik/PiikSettings';
import { immersiveMaterial, materialDiagnostics } from '../piik/PiikMaterial';
import { parseLogTail, PiikLogRecord, PiikTheme } from '../piik/PiikTheme';
import {
  DARK_PALETTE, LIGHT_PALETTE, PiikPalette, PiikScheme, PiikThemeMode, resolveScheme, webThemeName
} from '../piik/PiikPalette';
import { BrandMotion, PiikBrandMark } from '../piik/PiikBrandMark';
import {
  PAGE_SCRIPTS, PI_1_HIDE_BROWSER_CAPTURE, PROBE_OK, PROBE_PREFIX, SCROLL_PREFIX, STATS_PREFIX
} from '../web/WebScripts';
import { PiikGlassLayer } from '../view/kit/PiikAtoms';
import { PANEL_SHARE_CHECK, PANEL_SHARE_LOG, PANEL_SHARE_SHEET,
  panelHeightFor, panelShadowFor } from '../view/kit/PanelMetrics';
import {
  APP_TITLE, PAGE_ABOUT, PAGE_CONNECT, PAGE_DIAG, PAGE_ROOT, PAGE_SUPPORT, pageTitle
} from '../view/sheet/PageRegistry';
import { AboutPage } from '../view/sheet/AboutPage';
import { ConnectPage } from '../view/sheet/ConnectPage';
import { DiagPage } from '../view/sheet/DiagPage';
import { SheetIndexPage } from '../view/sheet/SheetIndexPage';
import { SupportPage } from '../view/sheet/SupportPage';
import { setSchemeListener } from '../entryability/EntryAbility';

// Same domain as the native side (0xFF10) on purpose: hilog drops domain 0x0000,
// so every page-side line about the chooser — presented, refused, retried — was
// invisible in a device log. That is why the strip could say "pending" with no
// way to tell whether the page had ever asked for a chooser at all.
const DOMAIN: number = 0xFF10;
const TAG: string = 'PiikIndex';


/**
 * The panels that can be opened, by name.
 *
 * They are named rather than toggled field by field because exactly one may be
 * open: all three are full-width overlays drawn into the same Stack, so two open
 * at once means the newer one covers the older one and closing it reveals a
 * panel the user already dismissed.
 */
const PANEL_LOG: string = 'log';
const PANEL_CHECK: string = 'check';
const PANEL_SETTINGS: string = 'settings';

/**
 * How long the bottom bar stays hidden after the page stops scrolling.
 *
 * The bar is chrome over someone else's page, so it has to get out of the way
 * while the page moves and come back by itself once it does not — a bar that
 * only returns on a tap leaves the room permanently one gesture short of its
 * controls.
 *
 * It used to be 1.1 s, chosen to sit just past a momentum scroll. On a real
 * device that read as a stall: the page had visibly been still for a second
 * before the bar agreed to come back, and every extra frame of waiting made the
 * bar feel stuck rather than out of the way. 480 ms is still past the point
 * where the page's own 220 ms quiet window has elapsed, so a flick does not
 * flap the bar, and it is short enough that the return reads as part of the
 * same gesture.
 */
const STRIP_RESTORE_MS: number = 480;

/** Ignore a link report older than this; the page sends one a second. */
const STATS_STALE_MS: number = 5000;

/**
 * Width of one dock button.
 *
 * Fixed rather than fitted, so the pill does not collapse to the width of its
 * label and lose the shape the rest of the UI uses. One button now, but the
 * constant stays: the dock's character budget for the diagnostic line is
 * derived from it, and a hard-coded 56 in two places is one place too many.
 */
const STRIP_ACTION_W: number = 56;

/**
 * Height of the specular highlight across the top of the dock.
 *
 * Not a percentage: the dock's height is derived from its own content, so a
 * percentage child would be measured against a size that is still being
 * computed from that child. 26 vp reaches just past the middle of the 36 vp
 * control row, which is where a real pane's highlight has already fallen off.
 */
const STRIP_SHEEN_H: number = 26;

/**
 * The link half of the efficiency reading, as the injected page script reports
 * it. All fields are optional-in-practice zeros: a browser that answers no
 * candidate pair reports 0, which the panel shows as "—" rather than "0 Mbps".
 */
interface PiikLinkStats {
  bwe: number;
  rtt: number;
  loss: number;
  jitter: number;
  fps: number;
}

/**
 * How long the brand mark is guaranteed to stay on screen, regardless of how
 * fast the page arrives.
 *
 * The system start window is a flat colour and cannot animate, so this view *is*
 * the launch animation. It has no fixed length: the curtain lifts the moment the
 * page is actually readable. That is right for a slow start — the gesture plays
 * through and the loop takes over — but it is wrong for a fast one, where the
 * page can be ready before the mark has finished drawing itself. Lifting the
 * curtain mid-stroke leaves the user with half a logo, which reads as a glitch
 * rather than an introduction. 580 ms of drawing plus 180 ms of face fade-in is
 * the first instant the mark is whole; leaving it on screen for 200 ms after
 * that is what makes it a logo rather than a frame that happened to be caught.
 *
 * Anything longer than this would be the animation delaying the App, which is
 * the opposite of the point.
 */
const SPLASH_FLOOR_MS: number = 960;

/**
 * How long a start has to be stuck before the escape hatches appear.
 *
 * 连接设置 and 查看日志 exist for a start that never arrives. Showing them during
 * a normal one-second launch puts two buttons in front of someone who is only
 * waiting, and makes a healthy start look like it needs intervention. A failure
 * is different and shows them at once — there is nothing left to wait for.
 */
const SPLASH_SLOW_MS: number = 4000;

/** Bytes of client.log the panel holds. The recorder rotates at 8 MiB. */
const LOG_TAIL_BYTES: number = 64 * 1024;
/** Records rendered at once; older ones stay in the file. */
const LOG_VISIBLE_RECORDS: number = 200;

/**
 * How many one-second polls pass between full diagnostic snapshots while the
 * diagnostics panel is closed.
 *
 * The five snapshots behind it are synchronous NAPI calls, and each result is a
 * state write that invalidates the page. None of them is displayed anywhere
 * except that panel, so refreshing them every second while it is shut is pure
 * cost on the UI thread — measured as jank on a share that is otherwise fine.
 * The verdict itself is recomputed every tick, so the status strip stays live.
 */
const DIAGNOSTIC_DETAIL_TICKS: number = 5;

/**
 * The system chooser can refuse for reasons that clear on their own (the capture
 * hadn't reached STARTED yet, or a previous chooser was still closing). Retrying
 * a bounded number of times is what turns "tapping share does nothing" into the
 * picker appearing a moment later; retrying forever would stack requests.
 */
const PICKER_MAX_ATTEMPTS: number = 6;
/** Picker polls between two presentation attempts. 200 ms x 6 = 1.2 s. */
const PICKER_RETRY_POLLS: number = 3;
/**
 * Period of the chooser pump.
 *
 * The pump exists only between START_VIDEO and STOP. It used to run for the life
 * of the page: five cross-language calls a second, forever, to ask whether a
 * chooser was waiting — a question whose answer is "no" for every second the app
 * is not sharing its screen. Arming it from the event that starts a share keeps
 * the responsiveness where it belongs and costs nothing the rest of the time.
 */
const PICKER_POLL_MS: number = 200;

/**
 * Cap for the one-line status strip. The native diagnostics are already bounded
 * (320 bytes); this is the UI budget, chosen so the line stays readable next to
 * the action buttons on a phone. Everything beyond it is in the settings panel.
 */
const DIAG_MAX_CHARS: number = 220;


/**
 * Attaches the system material to the Toggle used as a panel carrier.
 *
 * An AttributeModifier rather than a plain chain call for one reason: the
 * material has to be the *last* thing applied to the node. Anything set on the
 * component after `systemMaterial` — a background, a border — replaces it, and
 * a modifier runs after the whole chain.
 *
 * When no material is available this sets a frosted backdrop instead, which is
 * the same visual weight the panels had before the material existed.
 *
 * The modifier is rebuilt whenever the palette object changes identity — one
 * new instance per scheme switch, not per frame. `Material` captures its tint
 * and glow at construction, so a modifier holding a material built for the other
 * scheme would keep painting the old colours; rebuilding is what makes a
 * day/night switch reach the material itself. The build cost is three small
 * objects, and it happens once per theme change.
 */
class PiikMaterialModifier implements AttributeModifier<ToggleAttribute> {
  private readonly radius: number;
  private readonly tint: string;
  private readonly glow: string;
  /** Blur strength for the frosted fallback; a panel can afford more than a dock. */
  private readonly blur: BlurStyle;
  private material: uiMaterial.Material | null = null;
  /** Which palette the cached material was built for. */
  private builtFor: string = '';

  constructor(radius: number, tint: string, glow: string, blur: BlurStyle) {
    this.radius = radius;
    this.tint = tint;
    this.glow = glow;
    this.blur = blur;
  }

  applyNormalAttribute(instance: ToggleAttribute): void {
    // Rebuilt lazily rather than in the constructor so the object stays cheap to
    // create during layout, which is where modifiers are instantiated.
    if (this.material === null || this.builtFor !== this.tint + this.glow) {
      this.material = immersiveMaterial(this.tint, true, this.glow);
      this.builtFor = this.tint + this.glow;
    }
    if (this.material !== null) {
      instance.systemMaterial(this.material);
      return;
    }
    // Frosted fallback. A blur needs something behind it to sample, and the
    // panels sit over the room, so this still reads as glass.
    instance.backgroundBlurStyle(this.blur, {
      colorMode: ThemeColorMode.SYSTEM,
      adaptiveColor: AdaptiveColor.DEFAULT
    });
    instance.backgroundColor(this.tint);
  }
}

/**
 * The Piik client is its own Web UI. This page hosts ArkWeb and forwards the
 * runtime's lifecycle events; the room, invitations and the media pipeline all
 * live in the Go runtime behind libpiikhost.so.
 *
 * The App is the primary surface: it starts the runtime, connects on its own and
 * keeps the session in ArkWeb. The browser is only opened when a link cannot be
 * rendered here.
 */
@Entry
@Component
struct Index {
  @State status: string = '正在启动流沙Piik…';
  @State failed: boolean = false;
  @State entryUrl: string = '';
  // One short line of native state, kept visible while the port is being proven
  // on real hardware: capture failures cost a reinstall to reproduce, so the
  // reason has to be readable on screen instead of only in a log file.
  @State diagnostic: string = '';
  /**
   * Capture diagnostics, read from the native module by the same one-second poll.
   *
   * The status strip is one line, so the details live here and the strip only
   * carries the conclusion. All five come from appended native exports rather
   * than new events: the event numbering is a cross-language contract.
   */
  @State attemptLog: string = '';
  @State dropStats: string = '';
  @State displayInfo: string = '';
  @State consentInfo: string = '';
  @State micDiag: string = '';
  /** The single conclusion shown in the strip: failure triple / cancelled / silent / live. */
  @State captureVerdict: string = '';
  /**
   * The full `state=… port=… mic=…` line, kept for the diagnostics page.
   *
   * The dock shows a short human summary now; this is the raw reading a bug
   * report needs, and it is produced in the same pass so nothing is recomputed.
   */
  @State diagnosticRaw: string = '';
  @State microphoneGranted: boolean = false;
  @State cameraGranted: boolean = false;
  @State lanAddress: string = '';
  /**
   * The site the runtime actually connected to, read back from the runtime.
   *
   * Empty once a fallback has run, so it describes the live connection and not
   * the user's choice. Use configuredSite for anything that asks "where should
   * the App go".
   */
  @State siteName: string = '';
  /**
   * The destination the user chose, which a fallback does not change.
   *
   * The two are separate because a fallback is a recovery, not a preference
   * change: after one, "重新连接" has to head back to the site instead of
   * pinning the App to the local room for good.
   */
  @State configuredSite: string = '';
  /**
   * One line explaining an automatic fallback, cleared on the next good load.
   *
   * Silence would be worse than the fallback itself: the user would see a room
   * appear that they did not ask for and no reason why.
   */
  @State fallbackNotice: string = '';
  @State logOpen: boolean = false;
  @State settingsOpen: boolean = false;
  @State siteInput: string = '';
  @State siteError: string = '';
  @State logRecords: PiikLogRecord[] = [];
  @State logPath: string = '';
  @State logError: string = '';
  @State logSize: number = 0;
  /**
   * Filter state. The panel is the only way to read this log on a device with no
   * attached host, so it has to behave like a log viewer rather than a wall of
   * text: level filter, free-text search, and a paused live tail are the three
   * things that make a long run readable.
   */
  @State logLevel: string = 'all';
  @State logQuery: string = '';
  /**
   * The filtered view, materialised once per change instead of once per read.
   *
   * ForEach evaluates its data source expression on every build pass, and the
   * filter is a full scan of every record with a case-folded substring search.
   * Deriving it inline therefore repeated that work for the whole list on each
   * frame that touched any log state — including every keystroke in the search
   * box. Holding the result in state means the scan runs when the input changes
   * and the renderer only walks an array that already exists.
   */
  @State logVisible: PiikLogRecord[] = [];
  @State logPaused: boolean = false;
  @State logExpanded: boolean = false;
  /**
   * Row density: "compact" fits more history on a phone, "readable" enlarges the
   * type for reading an error off the screen. This is the log's legibility knob —
   * the panel is read at arm's length, not on a desktop monitor.
   */
  @State logDensity: string = 'compact';
  // Functional self-check: the App is the only place these can be observed on a
  // device that cannot be attached to a debugger.
  @State checkOpen: boolean = false;
  @State checkRunning: boolean = false;
  @State checkAt: string = '';
  @State checkItems: PiikCheckItem[] = [];
  @State checkSummary: string = '';
  // A page that fails to load shows as a blank ArkWeb surface, which is
  // indistinguishable from a hung runtime. Recording the cause makes the failure
  // actionable instead of looking like a freeze.
  @State webError: string = '';
  @State webLoaded: boolean = false;
  /**
   * Whether the launch animation has had its guaranteed moment yet.
   *
   * The page can be ready before the mark finishes drawing; this is the floor
   * that keeps the curtain from lifting on a half-drawn logo. See
   * SPLASH_FLOOR_MS for why the number is what it is.
   */
  @State splashFloorPassed: boolean = false;
  /** True once a start has dragged on long enough to need the escape hatches. */
  @State splashSlow: boolean = false;
  /**
   * What the injected probe saw inside the page, shown in the settings panel.
   *
   * Sharing starts only if the page believes it is App-hosted, its
   * getDisplayMedia is gone, and it can reach the control port. Each of those
   * fails silently in the UI, so the phone reports them as its own "nothing
   * happened". These two lines are the difference between guessing and knowing
   * on a device that cannot be attached to a debugger.
   */
  @State webProbeFlags: string = '';
  @State webProbePorts: string = '';
  /**
   * The URL the *Web component* was created with. It is separate from entryUrl
   * on purpose: ArkWeb loads `src` only when the component is created, so a new
   * destination has to reach it either by re-creating the component (webSrc
   * cleared, then set) or through loadUrl on the live controller.
   */
  @State webSrc: string = '';
  private pickerAttempts: number = 0;
  private pickerPolls: number = 0;
  /**
   * True once the automatic path used every attempt without the platform
   * accepting one. It only changes the wording of the status strip: refusing to
   * retry automatically must not hide the fact that the chooser never opened.
   */
  @State pickerExhausted: boolean = false;

  // Set once the platform accepted a chooser for the current share. Presenting
  // again while that first chooser is still on screen restarts the picker
  // ability and closes the window the user is reading — from the outside that
  // looks like "the chooser never appears", and on this device it is the
  // difference between the list showing and not showing. Only an explicit
  // refusal (rc != 0) is retried, and a manual tap always clears this so the
  // user can ask again deliberately.
  private pickerPresented: boolean = false;
  /**
   * True once a failed site has already been retried as the device-owned room.
   *
   * Reset when the user picks a destination by hand, not inside restartRuntime:
   * the fallback restarts the runtime itself, so clearing it there would let a
   * single unreachable site retry forever.
   */
  private siteFallbackDone: boolean = false;
  /** Result of the most recent manual chooser request, shown in the settings panel. */
  @State pickerHint: string = '';
  /**
   * True while the long-running task is held, i.e. the system has been told this
   * app must keep capturing in the background. Requesting it twice is an error,
   * so the flag guards the call rather than trusting the request to be idempotent.
   */
  private backgroundTaskActive: boolean = false;
  /**
   * True once the microphone was refused. requestPermissionsFromUser answers -1
   * from then on without showing a dialog, so the page has to offer the settings
   * route instead of silently retrying a call that can never succeed.
   */
  @State permissionsBlocked: boolean = false;
  /** Result of the most recent permission-settings attempt. */
  @State permissionHint: string = '';
  private controller: webview.WebviewController = new webview.WebviewController();
  /**
   * The log list scrolls to its own end. Records are appended oldest-first, so
   * without this the panel opens on the oldest of the 200 buffered lines and the
   * record the user is looking for — the one that just happened — is off screen
   * below. It follows only while the view is already at the bottom, so reading
   * history is not interrupted by the live tail.
   */
  private logScroller: Scroller = new Scroller();
  @State logAtBottom: boolean = true;
  private diagnosticTimer: number = -1;
  /** Polls since the last full snapshot; see DIAGNOSTIC_DETAIL_TICKS. */
  private diagnosticTicks: number = 0;
  // The chooser has to appear within a heartbeat of the tap, not up to a second
  // later, so it gets a faster timer than the status strip.
  private pickerTimer: number = -1;
  private logTimer: number = -1;
  // One-shot timers, not intervals: each fires once and clears its own handle,
  // so a start that finishes quickly never pays for them again.
  private splashFloorTimer: number = -1;
  private splashSlowTimer: number = -1;
  // Bottom safe-area inset in vp, measured once the window is laid out. Applying
  // it to the page padding is what removes the black strip the user reported:
  // the content was drawn under the navigation bar and the uncovered band showed
  // the window background instead of the UI.
  @State bottomInset: number = 0;
  @State topInset: number = 0;
  /** Window width in vp, measured once laid out; 0 until then. */
  @State windowWidth: number = 0;
  /** Window height in vp, measured once laid out; 0 until then. */
  @State windowHeight: number = 0;
  /** Detaches the window-size subscription; see watchWindowSize. */
  private resizeOff?: () => void;

  /**
   * Whether the bottom bar is currently out of the way.
   *
   * Hidden while the page scrolls and while a panel is open, restored on its own
   * once the page settles. Kept as one flag rather than two so the two reasons
   * cannot disagree — a bar hidden by a panel and then un-hidden by a scroll
   * settle is the bug this prevents.
   */
  @State stripHidden: boolean = false;
  /** Restore timer; restarted by every scroll report, cleared on a panel. */
  private stripTimer: number = -1;
  /**
   * The settings sheet's page stack.
   *
   * A stack, not a single current-page string, because the pages are not leaves:
   * 关于 is reached from the index *and* from the version line, and a back
   * gesture has to return to whatever opened it. The array holds only the pages
   * above the index, so an empty stack is the index itself — which keeps "how
   * deep am I" and "which page is showing" from disagreeing.
   *
   * Kept as strings rather than class instances so a page can be added by
   * appending one branch in SheetPageHost and one title in sheetTitle().
   */
  @State routeStack: string[] = [];
  /** Donation channel on the donate page: 'wechat' | 'alipay'. */
  @State donateChannel: string = 'wechat';
  /**
   * The installed version, read from the bundle.
   *
   * Read rather than hard-coded: a literal in the source is one bump away from
   * lying, and the number is only ever displayed as a support detail.
   */
  @State appVersion: string = '';

  // ---------------------------------------------------------------------------
  // Live throughput. See refreshRate() for why the numbers are split in two.
  // ---------------------------------------------------------------------------
  /** Whether the reading is shown at all; persisted in PiikSettings. */
  @State showRate: boolean = true;
  /** Encoder output over the last sampling window, kbit/s. */
  @State rateKbps: number = 0;
  /** Tenths of a frame per second, so 29.97 survives as an integer. */
  @State rateFpsX10: number = 0;
  /**
   * Whether anything is being encoded.
   *
   * Kept apart from the rate so a stopped share reads "未共享" instead of
   * "0.0 Mbps": the second looks like a broken link, the first is a fact.
   */
  @State rateActive: boolean = false;
  // Detail below is only written while a panel that shows it is open: each write
  // re-renders this page, and none of these numbers is visible from the dock.
  @State rateBytes: number = 0;
  @State rateElapsedMs: number = 0;
  @State rateDropped: number = 0;
  @State rateSrcW: number = 0;
  @State rateSrcH: number = 0;
  @State rateEncW: number = 0;
  @State rateEncH: number = 0;
  /** Available outgoing bandwidth reported by the page, kbit/s; 0 = unknown. */
  @State linkBweKbps: number = 0;
  @State linkRttMs: number = 0;
  @State linkLossPct: number = 0;
  /** When the last page-side report arrived; 0 = never. */
  private linkStatsAtMs: number = 0;
  /**
   * The runtime state as of the last tick: 0 idle, 1 starting, 2 running, 3 failed.
   *
   * Cached because the status dot needs it during layout and asking the runtime
   * from `build()` is a synchronous cross-language call on every re-render.
   */
  @State linkState: number = 0;

  // ---------------------------------------------------------------------------
  // Appearance. See piik/PiikPalette.
  // ---------------------------------------------------------------------------
  /**
   * The palette every surface paints with, provided to the whole subtree.
   *
   * A `@Provide` rather than a parameter because the components that need it
   * are leaves: a pill button, a settings row, a diagnostic row. Threading a
   * palette through each of them would put the colour scheme in every call
   * signature for no benefit, and the value is a shared immutable object, so
   * switching schemes is one assignment.
   */
  @Provide('piikPalette') pal: PiikPalette = DARK_PALETTE;
  /**
   * Which scheme is painting, as opposed to which mode the user chose.
   *
   * Kept separate from the mode because "system" is not a scheme: the strip's
   * colour, the window background and the Web view all need a concrete light or
   * dark answer, and they have to agree.
   */
  @State scheme: PiikScheme = PiikScheme.DARK;
  /** 'system' | 'light' | 'dark'; persisted in PiikSettings. */
  @State themeMode: string = PiikSettings.DEFAULT_THEME_MODE;
  /** The system's own scheme, refreshed on every configuration change. */
  @State systemDark: boolean = true;

  aboutToAppear(): void {
    // Appearance first, before anything paints: a palette applied after the
    // first frame is a visible flash of the wrong scheme.
    this.applyAppearance(true);
    // The system hands colour changes to the ability, not to the page. The
    // callback is dropped on detach so a destroyed page is never painted.
    setSchemeListener((dark: boolean): void => {
      this.onSystemSchemeChanged(dark);
    });
    PiikBridge.subscribe((kind: number, payload: string): void => {
      this.onPiikEvent(kind, payload);
    });
    // MICROPHONE and CAMERA are user_grant permissions: declaring them in
    // module.json5 is not enough, and getUserMedia / OH_AudioCapturer fail
    // silently without them.
    //
    // They are deliberately NOT requested here. AppGallery rejects an app that
    // raises a permission dialog before the user has seen the privacy consent
    // pop-up: the order has to be privacy first, permission later, and only
    // when the permission is actually about to be used. Asking on launch also
    // reads as grabbing camera and microphone access with no context, which is
    // its own review finding even when consent exists.
    //
    // The request now happens the first time a share is started — see
    // ensureMediaPermissions(), called from the share action and from the
    // settings panel's explicit "申请麦克风权限" button. Nothing in the capture
    // path is reached before that, so deferring costs nothing.
    // Private Network Access makes ArkWeb preflight every request an https page
    // sends to a loopback address, and honour the answer before the request
    // leaves. The control server does answer the preflight
    // (internal/app/loopback/server.go, allowPrivateNetwork), but that leaves
    // sharing dependent on a handshake the App cannot verify from here — and a
    // rejected preflight is not a degradation, it is total: discovery finds no
    // control port, so the picker offers no native source and the tap reads as
    // dead. Switching the check off removes the dependency instead of relying
    // on both sides of it staying in step.
    try {
      webview.WebviewController.enablePrivateNetworkAccess(false);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'private network access check stays enabled: %{public}s',
        (error as BusinessError).message);
    }
    const context = this.abilityContext();
    // A site the user saved earlier is what the App connects to on its own. With
    // none saved, PiikSettings answers with the public site so out-of-network
    // sharing works out of the box; an unreachable site falls back to the
    // device-owned room once the page load fails.
    const site: string = PiikSettings.readSite(context);
    this.configuredSite = site;
    this.siteFallbackDone = false;
    const roomMode: string = PiikSettings.readRoomMode(context);
    // Read once, before the first tick: a fresh install shows the reading, and a
    // user who turned it off does not pay for a native read they cannot see.
    this.showRate = PiikSettings.readShowRate(context);
    // Warm the path to the site before the URL that needs it exists.
    //
    // The cold-start profile put 1715ms of a 2766ms launch inside the Web
    // first paint, while the native side reported READY after 45ms. The gap is
    // the network: DNS, TCP and TLS to an origin the App cannot name until the
    // runtime answers, so the handshake cannot start any earlier than READY by
    // default. But the origin *is* known here without asking the runtime — it
    // is the site in settings, the same value handed to PiikBridge.start() two
    // lines down.
    //
    // preresolve + preconnect from here, so the handshake overlaps the runtime
    // boot instead of following it. Only a real remote site is worth it: a
    // loopback room has no DNS to resolve and no TLS to negotiate, and passing
    // its URL would just burn a syscall. The result is ignored on purpose —
    // an unreachable site fails at load time with the fallback it already has,
    // and failing to *warm* is never a reason to fail startup.
    this.prewarmSite(site);
    // Both directories are inside the HAP sandbox and are what the desktop App
    // calls its data and cache directories.
    const result: number = PiikBridge.start({
      dataDirectory: context.filesDir,
      temporaryDirectory: context.cacheDir,
      site: site,
      roomMode: roomMode
    });
    if (result !== 0) {
      this.failed = true;
      this.status = '流沙Piik未能接受启动配置。';
      hilog.error(DOMAIN, TAG, 'start rejected rc=%{public}d', result);
    }
    hilog.info(DOMAIN, TAG, 'start requested site=%{public}s mode=%{public}s',
      site === '' ? '(local room)' : site, roomMode);
    this.diagnosticTimer = setInterval((): void => {
      this.refreshDiagnostic();
    }, 1000);
    // The chooser pump is armed by START_VIDEO and disarmed by STOP, not
    // started here: see PICKER_POLL_MS.
    this.logTimer = setInterval((): void => {
      // Honouring the pause is what makes it a pause: a frozen tail that keeps
      // scrolling under the user is unusable for reading an error.
      if (this.logOpen && !this.logPaused) {
        this.refreshLog();
      }
    }, 1500);
    // Both start now, at the same instant the mark's own clock starts, so the
    // floor is measured from the first frame rather than from whenever the page
    // happens to be ready.
    this.splashFloorTimer = setTimeout((): void => {
      this.splashFloorTimer = -1;
      this.splashFloorPassed = true;
    }, SPLASH_FLOOR_MS);
    this.splashSlowTimer = setTimeout((): void => {
      this.splashSlowTimer = -1;
      this.splashSlow = true;
    }, SPLASH_SLOW_MS);
    this.refreshDiagnostic();
    // Measured before the first READY so the loading screen already accounts for
    // the navigation bar instead of showing a black band under it.
    this.measureInsets();
    this.watchWindowSize();
    this.readAppVersion();
  }

  /**
   * Keeps the measured window size current.
   *
   * Measuring once is only correct until the user rotates the device, drags the
   * PC window, or enters split screen — and those are exactly the cases where a
   * panel sized from a stale height overflows the window or stops short of the
   * bottom. The subscription is deliberately indirect: it re-runs the same
   * measurement instead of trusting the callback's own numbers, because the
   * callback reports pixels while the layout works in vp.
   */
  private watchWindowSize(): void {
    try {
      const mainWindow = window.getLastWindow(this.abilityContext());
      mainWindow.then((created: window.Window): void => {
        this.resizeOff?.();
        this.resizeOff = (): void => {
          created.off('windowSizeChange');
        };
        created.on('windowSizeChange', (): void => {
          this.measureInsets();
        });
      }).catch((error: Object): void => {
        hilog.warn(DOMAIN, TAG, 'window size watch unavailable: %{public}s', String(error));
      });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'window size watch unavailable: %{public}s', String(error));
    }
  }

  /**
   * Reads the installed version for the sheet's footer.
   *
   * Best effort on purpose: a bundle query that fails must not keep the sheet
   * from opening, and an empty string simply hides the line.
   */
  private readAppVersion(): void {
    try {
      const info = bundleManager.getBundleInfoForSelfSync(
        bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
      const name: string = info.versionName;
      if (name !== '') {
        this.appVersion = name;
      }
    } catch (error) {
      hilog.debug(DOMAIN, TAG, 'bundle version unavailable: %{public}s', String(error));
    }
  }

  aboutToDisappear(): void {
    // The ability outlives the page, so its listener has to be released here or
    // a configuration change after teardown would call into a dead component.
    setSchemeListener(null);
    if (this.diagnosticTimer !== -1) {
      clearInterval(this.diagnosticTimer);
      this.diagnosticTimer = -1;
    }
    this.clearStripTimer();
    if (this.pickerTimer !== -1) {
      clearInterval(this.pickerTimer);
      this.pickerTimer = -1;
    }
    if (this.logTimer !== -1) {
      clearInterval(this.logTimer);
      this.logTimer = -1;
    }
    if (this.splashFloorTimer !== -1) {
      clearTimeout(this.splashFloorTimer);
      this.splashFloorTimer = -1;
    }
    if (this.splashSlowTimer !== -1) {
      clearTimeout(this.splashSlowTimer);
      this.splashSlowTimer = -1;
    }
    // The window-size subscription outlives the page if it is not detached: the
    // callback closes over `this`, so a rotation after leaving would re-enter a
    // destroyed component and rewrite its @State.
    this.resizeOff?.();
    this.resizeOff = undefined;
    // The task is released with the page: keeping it after the runtime is closed
    // would leave a permanent "recording" notice for an app that captures
    // nothing. The context is read before close() so it is still valid.
    this.stopBackgroundTask();
    PiikBridge.close();
  }

  /**
   * The ability context for files, preferences, permissions and link opening.
   *
   * `getContext(this)` is deprecated; the UIContext accessor is the supported
   * route on the current SDK and returns the same ability context.
   */
  private abilityContext(): common.UIAbilityContext {
    return this.getUIContext().getHostContext() as common.UIAbilityContext;
  }

  /**
   * Asks the system to keep this process alive while a share is running.
   *
   * Screen sharing is only meaningful when the app that is being shared has
   * focus, so Piik is in the background for essentially the whole session. A
   * backgrounded process is suspended by the system, the recorder stops with it,
   * and the viewers keep the last frame — which is indistinguishable from "it
   * never captured anything". module.json5 declares `backgroundModes` and the
   * KEEP_BACKGROUND_RUNNING permission for this call; without both, it fails
   * with 9800002/9800005 and the share dies the moment the user switches away.
   *
   * The context must be a UIAbilityContext; a page context is rejected.
   */
  private async startBackgroundTask(): Promise<void> {
    if (this.backgroundTaskActive) {
      return;
    }
    try {
      const context = this.abilityContext();
      const info: wantAgent.WantAgentInfo = {
        wants: [{
          bundleName: context.abilityInfo.bundleName,
          abilityName: context.abilityInfo.name
        }],
        actionType: wantAgent.OperationType.START_ABILITY,
        requestCode: 0,
        actionFlags: [wantAgent.WantAgentFlags.UPDATE_PRESENT_FLAG]
      };
      const agent = await wantAgent.getWantAgent(info);
      // AUDIO_RECORDING is the mode the AVScreenCapture guide pairs with the
      // capture session, because capture may open the microphone source too.
      await backgroundTaskManager.startBackgroundRunning(context,
        backgroundTaskManager.BackgroundMode.AUDIO_RECORDING, agent);
      this.backgroundTaskActive = true;
      hilog.info(DOMAIN, TAG, 'long-running task started');
    } catch (error) {
      const err = error as BusinessError;
      hilog.error(DOMAIN, TAG, 'long-running task failed code=%{public}d msg=%{public}s',
        err.code, err.message);
    }
  }

  /** Releases the long-running task so the app can be suspended normally again. */
  private async stopBackgroundTask(): Promise<void> {
    if (!this.backgroundTaskActive) {
      return;
    }
    this.backgroundTaskActive = false;
    try {
      await backgroundTaskManager.stopBackgroundRunning(this.abilityContext());
      hilog.info(DOMAIN, TAG, 'long-running task stopped');
    } catch (error) {
      const err = error as BusinessError;
      hilog.error(DOMAIN, TAG, 'stop long-running task failed code=%{public}d', err.code);
    }
  }

  /**
   * Applies a grant-result list that is parallel to the requested permission
   * array. 0 means granted and -1 means denied, and the -1 case is sticky: once
   * the user has refused, requestPermissionsFromUser keeps answering -1 without
   * showing anything, so a denial has to be remembered and retried through the
   * settings dialog instead.
   */
  private applyPermissionResults(results: number[]): void {
    this.microphoneGranted = results.length > 0 && results[0] === 0;
    this.cameraGranted = results.length > 1 && results[1] === 0;
    hilog.info(DOMAIN, TAG, 'permissions mic=%{public}s camera=%{public}s raw=%{public}s',
      String(this.microphoneGranted), String(this.cameraGranted), JSON.stringify(results));
  }

  /**
   * Whether the privacy consent pop-up has been answered. Everything that
   * touches user data or a user_grant permission waits on this.
   *
   * Kept in memory rather than persisted: the authoritative record is the one
   * AppGallery keeps (privacyManager.getAppPrivacyResult), and re-reading it on
   * every launch is cheaper than risking a stale local copy that says "agreed"
   * after the user revoked consent in system settings.
   */
  @State private privacySettled: boolean = false;

  /**
   * Runs the privacy gate, then the media permission request, in that order.
   *
   * This is the only entry point allowed to raise the microphone/camera dialog.
   * AppGallery rejects the reverse order, so the gate is enforced here instead
   * of at each call site: a call site that forgets leaves the permission
   * ungranted rather than the app non-compliant.
   */
  private async ensureMediaPermissions(): Promise<void> {
    if (!(await this.ensurePrivacyConsent())) {
      hilog.info(DOMAIN, TAG, 'privacy consent not given, media permissions withheld');
      this.permissionHint = '需要先同意隐私政策';
      return;
    }
    await this.requestMediaPermissions();
  }

  /**
   * Shows the standardised AppGallery privacy pop-up if consent is still
   * missing, and answers whether it is now in place.
   *
   * privacyManager throws 1006700003 when the app has no hosted privacy
   * statement configured. That is expected during local development and for a
   * debug build that is not associated with a published privacy statement, so
   * it is treated as "no gate to enforce" rather than as a failure — otherwise
   * a developer build could never reach the permission dialog at all. A
   * release build attached to a hosted statement will not hit that branch.
   */
  private async ensurePrivacyConsent(): Promise<boolean> {
    if (this.privacySettled) {
      return true;
    }
    try {
      const results = privacyManager.getAppPrivacyResult();
      const agreed = results.some((item: privacyManager.AppPrivacyResult): boolean =>
        item.type === privacyManager.AppPrivacyType.PRIVACY_AGREEMENT &&
          item.result === privacyManager.AppPrivacyResultType.FULL_MODE_AGREED);
      if (agreed) {
        this.privacySettled = true;
        return true;
      }
      const outcome = await privacyManager.requestAppPrivacyConsent(this.abilityContext());
      const accepted = outcome.results.some((item: privacyManager.AppPrivacyResult): boolean =>
        item.type === privacyManager.AppPrivacyType.PRIVACY_AGREEMENT &&
          item.result === privacyManager.AppPrivacyResultType.FULL_MODE_AGREED);
      this.privacySettled = accepted;
      return accepted;
    } catch (error) {
      const err = error as BusinessError;
      if (err.code === 1006700003) {
        // No hosted privacy statement on this build; nothing to gate on.
        hilog.info(DOMAIN, TAG, 'privacy manager not configured, gate skipped');
        this.privacySettled = true;
        return true;
      }
      hilog.warn(DOMAIN, TAG, 'privacy gate unavailable code=%{public}d', err.code);
      return false;
    }
  }

  private async requestMediaPermissions(): Promise<void> {
    const context = this.abilityContext();
    try {
      const manager = abilityAccessCtrl.createAtManager();
      const permissions: Permissions[] = ['ohos.permission.MICROPHONE', 'ohos.permission.CAMERA'];
      const outcome = await manager.requestPermissionsFromUser(context, permissions);
      // requestPermissionsFromUser answers in request order and uses -1 for a
      // permission that is not declared at all.
      this.applyPermissionResults(outcome.authResults);
      // A denial here is permanent for this API: asking again shows no dialog.
      // Recording it is what lets the settings panel offer the only remaining
      // route, which is the permission settings dialog.
      this.permissionsBlocked = !this.microphoneGranted;
    } catch (error) {
      hilog.error(DOMAIN, TAG, 'permission request failed: %{public}s', String(error));
      this.permissionsBlocked = true;
    }
  }

  /**
   * Re-opens the permission dialog for a permission the user already refused.
   *
   * This is the only way back: requestPermissionsFromUser reports -1 forever
   * after a refusal without displaying anything, so a share could keep failing
   * with no way for the user to fix it from inside the app.
   */
  private async openPermissionSettings(): Promise<void> {
    try {
      const manager = abilityAccessCtrl.createAtManager();
      const permissions: Permissions[] = ['ohos.permission.MICROPHONE', 'ohos.permission.CAMERA'];
      const results: number[] = await manager.requestPermissionOnSetting(this.abilityContext(), permissions);
      this.applyPermissionResults(results);
      this.permissionsBlocked = !this.microphoneGranted;
      this.permissionHint = this.microphoneGranted ? '麦克风已授权' : '麦克风仍未授权';
    } catch (error) {
      const err = error as BusinessError;
      hilog.error(DOMAIN, TAG, 'permission settings failed code=%{public}d', err.code);
      this.permissionHint = `无法打开权限设置 code=${err.code}`;
    }
  }

  /**
   * Arms the chooser pump. Idempotent: START_VIDEO can arrive for a stream that
   * replaces another one while the pump is still running from the first.
   */
  private startPickerPump(): void {
    if (this.pickerTimer !== -1) {
      return;
    }
    this.pickerTimer = setInterval((): void => {
      this.presentPendingPicker();
    }, PICKER_POLL_MS);
  }

  /** Disarms it. Called when the stream ends, so no timer outlives the share. */
  private stopPickerPump(): void {
    if (this.pickerTimer !== -1) {
      clearInterval(this.pickerTimer);
      this.pickerTimer = -1;
    }
  }

  private presentPendingPicker(): void {
    // The native side can only publish *that* a chooser is wanted; presenting it
    // is this thread's job. Doing it here (rather than in the recorder callback)
    // is what makes the chooser actually appear: the callback thread's request
    // is dropped without an error.
    if (!PiikBridge.pickerPending()) {
      // Nothing is waiting: either no share is running, or this share's request
      // was already answered. Reset every counter so the next share starts with
      // a full budget — pickerExhausted is included deliberately. It used to
      // survive here, so once the ceiling was hit the panel kept claiming the
      // platform does not support the chooser and every later share skipped the
      // retry entirely, which reads exactly like "the picker never appears".
      this.pickerAttempts = 0;
      this.pickerPolls = 0;
      this.pickerPresented = false;
      if (this.pickerExhausted) {
        this.pickerExhausted = false;
      }
      return;
    }
    // The platform only accepts a chooser once capture reached STARTED, and this
    // poll can run one tick before that. Waiting a few ticks is a retry; firing
    // every tick would stack requests on a refused one.
    if (this.pickerPolls < PICKER_RETRY_POLLS) {
      this.pickerPolls++;
      return;
    }
    // An accepted request is waited out, not repeated. The chooser takes about a
    // second to build, and a second request in that window tears it down; the
    // selection callback is what ends the wait, not this poll.
    if (this.pickerPresented) {
      return;
    }
    if (this.pickerAttempts >= PICKER_MAX_ATTEMPTS) {
      // Stop asking, but leave a readable reason: PICKER_MAX_ATTEMPTS being
      // reached with capture running means the platform refuses to show a
      // chooser at all, which the status strip must say instead of looking
      // like the user simply did not pick anything.
      this.pickerExhausted = true;
      return;
    }
    this.pickerAttempts++;
    this.pickerPolls = 0;
    const presented: number = PiikBridge.presentPicker();
    hilog.info(DOMAIN, TAG, 'picker presented rc=%{public}d attempt=%{public}d',
      presented, this.pickerAttempts);
    if (presented !== 0) {
      // Keep polling: a refusal right after STARTED is common and clears on its
      // own. The native side deliberately keeps wantPicker set on a retryable
      // refusal, which is what lets this loop continue at all.
      hilog.warn(DOMAIN, TAG, 'picker refused rc=%{public}d, will retry', presented);
    } else {
      this.pickerExhausted = false;
      this.pickerPresented = true;
    }
  }

  /**
   * Asks for the system chooser on demand.
   *
   * The automatic path can only try while a share is starting, and on this
   * platform the first requests are refused because STARTED arrives before the
   * recorder service accepts a chooser. A deliberate tap has to work after
   * that window too, otherwise the only way to retry is to start a new share —
   * which is exactly why "the chooser does nothing" was reported repeatedly.
   */
  private askForPicker(): void {
    const pending: boolean = PiikBridge.pickerPending();
    const presented: number = PiikBridge.presentPicker();
    hilog.info(DOMAIN, TAG, 'picker manual rc=%{public}d pending=%{public}s',
      presented, String(pending));
    if (presented === 0) {
      this.pickerExhausted = false;
      this.pickerPresented = true;
      this.pickerHint = pending ? '已请求系统选择器' : '已请求系统选择器（无等待项，按最近一次共享会话提交）';
    } else {
      this.pickerHint = `系统选择器被拒绝 rc=${presented}`;
    }
    this.refreshDiagnostic();
  }

  /** Reloads the ArkWeb surface that failed to paint. */
  private reloadPage(): void {
    this.webError = '';
    this.webLoaded = false;
    if (this.webSrc === '') {
      return;
    }
    // Clear then restore so the component is rebuilt: `src` is only honoured at
    // creation time, and refresh() on a failed load often keeps the error page.
    const target: string = this.webSrc;
    this.webSrc = '';
    setTimeout((): void => {
      // A fallback may have retired this destination while the timer was
      // pending. Restoring the old URL then would resurrect the site the
      // fallback just abandoned, and the room it loads into no longer exists.
      if (this.siteFallbackDone && this.configuredSite !== '' && this.siteName === '') {
        return;
      }
      this.webSrc = target;
      hilog.info(DOMAIN, TAG, 'page reload requested: %{public}s', target);
    }, 60);
  }

  private runSelfCheck(): void {
    if (this.checkRunning) {
      return;
    }
    this.checkRunning = true;
    this.checkItems = [];
    this.checkSummary = '';
    const started: number = PiikBridge.selfCheck();
    hilog.info(DOMAIN, TAG, 'self check requested started=%{public}d', started);
    // The report is an event; this only clears the spinner if the runtime refused
    // to start the probe set (it still emits a report explaining why).
    if (started === 0) {
      this.checkRunning = false;
      this.checkSummary = '运行时未在运行，无法自检。';
    }
  }

  private refreshDiagnostic(): void {
    // The log length belongs to the same "what is the runtime doing right now"
    // read as the state line: the settings panel and the log header both show
    // it, and neither is open most of the time.
    this.refreshLogMeta();
    this.refreshRate();
    const state: number = PiikBridge.state();
    // Cached for build(): the status dot colours itself from this instead of
    // calling back into the runtime on every re-render. See statusDotColor().
    if (this.linkState !== state) {
      this.linkState = state;
    }
    const capture: string = PiikBridge.lastCaptureError();
    const stats: string = PiikBridge.captureStats();
    this.refreshCaptureDiagnostics(capture, stats);
    // The moment a capture is running is the moment the app must be allowed to
    // keep running in the background. Requesting it here — while the page is
    // still in the foreground — is what makes the request legal: it is refused
    // once the app has already been backgrounded, and by then the recorder is
    // gone. The call itself is guarded, so re-running this tick costs nothing.
    if (stats.indexOf('started') === 0 && !this.backgroundTaskActive) {
      this.startBackgroundTask();
    }
    const port: string = this.entryUrl === '' ? '-' : this.entryUrl.replace('http://127.0.0.1:', '');
    let line: string =
      `state=${state} port=${port} lan=${this.lanAddress === '' ? 'none' : this.lanAddress}` +
      ` mic=${this.microphoneGranted ? 'on' : 'off'} cam=${this.cameraGranted ? 'on' : 'off'}`;
    if (stats !== '') {
      line = `${line} cap=${stats}`;
    }
    if (capture !== '') {
      line = `${line} err=${capture}`;
    }
    if (this.captureVerdict !== '') {
      line = `${line} v=${this.captureVerdict}`;
    }
    const bounded: string = this.clampDiagnostic(this.stripSummary(state, stats));
    const raw: string = this.clampDiagnostic(line);
    // Assigned outside the summary check on purpose: the summary can stay
    // identical while the raw line moves (a port change, a drop tally), and the
    // diagnostics page has to show the current one either way. Both writes are
    // compared first, so an unchanged tick still costs nothing.
    if (raw !== this.diagnosticRaw) {
      this.diagnosticRaw = raw;
    }
    if (bounded !== this.diagnostic) {
      this.diagnostic = bounded;
      if (capture !== '') {
        hilog.error(DOMAIN, TAG, 'capture failed: %{public}s', capture);
      }
    }
  }

  /**
   * Samples the live throughput and updates only what changed.
   *
   * Two cadences on purpose. The dock shows a rate and a frame rate, so those
   * two are refreshed every tick; the byte total, the sizes, the drop count and
   * the link numbers are only readable from a panel, and writing them while no
   * panel is open would re-render a 4000-line page once a second to display
   * nothing. Every assignment is compared first, for the same reason the
   * diagnostic line already is.
   *
   * Nothing here runs when the switch is off — not even the native read.
   */
  private refreshRate(): void {
    // Nothing to show and nothing reading it: the read is skipped rather than
    // discarded, because it is the only part of the tick that can be skipped.
    // A panel overrides the switch — the diagnostics page reports the numbers
    // whether or not the bar advertises them.
    if (!this.showRate && !this.panelVisible()) {
      if (this.rateActive) {
        this.rateActive = false;
      }
      if (this.rateKbps !== 0) {
        this.rateKbps = 0;
      }
      if (this.rateFpsX10 !== 0) {
        this.rateFpsX10 = 0;
      }
      return;
    }
    const snapshot: PiikRateSnapshot | null = PiikBridge.captureRate();
    if (snapshot === null) {
      return;
    }
    if (this.rateActive !== snapshot.active) {
      this.rateActive = snapshot.active;
    }
    const kbps: number = snapshot.active ? snapshot.kbps : 0;
    const fpsX10: number = snapshot.active ? snapshot.fpsX10 : 0;
    if (this.rateKbps !== kbps) {
      this.rateKbps = kbps;
    }
    if (this.rateFpsX10 !== fpsX10) {
      this.rateFpsX10 = fpsX10;
    }
    // The link half is page-reported. A stale report is cleared rather than
    // kept: an available-bandwidth figure from a connection that has since gone
    // away is worse than no figure.
    if (this.linkStatsAtMs > 0 && Date.now() - this.linkStatsAtMs > STATS_STALE_MS) {
      this.linkStatsAtMs = 0;
      if (this.linkBweKbps !== 0) {
        this.linkBweKbps = 0;
      }
      if (this.linkRttMs !== 0) {
        this.linkRttMs = 0;
      }
      if (this.linkLossPct !== 0) {
        this.linkLossPct = 0;
      }
    }
    if (!this.panelVisible()) {
      return;
    }
    if (this.rateBytes !== snapshot.bytes) {
      this.rateBytes = snapshot.bytes;
    }
    if (this.rateElapsedMs !== snapshot.elapsedMs) {
      this.rateElapsedMs = snapshot.elapsedMs;
    }
    if (this.rateDropped !== snapshot.dropped) {
      this.rateDropped = snapshot.dropped;
    }
    if (this.rateSrcW !== snapshot.srcW || this.rateSrcH !== snapshot.srcH) {
      this.rateSrcW = snapshot.srcW;
      this.rateSrcH = snapshot.srcH;
    }
    if (this.rateEncW !== snapshot.encW || this.rateEncH !== snapshot.encH) {
      this.rateEncW = snapshot.encW;
      this.rateEncH = snapshot.encH;
    }
  }

  /** Applies one link report from the injected page script; see STATS_PREFIX. */
  private applyLinkStats(text: string): void {
    try {
      const raw: PiikLinkStats = JSON.parse(text) as PiikLinkStats;
      this.linkStatsAtMs = Date.now();
      const bweKbps: number = Math.round(Math.max(0, raw.bwe) / 1000);
      const rttMs: number = Math.round(Math.max(0, raw.rtt));
      const lossPct: number = Math.round(Math.max(0, Math.min(100, raw.loss)));
      if (this.linkBweKbps !== bweKbps) {
        this.linkBweKbps = bweKbps;
      }
      if (this.linkRttMs !== rttMs) {
        this.linkRttMs = rttMs;
      }
      if (this.linkLossPct !== lossPct) {
        this.linkLossPct = lossPct;
      }
    } catch (error) {
      // A malformed report is dropped: the panel keeps showing the last good
      // one until it goes stale.
      hilog.debug(DOMAIN, TAG, 'link report unreadable: %{public}s', String(error));
    }
  }

  /** "3.4M · 30f" — the dock's compact form, empty when there is nothing to say. */
  private rateBadge(): string {
    if (!this.showRate || !this.rateActive) {
      return '';
    }
    return `↑${(this.rateKbps / 1000).toFixed(1)}M · ${(this.rateFpsX10 / 10).toFixed(0)}f`;
  }

  /** "3.4 Mbps · 30 fps", for the settings card. */
  private rateHeadline(): string {
    if (!this.showRate) {
      return '已关闭';
    }
    if (!this.rateActive) {
      return '未共享';
    }
    return `↑ ${(this.rateKbps / 1000).toFixed(1)} Mbps · ${(this.rateFpsX10 / 10).toFixed(1)} fps`;
  }

  /** "1600×900 → 1600×900": what is being encoded, and at what size. */
  private rateSizeText(): string {
    if (this.rateSrcW < 2 || this.rateEncW < 2) {
      return '—';
    }
    const scaled: boolean = this.rateSrcW !== this.rateEncW || this.rateSrcH !== this.rateEncH;
    return `${this.rateSrcW}×${this.rateSrcH} → ${this.rateEncW}×${this.rateEncH}${scaled ? '（缩放）' : ''}`;
  }

  /** "1.2 GB · 12:34" — cumulative traffic and how long it has been running. */
  private rateTrafficText(): string {
    const megabytes: number = this.rateBytes / (1024 * 1024);
    const size: string = megabytes >= 1024 ? `${(megabytes / 1024).toFixed(2)} GB` : `${megabytes.toFixed(1)} MB`;
    const totalSeconds: number = Math.floor(this.rateElapsedMs / 1000);
    const minutes: number = Math.floor(totalSeconds / 60);
    const seconds: number = totalSeconds % 60;
    const clock: string = `${minutes}:${seconds < 10 ? '0' : ''}${seconds}`;
    return `${size} · ${clock}`;
  }

  /** "可用带宽 8.1 Mbps · RTT 24 ms" or "—" when the page has not reported. */
  private rateLinkText(): string {
    if (this.linkBweKbps <= 0) {
      return '—';
    }
    const loss: string = this.linkLossPct > 0 ? ` · 丢包 ${this.linkLossPct}%` : '';
    return `可用带宽 ${(this.linkBweKbps / 1000).toFixed(1)} Mbps · RTT ${this.linkRttMs} ms${loss}`;
  }

  /**
   * How much of the planned frame rate is getting out, 0..1.
   *
   * A real ratio rather than a fake progress bar: there is no "total" to be a
   * percentage of, so the only honest progress a share has is "the encoder was
   * planned for 30 fps and 28 reached the wire".
   */
  private rateFpsRatio(): number {
    const planned: number = 30;
    const actual: number = this.rateFpsX10 / 10;
    return Math.max(0, Math.min(1, actual / planned));
  }

  /** Share of the estimated link capacity the stream is using, 0..1; 0 if unknown. */
  private rateLinkRatio(): number {
    if (this.linkBweKbps <= 0 || this.rateKbps <= 0) {
      return 0;
    }
    return Math.max(0, Math.min(1, this.rateKbps / this.linkBweKbps));
  }

  /** Persists the throughput switch and applies it at once. */
  private setShowRate(show: boolean): void {
    if (this.showRate === show) {
      return;
    }
    this.showRate = show;
    PiikSettings.writeShowRate(this.abilityContext(), show);
    if (show) {
      this.refreshRate();
    }
  }

  // ---------------------------------------------------------------------------
  // Appearance
  // ---------------------------------------------------------------------------

  /**
   * Recomputes the scheme from the stored mode and the system's own answer, then
   * pushes it to everything that has its own copy of a colour.
   *
   * `first` marks the launch pass, where reading the stored mode is part of the
   * work. Later passes only re-resolve, because the mode itself has not changed.
   *
   * Three surfaces keep their own colour and cannot read the palette: the window
   * background (set by the ability), the system bar glyphs (set per window), and
   * the Web view (which paints from its own CSS). All three are updated here so
   * a scheme change cannot leave one of them behind — that mismatch is what
   * shows up as a black band under a light page, or as dark status-bar glyphs on
   * a dark wall where they disappear.
   */
  private applyAppearance(first: boolean): void {
    if (first) {
      this.themeMode = PiikSettings.readThemeMode(this.abilityContext());
      this.systemDark = this.readSystemDark();
    }
    const scheme: PiikScheme = resolveScheme(this.themeMode as PiikThemeMode, this.systemDark);
    if (this.scheme !== scheme) {
      this.scheme = scheme;
    }
    const next: PiikPalette = scheme === PiikScheme.LIGHT ? LIGHT_PALETTE : DARK_PALETTE;
    // Identity compared, not fields: both palettes are shared singletons, so an
    // unchanged scheme must not replace the object and re-render the subtree.
    if (this.pal !== next) {
      this.pal = next;
    }
    this.syncNativeWindow(next);
    this.syncWebTheme(scheme);
  }

  /**
   * The system's own light/dark answer.
   *
   * Read from the ability's configuration, which is the value the system
   * maintains; there is no separate global query that is cheaper. The context is
   * only reachable once the page is attached, which is why the first call
   * happens from aboutToAppear and not from a field initialiser.
   */
  private readSystemDark(): boolean {
    try {
      const config = this.abilityContext().config;
      // ColorMode is an enum whose numeric values are 0 for dark and 1 for
      // light; comparing the string is the documented form and does not depend
      // on that ordering.
      return config.colorMode === ConfigurationConstant.ColorMode.COLOR_MODE_DARK;
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'system colour mode unreadable: %{public}s', String(error));
      return true;
    }
  }

  /**
   * Repaints the parts of the window the page does not own.
   *
   * The ability sets the initial background, but it cannot know about a scheme
   * the user picks later, so the page takes over. Bar glyph colour is the part
   * that matters: transparent bars inherit the page behind them, so the glyphs
   * have to be light on a dark page and dark on a light one, or they vanish.
   */
  private syncNativeWindow(pal: PiikPalette): void {
    try {
      window.getLastWindow(this.abilityContext()).then((mainWindow: window.Window): void => {
        try {
          mainWindow.setWindowBackgroundColor(pal.WALL);
        } catch (error) {
          hilog.debug(DOMAIN, TAG, 'window background not applied: %{public}s', String(error));
        }
        // 2in1 has no system bars to recolour and the SDK reports the API as
        // unavailable there; the same guard the ability uses.
        if (deviceInfo.deviceType === '2in1') {
          return;
        }
        mainWindow.setWindowSystemBarProperties({
          statusBarColor: '#00000000',
          statusBarContentColor: pal.INK,
          navigationBarColor: '#00000000',
          navigationBarContentColor: pal.INK
        }).catch((error: BusinessError): void => {
          hilog.debug(DOMAIN, TAG, 'system bar colours not applied: %{public}s', error.message);
        });
      }).catch((error: BusinessError): void => {
        hilog.debug(DOMAIN, TAG, 'main window unavailable for theming: %{public}s', error.message);
      });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'window theming failed: %{public}s', String(error));
    }
  }

  /**
   * Tells the page which scheme to paint.
   *
   * The room's palette.css keys off a `data-theme` attribute on `:root` and
   * defaults to its light values, so the page has to be told explicitly — it
   * cannot infer the shell's choice. Runs after load and on every change.
   *
   * A failure here is dropped: the page keeps whatever it has, which is the
   * scheme it last loaded with. That is a cosmetic mismatch at worst, and it
   * must never touch the room's own state.
   */
  private syncWebTheme(scheme: PiikScheme): void {
    if (!this.webLoaded) {
      // The page will get the current value from onPageEnd; running a script
      // against a document that is still loading races its own first paint.
      hilog.info(DOMAIN, TAG, 'web theme deferred: page not ready, want %{public}s',
        webThemeName(scheme));
      return;
    }
    const name: string = webThemeName(scheme);
    // Sets the attribute *and* the persisted key the page's own theme module
    // reads on its next mount. Attribute alone is enough to repaint the current
    // document, because styles.css keys its variables off `html[data-theme]`;
    // the storage write is what keeps a reload from reverting to the system
    // answer, since that module falls back to `prefers-color-scheme` when it has
    // no stored preference.
    //
    // The console line is not decoration: this runs on the far side of a
    // language boundary and a silent no-op here is indistinguishable from a
    // scheme that never changed.
    const script: string =
      `(function(){try{var r=document.documentElement;if(!r){console.info('piik-theme:no-root');return;}` +
      `r.setAttribute('data-theme','${name}');` +
      `r.classList.toggle('dark','${name}'==='dark');` +
      `r.style.colorScheme='${name}';` +
      `try{window.localStorage.setItem('piik:ui-theme','${name}');}catch(e){}` +
      `console.info('piik-theme:${name}:'+(r.getAttribute('data-theme')||'none'));` +
      `}catch(e){console.info('piik-theme:error:'+e);}})();`;
    try {
      this.controller.runJavaScript(script).catch((error: BusinessError): void => {
        hilog.warn(DOMAIN, TAG, 'web theme script rejected: %{public}s', error.message);
      });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'web theme skipped: %{public}s', String(error));
    }
  }

  /** Persists the appearance choice and applies it immediately. */
  private setThemeMode(mode: string): void {
    if (this.themeMode === mode) {
      return;
    }
    this.themeMode = mode;
    PiikSettings.writeThemeMode(this.abilityContext(), mode);
    this.applyAppearance(false);
  }

  /** Called from the ability when the system's scheme changes. */
  private onSystemSchemeChanged(dark: boolean): void {
    if (this.systemDark === dark) {
      return;
    }
    this.systemDark = dark;
    // Only re-resolve: the user's own choice still wins over the system's.
    this.applyAppearance(false);
    hilog.info(DOMAIN, TAG, 'system scheme is now %{public}s', dark ? 'dark' : 'light');
  }

  /**
   * Turns the raw diagnostic line into the short sentence the dock shows.
   *
   * The dock used to print `state=2 port=https://... lan=192.168... mic=off`,
   * which is a developer's line — on a 3120 px tablet it consumed the whole bar
   * even truncated. What a person needs from that bar is three things: is the
   * room up, can others join, and is the microphone live. Everything else moved
   * to the diagnostics page, which still carries `diagnosticRaw`.
   *
   * A failure is the exception and is passed through almost verbatim: when
   * something is broken the raw code is what makes the report actionable, and a
   * polite summary would hide it.
   */
  private stripSummary(state: number, stats: string): string {
    const parts: string[] = [];
    if (this.captureVerdictIsFault()) {
      // A capture problem outranks everything: it is the difference between a
      // room that works and one that shows a frozen frame.
      return this.captureVerdict;
    }
    if (this.failed) {
      return this.status === '' ? '连接已中断' : this.status;
    }
    // The caller read both of these from the bridge already. Reading them again
    // here cost an extra cross-language call on every tick and could disagree
    // with the raw line by one tick.
    parts.push(state === 2 ? '房间在线' : '正在连接');
    parts.push(this.lanAddress === '' ? '仅本机可访问' : '局域网可加入');
    parts.push(this.microphoneGranted ? '语音开' : '语音关');
    const badge: string = this.rateBadge();
    if (badge !== '') {
      // In front of the summary, not behind it. The line is truncated from the
      // tail when it does not fit, and a rate that is the first thing cut is a
      // rate the user paid a setting for and cannot read.
      parts.unshift(badge);
    }
    if (stats.indexOf('started') === 0) {
      parts.push('采集中');
    } else if (stats !== '') {
      // Anything else means the recorder is not running, which is worth saying
      // out loud: "在线" with no capture looks like a working room showing black.
      parts.push('未采集');
    }
    return parts.join(' · ');
  }

  /**
   * Whether the capture conclusion is a fault, as opposed to a healthy reading
   * that merely has something to say.
   *
   * The strip used to treat "any non-empty verdict without 正常 in it" as a
   * fault, which was true when the only healthy verdict was the empty string.
   * It stopped being true once a running capture reported `采集中
   * state=streaming frames=757`: that is the healthiest state there is, yet it
   * matched the fault test and replaced the whole line — including the rate
   * badge, which is the one reading the user explicitly asked for a switch to
   * control. Only that one prefix is exempted; `已启动但无数据` stays a fault,
   * because "the session is up and nothing is coming out" is precisely the
   * silent failure the wording was written for. Everything else is still passed
   * through verbatim, because a failure is the case where the bare platform
   * code is worth more than a summary.
   */
  private captureVerdictIsFault(): boolean {
    if (this.captureVerdict === '') {
      return false;
    }
    if (this.captureVerdict.indexOf('正常') >= 0) {
      return false;
    }
    return this.captureVerdict.indexOf('采集中') !== 0;
  }

  /**
   * Reads the five native diagnostic snapshots and derives the one conclusion the
   * strip shows.
   *
   * The distinction this exists for (SC-002): "停在了某一步并带平台码"、"用户取消
   * 了授权"、"会话建立了但一帧都没有" must not read the same. Each of the three
   * below uses different wording, and the platform code only appears in the first.
   *
   * Every one of these is a synchronous NAPI call, and assigning the result is a
   * state write that invalidates the whole page for a re-render. They are only
   * ever read by the diagnostics panel, so when that panel is closed the snapshots
   * are refreshed at a fraction of the tick rate instead of every second.
   */
  private refreshCaptureDiagnostics(capture: string, stats: string): void {
    // The panel being open is the only case that needs live snapshots; otherwise
    // this runs on a slow cadence and the counter is the whole state. A reset to
    // zero (panel opened) makes the very next tick unconditional.
    const due: boolean = this.diagnosticTicks === 0 || this.diagnosticTicks >= DIAGNOSTIC_DETAIL_TICKS;
    if (due || this.checkOpen) {
      this.attemptLog = PiikBridge.captureAttemptLog();
      this.dropStats = PiikBridge.captureDropStats();
      this.displayInfo = PiikBridge.captureDisplayInfo();
      this.consentInfo = PiikBridge.consentOutcome();
      this.micDiag = PiikBridge.micDiagnostics();
      this.diagnosticTicks = 0;
    }
    this.diagnosticTicks++;
    // The verdict is recomputed every tick from the values just read, so the
    // status strip stays current even while the snapshots are throttled.
    this.captureVerdict = this.captureVerdictFor(capture, stats);
  }

  /** The verdict for the last capture attempt, in the order the causes rank. */
  private captureVerdictFor(capture: string, stats: string): string {
    // 1. A cancellation is not a failure and must not borrow the failure wording
    //    (FR-011). The consent snapshot is authoritative: the native side keeps
    //    it out of lastCaptureError on purpose.
    if (this.consentInfo.indexOf('consent=canceled') >= 0) {
      return '用户取消授权：共享未开始（不是采集失败）';
    }
    // 2. A real failure always carries the triple: stage, platform code and the
    //    configuration that was in force (FR-003). Shown verbatim so a device
    //    report can be compared with what the native side logged. It is checked
    //    before the denial wording below, because a session the platform
    //    withdrew for want of authorisation does carry a code worth showing.
    if (capture !== '') {
      return `采集失败 ${capture}`;
    }
    if (this.consentInfo.indexOf('consent=denied') >= 0) {
      return '平台拒绝采集授权（不是配置失败，也没有错误码可指）';
    }
    if (this.dropStats.indexOf('state=declined') >= 0) {
      return '授权未完成：共享未开始（不是采集失败）';
    }
    // 3. Established but silent. This is the state that used to be reported as a
    //    failure, and the reason a static screen looked broken while the frame
    //    counter was climbing locally.
    if (this.dropStats.indexOf('state=started-silent') >= 0) {
      return `已启动但无数据 ${this.dropHead()}`;
    }
    if (this.dropStats.indexOf('state=streaming') >= 0) {
      return `采集中 ${this.dropHead()}`;
    }
    if (stats !== '' && this.dropStats === '') {
      // The native diagnostics are not readable yet (the module is still
      // loading). The older single line is better than nothing.
      return stats;
    }
    // 4. The chooser is the one part of a share that can fail while everything
    //    else reports success: the strategy is mounted by the recorder service,
    //    so a refusal at mount time looks exactly like "the share button just
    //    records the whole screen". Only the abnormal arming results are
    //    translated here — a mounted chooser says nothing worth replacing the
    //    frame counter with, and it would push the streaming conclusion out.
    const strategyHint: string = this.pickerStrategyHint(stats);
    if (strategyHint !== '') {
      return strategyHint;
    }
    // Nothing to conclude: the strip already carries the state and the picker
    // summary, and repeating them here would only make the line longer.
    return '';
  }

  /**
   * Translates `strat=` out of the capture summary. The arming result is written
   * as `armed(popup:mode:apply)`, i.e. the three platform return codes of the
   * three steps, so the step that refused can be read off directly instead of
   * inferred from "the picker did not appear".
   */
  private pickerStrategyHint(stats: string): string {
    if (stats.indexOf('strat=not-armed') >= 0) {
      return '系统选择器未挂载：本次共享录制整屏（本机可能不支持按窗口共享）';
    }
    if (stats.indexOf('strat=unsupported') >= 0) {
      return '本机系统不支持屏幕选择器（能力缺失）：只能共享整屏';
    }
    if (stats.indexOf('strat=popup-refused') >= 0) {
      return '系统拒绝弹出选择器：参数或平台授权被拒（见 strat 括号内码）';
    }
    if (stats.indexOf('strat=apply-refused') >= 0) {
      return '选择器策略被拒：采集按整屏运行（见 strat 括号内码）';
    }
    if (stats.indexOf('strat=no-callback') >= 0) {
      return '选择回调注册失败：即使弹出列表也收不到你的选择';
    }
    if (stats.indexOf('strat=wrong-moment') >= 0) {
      return '选择器策略挂载时机被拒：请在共享开始后重试';
    }
    return '';
  }

  /** "state=... frames=... first=..." — the drop classes stay in the panel. */
  private dropHead(): string {
    const cut: number = this.dropStats.indexOf(' beforeAnnounce=');
    if (cut < 0) {
      return this.dropStats;
    }
    return this.dropStats.substring(0, cut);
  }

  /**
   * Caps the status strip at one readable line. The full snapshots are in the
   * settings panel, so truncating here loses nothing that matters: the strip only
   * has to carry the conclusion, and an over-long line would push the buttons off
   * screen instead of being elided.
   */
  private clampDiagnostic(text: string): string {
    // The budget follows the dock's actual width instead of a fixed count. A
    // phone's dock fits roughly a fifth of what a desktop window's does, and a
    // fixed 220 characters was sized for neither: on the tablet it left the line
    // long enough to walk under the two action buttons, which is what pushed
    // 交流 off the right edge. 5.2 vp per monospace glyph at 10 sp is the measured
    // advance, and the two buttons plus their gaps are what is reserved first.
    const budget: number = Math.floor(this.diagnosticChars());
    if (text.length <= budget) {
      return text;
    }
    if (budget <= 3) {
      return '';
    }
    return `${text.substring(0, budget - 3)}...`;
  }

  /**
   * How many monospace characters fit in the dock beside its two buttons.
   *
   * Measured from the dock width rather than the window's, because the dock is
   * capped at a reading measure: on a wide window the spare space is outside the
   * glass, and counting it would let the line overrun the buttons again.
   */
  private diagnosticChars(): number {
    // One fixed-width button, the row's single gap, and the strip's own
    // horizontal padding. Two buttons used to be subtracted here; with one, the
    // same formula would under-report the room by STRIP_ACTION_W and truncate a
    // line that had space to spare.
    const buttons: number = STRIP_ACTION_W + PiikTheme.SPACE_S + PiikTheme.SPACE_M * 2;
    // The coloured status dot and its gap.
    const dot: number = 7 + PiikTheme.SPACE_S;
    const forText: number = this.stripWidth() - buttons - dot;
    const perChar: number = 5.2;
    const chars: number = Math.floor(forText / perChar);
    return chars > DIAG_MAX_CHARS ? DIAG_MAX_CHARS : chars;
  }

  /** Why the microphone is not delivering, in words; empty when it is fine. */
  private microphoneHint(): string {
    if (!this.microphoneGranted) {
      return '麦克风权限未授予：系统不会交付音频，请先授权。';
    }
    if (this.micDiag.indexOf('mic=refused') >= 0) {
      return '平台拒绝启动麦克风采集（见 code）。';
    }
    if (this.micDiag.indexOf('mic=started-silent') >= 0) {
      return '采集已启动但没有音频回调：检查输入设备或静音开关。';
    }
    if (this.micDiag.indexOf('mic=running') >= 0) {
      return '音频回调正常。';
    }
    return '';
  }

  /**
   * One-line reading of what the injected probe saw.
   *
   * The failures it can describe are the ways "tapping share does nothing"
   * happens, and each needs a different fix, so the panel names the one that is
   * actually in play rather than showing raw key=value to the user.
   */
  private probeVerdict(): string {
    if (this.webProbePorts === 'loopback=none') {
      return '页面连不上本机控制端口，分享无法启动。';
    }
    if (this.webProbeFlags.indexOf('dm=function') >= 0) {
      return '浏览器整屏抓屏没有被隐藏，点分享会走被拒绝的路径。';
    }
    if (this.webProbeFlags.indexOf('ls=-') >= 0 || this.webProbeFlags.indexOf('ls=blocked') >= 0) {
      return '页面没有把自己识别为应用内运行。';
    }
    if (this.webProbeFlags !== '' && this.webProbePorts !== '') {
      return PROBE_OK;
    }
    // Ports are still being probed, or the page has not reported yet.
    return '';
  }

  /**
   * Refreshes the log path and length only.
   *
   * The size is shown in the settings panel and the log header, and the settings
   * panel is what a user opens when they suspect the runtime is not starting. It
   * used to be refreshed from refreshLog(), which only runs while the log panel
   * is open, so the row read "暂无" forever unless the panel had been opened at
   * least once. Measuring is one stat per second, so it can run unconditionally.
   */
  private refreshLogMeta(): void {
    // Only the log panel and the diagnostics page display either value, and both
    // are closed almost all the time. This used to ask on every tick regardless:
    // logFile() builds a fresh std::string on the native side and logSize()
    // stats the file — two cross-language calls plus a string allocation every
    // second, forever, to reassign numbers that cannot change while no panel is
    // open. The path in particular is a constant after the first successful
    // read, so it is no longer re-read once it is known.
    if (!this.panelVisible()) {
      return;
    }
    if (this.logPath === '') {
      const path: string = PiikBridge.logFile();
      if (path !== '') {
        this.logPath = path;
      }
    }
    this.logSize = PiikBridge.logSize();
  }

  /**
   * Opens the log panel on the newest record.
   *
   * Every entry point goes through here because the follow flag is part of the
   * panel's state: a footer button, a failure overlay and the status strip all
   * want the same behaviour, and leaving the flag set from a previous session
   * would open the panel scrolled to the middle of old history.
   */
  private openLog(): void {
    this.openPanel(PANEL_LOG);
  }

  /**
   * Opens one panel and closes the rest, or closes everything for "".
   *
   * Every door to a panel goes through here. They used to set their own flag,
   * which is how 日志 and 自检 could both be open with one hidden behind the
   * other — and why closing a panel sometimes uncovered a stale one.
   *
   * The strip no longer has a key per panel: 设置 is the only one left, and the
   * other two are reached from inside it. The name parameter stays because those
   * two entries still have to be able to select their own panel.
   */
  private openPanel(name: string): void {
    const wantLog: boolean = name === PANEL_LOG;
    const wantCheck: boolean = name === PANEL_CHECK;
    const wantSettings: boolean = name === PANEL_SETTINGS;
    this.logOpen = wantLog;
    this.checkOpen = wantCheck;
    this.settingsOpen = wantSettings;
    // Any panel means the bar is out of the way, and it must not be brought
    // back by a scroll report from the page underneath — the settle timer is
    // cleared here for exactly that reason.
    this.clearStripTimer();
    this.stripHidden = wantLog || wantCheck || wantSettings;
    if (wantSettings) {
      // Every open starts at the index, never on whatever page was left behind:
      // a sheet that reopens on 捐赠 reads as if the index had been lost.
      this.resetPages();
    }
    if (wantLog) {
      this.logAtBottom = true;
      this.refreshLog();
    }
    if (wantCheck) {
      // Opening the panel must show current snapshots, not ones up to
      // DIAGNOSTIC_DETAIL_TICKS seconds old.
      this.diagnosticTicks = 0;
      this.runSelfCheck();
    }
    if (wantSettings) {
      // Re-read on every open: the panel is where a wrong destination is
      // noticed, so it must show the stored value rather than whatever was
      // typed and abandoned last time.
      this.siteInput = PiikSettings.readSite(this.abilityContext());
      this.siteError = '';
    }
    if (wantLog || wantCheck || wantSettings) {
      // The idle tick no longer walks the log file (see refreshLogMeta), so the
      // first read after a panel opens has to happen here — otherwise the
      // diagnostics page shows "暂无" for a second before the size appears.
      this.refreshLogMeta();
    } else {
      // Closing leaves no page behind: the next open must start at the index,
      // and a stack that outlived its sheet is state nothing can observe.
      this.resetPages();
    }
  }

  /** The page showing inside the settings sheet; PAGE_ROOT when the stack is empty. */
  private currentPage(): string {
    return this.routeStack.length === 0 ? PAGE_ROOT : this.routeStack[this.routeStack.length - 1];
  }

  /** Opens a page above the current one. Same-page pushes are ignored. */
  private pushPage(page: string): void {
    if (this.currentPage() === page) {
      return;
    }
    this.routeStack.push(page);
  }

  /** Back one page; at the index this closes the sheet. */
  private popPage(): void {
    if (this.routeStack.length > 0) {
      this.routeStack.pop();
      return;
    }
    this.closePanel();
  }

  /** Back to the index while keeping the sheet open. */
  private resetPages(): void {
    if (this.routeStack.length > 0) {
      this.routeStack.splice(0, this.routeStack.length);
    }
  }

  /**
   * System back, the side-swipe gesture and a 2-in-1 keyboard's Esc.
   *
   * Returning false lets the system do what it would have done — leave the
   * ability — which is the right answer when no panel is open. When one is, the
   * gesture has to mean "one level up" rather than "quit the app with a panel
   * covering the room", and that level is the sheet's own stack.
   */
  onBackPress(): boolean {
    if (!this.settingsOpen && !this.logOpen && !this.checkOpen) {
      return false;
    }
    if (this.settingsOpen && this.routeStack.length > 0) {
      this.routeStack.pop();
      return true;
    }
    this.closePanel();
    return true;
  }

  /** True while the named panel is the one on screen. */
  private panelActive(name: string): boolean {
    if (name === PANEL_LOG) {
      return this.logOpen;
    }
    if (name === PANEL_CHECK) {
      return this.checkOpen;
    }
    if (name === PANEL_SETTINGS) {
      return this.settingsOpen;
    }
    return false;
  }

  /** Strip behaviour: tapping the open panel's own button closes it. */
  private togglePanel(name: string): void {
    this.openPanel(this.panelActive(name) ? '' : name);
  }

  /**
   * Handles one scroll report from the page.
   *
   * `moving` is true while the page is scrolling and false once it has settled.
   * The bar hides on the first true and comes back a moment after the last
   * false, so a short flick that throws several reports still ends with exactly
   * one restore.
   *
   * A report that arrives while a panel or the loading screen is up is ignored:
   * the page can still be scrolled behind a sheet, and acting on it would fight
   * the panel over the same flag.
   */
  private onPageScroll(moving: boolean): void {
    if (this.panelVisible() || this.showLoading()) {
      return;
    }
    if (moving) {
      // A timer left over from the previous flick would restore the bar
      // mid-scroll, so every report restarts it rather than only the first.
      this.clearStripTimer();
      this.stripHidden = true;
      return;
    }
    this.scheduleStripRestore();
  }

  /**
   * Brings the bar back after the page has been still for a moment.
   *
   * The delay is what keeps a short flick from making the bar appear and vanish
   * again: the page reports "settled" after its own quiet window, and waiting one
   * more beat past that means the bar returns once, at the end.
   */
  private scheduleStripRestore(): void {
    this.clearStripTimer();
    this.stripTimer = setTimeout((): void => {
      this.stripTimer = -1;
      // A panel opened during the wait owns the flag now.
      if (this.panelVisible() || this.showLoading()) {
        return;
      }
      this.stripHidden = false;
    }, STRIP_RESTORE_MS);
  }

  /** Cancels a pending restore; safe to call when none is pending. */
  private clearStripTimer(): void {
    if (this.stripTimer !== -1) {
      clearTimeout(this.stripTimer);
      this.stripTimer = -1;
    }
  }

  /**
   * Closing the sheet restores the bar in the same frame.
   *
   * Without this the bar would wait out the settle timer after a panel was
   * dismissed, which reads as the bar being slow rather than as the sheet
   * closing.
   */
  private closePanel(): void {
    this.openPanel('');
  }

  /** Reloads the log panel from client.log. */
  private refreshLog(): void {
    // Re-read the path on every refresh instead of caching it: the file lives
    // under the given filesDir, but a runtime restart opens a new recorder, and
    // a stale empty path is what made the panel say "日志文件尚未创建" forever
    // even after the log existed.
    this.refreshLogMeta();
    const raw: string = PiikBridge.logTail(LOG_TAIL_BYTES);
    if (raw === '') {
      // The size comes from its own probe, so these two states are now
      // distinguishable: no file at all, versus a file that exists and is empty
      // (the runtime writes its first record before it starts the room).
      if (this.logSize > 0) {
        this.logError = `日志文件有 ${this.logSize} 字节，但末尾没有完整记录。`;
      } else if (this.logPath === '') {
        this.logError = '日志文件尚未创建（运行时可能未启动）。';
      } else {
        this.logError = '日志文件暂时为空，稍后再试。';
      }
      this.logRecords = [];
      this.applyLogFilter();
      return;
    }
    this.logError = '';
    this.logRecords = parseLogTail(raw, LOG_VISIBLE_RECORDS, this.logSize > LOG_TAIL_BYTES);
    this.applyLogFilter();
    this.followLogTail();
  }

  /**
   * Scrolls the log to its newest record when the view was already following.
   *
   * The deferred call waits one layout pass: a jump issued in the same tick as
   * the state change measures the old list height and lands short of the end,
   * which is exactly the "it keeps stopping above the last line" behaviour.
   */
  private followLogTail(): void {
    if (!this.logAtBottom || !this.logOpen) {
      return;
    }
    setTimeout((): void => {
      try {
        this.logScroller.scrollEdge(Edge.Bottom);
      } catch (error) {
        // The list may be detached (panel closed mid-refresh); nothing to do.
      }
    }, 30);
  }

  /**
   * Rebuilds the filtered view. Called when the records, the level or the query
   * change — never from a render pass, because a render pass may run for reasons
   * that have nothing to do with the log.
   */
  private applyLogFilter(): void {
    const query: string = this.logQuery.trim().toLowerCase();
    const wanted: string = this.logLevel;
    const result: PiikLogRecord[] = [];
    for (const record of this.logRecords) {
      if (wanted !== 'all' && !this.levelMatches(record.level, wanted)) {
        continue;
      }
      if (query !== '' && record.raw.toLowerCase().indexOf(query) < 0) {
        continue;
      }
      result.push(record);
    }
    this.logVisible = result;
  }

  /**
   * Level buckets, not string equality: slog writes "WARN"/"INFO", the runtime's
   * own records use lowercase, and an unparsable line carries "raw". A filter
   * that compared strings exactly would silently hide half the log.
   */
  private levelMatches(level: string, bucket: string): boolean {
    const value: string = level.toLowerCase();
    if (bucket === 'error') {
      return value === 'error' || value === 'fatal';
    }
    if (bucket === 'warn') {
      return value === 'warn' || value === 'warning';
    }
    if (bucket === 'raw') {
      return value === 'raw';
    }
    return value === 'info' || value === 'debug';
  }

  /** Count of records in one bucket, shown next to each filter chip. */
  private logCount(bucket: string): number {
    let count: number = 0;
    for (const record of this.logRecords) {
      if (bucket === 'all' || this.levelMatches(record.level, bucket)) {
        count++;
      }
    }
    return count;
  }

  /** The origin the App is currently showing, or "" before READY. */
  private origins(): string[] {
    const list: string[] = [];
    if (this.entryUrl !== '') {
      const match = this.entryUrl.match(/^(https?:\/\/[^/]+)/);
      if (match !== null) {
        list.push(match[1]);
      }
    }
    if (this.siteName !== '') {
      list.push(this.siteName);
    }
    return list;
  }

  /** True when the URL belongs to the room or site the App is showing. */
  private isInternalUrl(url: string): boolean {
    if (url === '' || url.startsWith('about:') || url.startsWith('data:')) {
      return true;
    }
    if (!url.startsWith('http://') && !url.startsWith('https://')) {
      // tel:, mailto:, piik:// and friends are handled by the system.
      return false;
    }
    const origins: string[] = this.origins();
    for (const origin of origins) {
      if (url === origin || url.startsWith(`${origin}/`) || url.startsWith(`${origin}?`) ||
        url.startsWith(`${origin}#`)) {
        return true;
      }
    }
    // Loopback is the device-owned room, whatever port it landed on.
    return url.startsWith('http://127.0.0.1:') || url.startsWith('http://localhost:');
  }

  /**
   * Hands a URL the App cannot render to the system browser.
   *
   * The App is the primary surface: everything in the room stays in ArkWeb.
   * A link leaves only when it is genuinely another origin (a site's marketing
   * page, an invitation for someone else) or a non-HTTP scheme the system owns.
   */
  private openExternally(url: string): void {
    const context = this.abilityContext();
    context.openLink(url, { appLinkingOnly: false }).then((): void => {
      hilog.info(DOMAIN, TAG, 'opened externally: %{public}s', url);
    }).catch((error: BusinessError): void => {
      hilog.warn(DOMAIN, TAG, 'could not open %{public}s: %{public}s', url, error.message);
    });
  }

  private measureInsets(): void {
    // setWindowLayoutFullScreen(true) means the page owns the whole surface, so
    // the system bars no longer reserve space. The navigation bar still covers
    // the bottom of the window; without this inset the page ends above it and
    // the uncovered band renders as a black strip.
    try {
      const mainWindow = window.getLastWindow(this.abilityContext());
      mainWindow.then((created: window.Window): void => {
        const avoid = created.getWindowAvoidArea(window.AvoidAreaType.TYPE_SYSTEM);
        const nav = created.getWindowAvoidArea(window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR);
        const vp = this.getUIContext().px2vp(Math.max(nav.bottomRect.height, avoid.bottomRect.height));
        this.bottomInset = vp > 0 ? vp : 0;
        const top = this.getUIContext().px2vp(avoid.topRect.height);
        this.topInset = top > 0 ? top : 0;
        // Measured rather than hard-coded: the panels size themselves from this,
        // and a tablet is twice a phone's width.
        const rect = created.getWindowProperties().windowRect;
        const measured = this.getUIContext().px2vp(rect.width);
        if (measured > 0) {
          this.windowWidth = measured;
        }
        const measuredHeight = this.getUIContext().px2vp(rect.height);
        if (measuredHeight > 0) {
          this.windowHeight = measuredHeight;
        }
      }).catch((error: Object): void => {
        hilog.warn(DOMAIN, TAG, 'avoid area unavailable: %{public}s', String(error));
      });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'window insets unavailable: %{public}s', String(error));
    }
  }

  /**
   * Preresolves DNS and preconnects TCP/TLS to a site's origin.
   *
   * Exists because the launch profile put 62% of the cold start inside the Web
   * first paint while the native runtime was ready in 45ms — the cost is the
   * network handshake, and it was serialised behind the runtime's own boot
   * because the URL could not be named any sooner. The configured site is known
   * before the runtime starts, so the handshake can run in parallel with it.
   *
   * Only absolute http(s) URLs are warmed. A loopback room has neither DNS nor
   * TLS to save, and the empty string a fresh install starts with would throw.
   * Every failure is swallowed: this is an optimisation, and an app that refuses
   * to launch because a *speculative* connection failed would be worse than the
   * latency it saved.
   */
  private prewarmSite(url: string): void {
    if (url === '' || (url.indexOf('http://') !== 0 && url.indexOf('https://') !== 0)) {
      return;
    }
    if (url.indexOf('http://127.0.0.1') === 0 || url.indexOf('http://localhost') === 0) {
      return;
    }
    let origin: string = url;
    const slash: number = url.indexOf('/', url.indexOf('//') + 2);
    if (slash > 0) {
      origin = url.substring(0, slash);
    }
    try {
      // Three sockets: the room pulls its document, its scripts and its media
      // from one origin, and one socket would serialise them behind a single
      // connection's slow start.
      webview.WebviewController.prepareForPageLoad(origin, true, 3);
      hilog.info(DOMAIN, TAG, 'prewarmed %{public}s', origin);
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'prewarm skipped for %{public}s: %{public}s',
        origin, (error as BusinessError).message);
    }
  }

  /**
   * Height of a bottom panel, in vp. The rule itself lives in
   * view/kit/PanelMetrics: it is the same formula for all three panels, and as a
   * pure function it can be reasoned about without building the page.
   */
  private panelHeight(share: number): number {
    return panelHeightFor(share, this.windowHeight, this.topInset, this.bottomInset);
  }

  /**
   * Reading width for a panel's content.
   *
   * A panel that stretches to a 1400 vp desktop window turns every log line and
   * every setting description into a line far longer than an eye can track back
   * from. Beyond a tablet the content is therefore centred at a fixed measure
   * while the glass still spans the window, so the sheet reads as a desktop
   * surface rather than a phone sheet stretched sideways.
   */
  /**
   * Window width in vp, or a phone's width before the first measurement.
   *
   * One helper rather than the same ternary in three places: the fallback is a
   * layout decision (a first frame that would otherwise divide by zero), and
   * three copies of it are three chances to change two of them.
   */
  private viewportWidth(): number {
    return this.windowWidth > 0 ? this.windowWidth : 360;
  }

  private contentWidth(): number {
    const width: number = this.viewportWidth();
    if (width > 1200) {
      return 1000;
    }
    if (width > 840) {
      return 760;
    }
    return width;
  }

  /**
   * Width of the floating dock.
   *
   * Same reading measure as a panel, so the bar lines up with the sheet it
   * opens. On a phone it spans the window minus its own margins; on a tablet or
   * a desktop window it stops at a measure instead of stretching a two-button
   * bar across a metre of glass, which is what made the old full-width band look
   * empty rather than deliberate.
   */
  private stripWidth(): number {
    const width: number = this.viewportWidth();
    const measure: number = this.contentWidth();
    // The margins come out of the window, not out of the measure, so the dock
    // never exceeds what the window can show.
    const available: number = width - PiikTheme.SPACE_M * 2;
    return measure < available ? measure : available;
  }

  /**
   * Distance the dock travels when it hides.
   *
   * Its own height plus the margin below it, so the last pixel clears the edge
   * rather than leaving a lip of glass on screen. Fixed rather than measured:
   * the strip's height is a constant (36 vp control plus 8 vp of padding on each
   * side), and a measured value would arrive one frame late and make the first
   * hide stutter.
   */
  private stripTravel(): number {
    return PiikTheme.CONTROL_DENSE_H + PiikTheme.SPACE_S * 2 + PiikTheme.SPACE_S + 24;
  }

  /**
   * Parses a native payload without letting a malformed one escape into the
   * NAPI callback. A throwing handler is reported as an uncaught JS error, which
   * can take the page down even though the runtime is healthy; a logged parse
   * failure keeps the rest of the event loop working.
   */
  private decodePayload(payload: string): Object | null {
    try {
      return JSON.parse(payload) as Object;
    } catch (error) {
      hilog.error(DOMAIN, TAG, 'event payload is not JSON: %{public}s', String(error));
      return null;
    }
  }

  private onPiikEvent(kind: number, payload: string): void {
    // A share is starting or ending, so the chooser pump has work to do (or no
    // longer does). Both are cheap and idempotent, and handling them before the
    // rest means a chooser request that lands during START_VIDEO is picked up on
    // the very next poll instead of waiting for a state change to be noticed.
    if (kind === PiikEventKind.START_VIDEO) {
      this.startPickerPump();
    }
    if (kind === PiikEventKind.STOP || kind === PiikEventKind.RUNTIME_STOPPED ||
      kind === PiikEventKind.CLOSED) {
      this.stopPickerPump();
    }
    if (kind === PiikEventKind.READY) {
      const decoded = this.decodePayload(payload);
      if (decoded === null) {
        return;
      }
      const ready = decoded as PiikReadyPayload;
      // The runtime reports READY once, after the destination is known. A second
      // READY with the same URL must not reload the room the user is already in,
      // but a *different* URL has to replace the page: connecting to a site or
      // restarting the runtime produces a new origin, and leaving the old page
      // loaded would show a room that no longer exists.
      const changed: boolean = this.entryUrl !== ready.entryUrl;
      this.status = '';
      this.failed = false;
      this.lanAddress = ready.lanAddress;
      this.entryUrl = ready.entryUrl;
      this.siteName = PiikBridge.site();
      // A site connection succeeded, so whatever fallback was in effect is no
      // longer the truth. Cleared here rather than on a page load: the local
      // room loads successfully too, and clearing there would erase the one
      // line that explains why the user is looking at it.
      if (this.siteName !== '') {
        this.fallbackNotice = '';
      }
      hilog.info(DOMAIN, TAG, 'ready at %{public}s lan=%{public}s site=%{public}s',
        ready.entryUrl, ready.lanAddress, this.siteName);
      if (changed) {
        this.webError = '';
        this.webLoaded = false;
        this.measureInsets();
        if (ready.entryUrl !== '') {
          // The prewarm above covered the *configured* site; this covers the
          // case where the runtime ended up somewhere else (a saved room URL, a
          // fallback origin). Cheap to repeat and a no-op when the origin
          // matches what was already warmed.
          this.prewarmSite(ready.entryUrl);
          // Re-create the Web component instead of calling loadUrl: the component
          // owns its own history and document state, and a fresh instance is the
          // only way to be sure the new origin starts from a clean page.
          this.webSrc = ready.entryUrl;
        }
      }
      return;
    }
    if (kind === PiikEventKind.FAILED) {
      const decoded = this.decodePayload(payload);
      if (decoded === null) {
        this.failed = true;
        this.status = '运行时报告了无法解析的失败信息。';
        return;
      }
      const failure = decoded as PiikFailedPayload;
      this.failed = true;
      this.status = failure.error;
      hilog.error(DOMAIN, TAG, 'runtime failed: %{public}s', failure.error);
      return;
    }
    if (kind === PiikEventKind.LOG) {
      // Live records land in hilog already; the panel reads the file so both
      // views show the same history instead of only what arrived while open.
      const decoded = this.decodePayload(payload);
      if (decoded === null) {
        return;
      }
      const record = decoded as PiikLogPayload;
      hilog.info(DOMAIN, TAG, 'runtime: %{public}s %{public}s', record.level, record.message);
      return;
    }
    if (kind === PiikEventKind.RUNTIME_STOPPED) {
      this.status = '房间已结束。重新打开流沙Piik即可再次共享。';
      return;
    }
    if (kind === PiikEventKind.SELF_CHECK) {
      const decoded = this.decodePayload(payload);
      if (decoded === null) {
        this.checkRunning = false;
        this.checkSummary = '自检结果无法解析。';
        return;
      }
      const report = decoded as PiikCheckReport;
      this.checkRunning = false;
      this.checkAt = report.at;
      this.checkItems = report.items;
      const parts: string[] = [`${report.pass} 项通过`];
      if (report.warn > 0) {
        parts.push(`${report.warn} 项警告`);
      }
      if (report.fail > 0) {
        parts.push(`${report.fail} 项失败`);
      }
      this.checkSummary = parts.join('，');
      hilog.info(DOMAIN, TAG, 'self check: %{public}s', this.checkSummary);
      return;
    }
  }

  @Builder
  /** One filter chip. Pill geometry matches the Web UI's controls. */
  LevelChip(bucket: string, label: string) {
    Text(`${label} ${this.logCount(bucket)}`)
      .fontSize(11)
      .fontWeight(FontWeight.Medium)
      .fontColor(this.logLevel === bucket ? this.pal.SELECTED_INK : this.pal.INK)
      .backgroundColor(this.logLevel === bucket ? this.pal.SELECTED : this.pal.WALL_2)
      .borderRadius(PiikTheme.RADIUS_PILL)
      .border({
        width: PiikTheme.BORDER,
        color: this.logLevel === bucket ? this.pal.SELECTED : this.pal.CONTROL_EDGE
      })
      .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
        top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
      .onClick((): void => {
        this.logLevel = bucket;
        this.applyLogFilter();
      })
  }


  @Builder
  LogPanel() {
    Stack() {
      // The glass, then the content. The material samples the room behind the
      // node, never its siblings, so it has to be its own layer underneath.
      PiikGlassLayer({ radius: PiikTheme.RADIUS, tint: this.pal.PAPER_TINT })
      Column() {
      // Title row: name, size, and the two actions that matter while the panel
      // is open. "暂停" freezes the tail so a record can be read while the
      // runtime keeps writing underneath it.
      Row({ space: PiikTheme.SPACE_S }) {
        Text('运行日志')
          .fontSize(15)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
        Text(this.logSize > 0 ? `${this.logSize} B` : '空')
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .fontFamily(PiikTheme.MONO)
          .layoutWeight(1)
        Text(this.logPaused ? '继续' : '暂停')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
          .backgroundColor(this.logPaused ? this.pal.SELECTED : this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_PILL)
          .border({ width: PiikTheme.BORDER,
            color: this.logPaused ? this.pal.SELECTED : this.pal.CONTROL_EDGE })
          .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
            top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
          // Same 24.7vp pill as the sheet header; see the note there.
          .height(PiikTheme.CONTROL_H)
          .onClick((): void => {
            this.logPaused = !this.logPaused;
            if (!this.logPaused) {
              this.refreshLog();
            }
          })
        Text('刷新')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
          .backgroundColor(this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_PILL)
          .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
          .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
            top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
          // Same 24.7vp pill as the sheet header; see the note there.
          .height(PiikTheme.CONTROL_H)
          .onClick((): void => {
            this.refreshLog();
          })
        Text('关闭')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
          .backgroundColor(this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_PILL)
          .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
          .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
            top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
          // Same 24.7vp pill as the sheet header; see the note there.
          .height(PiikTheme.CONTROL_H)
          .onClick((): void => {
            this.closePanel();
          })
      }
      .width('100%')
      .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L,
        top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_S })

      // Level filter. Counts are part of the label, so "0" tells the user the
      // level they are looking for genuinely never happened.
      Row({ space: PiikTheme.SPACE_S }) {
        this.LevelChip('all', '全部')
        this.LevelChip('error', '错误')
        this.LevelChip('warn', '警告')
        this.LevelChip('info', '信息')
        if (this.logCount('raw') > 0) {
          this.LevelChip('raw', '原文')
        }
      }
      .width('100%')
      .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L,
        bottom: PiikTheme.SPACE_S })

      TextInput({ text: this.logQuery, placeholder: '搜索消息、事件或错误码' })
        .type(InputType.Normal)
        .height(38)
        .fontSize(12)
        .borderRadius(PiikTheme.RADIUS_S)
        .backgroundColor(this.pal.WALL_2)
        .border({ width: 1, color: this.pal.CONTROL_EDGE })
        .fontColor(this.pal.INK)
        .placeholderColor(this.pal.MUTED)
        .width('100%')
        .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M })
        .onChange((value: string): void => {
          this.logQuery = value;
          this.applyLogFilter();
        })

      if (this.logError !== '') {
        Text(this.logError)
          .fontSize(12)
          .fontColor(this.pal.WARN)
          .width('100%')
          .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L,
            top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_M })
      }

      // The file path is a debugging aid, not primary content: keep it but only
      // after the filters, and on one ellipsised line.
      if (this.logPath !== '') {
        Text(this.logPath)
          .fontSize(9)
          .fontColor(this.pal.MUTED)
          .fontFamily(PiikTheme.MONO)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          .width('100%')
          .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L,
            top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_XS })
      }

      List({ space: PiikTheme.SPACE_XS, scroller: this.logScroller }) {
        ForEach(this.logVisible, (record: PiikLogRecord): void => {
          ListItem() {
            Column({ space: 2 }) {
              Row({ space: PiikTheme.SPACE_S }) {
                Text(record.level.toUpperCase())
                  .fontSize(this.logMetaSize())
                  .fontWeight(FontWeight.Medium)
                  .fontColor(this.levelColor(record.level))
                  .fontFamily(PiikTheme.MONO)
                  .backgroundColor(this.levelTint(record.level))
                  .borderRadius(4)
                  .padding({ left: 4, right: 4, top: 1, bottom: 1 })
                  .width(52)
                  .textAlign(TextAlign.Center)
                Text(record.time)
                  .fontSize(this.logMetaSize())
                  .fontColor(this.pal.MUTED)
                  .fontFamily(PiikTheme.MONO)
                  .width(74)
                Text(record.message)
                  .fontSize(this.logFontSize())
                  .fontColor(this.pal.INK)
                  .fontFamily(PiikTheme.MONO)
                  .layoutWeight(1)
                  .maxLines(this.logExpanded ? 8 : 2)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
              }
              .width('100%')
              .alignItems(VerticalAlign.Top)

              if (record.detail !== '' && this.logExpanded) {
                Text(record.detail)
                  .fontSize(this.logMetaSize())
                  .fontColor(this.pal.MUTED)
                  .fontFamily(PiikTheme.MONO)
                  .maxLines(4)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                  .width('100%')
                  .padding({ left: 60 })
              }
            }
            .width('100%')
            .alignItems(HorizontalAlign.Start)
          }
        }, (record: PiikLogRecord, index: number): string => `${index}-${record.raw}`)
      }
      .layoutWeight(1)
      .width('100%')
      .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L,
        top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_S })
      .scrollBar(BarState.Auto)
      // Keep the newest record visible. The list is the live tail, so following
      // it is what makes the panel usable right after a failure; the flag is
      // cleared as soon as the user scrolls away, so reading history stays put.
      .onScrollIndex((start: number, end: number, center: number): void => {
        const last: number = this.logVisible.length - 1;
        this.logAtBottom = last < 0 || end >= last;
      })
      .onReachEnd((): void => {
        this.logAtBottom = true;
      })

      // Footer: how many records the filter hides, plus the detail toggle. Both
      // exist so a sparse list is never mistaken for an empty log.
      Row({ space: PiikTheme.SPACE_S }) {
        Text(this.logSummary())
          .fontSize(11)
          .fontColor(this.pal.MUTED)
          .layoutWeight(1)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
        Text(this.logDensity === 'compact' ? '大字' : '紧凑')
          .fontSize(11)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
          .backgroundColor(this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_PILL)
          .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
          .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
            top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
          // Same 24.7vp pill as the sheet header; see the note there.
          .height(PiikTheme.CONTROL_H)
          .onClick((): void => {
            this.logDensity = this.logDensity === 'compact' ? 'readable' : 'compact';
          })
        Text(this.logExpanded ? '收起详情' : '展开详情')
          .fontSize(11)
          .fontColor(this.pal.ACCENT)
          .padding({ left: PiikTheme.SPACE_S, right: PiikTheme.SPACE_S,
            top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
          .onClick((): void => {
            this.logExpanded = !this.logExpanded;
          })
      }
      .width('100%')
      .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L,
        top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_M })
      .border({ width: { top: 1 }, color: this.pal.LINE })
      }
      .width(this.contentWidth())
      .height('100%')
    }
    .width('100%')
    .height(this.panelHeight(PANEL_SHARE_LOG))
    .borderRadius({ topLeft: PiikTheme.RADIUS, topRight: PiikTheme.RADIUS })
    .shadow(panelShadowFor(this.scheme === PiikScheme.DARK))
    .clip(true)
  }

  /** "显示 12 / 200 条" plus the paused hint. */
  private logSummary(): string {
    const shown: number = this.logVisible.length;
    const total: number = this.logRecords.length;
    let text: string = shown === total ? `共 ${total} 条` : `显示 ${shown} / ${total} 条`;
    if (this.logPaused) {
      text = `${text}　已暂停`;
    }
    return text;
  }

  /** Message type size: the legibility knob. */
  private logFontSize(): number {
    return this.logDensity === 'readable' ? 13 : 11;
  }

  /** Meta type size (timestamp, level badge). */
  private logMetaSize(): number {
    return this.logDensity === 'readable' ? 10 : 9;
  }

  /** Level tint for the badge background; the text colour stays from levelColor. */
  private levelTint(level: string): string {
    const value: string = level.toLowerCase();
    if (value === 'error' || value === 'fatal') {
      return '#22E25A52';
    }
    if (value === 'warn' || value === 'warning') {
      return '#22E8A33D';
    }
    if (value === 'debug') {
      return '#22C6C7C5';
    }
    return '#223FB97A';
  }

  /**
   * The settings sheet.
   *
   * The shell and the page dispatch moved to view/sheet: this used to be a
   * chain of if/else over five `@Builder`s plus a separate `sheetTitle()`, and a
   * new page had to be added in three places. Now the page bodies are
   * `@Component`s with declared inputs, and adding one means a `PageRegistry`
   * entry, a branch in `SheetPageBody` and a new file under view/sheet.
   *
   * What stays here is the part that needs the whole App's state: the sheet is
   * assembled from live readings, and the components take them as parameters.
   */
  @Builder
  SettingsPanel() {
    Stack() {
      PiikGlassLayer({ radius: PiikTheme.RADIUS, tint: this.pal.PAPER_TINT })
      Column() {
        this.SheetHeader()
        this.SheetPageBody()
      }
      .width(this.contentWidth())
      .height('100%')
      .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L })
    }
    .width('100%')
    .height(this.panelHeight(PANEL_SHARE_SHEET))
    .borderRadius({ topLeft: PiikTheme.RADIUS, topRight: PiikTheme.RADIUS })
    .shadow(panelShadowFor(this.scheme === PiikScheme.DARK))
    .clip(true)
  }

  /**
   * The sheet's title row.
   *
   * A second-level page gets a back arrow and its own name; the index gets the
   * App's name and a 关闭 button. Keeping one header for all pages is what makes
   * the back affordance sit in the same place every time.
   */
  @Builder
  SheetHeader() {
    Row({ space: PiikTheme.SPACE_S }) {
      if (this.currentPage() !== PAGE_ROOT) {
        Text('‹')
          .fontSize(20)
          .fontColor(this.pal.INK)
          .width(PiikTheme.CONTROL_H)
          .height(PiikTheme.CONTROL_H)
          .textAlign(TextAlign.Center)
          .borderRadius(PiikTheme.RADIUS_PILL)
          .backgroundColor(this.pal.WALL_2)
          .onClick((): void => {
            this.popPage();
          })
      }
      Text(this.sheetTitle())
        .fontSize(15)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.pal.INK)
        .layoutWeight(1)
        .maxLines(1)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
      Text('关闭')
        .fontSize(12)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.pal.INK)
        .backgroundColor(this.pal.WALL_2)
        .borderRadius(PiikTheme.RADIUS_PILL)
        .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
        .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
          top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
        // Measured at 24.7vp tall: a pill sized by its text, which reads as a
        // 44vp control and taps like a 25vp one. There is no
        // constrain-to-minimum modifier here, so the height is set directly and
        // the text is centred in it. The header row below was already 44vp, so
        // nothing about the panel's proportions changes.
        .height(PiikTheme.CONTROL_H)
        .onClick((): void => {
          this.siteError = '';
          this.closePanel();
        })
    }
    .width('100%')
    .padding({ top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_S })
  }

  /**
   * The page on top of the stack.
   *
   * One branch per page, and every branch passes the same shape: the values the
   * page reads, then the actions it may trigger. Only `ConnectPage` writes back,
   * and it does that through two callbacks rather than a link per field, so the
   * page itself stays a pure function of its parameters.
   */
  @Builder
  SheetPageBody() {
    if (this.currentPage() === PAGE_CONNECT) {
      ConnectPage({
        siteInput: this.siteInput,
        siteError: this.siteError,
        siteName: this.siteName,
        microphoneGranted: this.microphoneGranted,
        micHint: this.microphoneHint(),
        permissionHint: this.permissionHint,
        permissionsBlocked: this.permissionsBlocked,
        pickerExhausted: this.pickerExhausted,
        pickerHint: this.pickerHint,
        onApplySite: (value: string): void => {
          this.siteInput = value;
          this.applySite(value);
        },
        onLocalRoom: (): void => {
          this.applyLocalRoom();
        },
        onPicker: (): void => {
          this.askForPicker();
        },
        onPermissionSettings: (): void => {
          this.openPermissionSettings();
        },
        onClose: (): void => {
          this.closePanel();
        },
        onReconnect: (): void => {
          this.restartRuntime(this.configuredSite);
        }
      })
    } else if (this.currentPage() === PAGE_DIAG) {
      DiagPage({
        captureVerdict: this.captureVerdict,
        diagnosticRaw: this.diagnosticRaw,
        attemptLog: this.attemptLog,
        dropStats: this.dropStats,
        displayInfo: this.displayInfo,
        consentInfo: this.consentInfo,
        micDiag: this.micDiag,
        logPath: this.logPath,
        logSize: this.logSize,
        webProbeFlags: this.webProbeFlags,
        webProbePorts: this.webProbePorts,
        probeVerdict: this.probeVerdict(),
        rateActive: this.rateActive,
        rateKbps: this.rateKbps,
        rateFpsX10: this.rateFpsX10,
        rateDropped: this.rateDropped,
        rateSizeText: this.rateSizeText(),
        rateTrafficText: this.rateTrafficText(),
        rateLinkText: this.rateLinkText(),
        rateFpsRatio: this.rateFpsRatio(),
        rateLinkRatio: this.rateLinkRatio(),
        linkBweKbps: this.linkBweKbps,
        onOpenLog: (): void => {
          this.openLog();
        },
        onOpenCheck: (): void => {
          this.openPanel(PANEL_CHECK);
        }
      })
    } else if (this.currentPage() === PAGE_SUPPORT) {
      SupportPage({
        contentWidth: this.contentWidth(),
        onCopy: (label: string, value: string): void => {
          this.copyToClipboard(label, value);
        },
        onOpenUrl: (url: string): void => {
          this.openExternally(url);
        }
      })
    } else if (this.currentPage() === PAGE_ABOUT) {
      AboutPage({
        appVersion: this.appVersion,
        onOpenUrl: (url: string): void => {
          this.openExternally(url);
        }
      })
    } else {
      SheetIndexPage({
        entryUrl: this.entryUrl,
        siteName: this.siteName,
        lanAddress: this.lanAddress,
        appVersion: this.appVersion,
        invitationAddress: this.invitationAddress(),
        showRate: this.showRate,
        rateActive: this.rateActive,
        rateHeadline: this.rateHeadline(),
        rateSizeText: this.rateSizeText(),
        rateTrafficText: this.rateTrafficText(),
        rateLinkText: this.rateLinkText(),
        rateDropped: this.rateDropped,
        rateFpsRatio: this.rateFpsRatio(),
        rateLinkRatio: this.rateLinkRatio(),
        linkBweKbps: this.linkBweKbps,
        themeMode: this.themeMode,
        schemeIsDark: this.scheme === PiikScheme.DARK,
        onToggleShowRate: (on: boolean): void => {
          this.setShowRate(on);
        },
        onThemeMode: (mode: string): void => {
          this.setThemeMode(mode);
        },
        onCopyShare: (): void => {
          this.copyToClipboard('分享地址', this.invitationAddress());
        },
        onCopyDiagnostics: (): void => {
          this.copyToClipboard('诊断信息', this.diagnosticSnapshot());
        },
        onOpenPage: (page: string): void => {
          this.pushPage(page);
        }
      })
    }
  }

  /** Title for the current page; see PageRegistry. */
  private sheetTitle(): string {
    const page: string = this.currentPage();
    return page === PAGE_ROOT ? APP_TITLE : pageTitle(page);
  }

  /**
   * Stores the chosen destination and reconnects in place.
   *
   * The earlier revision only wrote the preference and told the user to reopen
   * the App, which made the panel look broken: pressing "连接站点" appeared to do
   * nothing. The runtime can be retired and started again inside one process
   * (see Core.Start), so the choice takes effect immediately.
   *
   * An empty field is NOT the device-owned room. The field's placeholder is the
   * default site, the panel says so, and the local room has its own button — so
   * treating "" as "local" made the one thing the user could reasonably expect
   * (leave it empty, get the default) the one thing that did not happen. An
   * empty submit therefore resolves to DEFAULT_SITE, and clearing the field is
   * the documented way to get back to it.
   */
  private applySite(value: string): void {
    const trimmed: string = value.trim();
    // Empty is a valid submission that means "the default one".
    let normalized: string = trimmed === '' ? PiikSettings.DEFAULT_SITE : '';
    if (trimmed !== '') {
      const candidate: string = trimmed.indexOf('://') < 0 ? `https://${trimmed}` : trimmed;
      if (!candidate.startsWith('https://')) {
        this.siteError = '站点必须是 HTTPS 地址。';
        return;
      }
      // ArkTS has no global URL, and the shape check is simple enough by hand:
      // scheme://host[:port] with no path, query or fragment.
      const rest: string = candidate.substring('https://'.length);
      const host: string = rest.endsWith('/') ? rest.substring(0, rest.length - 1) : rest;
      if (host === '' || host.indexOf('/') >= 0 || host.indexOf('?') >= 0 ||
        host.indexOf('#') >= 0 || host.indexOf('@') >= 0 || host.indexOf(' ') >= 0) {
        this.siteError = '只填写站点根地址，不要带路径或参数。';
        return;
      }
      normalized = `https://${host}`;
    }
    this.commitDestination(normalized);
  }

  /**
   * Switches to the device-owned room.
   *
   * Separate from applySite because "" reaching the runtime is a real choice,
   * and the empty-input case above must not be able to produce it by accident.
   */
  private applyLocalRoom(): void {
    this.commitDestination('');
  }

  /** Writes the destination, arms the fallback and reconnects. */
  private commitDestination(normalized: string): void {
    const context = this.abilityContext();
    PiikSettings.writeSite(context, normalized);
    this.siteInput = normalized;
    // An explicit choice is the only thing that re-arms the fallback: the user
    // just said where to go, so the next failure deserves one more recovery.
    this.configuredSite = normalized;
    this.siteFallbackDone = false;
    this.fallbackNotice = '';
    this.settingsOpen = false;
    this.siteError = '';
    hilog.info(DOMAIN, TAG, 'destination saved: %{public}s', normalized === '' ? '(local room)' : normalized);
    this.restartRuntime(normalized);
  }

  /**
   * The address another device has to open.
   *
   * A site room is joined by the site's own address; a device-owned room only
   * exists on the LAN, so its joinable address is the interface the runtime
   * reported. Both are read-only strings in the panel, and retyping either one
   * on a phone keyboard is how joins fail.
   */
  private invitationAddress(): string {
    if (this.siteName !== '') {
      return this.siteName;
    }
    return this.lanAddress;
  }

  /**
   * Copies text the user needs on another device.
   *
   * The panel is the only place these values are visible, and every one of them
   * is meant to leave the device — a join address for the viewer, a diagnostic
   * block for a bug report. A read-only row with no way out made the panel a
   * dead end.
   */
  private copyToClipboard(label: string, value: string): void {
    if (value === '') {
      this.toast(`没有可复制的${label}`);
      return;
    }
    try {
      const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, value);
      pasteboard.getSystemPasteboard().setData(data)
        .then((): void => {
          this.toast(`已复制${label}`);
        })
        .catch((error: BusinessError): void => {
          hilog.warn(DOMAIN, TAG, 'clipboard write failed: %{public}s', error.message);
          this.toast('复制失败，请长按选择文本');
        });
    } catch (error) {
      hilog.warn(DOMAIN, TAG, 'clipboard unavailable: %{public}s', String(error));
      this.toast('复制失败，请长按选择文本');
    }
  }

  /**
   * One text block holding everything a report needs.
   *
   * Collecting it by hand from four panels is what makes field reports say
   * "sharing does not work" and nothing else; this turns the same report into
   * one paste.
   */
  private diagnosticSnapshot(): string {
    const lines: string[] = [];
    lines.push(`站点: ${this.siteName === '' ? '本机房间' : this.siteName}`);
    lines.push(`当前地址: ${this.entryUrl === '' ? '未连接' : this.entryUrl}`);
    lines.push(`房间地址: ${this.lanAddress === '' ? '未获取' : this.lanAddress}`);
    lines.push(`状态: ${this.status}`);
    lines.push(`诊断: ${this.diagnostic}`);
    if (this.captureVerdict !== '') {
      lines.push(`采集结论: ${this.captureVerdict}`);
    }
    if (this.webProbeFlags !== '') {
      lines.push(`网页侧: ${this.webProbeFlags}`);
    }
    if (this.webProbePorts !== '') {
      lines.push(`控制端口: ${this.webProbePorts}`);
    }
    if (this.probeVerdict() !== '') {
      lines.push(`网页侧判定: ${this.probeVerdict()}`);
    }
    return lines.join('\n');
  }

  /** Short confirmation; the action itself already succeeded or it did not. */
  private toast(message: string): void {
    try {
      this.getUIContext().getPromptAction().showToast({ message: message, duration: 1600 });
    } catch (error) {
      hilog.debug(DOMAIN, TAG, 'toast unavailable: %{public}s', String(error));
    }
  }

  /**
   * A site that will not load is retried as the device-owned room, once.
   *
   * The runtime cannot answer this on its own: ConnectSite only validates and
   * saves, it never touches the network, so an unreachable site still reports a
   * successful connect and ArkWeb is the first component to notice.
   *
   * The restart is deferred because this runs inside an ArkWeb callback.
   * Retiring the runtime tears down the Web component whose callback is still
   * on the stack, so the work is moved off it rather than done in place.
   *
   * Only a page-level failure lands here — both callbacks return early for
   * subresources — and a page that loaded but could not reach the local control
   * port does not trigger either one, which is a different failure with a
   * different fix.
   */
  private fallbackToLocal(reason: string): void {
    if (this.siteFallbackDone || this.configuredSite === '') {
      return;
    }
    this.siteFallbackDone = true;
    hilog.warn(DOMAIN, TAG, 'site unreachable, falling back to the local room: %{public}s', reason);
    this.fallbackNotice = `站点 ${this.configuredSite} 不可达（${reason}），已切到本机房间。`;
    setTimeout((): void => {
      this.restartRuntime('');
    }, 0);
  }

  /**
   * Retires the running runtime and starts it again on the new destination.
   *
   * The entry URL is cleared first so the old room is unmounted before the new
   * one is announced; leaving it would let ArkWeb keep painting a room whose
   * server is already gone. The loading screen covers the gap.
   */
  private restartRuntime(site: string): void {
    const context = this.abilityContext();
    const roomMode: string = PiikSettings.readRoomMode(context);
    this.status = site === '' ? '正在启动本机房间…' : `正在连接 ${site}…`;
    this.failed = false;
    this.webError = '';
    this.webLoaded = false;
    this.entryUrl = '';
    this.webSrc = '';
    this.lanAddress = '';
    this.siteName = '';
    hilog.info(DOMAIN, TAG, 'restarting runtime site=%{public}s', site === '' ? '(local room)' : site);
    // Close is synchronous on the Go side and retires every listener, so the new
    // start cannot collide with the old room's ports.
    PiikBridge.close();
    const result: number = PiikBridge.start({
      dataDirectory: context.filesDir,
      temporaryDirectory: context.cacheDir,
      site: site,
      roomMode: roomMode
    });
    if (result !== 0) {
      this.failed = true;
      this.status = '流沙Piik未能接受启动配置。';
      hilog.error(DOMAIN, TAG, 'restart rejected rc=%{public}d', result);
    }
  }

  private levelColor(level: string): string {
    // slog writes INFO/WARN/ERROR in upper case; comparing the raw value left
    // every error row green.
    const value: string = level.toLowerCase();
    if (value === 'error' || value === 'fatal') {
      return this.pal.DANGER;
    }
    if (value === 'warn' || value === 'warning') {
      return this.pal.WARN;
    }
    if (value === 'debug') {
      return this.pal.MUTED;
    }
    return this.pal.LIVE;
  }

  /**
   * One status-strip action.
   *
   * The label never changes; the state is a bar under it. Swapping "设置" for
   * "收起设置" resized the pill on every tap, so the button moved out from under
   * the finger that was about to press it again and the whole strip reflowed
   * when a panel opened.
   *
   * The tap target is the full 36 vp box rather than the glyph, which is what
   * made these buttons feel unreliable on a phone: a 11 sp label in a 4 vp
   * padded pill is roughly a 20 vp target.
   */
  @Builder
  StripAction(label: string, active: boolean, action: () => void) {
    Column({ space: 3 }) {
      Text(label)
        .fontSize(12)
        .fontWeight(active ? FontWeight.Medium : FontWeight.Regular)
        .fontColor(active ? this.pal.SELECTED_INK : this.pal.INK)
      Row()
        .width(12)
        .height(3)
        .borderRadius(2)
        .backgroundColor(active ? this.pal.SELECTED_INK : Color.Transparent)
    }
    .justifyContent(FlexAlign.Center)
    .height(PiikTheme.CONTROL_DENSE_H)
    // A fixed width, not padding-driven. A pill's radius is half its height, so
    // a button that is allowed to shrink until it is as narrow as it is tall
    // turns into a circle — which is exactly what the two-digit labels did. The
    // width is set here so the radius has something rectangular to round.
    .width(STRIP_ACTION_W)
    .padding({ left: PiikTheme.SPACE_XS, right: PiikTheme.SPACE_XS })
    .backgroundColor(active ? this.pal.SELECTED : this.pal.BUTTON_ON_GLASS)
    .borderRadius(PiikTheme.CONTROL_DENSE_H / 2)
    .border({ width: 1.5, color: active ? this.pal.SELECTED : this.pal.CONTROL_EDGE })
    // Never shrinks. The diagnostic line is the flexible one in the row, and a
    // long line used to squeeze these two down until the label wrapped or the
    // pill collapsed to its padding — the buttons have to keep their size and
    // let the text be the thing that gives.
    .flexShrink(0)
    .onClick(action)
  }

  @Builder
  StatusStrip() {
    Row({ space: PiikTheme.SPACE_S }) {
      // A coloured dot is the fastest read of "is the room healthy", which is
      // what the one-line diagnostic text cannot convey at a glance.
      Row({ space: PiikTheme.SPACE_S }) {
        Row()
          .width(7)
          .height(7)
          .borderRadius(4)
          .backgroundColor(this.statusDotColor())
        Text(this.diagnostic)
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .fontFamily(PiikTheme.MONO)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
          // The character budget is computed when the snapshot is refreshed, so a
          // resize between two refreshes can leave a line longer than the dock.
          // Constraining the text to its own share of the row is what keeps the
          // buttons on screen in that window; the ellipsis then does the cutting
          // the budget would have done.
          .constraintSize({ maxWidth: '100%' })
          .layoutWeight(1)
      }
      .layoutWeight(1)
      .height(PiikTheme.CONTROL_DENSE_H)
      // The strip only has room for the conclusion; the full readings live in
      // the settings panel, so tapping the line is the shortest path to them.
      .onClick((): void => {
        this.openPanel(PANEL_SETTINGS);
      })

      // One action, not two. 交流 used to sit here as a peer of 设置, which gave a
      // rarely-used page the same visual weight as the only way into the App's
      // configuration — and put a button on the dock that did not change when
      // the settings sheet behind it did. It lives inside the sheet now, on the
      // same page as the tip jar.
      //
      // `active` is simply "a panel is open": with one button there is no page
      // to disambiguate, and the pressed state now means what its label says.
      this.StripAction('设置', this.settingsOpen,
        (): void => {
          this.togglePanel(PANEL_SETTINGS);
        })
    }
    .width('100%')
    .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
      top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_S })
  }

  /**
   * The strip's own glass.
   *
   * Drawn as a separate layer behind the buttons for the same reason as the
   * panels: the strip is a Row, and a material on a Row only renders inside a
   * Navigation title bar or a bottom TabBar. The tint is denser than a panel's
   * because the strip carries small monospace text that has to stay readable
   * against whatever the room happens to be showing underneath.
   */
  @Builder
  StatusStripGlass() {
    Toggle({ type: ToggleType.Button, isOn: false })
      .width(LayoutPolicy.matchParent)
      .height(LayoutPolicy.matchParent)
      .backgroundColor(Color.Transparent)
      .enabled(false)
      .focusable(false)
      .accessibilityLevel('no')
      .hitTestBehavior(HitTestMode.None)
      .attributeModifier(new PiikMaterialModifier(0, this.pal.STRIP_TINT, this.pal.LIGHT_EFFECT, BlurStyle.Thick))
  }

  /**
   * True while one of the bottom panels is open.
   *
   * The failure and load-error banners are full-window layers drawn after the
   * panels, so leaving them up would hide the panel a banner button just opened.
   */
  private panelVisible(): boolean {
    return this.logOpen || this.checkOpen || this.settingsOpen;
  }

  /**
   * True while the brand mark should be covering the page.
   *
   * The sequence this has to get right: the runtime starts, a destination is
   * chosen, the Web component is created, the document parses, the bundle runs,
   * and only then is there anything worth looking at. The view is kept up for
   * all of it and withdrawn at the first of: a first paint (the honest signal),
   * the end of the page load (a fallback for pages that never report one), or a
   * load error (where the error banner takes over instead).
   */
  private showLoading(): boolean {
    if (this.failed) {
      // A failed start keeps its own screen with the retry button — but only
      // while there is no page underneath to look at.
      return this.webSrc === '';
    }
    if (this.webSrc === '') {
      return true;
    }
    // A start that failed early would otherwise cut the animation off mid-stroke
    // and hand over to the error banner. Both screens are the same colour, so
    // waiting out the floor costs nothing and keeps the failure from looking like
    // a rendering fault.
    if (this.webError !== '') {
      return !this.splashFloorPassed;
    }
    // Two independent reasons to keep the curtain up: the page is not readable
    // yet, or it is readable but the mark has not finished introducing itself.
    // The second is the floor, not a fixed delay — the moment it passes, a ready
    // page takes over with no further wait.
    return !this.webLoaded || !this.splashFloorPassed;
  }

  /**
   * Green running, amber starting, red failed, grey otherwise.
   *
   * Reads the state the one-second tick already fetched instead of asking the
   * runtime again. It used to call `PiikBridge.state()` — a synchronous
   * cross-language call — from inside `build()`, so every re-render for any
   * reason (a rate update, a scroll report, a panel opening) paid for a NAPI
   * round trip to colour a 7 vp dot. The tick refreshes `linkState` a second
   * ahead of the display, which is far finer than a status dot needs.
   */
  private statusDotColor(): string {
    const state: number = this.linkState;
    if (state === 2) {
      return this.pal.LIVE;
    }
    if (state === 3) {
      return this.pal.DANGER;
    }
    if (state === 1) {
      return this.pal.WARN;
    }
    return this.pal.MUTED;
  }

  @Builder
  CheckPanel() {
    Stack() {
      PiikGlassLayer({ radius: PiikTheme.RADIUS, tint: this.pal.PAPER_TINT })
      Column({ space: PiikTheme.SPACE_S }) {
      Row({ space: PiikTheme.SPACE_S }) {
        Text('功能自检')
          .fontSize(15)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
          .layoutWeight(1)
        Text(this.checkRunning ? '检查中…' : '重新检查')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.checkRunning ? this.pal.MUTED : this.pal.INK)
          .backgroundColor(this.checkRunning ? this.pal.WALL_2 : this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_PILL)
          .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
          .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
            top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
          // Same 24.7vp pill as the sheet header; see the note there.
          .height(PiikTheme.CONTROL_H)
          .onClick((): void => {
            this.runSelfCheck();
          })
        Text('关闭')
          .fontSize(12)
          .fontWeight(FontWeight.Medium)
          .fontColor(this.pal.INK)
          .backgroundColor(this.pal.WALL_2)
          .borderRadius(PiikTheme.RADIUS_PILL)
          .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
          .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
            top: PiikTheme.SPACE_XS, bottom: PiikTheme.SPACE_XS })
          // Same 24.7vp pill as the sheet header; see the note there.
          .height(PiikTheme.CONTROL_H)
          .onClick((): void => {
            this.closePanel();
          })
      }
      .width('100%')

      if (this.checkSummary !== '') {
        Row({ space: PiikTheme.SPACE_S }) {
          Text(this.checkSummary)
            .fontSize(11)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.checkItems.some((item: PiikCheckItem): boolean => item.status === 'fail')
              ? this.pal.DANGER : this.pal.LIVE)
          Text(this.checkAt)
            .fontSize(10)
            .fontColor(this.pal.MUTED)
            .fontFamily(PiikTheme.MONO)
            .layoutWeight(1)
            .textAlign(TextAlign.End)
        }
        .width('100%')
      }

      if (this.checkItems.length === 0) {
        Text(this.checkRunning ? '正在逐项探测本机端口与资源…' : '尚未检查。')
          .fontSize(12)
          .fontColor(this.pal.MUTED)
          .width('100%')
          .padding({ top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_M })
      }

      List({ space: PiikTheme.SPACE_XS }) {
        ForEach(this.checkItems, (item: PiikCheckItem): void => {
          ListItem() {
            Row({ space: PiikTheme.SPACE_S }) {
              Text(this.checkStatusMark(item.status))
                .fontSize(9)
                .fontWeight(FontWeight.Medium)
                .fontFamily(PiikTheme.MONO)
                .fontColor(this.checkStatusColor(item.status))
                .backgroundColor(this.levelTint(this.checkStatusLevel(item.status)))
                .borderRadius(4)
                .padding({ left: 5, right: 5, top: 1, bottom: 1 })
                .width(44)
                .textAlign(TextAlign.Center)
              Column({ space: 1 }) {
                Text(item.name)
                  .fontSize(12)
                  .fontColor(this.pal.INK)
                  .fontFamily(PiikTheme.MONO)
                Text(item.detail)
                  .fontSize(10)
                  .fontColor(this.pal.MUTED)
                  .maxLines(3)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
              }
              .layoutWeight(1)
              .alignItems(HorizontalAlign.Start)
            }
            .width('100%')
            .alignItems(VerticalAlign.Top)
          }
        }, (item: PiikCheckItem, index: number): string => `${index}-${item.name}-${item.status}`)
      }
      .layoutWeight(1)
      .width('100%')
      .scrollBar(BarState.Auto)
      }
      .width(this.contentWidth())
      .height('100%')
      .padding({ left: PiikTheme.SPACE_L, right: PiikTheme.SPACE_L,
        top: PiikTheme.SPACE_M, bottom: PiikTheme.SPACE_M })
    }
    .width('100%')
    .height(this.panelHeight(PANEL_SHARE_CHECK))
    .borderRadius({ topLeft: PiikTheme.RADIUS, topRight: PiikTheme.RADIUS })
    .shadow(panelShadowFor(this.scheme === PiikScheme.DARK))
    .clip(true)
  }

  /** Maps a check status onto the log colour buckets so tints stay consistent. */
  private checkStatusLevel(status: string): string {
    if (status === 'pass') {
      return 'info';
    }
    if (status === 'warn') {
      return 'warn';
    }
    if (status === 'fail') {
      return 'error';
    }
    return 'debug';
  }

  private checkStatusMark(status: string): string {
    if (status === 'pass') {
      return 'OK';
    }
    if (status === 'warn') {
      return 'WARN';
    }
    if (status === 'fail') {
      return 'FAIL';
    }
    return 'SKIP';
  }

  private checkStatusColor(status: string): string {
    if (status === 'pass') {
      return this.pal.LIVE;
    }
    if (status === 'warn') {
      return this.pal.WARN;
    }
    if (status === 'fail') {
      return this.pal.DANGER;
    }
    return this.pal.MUTED;
  }

  @Builder
  LoadingView() {
    Column({ space: PiikTheme.SPACE_L }) {
      // The mark draws itself, blinks once, then keeps blinking on its own
      // cycle. It replaces a static icon plus a spinner: the animation is
      // already a heartbeat, and a second, evenly-paced spinner next to it reads
      // as two systems disagreeing about whether the App is working.
      //
      // This is the first thing on screen — the system start window above it is
      // deliberately a flat colour — so it is sized as a launch mark, not as an
      // inline icon. 96 vp read as a stamp on a 1256 px tablet.
      PiikBrandMark({ markSize: 120, markMotion: BrandMotion.LOOP })
      // The status is cleared once the runtime is READY, but this view stays up
      // until the page has actually painted — so the empty string is a real
      // state here, not a missing one, and it needs its own wording.
      Text(this.status === '' ? '正在载入界面…' : this.status)
        .fontSize(14)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.failed ? this.pal.DANGER : this.pal.MUTED)
        .textAlign(TextAlign.Center)
        .padding({ left: 32, right: 32 })
      // Same two actions as the failure overlay: a start that never reaches
      // READY must not leave the user with only an animation and no way out.
      //
      // They are conditional because a healthy start does not need them. Two
      // buttons under a one-second logo read as "this needs fixing", which is
      // exactly backwards. A failure shows them at once — nothing is coming —
      // and a merely slow start reaches them after SPLASH_SLOW_MS.
      if (this.failed || this.splashSlow) {
        Row({ space: PiikTheme.SPACE_M }) {
          Text(this.failed ? '重试' : '连接设置')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.pal.SELECTED_INK)
            .backgroundColor(this.pal.SELECTED)
            .borderRadius(PiikTheme.RADIUS_PILL)
            .border({ width: PiikTheme.BORDER, color: this.pal.SELECTED })
            .height(PiikTheme.CONTROL_H)
            .padding({ left: PiikTheme.SPACE_XL, right: PiikTheme.SPACE_XL })
            .textAlign(TextAlign.Center)
            .onClick((): void => {
              if (this.failed) {
                // A manual retry is a fresh attempt, so the next page failure is
                // allowed to fall back again.
                this.siteFallbackDone = false;
                this.restartRuntime(this.configuredSite);
                return;
              }
              this.openPanel(PANEL_SETTINGS);
            })
          Text('查看日志')
            .fontSize(13)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.pal.INK)
            .backgroundColor(this.pal.WALL_2)
            .borderRadius(PiikTheme.RADIUS_PILL)
            .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
            .height(PiikTheme.CONTROL_H)
            .padding({ left: PiikTheme.SPACE_XL, right: PiikTheme.SPACE_XL })
            .textAlign(TextAlign.Center)
            .onClick((): void => {
              this.openLog();
            })
        }
        .transition(TransitionEffect.OPACITY.animation({ duration: 200, curve: Curve.EaseOut }))
      }
    }
    .justifyContent(FlexAlign.Center)
    .alignItems(HorizontalAlign.Center)
    .width('100%')
    .height('100%')
    // It is layered over the page, not swapped for it, so it has to paint its
    // own background or the half-loaded page shows through.
    .backgroundColor(this.pal.WALL)
    // The fade-out only exists because this view and the page coexist for a
    // moment; see showLoading() and the Stack below.
    .transition(TransitionEffect.OPACITY.animation({ duration: 220, curve: Curve.EaseOut }))
  }

  build() {
    Stack({ alignContent: Alignment.Bottom }) {
      // The system background and the ArkWeb surface are the same colour, so a
      // resize or a page repaint never flashes a black frame.
      Column() {
        // Layered, not swapped. With if/else the loading view is destroyed on
        // the very frame the Web component is created, so there is nothing left
        // to fade out and the screen cuts. Keeping both alive lets the curtain
        // lift; the Stack order already has the page underneath.
        Stack() {
          if (this.webSrc !== '') {
            Web({ src: this.webSrc, controller: this.controller })
            .javaScriptAccess(true)
            .domStorageAccess(true)
            .mixedMode(MixedMode.All)
            // Follows the shell's scheme instead of being pinned to dark.
            //
            // This was `WebDarkMode.On` with `forceDarkAccess(false)`, which was
            // correct while the shell had only a dark scheme: it told the engine
            // that *this page is dark*, so form controls, scrollbars and the
            // canvas background it draws before CSS loads all matched. Pinned, it
            // becomes the bug the moment the shell can be light — the page would
            // keep drawing dark scrollbars and a dark canvas under a light UI.
            //
            // `forceDarkAccess` stays false: the room ships its own palette and
            // an algorithmically inverted page is worse than a mismatched one.
            .darkMode(this.scheme === PiikScheme.DARK ? WebDarkMode.On : WebDarkMode.Off)
            .forceDarkAccess(false)
            // Repaints the surface behind the document. Without it the area the
            // page has not painted yet keeps the previous scheme's colour, which
            // is visible during a scheme switch as a band at the edge.
            .backgroundColor(this.pal.WALL)
            // Every injected script, in one place; see web/WebScripts.ets. The
            // array is a module constant so the Web node is never re-created
            // because a literal was rebuilt.
            .javaScriptOnDocumentStart(PAGE_SCRIPTS)
            .onConsole((event: OnConsoleEvent) => {
              const message: string = event.message.getMessage();
              hilog.info(DOMAIN, TAG, 'web: %{public}s', message);
              // The probe exists so the phone can be diagnosed without a cable;
              // mirroring it into page state is the only way it becomes visible
              // there.
              const at: number = message.indexOf(PROBE_PREFIX);
              if (at >= 0) {
                const text: string = message.substring(at + PROBE_PREFIX.length).trim();
                if (text.indexOf('loopback=') === 0) {
                  this.webProbePorts = text;
                } else {
                  this.webProbeFlags = text;
                }
                return false;
              }
              // The page reports scrolling under its own prefix. Handled before
              // the probe branch so one line cannot be read as the other.
              const scrollAt: number = message.indexOf(SCROLL_PREFIX);
              if (scrollAt >= 0) {
                this.onPageScroll(message.substring(scrollAt + SCROLL_PREFIX.length).trim() === '1');
                return false;
              }
              // Link numbers, once a second. Dropped silently when the page never
              // installed the shim: the panel shows "—" and nothing breaks.
              const statsAt: number = message.indexOf(STATS_PREFIX);
              if (statsAt >= 0) {
                this.applyLinkStats(message.substring(statsAt + STATS_PREFIX.length).trim());
                return false;
              }
              return false;
            })
            // The App is the primary surface. Only a URL it cannot render — a
            // different origin, or a scheme the system owns — goes to the
            // browser; everything inside the room stays here.
            .onLoadIntercept((event: OnLoadInterceptEvent) => {
              const target: string = event.data.getRequestUrl();
              if (this.isInternalUrl(target)) {
                return false;
              }
              hilog.info(DOMAIN, TAG, 'external link handed to the system: %{public}s', target);
              this.openExternally(target);
              return true;
            })
            .onScreenCaptureRequest((event: OnScreenCaptureRequestEvent) => {
              // Kept as a last resort: if a page still reaches getDisplayMedia,
              // ArkWeb offers no window choice, so deny rather than silently
              // capture the whole screen. The UI already prefers the native path.
              hilog.info(DOMAIN, TAG, 'web screen capture request denied origin=%{public}s',
                event.handler.getOrigin());
              event.handler.deny();
            })
            .onPermissionRequest((event: OnPermissionRequestEvent) => {
              // Commentary microphone and camera prompts from getUserMedia.
              //
              // Granting unconditionally here defeated the point of the gate:
              // the page could hand out the microphone before the user had ever
              // seen the privacy pop-up. The privacy check runs first now, and
              // only its answer decides the grant. It resolves immediately when
              // consent already exists, so the common path is unchanged.
              this.ensurePrivacyConsent().then((accepted: boolean): void => {
                if (accepted) {
                  event.request.grant(event.request.getAccessibleResource());
                  return;
                }
                hilog.info(DOMAIN, TAG, 'web permission denied: no privacy consent');
                event.request.deny();
              });
            })
            // A failed request paints nothing, which reads as a hung runtime.
            // Both callbacks feed the same banner so the cause is on screen.
            //
            // Only the main frame counts. Subresources fail for reasons that do
            // not affect the page at all — a missing favicon, an optional font, a
            // tracker the network blocked — and ArkWeb reports them through the
            // same callback. Treating one as a page failure covered a perfectly
            // usable room with the reload banner, which is the "页面未能加载"
            // screen that appeared while the room was in fact running.
            .onErrorReceive((event: OnErrorReceiveEvent) => {
              if (!event.request.isMainFrame()) {
                hilog.debug(DOMAIN, TAG, 'subresource load failed: %{public}s',
                  event.request.getRequestUrl());
                return;
              }
              const error = event.error;
              const detail: string = `${error.getErrorCode()} ${error.getErrorInfo()}`;
              hilog.error(DOMAIN, TAG, 'web load failed: %{public}s %{public}s', event.request.getRequestUrl(), detail);
              this.webError = `页面加载失败：${detail}`;
              this.webLoaded = false;
              // A site that cannot be reached at all is not worth a reload
              // banner: the room this device can host itself is one tap away,
              // and the fallback is what makes the App usable offline.
              this.fallbackToLocal(detail);
            })
            .onHttpErrorReceive((event: OnHttpErrorReceiveEvent) => {
              const response = event.response;
              const code: number = response.getResponseCode();
              if (code < 400) {
                return;
              }
              // A 404 on an image or a manifest is not a broken page. The
              // document itself answering 4xx/5xx is.
              if (!event.request.isMainFrame()) {
                hilog.debug(DOMAIN, TAG, 'subresource http %{public}d for %{public}s', code,
                  event.request.getRequestUrl());
                return;
              }
              hilog.error(DOMAIN, TAG, 'web http %{public}d for %{public}s', code, event.request.getRequestUrl());
              this.webError = `页面返回 ${code}：${event.request.getRequestUrl()}`;
              this.webLoaded = false;
              // A site answering 5xx is down; 4xx on the document itself means
              // the path this App was told to open is gone. Neither is fixed by
              // retrying the same URL, so the local room takes over once.
              this.fallbackToLocal(`HTTP ${code}`);
            })
            .onPageEnd((event: OnPageEndEvent) => {
              hilog.info(DOMAIN, TAG, 'web page end: %{public}s', event.url);
              // The document has parsed, but that is not the same as "pixels
              // exist". Kept as the fallback for pages that never report a
              // first paint; see onFirstContentfulPaint below.
              this.webLoaded = true;
              // Document-start injection is configured before the first load, so
              // this is a second chance for a document that arrived without a
              // navigation — a restored page, or a reload the page started
              // itself. The script is idempotent, so re-running it costs one
              // no-op when it already applied.
              this.controller.runJavaScript(PI_1_HIDE_BROWSER_CAPTURE)
                .catch((error: BusinessError): void => {
                  hilog.debug(DOMAIN, TAG, 'hide script re-injection skipped: %{public}s', error.message);
                });
              // A later navigation may have succeeded; only a load error that is
              // still current keeps the banner up.
              if (this.webError !== '' && this.webError.indexOf('页面加载失败') === 0) {
                this.webError = '';
              }
              // The page has just painted with whatever scheme it was built
              // with; this is the first moment its DOM can be told otherwise.
              this.syncWebTheme(this.scheme);
            })
            // The one signal that the surface is not blank. `onPageEnd` fires
            // when parsing is done, which for a single-page app is well before
            // the bundle has mounted and painted anything — lifting the curtain
            // there is exactly the white flash this view was supposed to cover.
            .onFirstContentfulPaint((event: OnFirstContentfulPaintEvent) => {
              hilog.info(DOMAIN, TAG, 'web first paint after %{public}d ms',
                event.firstContentfulPaintMs);
              this.webLoaded = true;
            })
            .width('100%')
            .height('100%')
            .backgroundColor(this.pal.WALL)
          }
          // Drawn over the page rather than instead of it, and only while
          // showLoading() says the page is not worth looking at yet.
          if (this.showLoading()) {
            this.LoadingView()
          }
        }
        .width('100%')
        .height('100%')
      }
      .width('100%')
      .height('100%')
      .backgroundColor(this.pal.WALL)

      if (this.logOpen) {
        this.LogPanel()
      }
      if (this.checkOpen) {
        this.CheckPanel()
      }
      if (this.settingsOpen) {
        this.SettingsPanel()
      }
      // A page that failed to load renders as an empty ArkWeb surface. Without
      // this banner the App looks frozen while the runtime is fine; with it the
      // cause and a reload path are both on screen.
      //
      // It is drawn after the panels, so an open panel would be covered — and the
      // banner's own "查看日志" button would look dead. Any open panel wins:
      // the strip stays reachable and the banner comes back when it is closed.
      if (this.webError !== '' && !this.failed && !this.panelVisible()) {
        Column({ space: PiikTheme.SPACE_M }) {
          Text('页面未能加载')
            .fontSize(16)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.pal.INK)
          Text(this.webError)
            .fontSize(12)
            .fontColor(this.pal.MUTED)
            .textAlign(TextAlign.Center)
            .maxLines(4)
            .textOverflow({ overflow: TextOverflow.Ellipsis })
          Row({ space: PiikTheme.SPACE_M }) {
            Text('重新加载')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.pal.SELECTED_INK)
              .backgroundColor(this.pal.SELECTED)
              .borderRadius(PiikTheme.RADIUS_PILL)
              .border({ width: PiikTheme.BORDER, color: this.pal.SELECTED })
              .height(PiikTheme.CONTROL_H)
              .padding({ left: PiikTheme.SPACE_XL, right: PiikTheme.SPACE_XL })
              .textAlign(TextAlign.Center)
              .onClick((): void => {
                this.reloadPage();
              })
            Text('查看日志')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.pal.INK)
              .backgroundColor(this.pal.WALL_2)
              .borderRadius(PiikTheme.RADIUS_PILL)
              .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
              .height(PiikTheme.CONTROL_H)
              .padding({ left: PiikTheme.SPACE_XL, right: PiikTheme.SPACE_XL })
              .textAlign(TextAlign.Center)
              .onClick((): void => {
                this.openLog();
              })
          }
        }
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
        .width('100%')
        .height('100%')
        .padding(PiikTheme.SPACE_XL)
        .backgroundColor(this.pal.WALL)
      }
      // A failure after the page is up would otherwise be invisible: ArkWeb keeps
      // showing the last painted room while the runtime behind it is gone. The
      // overlay is what makes "the room stopped" visible instead of a frozen UI.
      if (this.failed && this.entryUrl !== '' && !this.panelVisible()) {
        Column({ space: PiikTheme.SPACE_M }) {
          Text('连接已中断')
            .fontSize(16)
            .fontWeight(FontWeight.Medium)
            .fontColor(this.pal.INK)
          Text(this.status)
            .fontSize(12)
            .fontColor(this.pal.MUTED)
            .textAlign(TextAlign.Center)
          Row({ space: PiikTheme.SPACE_M }) {
            Text('查看日志')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.pal.INK)
              .backgroundColor(this.pal.WALL_2)
              .borderRadius(PiikTheme.RADIUS_PILL)
              .border({ width: PiikTheme.BORDER, color: this.pal.CONTROL_EDGE })
              .height(PiikTheme.CONTROL_H)
              .padding({ left: PiikTheme.SPACE_XL, right: PiikTheme.SPACE_XL })
              .textAlign(TextAlign.Center)
              .onClick((): void => {
                this.openLog();
              })
            Text('重新连接')
              .fontSize(13)
              .fontWeight(FontWeight.Medium)
              .fontColor(this.pal.SELECTED_INK)
              .backgroundColor(this.pal.SELECTED)
              .borderRadius(PiikTheme.RADIUS_PILL)
              .border({ width: PiikTheme.BORDER, color: this.pal.SELECTED })
              .height(PiikTheme.CONTROL_H)
              .padding({ left: PiikTheme.SPACE_XL, right: PiikTheme.SPACE_XL })
              .textAlign(TextAlign.Center)
              .onClick((): void => {
                this.restartRuntime(this.configuredSite);
              })
          }
        }
        .justifyContent(FlexAlign.Center)
        .alignItems(HorizontalAlign.Center)
        .width('100%')
        .height('100%')
        .padding(PiikTheme.SPACE_XL)
        .backgroundColor(this.pal.WALL)
      }

      // The strip sits above the navigation bar, and the extra inset below it is
      // painted with the panel colour rather than left to the window background.
      Column() {
        // Floating dock: the bar is a rounded sheet inset from both edges rather
        // than a band welded to the bottom. A band reads as browser chrome and
        // eats the room's last 40 vp on every page; a dock reads as something
        // laid *over* the room, which is what makes the material legible as
        // glass instead of as a grey stripe.
        //
        // The whole dock — material, strip, sheen — travels and fades as one
        // unit, so the notice cannot be left behind when the strip hides and the
        // sheen cannot be left floating over an empty page.
        //
        // Layers, bottom to top: the system material, the strip's own content,
        // then the sheen. The sheen has to be topmost because it is what the eye
        // reads as a reflection *on* the pane; underneath the text it would only
        // wash the text out.
        Stack({ alignContent: Alignment.TopStart }) {
          Column() {
            // A fallback is a silent change of destination unless it says so.
            // The line sits above the strip, in warning colour, and clears
            // itself once the user is back on the site or dismisses it.
            if (this.fallbackNotice !== '') {
              Text(this.fallbackNotice)
                .fontSize(10)
                .fontColor(this.pal.WARN)
                .width('100%')
                .maxLines(2)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
                .padding({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
                  top: PiikTheme.SPACE_S })
                .onClick((): void => {
                  this.fallbackNotice = '';
                })
            }
            if (this.diagnostic !== '') {
              // The glass sits under the strip's controls, in its own Stack,
              // because a material on the Row itself does not render outside a
              // Navigation title bar or a bottom TabBar.
              Stack() {
                this.StatusStripGlass()
                this.StatusStrip()
              }
              .width('100%')
              .clip(true)
              .borderRadius(PiikTheme.RADIUS)
            }
          }
          .width('100%')

          // The specular sheen. A material filters what is behind it but adds no
          // light of its own, so on a dark room the dock stayed a dark rectangle
          // however good the blur was — the blur was there, it just had nothing
          // bright to reveal. This is the light: brightest along the top edge and
          // gone by the bar's midline.
          //
          // A fixed height rather than a percentage: the dock's height comes
          // from its content, so a percentage child would be measured against a
          // size that is still being computed from that same child.
          Column()
            .width('100%')
            .height(STRIP_SHEEN_H)
            .linearGradient({
              angle: 180,
              colors: [[this.pal.SHEEN_TOP, 0], [this.pal.SHEEN_END, 1]]
            })
            .hitTestBehavior(HitTestMode.None)
        }
        .width(this.stripWidth())
        .margin({ left: PiikTheme.SPACE_M, right: PiikTheme.SPACE_M,
          bottom: PiikTheme.SPACE_S })
        .clip(true)
        .borderRadius(PiikTheme.RADIUS)
        // A hairline of light along the top edge. The material's own rim is
        // suppressed in PiikMaterial, and without a specular edge a translucent
        // sheet over a dark page reads as a shadow rather than as glass.
        .border({ width: 1, color: this.pal.RIM })
        // Lifted off the page. A dock that is inset but not shaded reads as a
        // painted band on the room; the shadow is what says it is lying on top.
        .shadow({ radius: 26, color: this.pal.SHADOW_FLOAT, offsetX: 0, offsetY: 10 })
        .translate({ y: this.stripHidden ? this.stripTravel() : 0 })
        .opacity(this.stripHidden ? 0 : 1)
        // Out of the way means out of the touch tree too: at opacity 0 the dock
        // still owns its rectangle, and a tap meant for the page below would
        // land on an invisible 设置 button.
        .hitTestBehavior(this.stripHidden ? HitTestMode.None : HitTestMode.Default)
        .animation({ duration: 220, curve: Curve.FastOutSlowIn })

        // Reserved space for the navigation bar. Drawing it in the same colour as
        // the strip is what removes the black band along the bottom edge.
        //
        // Deliberately not animated: it is the window's own edge, so sliding it
        // would uncover unpainted black for the length of the animation.
        Row()
          .width('100%')
          .height(this.bottomInset)
          .backgroundColor(this.pal.WALL_2)
      }
      .width('100%')
      // 面板打开时整条 dock 不参与触摸命中。
      //
      // 这一条是"设置面板滚不动"的真正原因，找了很久，因为现象太像布局问题：
      // dumpLayout 里 Scroll 报告视口 920、内容 1610，scrollable=true，但所有
      // 拖动都没有位移；onScroll/onDidScroll 一次都不触发。
      //
      // 直到给 List 加 onTouch 打点才发现：拖动的 touch 事件根本没进组件。
      // 再用坐标反查命中节点，起点 (1100,1400) 命中的是这条 dock 的 Column
      // ([76,1353][2166,1469]) —— 它在本 build() 里绘制于 SettingsPanel 之后，
      // 也就是盖在面板上面，吃掉了落在这一横带里的所有触摸。面板底部正好被它
      // 遮住 116vp，于是"从面板下半部往上拖"永远无效，"点上半部的按钮"却正常。
      //
      // 面板可见时让 dock 退出命中树，是修在根上：面板本来就盖住了它，看不见
      // 的东西不该还能接收触摸。默认 Default 保持关闭面板后底栏可用。
      .hitTestBehavior(this.panelVisible() ? HitTestMode.None : HitTestMode.Default)
    }
    .backgroundColor(this.pal.WALL)
    .width('100%')
    .height('100%')
    // Both edges: the Web surface must reach the physical bottom, otherwise the
    // band the navigation bar reserves stays unpainted and reads as a black
    // strip. The status strip then pads itself by the measured inset so it is
    // never hidden behind that bar.
    .expandSafeArea([SafeAreaType.SYSTEM], [SafeAreaEdge.TOP, SafeAreaEdge.BOTTOM])
  }
}