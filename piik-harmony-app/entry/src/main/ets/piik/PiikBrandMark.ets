import { displaySync } from '@kit.ArkGraphics2D';
import { accessibility } from '@kit.AccessibilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { PiikEase, PiikEaseSet, PiikKey, clamp01, rad, sampleTrack, span } from './PiikEase';
import { PiikTheme } from './PiikTheme';
import { PiikPalette } from './PiikPalette';

const DOMAIN: number = 0xFF10;
const TAG: string = 'PiikBrand';

/** How the mark behaves. `static` is the print version, with no motion at all. */
export class BrandMotion {
  static readonly STATIC: string = 'static';
  static readonly ONCE: string = 'once';
  static readonly LOOP: string = 'loop';
}

/**
 * Geometry, copied from the drawing in `piik-src/src/client/components/living/
 * BrandMark.tsx`. The viewBox is 32×32 and every coordinate below is in those
 * units — the canvas is scaled once so nothing here has to be converted.
 */
const VIEW: number = 32;
const STROKE: number = 2;
const STROKE_STILL: number = 2.4;
/** Frame rect: x=4 y=8 w=24 h=18 rx=4, as a rounded-rectangle perimeter. */
const FRAME_X: number = 4;
const FRAME_Y: number = 8;
const FRAME_W: number = 24;
const FRAME_H: number = 18;
const FRAME_R: number = 4;
const EYE_LEFT_X: number = 11.5;
const EYE_RIGHT_X: number = 21.35;
const EYE_Y: number = 16.5;
const EYE_R: number = 1.25;

/**
 * Path lengths, for the drawing phase.
 *
 * The SVG marks these paths `pathLength=1` and animates `stroke-dashoffset` from
 * 1 to 0, which normalises the dash to the path and needs no measurement at all.
 * Canvas has no equivalent — `setLineDash` takes absolute lengths — so the
 * browser's free lunch becomes six constants here. Each is computed from the
 * same geometry, not measured off a screenshot:
 *
 *   frame   2*(24-8) + 2*(18-8) + 2π*4              = 77.1327
 *   antenna 2 * |(11,4)-(16,8)|  = 2*√41            = 12.8062
 *   feet    2 * |(10,29)-(12,26)| = 2*√13           =  7.2111
 *   wink    cubic (19,17)→(23.7,17), controls ±1.8  =  5.5997
 *   sparkle outer, traced point by point            = 16.4918
 *   sparkle inner, traced point by point            =  9.5084
 */
const FRAME_LEN: number = 77.1327;
const ANTENNA_LEN: number = 12.8062;
const FEET_LEN: number = 7.2111;
const WINK_LEN: number = 5.5997;

/**
 * Fill-box centres, used as rotation and scale origins.
 *
 * CSS gets these for free with `transform-box: fill-box; transform-origin:
 * center`. Canvas has no such notion: a transform applies about the current
 * origin, so each animated part has to translate to its own centre, transform,
 * and translate back. These are the tight bounding-box centres of each group.
 */
const FACE_CX: number = 16.975;
const FACE_CY: number = 16.5;
const SPARK_TOP_CX: number = 25;
const SPARK_TOP_CY: number = 14.2;
const SPARK_LOW_CX: number = 25;
const SPARK_LOW_CY: number = 18.75;
/** `transform-origin: 16px 8px` on the antenna group, straight from the CSS. */
const ANTENNA_PIVOT_X: number = 16;
const ANTENNA_PIVOT_Y: number = 8;

/**
 * Timeline, read off `site/assets/brand-motion.css`.
 *
 * | t (ms)  | what happens                                             |
 * |---------|----------------------------------------------------------|
 * | 0→380   | the frame draws itself                                   |
 * | 260→520 | the antenna strokes on, after the frame is under way     |
 * | 360→580 | the feet stroke on                                       |
 * | 580     | the face pops in, 180 ms                                  |
 * | 580→2180| one 1.6 s gesture: blink, then two sparkles fly off      |
 * | 2180→   | the same gesture, looped on a 3.6 s cycle                |
 */
const FRAME_DRAW_MS: number = 380;
const ANTENNA_DELAY_MS: number = 260;
const ANTENNA_DRAW_MS: number = 260;
const FEET_DELAY_MS: number = 360;
const FEET_DRAW_MS: number = 220;
const DRAW_END_MS: number = 580;
const FACE_IN_MS: number = 180;
const INTRO_MS: number = 1600;
const INTRO_END_MS: number = DRAW_END_MS + INTRO_MS;
const LOOP_MS: number = 3600;
/**
 * The second sparkle runs 45 ms late in the intro and 90 ms late in the loop.
 * That is not a quirk: the loop is 2.25× the intro, so the offset is scaled to
 * keep the two sparkles the same visual distance apart at the faster cadence.
 */
const SPARK_DELAY_INTRO_MS: number = 45;
const SPARK_DELAY_LOOP_MS: number = 90;

/**
 * A frame budget for the elapsed-time accumulator.
 *
 * `displaySync` reports the arrival time of each frame. The epoch it counts from
 * is not specified, so absolute values cannot be compared against anything but
 * each other — hence accumulating deltas instead. The clamp matters more than it
 * looks: a frame arriving 400 ms late (a garbage collection, or the App coming
 * back from the background) would otherwise jump the animation a quarter of a
 * way through its opening in a single step, and the user would see the shell
 * already drawn with no idea why. Capping the step trades a slightly slow
 * animation for one that never skips.
 */
const MAX_STEP_MS: number = 100;

/** Below this, a dash is skipped entirely rather than drawn as a stray dot. */
const DASH_EPSILON: number = 0.004;

// ---------------------------------------------------------------------------
// Keyframe tracks, transcribed from brand-motion.css.
//
// These live outside the component for two reasons: ArkTS structs have no
// static members, and the intro and loop variants differ only in their
// closing stops — placed side by side they are reviewable, which is the whole
// point of not inlining the numbers at each use site.
// ---------------------------------------------------------------------------
const EYE_INTRO: PiikKey[] = [
    new PiikKey(0, 1), new PiikKey(0.34, 1), new PiikKey(0.38, 0), new PiikKey(1, 0)
];
const EYE_LOOP: PiikKey[] = [
    new PiikKey(0, 1), new PiikKey(0.34, 1), new PiikKey(0.38, 0), new PiikKey(0.76, 0),
    new PiikKey(0.84, 1), new PiikKey(1, 1)
];
const EYE_SQUASH_INTRO: PiikKey[] = [
    new PiikKey(0, 1), new PiikKey(0.34, 1), new PiikKey(0.38, 0.15), new PiikKey(1, 0.15)
];
const EYE_SQUASH_LOOP: PiikKey[] = [
    new PiikKey(0, 1), new PiikKey(0.34, 1), new PiikKey(0.38, 0.15), new PiikKey(0.76, 0.15),
    new PiikKey(0.84, 1), new PiikKey(1, 1)
];
const WINK_ALPHA_INTRO: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.34, 0), new PiikKey(0.38, 1), new PiikKey(1, 1)
];
const WINK_ALPHA_LOOP: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.34, 0), new PiikKey(0.38, 1), new PiikKey(0.76, 1),
    new PiikKey(0.84, 0), new PiikKey(1, 0)
];
const WINK_DRAW_INTRO: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.38, 0), new PiikKey(0.44, 1), new PiikKey(1, 1)
];
const WINK_DRAW_LOOP: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.38, 0), new PiikKey(0.44, 1), new PiikKey(0.76, 1),
    new PiikKey(0.84, 0), new PiikKey(1, 0)
];
const ANTENNA_INTRO: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.08, 0), new PiikKey(0.13, -10), new PiikKey(0.18, 8),
    new PiikKey(0.23, -10), new PiikKey(0.3, 0), new PiikKey(1, 0)
];
const ANTENNA_LOOP: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.08, 0), new PiikKey(0.13, -10), new PiikKey(0.18, 8),
    new PiikKey(0.23, -10), new PiikKey(0.3, 0), new PiikKey(1, 0)
];
const SPARK_ALPHA_INTRO: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.42, 0), new PiikKey(0.48, 1), new PiikKey(0.6, 0.9),
    new PiikKey(0.74, 0.35), new PiikKey(0.82, 0), new PiikKey(1, 0)
];
const SPARK_ALPHA_LOOP: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.42, 0), new PiikKey(0.48, 1), new PiikKey(0.6, 0.9),
    new PiikKey(0.74, 0.35), new PiikKey(0.82, 0), new PiikKey(1, 0)
];
const SPARK_ALPHA_ALT_INTRO: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.42, 0), new PiikKey(0.48, 0.95), new PiikKey(0.6, 0.8),
    new PiikKey(0.74, 0.3), new PiikKey(0.82, 0), new PiikKey(1, 0)
];
const SPARK_ALPHA_ALT_LOOP: PiikKey[] = [
    new PiikKey(0, 0), new PiikKey(0.42, 0), new PiikKey(0.48, 0.95), new PiikKey(0.6, 0.8),
    new PiikKey(0.74, 0.3), new PiikKey(0.82, 0), new PiikKey(1, 0)
];
const SPARK_X_UP: PiikKey[] = [
    new PiikKey(0, -1), new PiikKey(0.42, -1), new PiikKey(0.48, 0), new PiikKey(0.6, 5),
    new PiikKey(0.74, 9), new PiikKey(0.82, 12), new PiikKey(1, 12)
];
const SPARK_Y_UP: PiikKey[] = [
    new PiikKey(0, 2), new PiikKey(0.42, 2), new PiikKey(0.48, 0), new PiikKey(0.6, -5),
    new PiikKey(0.74, -9), new PiikKey(0.82, -12), new PiikKey(1, -12)
];
const SPARK_X_DOWN: PiikKey[] = [
    new PiikKey(0, -1), new PiikKey(0.42, -1), new PiikKey(0.48, 0), new PiikKey(0.6, 4),
    new PiikKey(0.74, 8), new PiikKey(0.82, 11), new PiikKey(1, 11)
];
const SPARK_Y_DOWN: PiikKey[] = [
    new PiikKey(0, -1), new PiikKey(0.42, -1), new PiikKey(0.48, 0), new PiikKey(0.6, 4),
    new PiikKey(0.74, 8), new PiikKey(0.82, 11), new PiikKey(1, 11)
];
const SPARK_S_UP: PiikKey[] = [
    new PiikKey(0, 0.12), new PiikKey(0.42, 0.12), new PiikKey(0.48, 0.85), new PiikKey(0.6, 1),
    new PiikKey(0.74, 0.55), new PiikKey(0.82, 0.2), new PiikKey(1, 0.2)
];
const SPARK_S_DOWN: PiikKey[] = [
    new PiikKey(0, 0.12), new PiikKey(0.42, 0.12), new PiikKey(0.48, 0.75), new PiikKey(0.6, 0.95),
    new PiikKey(0.74, 0.5), new PiikKey(0.82, 0.18), new PiikKey(1, 0.18)
];
const SPARK_R_UP: PiikKey[] = [
    new PiikKey(0, -20), new PiikKey(0.42, -20), new PiikKey(0.48, 0), new PiikKey(0.6, 18),
    new PiikKey(0.74, 34), new PiikKey(0.82, 48), new PiikKey(1, 48)
];
const SPARK_R_DOWN: PiikKey[] = [
    new PiikKey(0, 18), new PiikKey(0.42, 18), new PiikKey(0.48, 0), new PiikKey(0.6, -16),
    new PiikKey(0.74, -30), new PiikKey(0.82, -42), new PiikKey(1, -42)
];
/**
 * The Piik mark, drawn on a canvas and animated frame by frame.
 *
 * The declarative alternative — `keyframeAnimateTo` per animated part — was
 * rejected for one concrete reason: this mark is six independently delayed
 * tracks over a shared timeline, and the phase has to be a pure function of
 * elapsed time. Canvas plus a frame callback gives exactly that: at any instant
 * the whole picture is recomputed from `elapsedMs`, so a dropped frame costs
 * sharpness and nothing else. A chain of animations would instead have to
 * sequence themselves through `onFinish` callbacks, and every one of those is a
 * place where the state machine can desynchronise from the clock.
 */
@Component
export struct PiikBrandMark {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  /**
   * Edge length of the square the mark is drawn in, in vp.
   *
   * Prefixed because a bare `size` collides with the attribute every component
   * already has, which the compiler reports as an incompatible override.
   */
  @Prop markSize: number = 88;
  /** One of `BrandMotion`. */
  @Prop markMotion: string = BrandMotion.LOOP;
  /**
   * Shell, face and left eye.
   *
   * Empty means "the palette's ink", resolved at draw time rather than at
   * construction: a field initialiser cannot read `this.pal`, and the mark has
   * to be repainted when the scheme changes anyway.
   */
  @Prop markColor: string = '';
  /** The sparkles; see brand-motion.css:129 for the two-scheme values. */
  @Prop sparkleColor: string = '';

  private settings: RenderingContextSettings = new RenderingContextSettings(true);
  private context: CanvasRenderingContext2D = new CanvasRenderingContext2D(this.settings);
  private sync: displaySync.DisplaySync | null = null;
  private handler: (info: displaySync.IntervalInfo) => void = (info: displaySync.IntervalInfo): void => {
    this.onFrame(info);
  };
  private ready: boolean = false;
  private still: boolean = false;
  private elapsedMs: number = 0;
  private lastStampNs: number = -1;

  /**
   * The resolved mark colour: the caller's override, or the palette's ink.
   *
   * Resolved per draw rather than stored, because the Canvas is repainted on
   * every animation frame and the palette can change between frames when the
   * system switches scheme.
   */
  private inkColor(): string {
    return this.markColor !== '' ? this.markColor : this.pal.INK;
  }

  /**
   * The resolved sparkle colour.
   *
   * The two scheme values are not a tint of each other: #F4C14D on the dark wall
   * and #D08A22 on paper, because the same amber that reads as a highlight on
   * #242A34 washes out to nearly nothing on #FFFEFB. brand-motion.css:129 is the
   * source.
   */
  private sparkleInk(): string {
    if (this.sparkleColor !== '') {
      return this.sparkleColor;
    }
    return this.pal.WALL === '#242A34' ? '#F4C14D' : '#D08A22';
  }

  aboutToAppear(): void {
    // "static" is a caller's choice; the other reason to stand still is the
    // system's, and it wins — an animation that ignores the accessibility
    // setting is worse than no animation.
    this.still = this.markMotion === BrandMotion.STATIC || reducedMotion();
  }

  aboutToDisappear(): void {
    // Not cosmetic: an unmounted component still receives frame callbacks, and
    // each one would touch a destroyed canvas.
    this.stopSync();
  }

  build() {
    Canvas(this.context)
      .width(this.markSize)
      .height(this.markSize)
      .onReady((): void => {
        this.ready = true;
        if (this.still) {
          // The finished gesture, held: that is what the reduced-motion CSS
          // block renders, not the empty shell.
          this.draw(INTRO_END_MS);
          return;
        }
        if (this.sync !== null) {
          // onReady fires again after a size change; the timer is already
          // running, so only the pixels need replacing.
          this.draw(this.elapsedMs);
          return;
        }
        this.startSync();
      })
  }

  private startSync(): void {
    try {
      const created: displaySync.DisplaySync = displaySync.create();
      created.setExpectedFrameRateRange({ expected: 60, min: 30, max: 60 });
      created.on('frame', this.handler);
      created.start();
      this.sync = created;
    } catch (error) {
      // No frame source. Draw the finished mark rather than an empty square:
      // a static logo still reads as the App, a blank one reads as a hang.
      hilog.warn(DOMAIN, TAG, 'displaySync unavailable, holding the final frame');
      this.draw(INTRO_END_MS);
    }
  }

  private stopSync(): void {
    const running: displaySync.DisplaySync | null = this.sync;
    if (running === null) {
      return;
    }
    this.sync = null;
    try {
      running.off('frame', this.handler);
      running.stop();
    } catch (error) {
      // Stopping a display that already went away is not a failure.
    }
  }

  private onFrame(info: displaySync.IntervalInfo): void {
    const stamp: number = info.timestamp;
    if (this.lastStampNs < 0) {
      // The first callback only establishes a baseline; there is no previous
      // frame to measure from, and the animation starts at zero by definition.
      this.lastStampNs = stamp;
      this.draw(0);
      return;
    }
    let delta: number = (stamp - this.lastStampNs) / 1e6;
    this.lastStampNs = stamp;
    if (!(delta > 0)) {
      return;
    }
    if (delta > MAX_STEP_MS) {
      delta = MAX_STEP_MS;
    }
    this.elapsedMs += delta;
    if (this.markMotion === BrandMotion.ONCE && this.elapsedMs >= INTRO_END_MS) {
      this.draw(INTRO_END_MS);
      // One pass was the whole request; holding a frame per display refresh
      // after it is over is battery for nothing.
      this.stopSync();
      return;
    }
    this.draw(this.elapsedMs);
  }

  // ---------------------------------------------------------------- drawing

  private draw(ms: number): void {
    if (!this.ready) {
      return;
    }
    const ctx: CanvasRenderingContext2D = this.context;
    // Clearing must happen before the scale, while the coordinate system still
    // matches the viewport: clearRect is not affected by the transform on every
    // implementation, and a scaled clear is the usual cause of a one-pixel
    // residue around the edge.
    ctx.clearRect(0, 0, this.markSize, this.markSize);
    ctx.save();
    ctx.scale(this.markSize / VIEW, this.markSize / VIEW);
    ctx.lineCap = 'round';
    ctx.lineJoin = 'round';
    ctx.lineWidth = this.still || this.markMotion === BrandMotion.STATIC ? STROKE_STILL : STROKE;
    ctx.strokeStyle = this.inkColor();
    ctx.fillStyle = this.inkColor();

    this.drawShell(ctx, ms);
    this.drawFace(ctx, ms);
    this.drawSparkles(ctx, ms);
    ctx.restore();
  }

  /**
   * The shell: frame, antenna, feet.
   *
   * While drawing, the face and sparkles are not drawn at all. The CSS hides
   * them with `visibility: hidden` for the same reason: a composited wink on top
   * of a half-drawn shell looks like a rendering fault, not an introduction.
   */
  private drawShell(ctx: CanvasRenderingContext2D, ms: number): void {
    if (!this.still) {
      ctx.globalAlpha = 1;
      this.strokeFrame(ctx, span(ms, FRAME_DRAW_MS, 0));
      this.strokeAntenna(ctx, ms);
      this.strokeFeet(ctx, span(ms, FEET_DRAW_MS, FEET_DELAY_MS));
      return;
    }
    ctx.globalAlpha = 1;
    ctx.beginPath();
    this.framePath(ctx);
    ctx.stroke();
    ctx.beginPath();
    this.antennaPath(ctx);
    ctx.stroke();
    ctx.beginPath();
    this.feetPath(ctx);
    ctx.stroke();
  }

  private strokeFrame(ctx: CanvasRenderingContext2D, progress: number): void {
    const reveal: number = PiikEaseSet.DRAW.at(progress);
    if (reveal <= DASH_EPSILON) {
      return;
    }
    ctx.setLineDash([FRAME_LEN, FRAME_LEN]);
    ctx.lineDashOffset = FRAME_LEN * (1 - Math.min(1, reveal));
    ctx.beginPath();
    this.framePath(ctx);
    ctx.stroke();
    ctx.setLineDash([]);
  }

  private strokeAntenna(ctx: CanvasRenderingContext2D, ms: number): void {
    const drawProgress: number = span(ms, ANTENNA_DRAW_MS, ANTENNA_DELAY_MS);
    const reveal: number = PiikEaseSet.DRAW.at(drawProgress);
    if (reveal <= DASH_EPSILON) {
      return;
    }
    ctx.save();
    // The wiggle is the antenna group's transform, and it only starts once the
    // shell is complete — the CSS attaches it with :not(.is-drawing).
    if (ms > DRAW_END_MS) {
      ctx.translate(ANTENNA_PIVOT_X, ANTENNA_PIVOT_Y);
      ctx.rotate(rad(this.antennaAngle(ms)));
      ctx.translate(-ANTENNA_PIVOT_X, -ANTENNA_PIVOT_Y);
    }
    ctx.setLineDash([ANTENNA_LEN, ANTENNA_LEN]);
    ctx.lineDashOffset = ANTENNA_LEN * (1 - Math.min(1, reveal));
    ctx.beginPath();
    this.antennaPath(ctx);
    ctx.stroke();
    ctx.setLineDash([]);
    ctx.restore();
  }

  private strokeFeet(ctx: CanvasRenderingContext2D, progress: number): void {
    const reveal: number = PiikEaseSet.DRAW.at(progress);
    if (reveal <= DASH_EPSILON) {
      return;
    }
    ctx.setLineDash([FEET_LEN, FEET_LEN]);
    ctx.lineDashOffset = FEET_LEN * (1 - Math.min(1, reveal));
    ctx.beginPath();
    this.feetPath(ctx);
    ctx.stroke();
    ctx.setLineDash([]);
  }

  /**
   * The face: appear, then blink in step with the eye.
   *
   * Two eyes are involved and only one of them moves. The left is a permanent
   * dot; the right alternates between a dot and a curved stroke, and the two are
   * never visible together — the dot's opacity falls as the stroke's rises. That
   * swap is the wink.
   */
  private drawFace(ctx: CanvasRenderingContext2D, ms: number): void {
    const intro: number = this.still ? 1 : PiikEaseSet.OUT.at(span(ms, FACE_IN_MS, DRAW_END_MS));
    if (!this.still && intro <= 0) {
      // Still inside the drawing phase. Nothing of the face exists yet.
      return;
    }
    // The face scales up from .35 about its own centre while fading in.
    const scale: number = 0.35 + 0.65 * intro;
    ctx.save();
    ctx.globalAlpha = clamp01(intro);
    ctx.translate(FACE_CX, FACE_CY);
    ctx.scale(scale, scale);
    ctx.translate(-FACE_CX, -FACE_CY);

    // The left eye is unconditional: it is part of the face, not part of the
    // blink. Reduced motion shows it, which is why it is drawn before the
    // still check below.
    ctx.beginPath();
    ctx.arc(EYE_LEFT_X, EYE_Y, EYE_R, 0, Math.PI * 2);
    ctx.fill();

    if (this.still) {
      // Static version: the wink stroke is drawn and the right dot is not, so
      // the mark reads as mid-wink rather than mid-glance.
      this.drawWinkStroke(ctx, 1, 1);
    } else {
      this.drawBlink(ctx, ms);
    }
    ctx.restore();
  }

  /**
   * The blink, which is two channels moving in opposite directions.
   *
   * Progress is measured over the gesture window, so the same code covers both
   * the single intro pass and the loop: only the window's length differs. The
   * numbers are the CSS stops — the eye holds until 34%, is shut by 38%, and in
   * the loop reopens at 84%.
   */
  private drawBlink(ctx: CanvasRenderingContext2D, ms: number): void {
    const p: number = this.gesturePhase(ms);
    const looping: boolean = this.loopActive(ms);

    const eyeAlpha: number = looping
      ? sampleTrack(EYE_LOOP, p, PiikEaseSet.IN_OUT)
      : sampleTrack(EYE_INTRO, p, PiikEaseSet.IN_OUT);
    const eyeSquash: number = looping
      ? sampleTrack(EYE_SQUASH_LOOP, p, PiikEaseSet.IN_OUT)
      : sampleTrack(EYE_SQUASH_INTRO, p, PiikEaseSet.IN_OUT);

    // Right eye as a dot, squashed vertically into a line as it closes.
    if (eyeAlpha > 0) {
      ctx.save();
      ctx.globalAlpha = clamp01(eyeAlpha);
      ctx.translate(EYE_RIGHT_X, EYE_Y);
      ctx.scale(1, eyeSquash);
      ctx.beginPath();
      ctx.arc(0, 0, EYE_R, 0, Math.PI * 2);
      ctx.fill();
      ctx.restore();
    }

    const winkAlpha: number = looping
      ? sampleTrack(WINK_ALPHA_LOOP, p, PiikEaseSet.IN_OUT)
      : sampleTrack(WINK_ALPHA_INTRO, p, PiikEaseSet.IN_OUT);
    const winkDraw: number = looping
      ? sampleTrack(WINK_DRAW_LOOP, p, PiikEaseSet.IN_OUT)
      : sampleTrack(WINK_DRAW_INTRO, p, PiikEaseSet.IN_OUT);
    if (winkAlpha > 0) {
      this.drawWinkStroke(ctx, winkAlpha, winkDraw);
    }
  }

  private drawWinkStroke(ctx: CanvasRenderingContext2D, alpha: number, drawProgress: number): void {
    const reveal: number = Math.min(1, Math.max(0, drawProgress));
    if (reveal <= DASH_EPSILON) {
      // At zero the dash leaves the round cap behind as a dot of its own, which
      // reads as a third eye rather than a closed one.
      return;
    }
    ctx.save();
    ctx.globalAlpha = clamp01(alpha);
    ctx.setLineDash([WINK_LEN, WINK_LEN]);
    ctx.lineDashOffset = WINK_LEN * (1 - reveal);
    ctx.beginPath();
    // "M19 17c1.5-1.8 3.2-1.8 4.7 0"
    ctx.moveTo(19, 17);
    ctx.bezierCurveTo(20.5, 15.2, 22.2, 15.2, 23.7, 17);
    ctx.stroke();
    ctx.setLineDash([]);
    ctx.restore();
  }

  /** The two sparkles: a big one flying up-left, a small one down-right. */
  private drawSparkles(ctx: CanvasRenderingContext2D, ms: number): void {
    if (this.still || ms < DRAW_END_MS) {
      // Hidden until the shell is finished, exactly as the CSS does.
      return;
    }
    const looping: boolean = this.loopActive(ms);
    const delay: number = looping ? SPARK_DELAY_LOOP_MS : SPARK_DELAY_INTRO_MS;
    const big: number = this.gesturePhase(ms);
    const small: number = this.gesturePhase(ms - delay);

    ctx.strokeStyle = this.sparkleInk();
    // The over-shooting curve takes opacity past 1, and Canvas ignores an
    // out-of-range globalAlpha instead of clamping it, so the values below are
    // clamped where they are used.
    const bigAlpha: number = looping
      ? sampleTrack(SPARK_ALPHA_LOOP, big, PiikEaseSet.SPARKLE)
      : sampleTrack(SPARK_ALPHA_INTRO, big, PiikEaseSet.SPARKLE);
    const smallAlpha: number = looping
      ? sampleTrack(SPARK_ALPHA_ALT_LOOP, small, PiikEaseSet.SPARKLE)
      : sampleTrack(SPARK_ALPHA_ALT_INTRO, small, PiikEaseSet.SPARKLE);

    if (bigAlpha > 0) {
      this.drawSparkle(ctx, big, true, bigAlpha);
    }
    if (smallAlpha > 0) {
      this.drawSparkle(ctx, small, false, smallAlpha);
    }
    ctx.strokeStyle = this.inkColor();
  }

  /**
   * One sparkle, positioned by sampling its own four channels.
   *
   * Translate, scale and rotate are separate tracks rather than a single
   * composite, because CSS interpolates each independently and the shoulder
   * angles at 60% are what give the pair its drift. Sampling them together would
   * produce a straight line where the original arcs.
   */
  private drawSparkle(ctx: CanvasRenderingContext2D, p: number, upper: boolean, alpha: number): void {
    const dx: number = upper
      ? sampleTrack(SPARK_X_UP, p, PiikEaseSet.SPARKLE)
      : sampleTrack(SPARK_X_DOWN, p, PiikEaseSet.SPARKLE);
    const dy: number = upper
      ? sampleTrack(SPARK_Y_UP, p, PiikEaseSet.SPARKLE)
      : sampleTrack(SPARK_Y_DOWN, p, PiikEaseSet.SPARKLE);
    const scale: number = upper
      ? sampleTrack(SPARK_S_UP, p, PiikEaseSet.SPARKLE)
      : sampleTrack(SPARK_S_DOWN, p, PiikEaseSet.SPARKLE);
    const spin: number = upper
      ? sampleTrack(SPARK_R_UP, p, PiikEaseSet.SPARKLE)
      : sampleTrack(SPARK_R_DOWN, p, PiikEaseSet.SPARKLE);
    if (!(scale > 0)) {
      return;
    }
    const cx: number = upper ? SPARK_TOP_CX : SPARK_LOW_CX;
    const cy: number = upper ? SPARK_TOP_CY : SPARK_LOW_CY;

    ctx.save();
    ctx.globalAlpha = clamp01(alpha);
    ctx.translate(cx + dx, cy + dy);
    ctx.rotate(rad(spin));
    ctx.scale(scale, scale);
    ctx.translate(-cx, -cy);
    ctx.beginPath();
    if (upper) {
      sparklePath(ctx, 25, 11.5, 0.8, 1.9);
    } else {
      sparklePath(ctx, 25, 17.2, 0.45, 1.1);
    }
    ctx.stroke();
    ctx.restore();
  }

  /**
   * A four-pointed sparkle, traced from the SVG `d` attribute.
   *
   * The path is eight alternating moves from a centre-relative start, so it is
   * parameterised by its start point and its two radii rather than duplicated.
   * The two sparkles differ only in those numbers.
   */
  /**
   * The antenna's swing.
   *
   * `0%, 8%, 30%, 100%` at rest with two dips and a rebound in between, which is
   * a twitch rather than a sway. Sampled as one track because it is one track.
   */
  private antennaAngle(ms: number): number {
    if (!this.loopActive(ms)) {
      return sampleTrack(ANTENNA_INTRO,
        clamp01((ms - DRAW_END_MS) / INTRO_MS), PiikEaseSet.IN_OUT);
    }
    return sampleTrack(ANTENNA_LOOP, this.gesturePhase(ms), PiikEaseSet.IN_OUT);
  }

  /** True once the intro has finished and the loop has taken over. */
  private loopActive(ms: number): boolean {
    return this.markMotion === BrandMotion.LOOP && ms >= INTRO_END_MS;
  }

  /**
   * Progress through the current gesture window.
   *
   * The intro plays once and then the loop takes over, but both are the same
   * gesture at different speeds, so everything downstream has one input. The
   * small sparkle's delay is applied by subtracting it from `ms` before calling
   * here — its own window starts that much later and, because the subtraction
   * happens before the modulo, the delay applies once rather than every cycle.
   */
  private gesturePhase(ms: number): number {
    if (this.loopActive(ms)) {
      const into: number = ms - INTRO_END_MS;
      return ((into % LOOP_MS) + LOOP_MS) % LOOP_MS / LOOP_MS;
    }
    return clamp01((ms - DRAW_END_MS) / INTRO_MS);
  }

  // ------------------------------------------------------------- path shapes

  private framePath(ctx: CanvasRenderingContext2D): void {
    const right: number = FRAME_X + FRAME_W;
    const bottom: number = FRAME_Y + FRAME_H;
    // Drawn clockwise from the top-left corner, with the four corners as arcs.
    // The length of this path is what FRAME_LEN above is derived from.
    ctx.moveTo(FRAME_X + FRAME_R, FRAME_Y);
    ctx.lineTo(right - FRAME_R, FRAME_Y);
    ctx.arc(right - FRAME_R, FRAME_Y + FRAME_R, FRAME_R, -Math.PI / 2, 0);
    ctx.lineTo(right, bottom - FRAME_R);
    ctx.arc(right - FRAME_R, bottom - FRAME_R, FRAME_R, 0, Math.PI / 2);
    ctx.lineTo(FRAME_X + FRAME_R, bottom);
    ctx.arc(FRAME_X + FRAME_R, bottom - FRAME_R, FRAME_R, Math.PI / 2, Math.PI);
    ctx.lineTo(FRAME_X, FRAME_Y + FRAME_R);
    ctx.arc(FRAME_X + FRAME_R, FRAME_Y + FRAME_R, FRAME_R, Math.PI, Math.PI * 1.5);
    ctx.closePath();
  }

  /** "m11 4 5 4 5-4" — a shallow V above the frame. */
  private antennaPath(ctx: CanvasRenderingContext2D): void {
    ctx.moveTo(11, 4);
    ctx.lineTo(16, 8);
    ctx.lineTo(21, 4);
  }

  /** "M10 29l2-3m10 3-2-3" — two short legs angled inward. */
  private feetPath(ctx: CanvasRenderingContext2D): void {
    ctx.moveTo(10, 29);
    ctx.lineTo(12, 26);
    ctx.moveTo(20, 29);
    ctx.lineTo(18, 26);
  }
}

/**
 * A four-pointed sparkle, traced from the SVG `d` attribute.
 *
 * The path is eight alternating moves out from a start point, so it is
 * parameterised by that point and its two radii rather than duplicated. The two
 * sparkles differ only in those numbers: (0.8, 1.9) for the large one and
 * (0.45, 1.1) for the small.
 */
function sparklePath(ctx: CanvasRenderingContext2D, x: number, y: number,
  near: number, far: number): void {
  ctx.moveTo(x, y);
  ctx.lineTo(x + near, y + far);
  ctx.lineTo(x + near + far, y + far + near);
  ctx.lineTo(x + near, y + far + 2 * near);
  ctx.lineTo(x, y + 2 * far + 2 * near);
  ctx.lineTo(x - near, y + far + 2 * near);
  ctx.lineTo(x - near - far, y + far + near);
  ctx.lineTo(x - near, y + far);
  ctx.closePath();
}

/**
 * True when the system asks for reduced motion; API 23 and up.
 *
 * This is the HarmonyOS counterpart of `prefers-reduced-motion`. A device that
 * cannot answer is not a reason to refuse to animate, so the failure path says
 * "animate".
 */
function reducedMotion(): boolean {
  try {
    return accessibility.isAnimationReduceEnabledSync();
  } catch (error) {
    hilog.debug(DOMAIN, TAG, 'reduced-motion query unavailable');
    return false;
  }
}
