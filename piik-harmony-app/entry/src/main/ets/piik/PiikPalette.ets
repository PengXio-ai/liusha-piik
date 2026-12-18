/**
 * The two colour schemes the shell can render, and the palette type that names
 * every role in them.
 *
 * This file exists because the shell used to have exactly one scheme. Every
 * colour was a `static readonly` on PiikTheme, copied from the Web UI's dark
 * variables, and the Web view was pinned to dark with `WebDarkMode.On`. That
 * worked as long as the room was always dark — and the room's own palette.css
 * defaults to *light*, so the shell was the only part of the App that could not
 * follow the system.
 *
 * The split is now:
 *
 *   - PiikTheme keeps the geometry — spacing, radii, control heights, fonts.
 *     None of it changes with the scheme, so it stays static.
 *   - PiikPalette carries every colour, as a value object built once per scheme.
 *
 * Colours are kept as *instance* fields with the same names the static constants
 * had, so a call site changes from `PiikTheme.INK` to `this.pal.INK` and nothing
 * else about the line changes. That was deliberate: 224 colour references across
 * eight files is a migration that goes wrong quietly, and a same-name rename is
 * the version a reviewer can check by eye.
 *
 * Values are not invented. The light scheme copies `:root` from
 * piik-src/src/client/ui/palette.css and the dark scheme copies `:root.dark`,
 * so the native chrome and the Web UI transition without a colour step. Where
 * the native shell needs a role the Web UI has no variable for — a material
 * tint, a specular sheen — the value is derived from the Web colour and the
 * derivation is written down next to it.
 */

/** Which scheme the shell is painting. Never "system" — that is resolved first. */
export enum PiikScheme {
  LIGHT = 'light',
  DARK = 'dark'
}

/**
 * A dark or light palette.
 *
 * One class rather than two so that components can hold a single typed field
 * and switch content, not type. Fields are `readonly`: a palette is swapped
 * wholesale when the scheme changes, never edited in place, which is what keeps
 * a half-updated palette from ever reaching a frame.
 */
export class PiikPalette {
  // ---- Surfaces ------------------------------------------------------------
  /** Page / wall behind everything. `--wall`. */
  readonly WALL: string;
  /** Secondary wall: cards, the navigation-bar reserve. `--wall-2`. */
  readonly WALL_2: string;
  /** Opaque paper. Only used where a fill must not be translucent. `--paper`. */
  readonly PAPER: string;
  // ---- Text ---------------------------------------------------------------
  /** Primary text. `--ink`. */
  readonly INK: string;
  /** Secondary text and hints. `--muted`. */
  readonly MUTED: string;
  /** Hairline dividers. `--line`. */
  readonly LINE: string;
  // ---- Status -------------------------------------------------------------
  /** Busy / accent. `--busy`. */
  readonly ACCENT: string;
  /** Healthy / live. `--live`. */
  readonly LIVE: string;
  /** Warning. `--warn`. */
  readonly WARN: string;
  /** Failure. `--danger`. */
  readonly DANGER: string;
  /** Primary action fill. `--primary`. */
  readonly PRIMARY: string;
  // ---- Controls -----------------------------------------------------------
  /** Control outline. `--control-edge`. */
  readonly CONTROL_EDGE: string;
  /** Pressed / hovered wash. `--control-hover`. */
  readonly HOVER: string;
  /** Selected control fill. `--control-selected`. */
  readonly SELECTED: string;
  /** Text on a selected control. `--control-selected-ink`. */
  readonly SELECTED_INK: string;
  // ---- Glass --------------------------------------------------------------
  /**
   * Tint for a large glass panel.
   *
   * Translucent on purpose: the system material filters what is behind the node,
   * and an opaque colour would sit in front of the filter. The alpha is the one
   * number that differs from the Web palette — the Web gets its glass from a
   * backdrop-filter with its own alpha, while here the tint is a separate layer
   * above the material, so it has to be weaker than `--paper-translucent`.
   */
  readonly PAPER_TINT: string;
  /** Tint for the status dock. Denser than a panel: 10 sp text sits on it. */
  readonly STRIP_TINT: string;
  /** Fill for a control that sits *on* the glass rather than on the wall. */
  readonly BUTTON_ON_GLASS: string;
  /** Specular highlight along a glass surface's top edge. */
  readonly SHEEN_TOP: string;
  /** The same highlight fully gone, for the other end of the gradient. */
  readonly SHEEN_END: string;
  /** Hairline rim along a glass surface's edge. */
  readonly RIM: string;
  /** Drop shadow under a floating surface. */
  readonly SHADOW_FLOAT: string;
  /**
   * The light-sensing feedback colour for the immersive material.
   *
   * This is the option users actually describe as 光感, and it is the one that
   * cannot be shared between schemes: on the dark scheme a soft white glow reads
   * as light catching the pane, but the *same* white glow over a near-white
   * panel is invisible — there is no headroom above white. The light scheme
   * therefore glows with a cool dark tint, which reads as the pane darkening
   * where it is touched, the same physical cue inverted.
   */
  readonly LIGHT_EFFECT: string;

  constructor(fields: PiikPaletteFields) {
    this.WALL = fields.WALL;
    this.WALL_2 = fields.WALL_2;
    this.PAPER = fields.PAPER;
    this.INK = fields.INK;
    this.MUTED = fields.MUTED;
    this.LINE = fields.LINE;
    this.ACCENT = fields.ACCENT;
    this.LIVE = fields.LIVE;
    this.WARN = fields.WARN;
    this.DANGER = fields.DANGER;
    this.PRIMARY = fields.PRIMARY;
    this.CONTROL_EDGE = fields.CONTROL_EDGE;
    this.HOVER = fields.HOVER;
    this.SELECTED = fields.SELECTED;
    this.SELECTED_INK = fields.SELECTED_INK;
    this.PAPER_TINT = fields.PAPER_TINT;
    this.STRIP_TINT = fields.STRIP_TINT;
    this.BUTTON_ON_GLASS = fields.BUTTON_ON_GLASS;
    this.SHEEN_TOP = fields.SHEEN_TOP;
    this.SHEEN_END = fields.SHEEN_END;
    this.RIM = fields.RIM;
    this.SHADOW_FLOAT = fields.SHADOW_FLOAT;
    this.LIGHT_EFFECT = fields.LIGHT_EFFECT;
  }
}

/** Plain shape for the two literals below; keeps the constructor's input typed. */
interface PiikPaletteFields {
  WALL: string;
  WALL_2: string;
  PAPER: string;
  INK: string;
  MUTED: string;
  LINE: string;
  ACCENT: string;
  LIVE: string;
  WARN: string;
  DANGER: string;
  PRIMARY: string;
  CONTROL_EDGE: string;
  HOVER: string;
  SELECTED: string;
  SELECTED_INK: string;
  PAPER_TINT: string;
  STRIP_TINT: string;
  BUTTON_ON_GLASS: string;
  SHEEN_TOP: string;
  SHEEN_END: string;
  RIM: string;
  SHADOW_FLOAT: string;
  LIGHT_EFFECT: string;
}

/**
 * Dark scheme. Copied from `:root.dark` in palette.css, unchanged from the
 * single scheme the shell used to have — this is the look the App has been
 * shipping, and it is the reference the light scheme is matched against.
 *
 * Tint and sheen values are the ones the shell had already tuned for the
 * material: the paper at a third of its alpha, and a 30% white sheen.
 */
const DARK_FIELDS: PiikPaletteFields = {
  WALL: '#242A34',
  WALL_2: '#2C3543',
  PAPER: '#354153',
  INK: '#F6F3EB',
  MUTED: '#C6C7C5',
  LINE: '#5C6572',
  ACCENT: '#82B1FF',
  LIVE: '#3FB97A',
  WARN: '#E8A33D',
  DANGER: '#E25A52',
  PRIMARY: '#2765CE',
  CONTROL_EDGE: '#91969C',
  HOVER: '#414F67',
  SELECTED: '#F6F3EB',
  SELECTED_INK: '#29374A',
  PAPER_TINT: '#66354153',
  STRIP_TINT: '#8F2C3543',
  BUTTON_ON_GLASS: '#332C3543',
  SHEEN_TOP: '#2EFFFFFF',
  SHEEN_END: '#00FFFFFF',
  RIM: '#1FDEEAFF',
  SHADOW_FLOAT: '#59000000',
  // Soft white: light catching the pane.
  LIGHT_EFFECT: '#59FFFFFF'
};

/**
 * Light scheme. Copied from `:root` in palette.css.
 *
 * Four roles need a different treatment than the dark scheme and are worth
 * naming, because they are where a naive inversion goes wrong:
 *
 *   - `SHEEN_TOP` is white at 30% on the dark scheme; over a near-white panel
 *     that is invisible, so it becomes a white at *full* alpha — the highlight
 *     has to be brighter than the surface, and on a 255,254,251 surface the only
 *     way to be brighter is to be opaque and slightly cool.
 *   - `RIM` inverts direction: on dark it is a faint light edge, on light it has
 *     to be a faint *dark* edge, or the panel loses its boundary against a
 *     white page.
 *   - `SHADOW_FLOAT` drops from 35% to 18%: the same shadow that reads as depth
 *     on #242A34 reads as dirt on #F3F5F8.
 *   - `LIGHT_EFFECT` becomes a cool dark tint — see the field's comment.
 */
const LIGHT_FIELDS: PiikPaletteFields = {
  WALL: '#F3F5F8',
  WALL_2: '#E5EAF2',
  PAPER: '#FFFEFB',
  INK: '#29374A',
  MUTED: '#5E6876',
  LINE: '#D4D6D8',
  ACCENT: '#3478E5',
  LIVE: '#2FA66A',
  WARN: '#D98E04',
  DANGER: '#D64541',
  PRIMARY: '#2765CE',
  CONTROL_EDGE: '#858C96',
  HOVER: '#EEF3FF',
  SELECTED: '#E5EFFF',
  SELECTED_INK: '#214C9B',
  // `--paper` (255,254,251) at 55%: a light panel shows its tint by darkening
  // slightly, so the same alpha as dark would grey the page out.
  PAPER_TINT: '#8CFFFEFB',
  // The dock keeps more body than a panel: 10 sp mono text sits on it, and over
  // a bright page a thin tint is not enough to hold contrast.
  STRIP_TINT: '#B8E5EAF2',
  BUTTON_ON_GLASS: '#4DE5EAF2',
  SHEEN_TOP: '#FFFFFF',
  SHEEN_END: '#00FFFFFF',
  RIM: '#2E294A63',
  SHADOW_FLOAT: '#2E242A34',
  // Cool dark, not white: over a white panel white has nowhere to go.
  LIGHT_EFFECT: '#3D3478E5'
};

/** The dark scheme, as a shared instance. */
export const DARK_PALETTE: PiikPalette = new PiikPalette(DARK_FIELDS);

/** The light scheme, as a shared instance. */
export const LIGHT_PALETTE: PiikPalette = new PiikPalette(LIGHT_FIELDS);

/** The palette for a scheme. Both instances are shared, so this allocates nothing. */
export function paletteFor(scheme: PiikScheme): PiikPalette {
  return scheme === PiikScheme.LIGHT ? LIGHT_PALETTE : DARK_PALETTE;
}

/** What the user chose, before the system's own scheme is consulted. */
export enum PiikThemeMode {
  SYSTEM = 'system',
  LIGHT = 'light',
  DARK = 'dark'
}

/**
 * Resolves the mode the user chose against the system's current scheme.
 *
 * A single place for this on purpose: the window background, the status bar
 * glyphs, the Web view and every panel all have to agree, and the bug this
 * prevents is one surface following the system while the rest follow the user.
 */
export function resolveScheme(mode: PiikThemeMode, systemIsDark: boolean): PiikScheme {
  if (mode === PiikThemeMode.LIGHT) {
    return PiikScheme.LIGHT;
  }
  if (mode === PiikThemeMode.DARK) {
    return PiikScheme.DARK;
  }
  return systemIsDark ? PiikScheme.DARK : PiikScheme.LIGHT;
}

/** The Web UI's theme name for a scheme — it keys off `data-theme`. */
export function webThemeName(scheme: PiikScheme): string {
  return scheme === PiikScheme.LIGHT ? 'light' : 'dark';
}