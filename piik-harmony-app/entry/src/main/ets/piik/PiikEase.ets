/**
 * CSS `cubic-bezier()` and keyframe sampling, for the brand mark.
 *
 * The brand animation is defined in CSS on the web side (site/assets/
 * brand-motion.css), and every value in it — the over-shooting sparkle curve,
 * the 34%/38% blink window, the delay on the second sparkle — has to land on the
 * same frame here. Reimplementing it with ArkUI's declarative animation would
 * mean translating each of those into a separate `animateTo` call and hoping the
 * schedulers agree; expressing the curve itself means the HarmonyOS canvas can
 * evaluate the same functions the browser does and only the drawing differs.
 *
 * Nothing here touches ArkUI, so it can be unit-checked by re-running the same
 * expressions under node.
 */

/**
 * A cubic Bézier easing curve, evaluated the way CSS evaluates one.
 *
 * CSS gives the curve as two control points; x is time and y is progress. The
 * browser inverts x to find the parameter u where the curve's x equals the
 * elapsed fraction, then reads y at that u. That inversion is what this does,
 * by bisection — the curve is monotonic in x for any easing a person would
 * write, and 24 halvings put the error below 1e-7, far under one 60 Hz frame of
 * progress.
 */
export class PiikEase {
  private x1: number;
  private y1: number;
  private x2: number;
  private y2: number;

  constructor(x1: number, y1: number, x2: number, y2: number) {
    this.x1 = x1;
    this.y1 = y1;
    this.x2 = x2;
    this.y2 = y2;
  }

  /**
   * Elapsed fraction in [0,1] → eased progress.
   *
   * The result is deliberately not clamped: `.3, 1.45, .45, 1` overshoots past
   * 1 in the middle, and that overshoot is the whole reason the sparkle appears
   * to pop. Callers that need a bounded value clamp it themselves.
   */
  at(p: number): number {
    if (!(p > 0)) {
      return 0;
    }
    if (p >= 1) {
      return 1;
    }
    let low: number = 0;
    let high: number = 1;
    let u: number = p;
    for (let i = 0; i < 24; i++) {
      u = (low + high) / 2;
      if (PiikEase.axis(u, this.x1, this.x2) < p) {
        low = u;
      } else {
        high = u;
      }
    }
    return PiikEase.axis(u, this.y1, this.y2);
  }

  /** One axis of a cubic Bézier from (0,0) to (1,1) with controls a,b. */
  private static axis(u: number, a: number, b: number): number {
    const v: number = 1 - u;
    return 3 * v * v * u * a + 3 * v * u * u * b + u * u * u;
  }
}

/** The four curves brand-motion.css actually uses, by name. */
export class PiikEaseSet {
  /** `lr-brand-draw` — slow to start, then a quick sweep. */
  static readonly DRAW: PiikEase = new PiikEase(0.45, 0.05, 0.35, 1);
  /** `lr-brand-sparkle` — overshoots, which is what makes the pop readable. */
  static readonly SPARKLE: PiikEase = new PiikEase(0.3, 1.45, 0.45, 1);
  /** CSS `ease-out`. */
  static readonly OUT: PiikEase = new PiikEase(0, 0, 0.58, 1);
  /** CSS `ease-in-out`. */
  static readonly IN_OUT: PiikEase = new PiikEase(0.42, 0, 0.58, 1);
  /** CSS `linear`, for anything that must not bend. */
  static readonly LINEAR: PiikEase = new PiikEase(0, 0, 1, 1);
}

/** One keyframe: at progress `p`, the channel has value `v`. */
export class PiikKey {
  p: number;
  v: number;

  constructor(p: number, v: number) {
    this.p = p;
    this.v = v;
  }
}

/**
 * Samples a CSS keyframe track at progress `p`.
 *
 * The important detail is that `animation-timing-function` in CSS applies
 * *between* keyframes, not across the whole animation. A track that goes
 * 1 → 0 over 34%..38% eases in and out of that 40 ms alone; treating the curve
 * as a global remap would smear the blink across the whole 3.6 s.
 *
 * `keys` must be sorted and start at or before p=0 and end at or after p=1.
 */
export function sampleTrack(keys: PiikKey[], p: number, ease: PiikEase): number {
  if (keys.length === 0) {
    return 0;
  }
  if (p <= keys[0].p) {
    return keys[0].v;
  }
  const last: PiikKey = keys[keys.length - 1];
  if (p >= last.p) {
    return last.v;
  }
  for (let i = 0; i < keys.length - 1; i++) {
    const from: PiikKey = keys[i];
    const to: PiikKey = keys[i + 1];
    if (p < from.p || p > to.p) {
      continue;
    }
    const width: number = to.p - from.p;
    if (!(width > 0)) {
      // Two keys on the same stop: the later one wins, as in CSS.
      continue;
    }
    const t: number = ease.at((p - from.p) / width);
    return from.v + (to.v - from.v) * t;
  }
  return last.v;
}

/**
 * Clamps into [0,1].
 *
 * Needed for opacity rather than for progress: Canvas 2D *ignores* an assignment
 * of `globalAlpha` outside [0,1] instead of clamping it, so an over-shooting
 * curve would leave the previous alpha in place. That failure looks like "the
 * sparkles are all fully opaque, all the time", which is a long way from the
 * one-line cause.
 */
export function clamp01(v: number): number {
  if (!(v > 0)) {
    return 0;
  }
  if (v > 1) {
    return 1;
  }
  return v;
}

/**
 * Progress of `ms` through a window that starts at `delay` and is `duration`
 * long, clamped to [0,1].
 *
 * `delay` is subtracted rather than the caller computing `ms - delay` because
 * before the delay elapses the value has to be exactly 0, not negative: a
 * negative fraction fed to a Bézier would be clamped to 0 by `at()` anyway, but
 * a caller that multiplies by it (a dash offset, say) would go out of range.
 */
export function span(ms: number, duration: number, delay: number): number {
  if (!(duration > 0)) {
    return ms >= delay ? 1 : 0;
  }
  return clamp01((ms - delay) / duration);
}

/** Linear interpolation, for channels that are not eased through a key track. */
export function lerp(from: number, to: number, t: number): number {
  return from + (to - from) * t;
}

/** Degrees to radians, since Canvas rotates in radians and CSS in degrees. */
export function rad(degrees: number): number {
  return degrees * Math.PI / 180;
}