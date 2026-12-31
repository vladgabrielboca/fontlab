# Rendering Baseline and Experiments

Current verified baseline for `fontlab`. Treat this as the floor for future changes: new work should improve on these numbers or add coverage without regressing them.

## Baseline (2026-12-06): Real `libfreetype.so.6` inside Chromium, Electron, and CEF

`chromium/text-shim.c` loads system `libfreetype.so.6` inside Chromium-family processes (`dlopen(RTLD_LAZY | RTLD_LOCAL)`, zero compile-time FreeType dependency) and hooks `SkFontationsScalerContext::generateMetrics` and `generateImage` via CFI-safe x86-64 inline trampolines. Font bytes (`fBridgeFontRef`) and normalized variation axes (`fBridgeNormalizedCoords`) are read zero-copy from memory (sandbox-safe), with struct offsets auto-detected from `generateMetrics` machine code and vtable discovery running a 1 to 3 hop BFS from Skia's `LCD_STOCK` anchor.

### Verified results

- **Setup:** Brave Origin `158.1.100.62` (Chromium 158), Zen `1.25b` (Firefox / FreeType reference), 27" 1440p `scale=1` (109 PPI), isolated `FONTCONFIG_FILE` and `gsettings` keyfile, `env -u LD_PRELOAD` (or pointed at the built shim with `FONTLAB_TEXT_CONF`).
- **Single glyphs (Inter 11 to 24px, all 31 glyphs x 9 sizes x 4 subpixel phases `0.00, 0.25, 0.50, 0.75`):** `relL1 = 0.0000`, `shapeDiff = 0`, `inkRatio = 1.0000` against Zen `lucidglyph`.
- **Multi-font prose (dark and light, 11/12/14px):**
  - `JetBrainsMono Nerd Font`: `1.000x` ink, `relL1 = 0.0000` vs. Zen.
  - `Liberation Serif`: `1.000x` ink, `relL1 = 0.0000–0.020` vs. Zen.
  - `Inter 400 / 700`: `1.000x` ink (`relL1 = 0.005–0.039` from Blink vs. Gecko HarfBuzz line kerning; individual glyphs are `0.0000`).
- **5-surface sweep (`#fff/#000`, `#fff/#121723`, `#e6e6e6/#24272e`, `#fff/#49659e`, `#1a1a1a/#fff`) + `@font-face` + color emoji:**
  - `lucidglyph` linear ink vs. Zen: `1.002 / 1.001 / 1.001 / 1.001 / 0.999`, partial-pixel share `0.692` (Zen `0.692`), solid share `0.232` (Zen `0.231`). Color emoji (`🚀🎉🔥`) pass through untouched (`chroma 255.0`).
  - `strong_small` (`500,500,1000,500,2500,400,4000,0`): matches Zen `strong_small` (`1.038 / 1.036 / 1.035 / 1.032 / 1.020`) with lower partial-pixel blur (`0.684` vs. `0.692`) and higher solid share (`0.242` vs. `0.231`), tapering to `+0.1%` on Bold.
- **Variable font (`Adwaita Sans` 14px, weights 300/400/500/700 + italic):** `1.000x` ink vs. Zen on all 5 styles.
- **Bytecode hinting (`hintfull` + `FREETYPE_PROPERTIES="truetype:interpreter-version=35"`, Liberation Serif 14px):** `L1 = 0.00` vs. Zen (`v40` differs by `639.62`).
- **Browser UI (`browser_ui_darkening=medium`, `UI_WEIGHT=500`, real Wayland Brave in nested headless `sway` + `grim`):** promotes Regular variable UI fonts (`Adwaita Sans`) to true `wght=500` via `FT_Get_MM_Var` + `FT_Set_Var_Blend_Coordinates` in the browser process only (static UI fonts fall back to `strong_small`). Omnibox partial-pixel share drops (`0.803` vs. `0.807` old outline hack) with web page pixels untouched (`max diff 0`).
- **Cross-engine coverage (startup hook + `fontlab doctor` ELF probe):**
  - `brave` (`/opt/brave-origin-bin/brave`): hop 1, hooked cleanly.
  - `vesktop` (`/opt/vesktop/vesktop`, Electron): hop 2, hooked across browser, zygote, and sandboxed pid-namespace renderer (`pid=1`), verified live FreeType glyph rasterization in nested headless `sway` (14,423 text pixels updated vs. stock Fontations, zero crashes).
  - `spotify` (`/opt/spotify/libcef.so`, CEF): hop 2, hooked cleanly.
  - `antigravity` (`/opt/Antigravity/antigravity`, Electron): hop 3, hooked cleanly.
  - `t3code` (`/tmp/.mount_T3-*/t3code`, Electron AppImage): hop 3, hooked cleanly.

## Still-relevant notes

- **Google Sans title weight flip:** Fresh address-bar Google searches omit the Google Sans `@font-face` and fall back to `sans-serif`, while in-page navigation loads Google Sans (~102% of stock Inter ink at 22px). The optional `googlesans` package installs stock `Google Sans Flex` and aliases `Google Sans`, `Google Sans Text`, and `Google Sans Display` to it (`0` differing pixels at 400/500/700 against Google's web font).
- **`FONTCONFIG_FILE` child isolation:** Renderers resolve families through the browser process over IPC, so only the Chromium process that loaded the shim needs `chromium-fonts.conf`. `child_env()` drops the shim's `FONTCONFIG_FILE` before every `exec*`/`posix_spawn` so terminals and helper tools opened by Electron apps keep the desktop fontconfig.
- **GPU OOP-R:** In nested headless `sway`, GPU OOP-R and `--disable-gpu-rasterization` produce `L1 = 0.0` at both `gamma=1.0` and `gamma=2.2`. The renderer applies `SkMaskGamma::PreBlend` before uploading glyph masks.

## Ruled out

Keep these out of future experiments unless upstream Chromium or Skia changes:

| Approach | Why it failed |
|---|---|
| `FREETYPE_PROPERTIES` in stock Chromium (>139) | Ignored since Chromium removed FreeType (`FontationsLinuxSystemFonts` deleted). Only reaches Chromium through `text-shim.c`'s `libfreetype.so.6` hook. |
| Post-hint outline widening in `generateImageFromPath` | Ran after Skia locked mask bounds, clipping/shifting 6 to 14 of 31 glyphs; centered widening smeared left stem edges; x-only thickening lacked y darkening; hardcoded stem width under-darkened monospace (`0.89x`) and serif (`0.97x`). Replaced by real FreeType. |
| Mask coverage lift (`a + k*a*(1-a)`) | Brightened partial-coverage edge pixels instead of widening stems, making text look blurry. |
| Raising `gamma` (`>= 1.3`) or stacking `gamma` with darkening | Softens edges on dark surfaces, thins light mode, and over-brightens white text on colored backgrounds (Skia assumes `dst = 1 - src`). Pair FreeType darkening with `gamma=1.0`, `contrast=0.0`. |
| `small_bold` (`fontconfig embolden`), `FC_MATRIX`, `font-variation-settings` on system fonts | Ignored by Chromium/Fontations (only GTK/Pango honors `embolden`; only `@font-face` honors CSS variation settings). |
| Synthetic bold / `prep`+`SHPIX` bytecode darkening | Synthetic bold strokes after hinting (blurring horizontal bars); `prep` y-tapers thin `s`/`a`/`S` spines; post-hint x shifts add 3-column fringes. |
| Static `ui_weight >= 475` at `slight` hinting (109 PPI) | Vertical stems cross the ~1.50px threshold without horizontal grid snapping and spill across 3 pixel columns. |
| Judging 1px text detail in `omaview` | GTK4 bilinear-filters images at odd margins (half-pixel shift). Inspect captures at 100% in a browser or pixel-diff directly. |
| `brave --headless=new --screenshot` | Hangs on `chrome://brave-origin-startup/`. Drive headless Brave over CDP (`--remote-debugging-port`, `Page.captureScreenshot`) with viewport height >= 120px, and seed `Local State` with `{"brave":{"origin":{"free_tier_accepted":true}}}` for headful windows. |

## Logging new experiments

Append new runs below with:
1. Date, app/engine versions, display scale/PPI, and surfaces/sizes tested.
2. Settings compared against this baseline (and stock if relevant).
3. Pixel metrics (`relL1`, linear ink ratio, partial/solid pixel share) plus visual notes at 1x and 3x.
4. Any new dead ends added to the "Ruled out" table above.

## Browser UI darkening on static Inter + `chromium_darkening` (2026-12-07)

- **Setup:** Brave Origin `158.1.100.62`, `libfreetype.so.6` (`hintslight`), `web_fonts=inter` (`Inter-Regular.ttf`, static), `chromium_darkening=freetype`, `gamma=1.0`, `contrast=0.0`, 109 PPI (`scale=1`), tabs (12px) and omnibox (14px).
- **Root cause found:** With `web_fonts=inter` + `chromium_darkening=freetype`, `browser_ui_darkening=medium` was previously a complete no-op: `Inter-Regular.ttf` is static (`FT_FACE_FLAG_MM == 0`), and `init_freetype()` only applied `UI_STRONG_PARAMS` when `!ft_darken`.
- **FreeType glyph measurements (`Inter-Regular` + `freetype` = `1.000x` baseline):**
  - `Inter-Regular` + `strong_small`: `1.062x` ink (`solid 0.193 / partial 0.807`) at 12px; `1.055x` (`0.198 / 0.802`) at 14px.
  - `Inter-Regular` + `strong_small` + X-only `FT_Outline_EmboldenXY(12..16, 0)`: `1.172–1.208x` (`0.221–0.232 / 0.779–0.768`) at 12px; `1.149–1.180x` (`0.217–0.253 / 0.783–0.747`) at 14px.
  - `InterVariable.ttf` (`opsz=14`, `0` GID mismatches across all 2,852 cmap codepoints, `num_glyphs=2937` identical to `Inter-Regular.ttf`) + `freetype`:
    - `subtle` (`wght=450`): `1.082x` (`0.199 / 0.801`) at 12px; `1.085x` (`0.277 / 0.723`) at 14px.
    - `medium` (`wght=500`): `1.160x` (`0.225 / 0.775`) at 12px; `1.165x` (`0.279 / 0.721`) at 14px.
- **Headless Brave CDP regression check (`off` vs `subtle`/`medium`/`strong`/`static_fb`):**
  - Browser process loaded `UI_VAR_FONT` (`family=Inter glyphs=2937`) and swapped static `Inter` to `InterVariable.ttf` at `wght=450/500/550` (confirmed via `FONTLAB_SHIM_DEBUG=1`).
  - Renderer process (`pid=1`) never loaded `UI_VAR_FONT`, and web page screenshots across dark/light/bold/emoji had `max pixel diff = 0` against `off` for all 4 modes.

## Browser UI double-darkening fix (2026-12-08)

- **Setup:** Live Brave Origin `158.1.100.62` (109 PPI `scale=1`, `web_fonts=inter`, `chromium_darkening=freetype`, `browser_ui_darkening=medium`, `gamma=1.0`, `contrast=0.0`, `hintslight`), omnibox (`14px`, `subx=0`, white `#ffffff` + gray `#a1a1a1` on `#000000`) and tabs (`15px`, `subx=0..3`, `#ffffff` on `#1a1a1a` and `#5b5b5b` on `#000000`).
- **Root cause found:** Weight-lifted variable UI faces (`InterVariable.ttf` and native `Adwaita Sans`) were opened on `ft_lib` with `autofitter:no-stem-darkening=0` still active (or `UI_STRONG_PARAMS` when `chromium_darkening=off`). Stacking X+Y stem darkening on top of `wght=500` pushed 14px stems to `1.66–1.73px` (`E` horizontal bar blur `128/255`) and 15px tab stems to `1.77px` (`84.7%` 3-column stems), making dimmed gray UI text look fuzzy.
- **Fix applied (`ft_lib_nodark` + `UI_WEIGHT` `475/500/550`):**
  - `ft_lib` strictly follows `ft_darken`/`darken_params`; `ft_lib_ui` (`strong_small`) applies only to static Regular UI fallback faces; weight-lifted variable UI faces use `ft_lib_nodark` (`no-stem-darkening=1`, with a companion `nodark` `FT_Face` on `FaceEntry` so native variable UI fonts keep `ft_lib` for Bold/Light).
  - Metrics vs. `Inter-Regular + freetype` (`1.000x` baseline):
    - `InterVariable wght=475` (`subtle`, no darken): `1.054x` ink at 14px (`l` stem `1.46px`).
    - `InterVariable wght=500` (`medium`, no darken): `1.098x` ink at 14px (`E` bar blur `104/255` vs. `128/255` stacked), 15px tab 3-column stems `68.1%` (down from `84.7%`).
    - `InterVariable wght=550` (`strong`, no darken): `1.186x` ink at 14px.
  - *Alternative benchmarked (kept in reserve):* normal-target autohinting (`FT_LOAD_FORCE_AUTOHINT` on lifted UI glyphs) cuts 14px omnibox 3-column stems further (`11.1%` vs. `44.4%`, `SolidStem 94.4%`, `E` bar blur `88/255`), at the cost of occasional ±1px horizontal bearing shifts relative to HarfBuzz linear advances (e.g. `=T`).
- **Headless Brave CDP regression check:** Browser process swapped static `Inter` to `InterVariable.ttf (wght=475/500, nodark)`; renderer web pages across Inter 400/700, Adwaita Sans 400/700, and emoji stayed byte-for-byte identical (`0` diff) to `off`.

## Variable-font `FT_Set_Var_Design_Coordinates` fix + `FT_OUTLINE_OVERLAP` finding (2026-12-31)

- **Setup:** Brave Origin, Chrome, Helium (Chromium 159+, `smallvec+0x18`, OS-wide `libpango-1.0.so.0` proxy via `LD_LIBRARY_PATH=$PWD/chromium`), Zen `--headless --screenshot` (FreeType 2.15.0 reference), matched darkening curve `500,400,1000,400,2500,400,4000,0`, `gamma=1.0`, `contrast=0.0`, `hintslight`, 62 ASCII glyphs (`A-Za-z0-9`) across `12, 14, 15, 16, 18, 24px`.
- **Two distinct causes identified:**
  1. **`F2Dot14` quantization + `skrifa` `avar` rounding (real shim bug, fixed):** Reading `skrifa::instance::Location` (`F2Dot14`) and shifting `<< 2` into `FT_Set_Var_Blend_Coordinates()` lost 2 bits of precision and differed from FreeType's `FT_Set_Var_Design_Coordinates()` normalization:
     - `InterVariable 400` and `Adwaita Sans 400` at `15px` (`font-optical-sizing: auto`): `opsz=15` normalized to `910 << 2 = 3640` instead of FreeType's `3641` (`65536/18`), differing on `30–31/62` glyphs (up to `67/255` on `N`, `1–4/255` on others).
     - `InterVariable 650` and `Adwaita Sans 650` across all sizes: `skrifa` rounded `avar`-mapped `wght=650` to `7373 << 2 = 29492` instead of FreeType's `29490`, differing on `28–42/62` glyphs (up to `14/255`).
     - **Fix:** `read_design_coords()` reads `BridgeNormalizedCoords::filtered_user_coords` (`Vec<VariationSetting>` at `nc + 0x00..0x18` when `NC_LAYOUT_SMALLVEC && ctx_nc_base >= 24`), validates every axis tag against `FT_MM_Var`, and calls `FT_Set_Var_Design_Coordinates()` directly (falling back cleanly to `FT_Set_Var_Blend_Coordinates()` on older `enum` Electron/CEF binaries). After the fix: `0/62` diffs (`max=0`) across all sizes (`12–24px`), both `optical-sizing: auto` and `none`, and both `wght=400` and `wght=650` on `InterVariable`, `Adwaita Sans`, and static `Inter`, and `0` diff across Brave (cold & warm), Chrome, and Helium.
  2. **`Google Sans Flex` overlapping contours (`OVERLAP_SIMPLE` / `FT_OUTLINE_OVERLAP`, not a fontlab bug):** All `26/62` differing glyphs (`A, B, E, F, G, H, K, P, Q, R, T, X, Y, a, e, ...`) have OpenType `OVERLAP_SIMPLE`/`OVERLAP_COMPOUND`, which sets `FT_OUTLINE_OVERLAP (0x40)` in FreeType. Brave + `text-shim.c` matches direct system `libfreetype.so.6` (`FT_Load_Glyph` + `FT_Render_Glyph`) with `0/62` diffs (`max=0`) at `400 auto` and `650 none`. Headless Zen `--screenshot` matched FreeType only with `FT_OUTLINE_OVERLAP` stripped (`0` diff), because Firefox's software Skia A8 path (`gfx/skia/skia/src/ports/SkFontHost_FreeType_common.cpp:1793`) calls `FT_Outline_Get_Bitmap` instead of `FT_Render_Glyph` (bypassing FreeType 2.10.3+'s overlap oversampling, which live GPU WebRender calls via `FT_Render_Glyph`).
