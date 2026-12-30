# Linux / Chromium / FreeType Rendering Pipeline

Upstream Chromium, Skia, Fontations, and FreeType behavior that `fontlab` relies on. Check these constraints before adding settings or changing defaults.

## Why Chromium diverged from native Linux text

- **Chromium dropped FreeType in version 139** (`crbug.com/349952802`, commit `2fc1ae19` deleted `--disable-features=FontationsLinuxSystemFonts`). All Chromium browsers, Electron apps, and CEF apps on Linux now rasterize glyphs through Skia's `SkTypeface_Fontations` / Skrifa backend.
- **Stock Chromium ignores `FREETYPE_PROPERTIES`** (`issuetracker.google.com/issues/415076053`, `WontFix`). Neither `autofitter:no-stem-darkening=0` / `cff:no-stem-darkening=0` nor `truetype:interpreter-version=35` reaches Fontations, and Skrifa has no stem darkening ([fontations#1407](https://github.com/googlefonts/fontations/issues/1407)).
- **Firefox / Zen, GTK, Qt, and terminals still use FreeType.** At `hintslight`, FreeType runs TrueType fonts through its autofitter (with pre-hint X+Y stem darkening when enabled, measured per face) and blends coverage linearly (`gamma=1.0`, `contrast=0.0`).

## Runtime FreeType hook (`chromium/text-shim.c`)

Rather than approximating FreeType in Skia's post-hint path stage, `chromium/text-shim.c` delegates `SkFontationsScalerContext` straight to the system `libfreetype.so.6` (already linked into Chromium, Electron, and CEF binaries):

1. **Discovery (startup, before glyph #0):** Walks `dl_iterate_phdr()` (main executable, `libcef.so`, `libelectron*`, `libskia.so`) for Skia's compiled-in `LCD_STOCK` table, finds the unique RIP-relative `LEA` to it, then runs a 1 to 3 hop caller BFS (or top-down AVX2/SSE2 scan) to find `SkFontationsScalerContext::generateImage` and its vtable (hop 1 in Brave, hop 2 in Vesktop and Spotify CEF, hop 3 in T3 Code and Antigravity Electron; fails closed without touching `.text` if unmatched).
2. **Dynamic layout detection:** Scans `generateMetrics` and its first Rust FFI callee (`unhinted_advance_width_or_zero`) at startup to auto-detect `fBridgeFontRef`, `fBridgeNormalizedCoords`, and the `BridgeNormalizedCoords` `Location` layout (`enum` in Chromium ≤158 / Electron vs `SmallVec` at `+0x18` in Chromium 159+). See [Shim Maintenance](shim-maintenance.md) when a future Skia/skrifa bump changes these layouts.
3. **Sandbox-safe zero-copy rasterization:** Installs CFI-safe x86-64 inline trampolines on `generateMetrics` and `generateImage` before the seccomp sandbox starts. At render time, font bytes `(data, len, ttc_index)` are read straight from `fBridgeFontRef` and normalized variation axes (`F2Dot14`) from `fBridgeNormalizedCoords` (`FT_Set_Var_Blend_Coordinates`). `FT_Face` handles live in a bounded LRU cache keyed by `(data, len, ttc, header/tail FNV-1a hash)` with a 1-slot bitmap bridge from `generateMetrics` to `generateImage`.
4. **Properties and passthrough:** `FT_Init_FreeType` inherits `FREETYPE_PROPERTIES` from the environment (including `truetype:interpreter-version=35`), and `FT_Property_Set` applies `DARKEN_PARAMS`. Skia's `fPreBlend.fG` gamma/contrast LUT still applies when `gamma != 1.0` or `contrast != 0.0`. Color emoji (COLR), embedded bitmaps, stroked paths, rotations, and huge glyphs (`> 128px`) pass through untouched to Fontations.
5. **Browser UI weight (`UI_WEIGHT=475|500|550`, optional `UI_VAR_FONT`):** In a browser's own process (`BROWSER_EXES` without `--type=`), Regular variable UI fonts (like `Adwaita Sans`) and static `Inter` (via `UI_VAR_FONT` when `family_name` and `num_glyphs` match `InterVariable.ttf`) are lifted to `wght=ui_weight` via `FT_Get_MM_Var` + `FT_Set_Var_Blend_Coordinates` on an un-darkened `FT_Library` (`no-stem-darkening=1`, avoiding double-darkening blur); other static Regular UI fonts use a dedicated `strong_small` `FT_Library` plus gentle X-only `FT_Outline_EmboldenXY(xstr, 0)` (preserving vertical grid snapping).

## Skia `SkMaskGamma` (`--text-contrast` and `--text-gamma`)

From Skia `src/core/SkMaskGamma.cpp` and Chromium `skia/BUILD.gn`:

| Platform | `SK_GAMMA_EXPONENT` | `SK_GAMMA_CONTRAST` | Notes |
|---|---:|---:|---|
| Linux / ChromeOS | `1.2` | `0.2` | Hardcoded compromise ([crbug/40267453](https://issues.chromium.org/issues/40267453)). |
| Android | `1.4` | `0.0` | Plus `SK_GAMMA_APPLY_TO_A8`. |
| macOS | `sRGB` (~`2.2`) | `0.0` | Paired with CoreGraphics stem darkening. |
| Windows | `sRGB` (~`2.2`) | `1.0` | Uses `contrast` to recover black-on-white weight. |

Key consequences of the LUT math (`dst = 1.0f - src`, `adjustedContrast = contrast * linDst`):

1. **`contrast` only affects dark text on light backgrounds.** For pure white text (`src = 1.0`), `linDst = 0.0`, so `contrast` has no effect.
2. **`gamma` pushes dark and light modes in opposite directions.** Higher `gamma` thickens light-on-dark (`rawSrca^(1/gamma)`) while thinning dark-on-light (`1 - (1 - srca)^(1/gamma)`).
3. **Skia assumes `dst = 1.0 - src`.** White text on a mid-tone colored surface (e.g. a blue chat bubble) gets over-brightened edges at high `gamma`.
4. **Match Firefox / native FreeType with `gamma=1.0`, `contrast=0.0` and FreeType stem darkening.** Gamma and contrast lift partial edge coverage (softer); FreeType stem darkening widens outlines before hinting (solid stems, sharper edges).

## Fontconfig and hinting behavior

- **Grayscale only:** `fontlab` always sets `rgba none`. Under grayscale, Skia collapses `full` hinting to `normal` (`if (kFull == h && !isLCD(*rec)) h = kNormal`).
- **`slight` forces vertical-only autohinting** (`FT_LOAD_TARGET_LIGHT`) and linear advances; bytecode (`interpreter-version=35` / `40`) only runs at `medium` or `full`.
- **Separate Chromium hinting:** Chromium reads `hintstyle` from fontconfig. When `chromium_hinting` differs from `hinting` or `mono_hinting`, `chromium-fonts.conf` appends a late rule visible only inside Chromium processes.
- **Fontconfig `embolden` (`small_bold`)** only works in GTK/Pango; Chromium and Qt ignore it.
- **109 PPI physical ceiling (1x 27" 1440p):** 14px UI text has ~11px cap height and 1.30 to 1.50px vertical stems. Pushing static `ui_weight` past ~450 under `slight` hinting crosses 1.50px and spills stems across 3 pixel columns. Pre-hint FreeType stem darkening avoids this by scaling per face and tapering with size.

## Sources

- [FreeType: On Slight Hinting, Proper Text Rendering, Stem Darkening and LCD Filters](https://freetype.org/freetype2/docs/hinting/text-rendering-general.html)
- [Fontations #1407: Support stem darkening for CFF driver and when autohinting](https://github.com/googlefonts/fontations/issues/1407)
- [Fontations PR #1496: `[skrifa]` support interpreter-version 35](https://github.com/googlefonts/fontations/pull/1496#issuecomment-3004330901)
- [Chromium #40267453: Wrong gamma correction value to Skia on Linux](https://issues.chromium.org/issues/40267453)
- [Arch Wiki: Font configuration](https://wiki.archlinux.org/title/Font_configuration)
- Upstream source checked: `google/skia` (`src/core/SkMaskGamma.cpp`, `src/core/SkScalerContext.cpp`, `src/ports/SkTypeface_fontations.cpp`) and `chromium/chromium` (`skia/BUILD.gn`, `ui/gfx/font_render_params_linux.cc`).
