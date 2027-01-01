# Linux / Chromium / FreeType Rendering Pipeline

Upstream Chromium, Skia, Fontations, and FreeType behavior that `fontlab` relies on. Check these constraints before adding settings or changing defaults.

## Why Chromium diverged from native Linux text

- **Chromium 139+ dropped FreeType on Linux** (`crbug.com/349952802`, `--disable-features=FontationsLinuxSystemFonts` deleted). Browsers, Electron apps, and CEF apps unconditionally rasterize glyphs through Skia's `SkTypeface_Fontations` / `skrifa`.
- **Chromium ignores `FREETYPE_PROPERTIES`** (`issuetracker.google.com/issues/415076053`, `WontFix`). Neither `autofitter:no-stem-darkening=0` nor `truetype:interpreter-version=35` reaches Fontations, and `skrifa` has no active stem darkening ([fontations#1407](https://github.com/googlefonts/fontations/issues/1407)).
- **Firefox / Zen, GTK, Qt, and terminals still use FreeType.** At `hintslight`, FreeType runs TrueType fonts through the autofitter (with pre-hint stem darkening when enabled) and blends linearly (`gamma=1.0`, `contrast=0.0`).

## How `chromium/text-shim.c` restores real FreeType

1. **Startup hooking (x86-64):** Locates Skia's `LCD_STOCK` table, verifies `SkFontationsScalerContext::generateImage` and vtable (1-3 hops, or ~30 us from `shim-cache`), auto-detects `fBridgeFontRef` and `fBridgeNormalizedCoords` (`enum` vs `SmallVec`), and installs CET/IBT-safe inline trampolines on `generateMetrics` and `generateImage` before seccomp starts. Fails closed if unmatched.
2. **Sandbox-safe zero-copy rendering:** Reads font bytes `(data, len, ttc_index)` from `fBridgeFontRef` and variation coordinates from `fBridgeNormalizedCoords` (preferring design-space `FT_Set_Var_Design_Coordinates` when `fvar` + `design_coords` are available, with `F2Dot14` `FT_Set_Var_Blend_Coordinates` fallback) straight from process memory. `FT_Init_FreeType` runs lazily per thread inside the renderer sandbox (zero syscalls). Color emoji (COLR), bitmaps, stroked paths, rotations, and glyphs outside `4..128px` pass through untouched to Fontations.
3. **Hinting & stem darkening modes:**
   - **`chromium_hinting=slight` (default with darkening):** Uses `FT_LOAD_TARGET_LIGHT` so FreeType's autofitter applies native pre-hint X+Y stem darkening from `DARKEN_PARAMS` (and `FREETYPE_PROPERTIES`, including `truetype:interpreter-version=35` when darkening is off at `medium`/`full`). Pixel-exact against Firefox/FreeType.
   - **`chromium_hinting=none` with darkening (`HINT_NONE=1`):** Uses `FT_LOAD_NO_HINTING` and applies piecewise-linear, weight-attenuated pre-render stem darkening (`FT_Outline_EmboldenXY` before `FT_Render_Glyph`, tapering to 0 at large sizes and bold weights) so hintless TrueType fonts darken cleanly with exact bounds and zero clipping. If system FreeType natively supports `truetype:no-stem-darkening`, delegates to it automatically.
4. **Browser UI weight (`UI_WEIGHT=475|500|550`, optional `UI_VAR_FONT`):** Active only in a browser's own process (`BROWSER_EXES` without `--type=`). Lifts Regular variable UI fonts (like `Adwaita Sans`) and static `Inter` (swapped to `InterVariable.ttf` when `family`, `num_glyphs`, and cmap probes match) to optical `wght` on an un-darkened `FT_Library` (no double-darkening blur). Other static Regular UI fonts use `strong_small` + gentle X-only `FT_Outline_EmboldenXY(xstr, 0)`.

## Skia `SkMaskGamma` (`--text-contrast` and `--text-gamma`)

| Platform | `SK_GAMMA_EXPONENT` | `SK_GAMMA_CONTRAST` | Notes |
|---|---:|---:|---|
| Linux / ChromeOS | `1.2` | `0.2` | Hardcoded compromise ([crbug/40267453](https://issues.chromium.org/issues/40267453)). |
| Android | `1.4` | `0.0` | Plus `SK_GAMMA_APPLY_TO_A8`. |
| macOS | `sRGB` (~`2.2`) | `0.0` | Paired with CoreGraphics stem darkening. |
| Windows | `sRGB` (~`2.2`) | `1.0` | Uses `contrast` to recover dark-on-light weight. |

LUT consequences (`dst = 1.0f - src`, `adjustedContrast = contrast * linDst`):
- `contrast` only affects dark text on light backgrounds (at pure white text, `linDst = 0`).
- Higher `gamma` thickens light-on-dark while thinning dark-on-light, and over-brightens white text on mid-tone colored surfaces.
- With `FREETYPE=1` + `gamma=1.0, contrast=0.0`, `copy_mask_with_preblend()` skips Skia's `fPreBlend.fG` LUT directly (`memcpy`), matching Firefox/FreeType with zero IPC/argv rewriting.

## Fontconfig constraints

- **Grayscale only:** `rgba none`. Under grayscale, Skia collapses `full` hinting to `normal`.
- **`slight` forces vertical-only autohinting** (`FT_LOAD_TARGET_LIGHT`) and linear advances; bytecode (`interpreter-version=35`/`40`) runs only at `medium`/`full`.
- **Separate Chromium hinting:** When `chromium_hinting` differs from `hinting`/`mono_hinting`, `chromium-fonts.conf` appends a late rule visible only inside Chromium.
- **109 PPI physical ceiling (1x 27" 1440p):** Pushing static `ui_weight` past ~450 under `slight` hinting pushes 14px stems past 1.50px across 3 pixel columns. Pre-hint stem darkening avoids this by scaling per face and tapering with size.

## Sources

- [FreeType: On Slight Hinting, Proper Text Rendering, Stem Darkening and LCD Filters](https://freetype.org/freetype2/docs/hinting/text-rendering-general.html)
- [Fontations #1407](https://github.com/googlefonts/fontations/issues/1407) | [Fontations PR #1496](https://github.com/googlefonts/fontations/pull/1496#issuecomment-3004330901) | [Chromium #40267453](https://issues.chromium.org/issues/40267453)
- Upstream source: `google/skia` (`SkMaskGamma.cpp`, `SkScalerContext.cpp`, `SkTypeface_fontations.cpp`), `chromium/chromium` (`skia/BUILD.gn`, `ui/gfx/font_render_params_linux.cc`).
