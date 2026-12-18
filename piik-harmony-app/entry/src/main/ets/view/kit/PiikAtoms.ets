/**
 * The shell's atomic display components.
 *
 * Everything here is presentational: no state of its own, no native calls, no
 * timers. That is the point of the split — a page can be read as layout because
 * the geometry lives here, and a change to "what a pill button looks like" is
 * one file rather than twenty call sites.
 *
 * These were `@Builder` methods on the single 4,500-line page component, which
 * made them impossible to reuse outside it and impossible to test in isolation:
 * a `@Builder` closes over its host's `this`, so the only way to see one was to
 * build the whole page. A `@Component` with plain parameters takes the same
 * inputs anywhere.
 */
import { uiMaterial } from '@kit.ArkUI';
import { PiikTheme } from '../../piik/PiikTheme';
import { PiikPalette } from '../../piik/PiikPalette';
import { immersiveMaterial } from '../../piik/PiikMaterial';

/**
 * The system material for a panel, drawn as a transparent Toggle.
 *
 * A layout container (Column/Row) is not allowed to carry `systemMaterial` in
 * the content area: the platform only honours it on a Navigation title bar or
 * a bottom TabBar. A Toggle is one of the components that honours it anywhere
 * on the page, so it is used purely as a carrier — nothing is drawn, it takes
 * no touches, and it is invisible to accessibility.
 *
 * The type has to be Button, not Switch. All three Toggle types accept the
 * material, but only Button sizes itself to the rectangle it is given: Switch
 * and Checkbox draw a fixed switch/checkbox graphic with their own default
 * margins, so the material would cover a small pill in the middle of the panel
 * instead of the panel. Button also has no default width — its width is the
 * parent's.
 *
 * What it must have, and why:
 *   - `matchParent` sizing: the parent has no intrinsic height, and a plain
 *     `100%` would let the carrier drive the panel's size instead of the
 *     panel driving it.
 *   - the panel's own corner radius: a different radius shows up as a smaller
 *     inset border ring inside the real one.
 *   - a transparent background: any fill would sit between the material and
 *     the room and turn the glass grey.
 *   - disabled, unfocusable, no hit test, no accessibility: otherwise it
 *     swallows taps meant for the panel's buttons.
 *
 * `systemMaterial` is applied last, through an attribute modifier, because
 * anything set after it would replace it.
 */
@Component
export struct PiikGlassLayer {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  // Static in practice — every caller passes the same two values — but a prop
  // anyway, so the next caller that wants a different corner treatment does not
  // have to discover the assignment-once behaviour the hard way.
  @Prop radius: number = PiikTheme.RADIUS;
  /**
   * Panel tint. Empty means "the palette's panel tint", resolved here rather than
   * at the call site so a scheme switch repaints the glass without every caller
   * having to know which palette is active.
   */
  @Prop tint: string = '';

  build() {
    Toggle({ type: ToggleType.Button, isOn: false })
      .width(LayoutPolicy.matchParent)
      .height(LayoutPolicy.matchParent)
      .borderRadius({ topLeft: this.radius, topRight: this.radius })
      .backgroundColor(Color.Transparent)
      .enabled(false)
      .focusable(false)
      .accessibilityLevel('no')
      .hitTestBehavior(HitTestMode.None)
      .attributeModifier(new PiikMaterialModifier(
        this.radius,
        this.tint !== '' ? this.tint : this.pal.PAPER_TINT,
        this.pal.LIGHT_EFFECT))
  }
}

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
 * The material is rebuilt when the tint or glow changes, which is exactly when
 * the scheme changes: `Material` captures both at construction, so a modifier
 * holding one built for the other scheme keeps painting the old colours. Both
 * palettes are shared singletons, so this happens once per theme switch.
 */
class PiikMaterialModifier implements AttributeModifier<ToggleAttribute> {
  private readonly radius: number;
  private readonly tint: string;
  private readonly glow: string;
  private material: uiMaterial.Material | null = null;
  private builtFor: string = '';

  constructor(radius: number, tint: string, glow: string) {
    this.radius = radius;
    this.tint = tint;
    this.glow = glow;
  }

  applyNormalAttribute(instance: ToggleAttribute): void {
    // Built lazily: modifiers are instantiated during layout, and constructing a
    // system material there would put a platform call on the layout path.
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
    instance.backgroundBlurStyle(BlurStyle.Thin, {
      colorMode: ThemeColorMode.SYSTEM,
      adaptiveColor: AdaptiveColor.DEFAULT
    });
    instance.backgroundColor(this.tint);
  }
}

/** A pill button, matching the Web UI's control geometry. */
@Component
export struct PillButtonView {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  // @Prop, not a plain member: a plain member is assigned once when the child is
  // constructed and never touched again, so the share button would keep reading
  // 开始分享 after the share had started. Everything the parent owns and can
  // change has to be a one-way prop for the child to re-render.
  @Prop label: string = '';
  @Prop primary: boolean = false;
  /** Share of the row the button takes; 1 = the whole row, 0 = fit content. */
  @Prop grow: number = 1;
  // The callback stays a plain member on purpose: it is a closure over the
  // parent's `this`, so nothing about it goes stale when the parent re-renders.
  action: () => void = (): void => {};

  build() {
    Text(this.label)
      .fontSize(13)
      .fontWeight(FontWeight.Medium)
      .fontColor(this.primary ? this.pal.SELECTED_INK : this.pal.INK)
      .backgroundColor(this.primary ? this.pal.SELECTED : this.pal.WALL_2)
      .borderRadius(PiikTheme.RADIUS_PILL)
      .border({
        width: PiikTheme.BORDER,
        color: this.primary ? this.pal.SELECTED : this.pal.CONTROL_EDGE
      })
      .height(PiikTheme.CONTROL_H)
      .layoutWeight(this.grow)
      .textAlign(TextAlign.Center)
      .onClick(this.action)
  }
}

/** Section label with an optional explanatory line. */
@Component
export struct SectionTitleView {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  @Prop title: string = '';
  @Prop hint: string = '';

  build() {
    Column({ space: 2 }) {
      Text(this.title)
        .fontSize(12)
        .fontWeight(FontWeight.Medium)
        .fontColor(this.pal.INK)
        .width('100%')
      if (this.hint !== '') {
        Text(this.hint)
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .width('100%')
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ top: PiikTheme.SPACE_S })
  }
}

/** One settings row: label, current value, and an optional hint line. */
@Component
export struct SettingRowView {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  @Prop label: string = '';
  @Prop value: string = '';
  @Prop hint: string = '';

  build() {
    Column({ space: 2 }) {
      Row({ space: PiikTheme.SPACE_S }) {
        Text(this.label)
          .fontSize(12)
          .fontColor(this.pal.MUTED)
          .layoutWeight(1)
        Text(this.value)
          .fontSize(12)
          .fontColor(this.pal.INK)
          .fontFamily(PiikTheme.MONO)
          .maxLines(1)
          .textOverflow({ overflow: TextOverflow.Ellipsis })
      }
      .width('100%')

      if (this.hint !== '') {
        Text(this.hint)
          .fontSize(10)
          .fontColor(this.pal.MUTED)
          .maxLines(2)
          .width('100%')
      }
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_S })
  }
}

/**
 * One diagnostic snapshot: label plus up to `lines` monospace lines.
 *
 * Separate from SettingRow because these values are long: the attempt ladder
 * and the drop tallies need to wrap onto a few lines to be readable, and
 * SettingRow deliberately keeps its value on one.
 */
@Component
export struct DiagRowView {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  @Prop label: string = '';
  @Prop value: string = '';
  @Prop lines: number = 2;

  build() {
    Column({ space: 2 }) {
      Text(this.label)
        .fontSize(11)
        .fontColor(this.pal.MUTED)
        .width('100%')
      Text(this.value === '' ? '暂无' : this.value)
        .fontSize(10)
        .fontColor(this.pal.INK)
        .fontFamily(PiikTheme.MONO)
        .width('100%')
        .maxLines(this.lines)
        .textOverflow({ overflow: TextOverflow.Ellipsis })
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
    .padding({ top: PiikTheme.SPACE_S, bottom: PiikTheme.SPACE_S })
  }
}

/**
 * A thin meter for a ratio that is already real: frames delivered against what
 * the encoder was planned for, or bytes against the estimated capacity.
 *
 * Two stacked rows rather than a Progress: the track and the fill have to keep
 * the same 4 vp height and 2 vp radius as the rest of the shell's lines, and a
 * Progress brings its own metrics. There is deliberately no percentage text
 * here — the caller supplies the label, because only the caller knows whether
 * the ratio means "delivered" or "used up".
 */
@Component
export struct RateMeterView {
  /** The active colour scheme, provided once by the page and consumed here.
   *
   * A `@Consume` rather than a parameter because every one of these
   * components paints with it and threading it through each call site
   * would put the scheme in the signature of a pill button. It is a
   * shared value object, so switching schemes swaps one reference and
   * every consumer re-renders. */
  @Consume('piikPalette') pal: PiikPalette;
  @Prop ratio: number = 0;
  @Prop label: string = '';

  build() {
    Column({ space: 4 }) {
      Stack({ alignContent: Alignment.Start }) {
        Row()
          .width('100%')
          .height(4)
          .borderRadius(2)
          .backgroundColor(this.pal.LINE)
          .opacity(0.4)
        Row()
          .width(`${Math.round(Math.max(0, Math.min(1, this.ratio)) * 100)}%`)
          .height(4)
          .borderRadius(2)
          .backgroundColor(this.pal.ACCENT)
      }
      .width('100%')
      .height(4)

      Text(this.label)
        .fontSize(10)
        .fontColor(this.pal.MUTED)
    }
    .width('100%')
    .alignItems(HorizontalAlign.Start)
  }
}