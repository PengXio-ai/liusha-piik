/**
 * Immersive system material (沉浸光感) capability probe and fallback.
 *
 * The shell draws its own chrome on top of the room: four bottom panels, a
 * status strip, and the failure banners. On API 26 those surfaces can take the
 * system's immersive material instead of a flat fill, which is what makes them
 * read as glass over the room rather than as opaque bands.
 *
 * The rules this file exists to keep:
 *
 *   1. The manifest has to enable the feature. `ohos.arkui.UIMaterial.state`
 *      set to `disable` disables material for the whole app and no code can
 *      override it, so the state is read rather than assumed.
 *   2. Never self-lock. A `MaterialState.DISABLE` result must not be turned
 *      into `Material.empty` — that is an explicit "draw nothing". The correct
 *      answer is `null`, which the caller pairs with a frosted fallback.
 *   3. Only some components honour a material anywhere on the page. Layout
 *      containers (Column/Row) do not — a material set on them only shows in a
 *      Navigation title bar or a bottom TabBar. Panels therefore carry the
 *      material on a transparent Toggle layer; see PanelsPanel in Index.ets.
 *   4. The material samples what is *behind* the node, never its siblings, so
 *      any tint has to be its own layer above the material.
 *
 * Every failure mode degrades to the frosted look this app had before, so a
 * device without the capability is a little flatter, never broken.
 */
import { uiMaterial } from '@kit.ArkUI';
import { deviceInfo } from '@kit.BasicServicesKit';
import { hilog } from '@kit.PerformanceAnalysisKit';

const DOMAIN: number = 0xFF10;
const TAG: string = 'PiikMaterial';

/** The material landed with API 26; earlier builds have no such namespace. */
export function isApi26OrAbove(): boolean {
  return deviceInfo.sdkApiVersion >= 26;
}

/**
 * The app-level material state from module.json5 metadata.
 *
 * `getMaterialInfo()` reads the manifest and never throws for a missing entry:
 * DEFAULT means "not configured", which still allows a per-component opt-in.
 */
export function materialState(): uiMaterial.MaterialState | undefined {
  if (!isApi26OrAbove()) {
    return undefined;
  }
  try {
    return uiMaterial.getMaterialInfo().state;
  } catch (error) {
    hilog.warn(DOMAIN, TAG, 'material info unavailable: %{public}s', String(error));
    return undefined;
  }
}

/** True only when the manifest forbids material outright. */
export function materialForbidden(): boolean {
  return materialState() === uiMaterial.MaterialState.DISABLE;
}

/**
 * True when the device can actually render the material.
 *
 * Both halves matter: the API has to exist *and* the device has to advertise
 * support. A device reporting false renders nothing for the material object,
 * which would leave the panel with no background at all if the fallback were
 * skipped.
 */
export function materialSupported(): boolean {
  if (!isApi26OrAbove() || materialForbidden()) {
    return false;
  }
  try {
    return uiMaterial.isImmersiveMaterialSupported();
  } catch (error) {
    hilog.warn(DOMAIN, TAG, 'material support probe failed: %{public}s', String(error));
    return false;
  }
}

/**
 * Device performance tier. Low-tier devices get a simplified material, so the
 * acceptance criteria are set against this rather than assuming the flagship
 * look.
 */
export function materialLevelName(): string {
  if (!isApi26OrAbove()) {
    return 'n/a';
  }
  try {
    const level: uiMaterial.MaterialLevel = uiMaterial.getGlobalMaterialLevel();
    if (level === uiMaterial.MaterialLevel.EXQUISITE) {
      return 'high';
    }
    if (level === uiMaterial.MaterialLevel.GENTLE) {
      return 'mid';
    }
    return 'low';
  } catch (error) {
    return 'n/a';
  }
}

/**
 * The light-sensing feedback colour, per scheme.
 *
 * The tint itself would be the obvious choice and is the wrong one: on the dark
 * scheme it is a dark translucent grey-blue, so a glow in that colour is
 * invisible against the panel it is drawn on. A soft white is what the system
 * uses by default, and the point of setting it explicitly is that `undefined`
 * means "no feedback".
 *
 * The light scheme inverts it. Over a near-white panel there is no headroom
 * above white, so the same glow disappears completely; a cool *dark* tint reads
 * as the pane deepening where it is touched, which is the same physical cue with
 * the sign flipped. The values live in PiikPalette (LIGHT_EFFECT) and are passed
 * in rather than defined here, so a palette change does not have to be mirrored
 * in two files.
 */

/**
 * Builds the material for a surface, or null when the caller must fall back.
 *
 * `tint` has to be translucent: a fully opaque colour blocks the filter and the
 * surface turns into a plain fill with the cost of a material and none of the
 * look.
 *
 * `glow` is the light-sensing colour and comes from the active palette; see the
 * note above for why it cannot be a constant.
 *
 * The style is THIN rather than REGULAR for a reason that is easy to get wrong:
 * `colorInvert` only reaches a material whose style is THIN or ULTRA_THIN —
 * with REGULAR the flag silently does nothing. A panel is a large translucent
 * sheet over an arbitrary page, so the thin end of the range is also the right
 * look; the two requirements agree.
 */
export function immersiveMaterial(tint: string, thin: boolean, glow: string): uiMaterial.Material | null {
  if (!materialSupported()) {
    return null;
  }
  try {
    return new uiMaterial.ImmersiveMaterial({
      style: thin ? uiMaterial.ImmersiveStyle.ULTRA_THIN : uiMaterial.ImmersiveStyle.THIN,
      materialColor: tint,
      // Lets the system adapt the material to the complement of the background.
      // Only the documented foreground attributes follow it, and the shell sets
      // its colours explicitly, so this is a refinement — it is set because it
      // costs nothing, not because legibility depends on it.
      colorInvert: true,
      // The shell draws its own rim and shadow; a second system shadow on top
      // reads as a double edge.
      applyShadow: false,
      // A panel is a surface, not a button: it must not deform under a press.
      interactive: false,
      // The light-sensing feedback. Omitting it is not neutral — `undefined`
      // means "no feedback", so a touch on the panel produces no light at all.
      // This is the part of the material users actually describe as 光感, and it
      // is the one option that works on every computing tier.
      lightEffect: { color: glow }
    });
  } catch (error) {
    // Construction failing is a degradation, not an error: the caller draws the
    // frosted version and everything stays usable.
    hilog.info(DOMAIN, TAG, 'material construction declined: %{public}s', String(error));
    return null;
  }
}

/**
 * True when the device is in the tier where the material is a real filter.
 *
 * Used for diagnostics only, and deliberately *not* to switch the carrier's
 * background. The SDK says `systemMaterial` itself affects `backgroundColor`,
 * `borderColor`, `borderWidth` and `shadow`, and advises against combining it
 * with those APIs — so filling in a background on the low tier would be fighting
 * the material rather than compensating for it. The carrier stays transparent on
 * every tier; whether that reads correctly on a `SMOOTH` device is the one thing
 * here that needs a device to confirm.
 */
export function materialIsFilter(): boolean {
  if (!isApi26OrAbove()) {
    return false;
  }
  try {
    return uiMaterial.getGlobalMaterialLevel() !== uiMaterial.MaterialLevel.SMOOTH;
  } catch (error) {
    return true;
  }
}

/**
 * One-line diagnosis for the settings panel.
 *
 * "No material" has four distinct causes — old API, manifest disabled, device
 * without support, construction refused — and they are indistinguishable on
 * screen. Naming the cause is what makes a report actionable.
 */
export function materialDiagnostics(): string {
  const api: number = deviceInfo.sdkApiVersion;
  if (!isApi26OrAbove()) {
    return `API ${api} < 26：无系统材质，使用毛玻璃。`;
  }
  const state: uiMaterial.MaterialState | undefined = materialState();
  if (state === uiMaterial.MaterialState.DISABLE) {
    return '清单已禁用材质（UIMaterial.state=disable），仅毛玻璃。';
  }
  if (!materialSupported()) {
    return '设备不支持沉浸材质，使用毛玻璃。';
  }
  const stateName: string = state === uiMaterial.MaterialState.ENABLE ? 'enable' : 'default';
  // The tier is part of the diagnosis on purpose: the same material looks
  // different across tiers, so "it looks wrong on this phone" is only
  // actionable once it says which tier that phone is.
  const tier: string = materialIsFilter() ? '高/中（滤镜）' : '低（无滤镜）';
  return `材质可用（清单 ${stateName}，算力 ${materialLevelName()} ${tier}）。`;
}