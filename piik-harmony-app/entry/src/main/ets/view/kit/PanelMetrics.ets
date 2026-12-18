/**
 * Panel geometry: the numbers three overlays have to agree on.
 *
 * The log panel, the settings sheet and the self-check report are three
 * separately-built `Column`s that must read as the same kind of surface. Their
 * heights came from one formula that lived on the page, and their shadow was a
 * literal repeated in each — this module is the one place they can drift from.
 *
 * The height rule is a pure function rather than a method on the page for a
 * reason worth stating: it is the rule the layout depends on most and the one
 * hardest to eyeball as correct. As a function of (share, window height, insets)
 * it can be reasoned about on its own, and every panel gets the same answer for
 * the same window instead of each holding its own copy of the formula.
 */

/** Share of the window each panel covers. */
export const PANEL_SHARE_LOG: number = 0.78;
export const PANEL_SHARE_SHEET: number = 0.72;
export const PANEL_SHARE_CHECK: number = 0.62;

/** Fallback window height, used only before the first measurement arrives. */
const FALLBACK_WINDOW_H: number = 640;
/** A window below this is a phone in landscape or a deliberately small window. */
const SHORT_WINDOW_H: number = 560;
/** How much extra the short-window case adds, and where it stops. */
const SHORT_WINDOW_BONUS: number = 0.18;
const SHORT_WINDOW_CAP: number = 0.94;
/** Above this the panel stops growing: a reading measure, not a wall of glass. */
const TALL_WINDOW_H: number = 900;
const READING_MEASURE_H: number = 720;
/** The top inset is only trusted once it is clearly a real status-bar band. */
const TOP_INSET_MIN: number = 200;

/**
 * The shadow every panel wears; the visual signature that ties them together.
 *
 * Two schemes, two shadows, and the difference is not cosmetic. On the dark wall
 * a 40% black shadow is what separates a panel from the page behind it — there
 * is little else to see, since both surfaces are dark. On the light wall the
 * same shadow reads as a dirty smudge: #F3F5F8 is bright, and a heavy black
 * drop under a white panel looks like a printing artefact rather than depth. The
 * light value is therefore weaker and cooler, and the panel leans on its rim
 * instead.
 */
export class PiikPanelShadow {
  readonly radius: number = 24;
  readonly color: string;
  readonly offsetY: number;

  constructor(color: string, offsetY: number) {
    this.color = color;
    this.offsetY = offsetY;
  }
}

/**
 * The panel shadow for a scheme.
 *
 * A function rather than one shared constant because the two are different
 * shadows, not one with an alpha: the light scheme also pulls the offset in, so
 * the panel reads as sitting closer to the page.
 */
export function panelShadowFor(dark: boolean): PiikPanelShadow {
  return dark ? new PiikPanelShadow('#66000000', -6) : new PiikPanelShadow('#2E24354E', -4);
}

/**
 * Height of a bottom panel, in vp.
 *
 * A fixed percentage is wrong on every form factor except the one it was tuned
 * on: 78% of a phone in landscape is a strip three lines tall, 78% of a desktop
 * window is a wall of empty space, and on a tablet the panel can stop short of
 * the bottom because the window is much taller than the content.
 *
 *   - the window is layout-fullscreen, so the raw height includes the status-bar
 *     band. Working from what is left below the top inset keeps the panel's own
 *     header off a camera cutout without changing the intended proportion;
 *   - a short window gets a larger share, because a percentage of a small number
 *     is the problem;
 *   - a tall window stops at a reading measure;
 *   - the bottom inset is added back, so the panel's own footer is never under
 *     the navigation bar.
 */
export function panelHeightFor(
  share: number, windowHeight: number, topInset: number, bottomInset: number): number {
  const height: number = windowHeight > 0 ? windowHeight : FALLBACK_WINDOW_H;
  const usable: number = height - topInset > TOP_INSET_MIN ? height - topInset : height;
  const effective: number = usable < SHORT_WINDOW_H
    ? Math.min(SHORT_WINDOW_CAP, share + SHORT_WINDOW_BONUS)
    : share;
  const ceiling: number = usable > TALL_WINDOW_H ? READING_MEASURE_H : usable;
  const wanted: number = usable * effective;
  const capped: number = wanted > ceiling ? ceiling : wanted;
  return capped + bottomInset;
}