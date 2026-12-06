# Rendering Experiments

Benchmarks already run on this repo. Check this log before testing new settings, and append new results at the bottom.

## Ruled out

| Hypothesis / setting | Tested on | Measured outcome |
|---|---|---|
| ~~`antialias=rgb` in Chromium~~ **Overturned by Experiment 5** | Chromium 158 (Fontations), 5 surfaces | The old verdict scored chroma as a defect, but Windows Chrome's ClearType text has more chroma (`0.47`) than Linux `rgb` (`0.37`). Measured against real Windows captures, `rgb` + `slight` is about 2x closer than any grayscale config. The softer edges it showed come from Skia's wide LCD filter (see Experiment 5). |
| `hinting=full` or `medium` for matching Windows Chrome | Chromium 158 vs Windows Chrome 150 captures (2026-11-27) | Rounded advances and Skrifa bytecode put glyphs on different pixels than Windows: Segoe UI 14px L1 to Windows `16.4` (`rgb full`) and `19.3` (`grayscale medium`) vs `9.3` (`rgb slight`). Windows Chrome uses subpixel positioning, which only `slight` keeps on Linux. |
| Static `darkening >= 0.35` with `gamma >= 1.6` | Chromium 158 + Messenger dark/blue screenshot | Double-thickens `#ffffff` text on `#121723` dark navy and `#49659e` blue bubbles (`dblW 20.6–22.3%`, `bld3 40.2%`, `B 1.29–1.33x`), leaving chalky doubled white stems. |
| Waxweiler `gamma=1.8, contrast=0.0` + static `darkening 0.10–0.30` | Chromium 158, 5 surfaces | Because `darken.py` is static (unlike macOS dynamic darkening), light mode washes out (`phys L 0.87–0.90x`) while dark mode still blooms (`dblW 20.2–21.9%`). |
| `gamma >= 2.0` even at `darkening=0.00` | Chromium 158, `#000`/`#121723`/`#49659e` | Even with stock Inter 400 outlines, `dblW` hits `21.1%` at `g=2.0` and `24.2%` at `g=2.2` on dark and colored surfaces. |
| `ui_weight 475` or `500` with `hinting=slight` | Chromium 158, 12–16px Inter | Vertical stems reach `1.50–1.56px` at 14px without horizontal grid snapping, spilling across 3 pixel columns (`4-9-4`/`3-9-5`; `3px bleed 35–46%` vs `14%` stock) and looking fuzzy. |
| `hinting=full` on instanced `Inter 430 / 450 / 475` | Chromium 158, 12–16px | Uneven spacing and skinny stems at 14px. Only `w500` crosses Skrifa's 2px snap threshold, and `w500 full` causes `+22–37px` line-width jumps across sizes. |
| `small_bold` (`fontconfig embolden`) in Chromium or Qt | Chromium 158 (`13px` and `22px`), 2026-11-23 | `0` differing pixels in Chromium and Qt at every size; only GTK/Pango honors it. |
| Size-dependent weight via CSS `@font-face` or `darken.py` | Chromium 158, 2026-11-23 | `@font-face` cannot override `sans-serif`/`system-ui`/missing-family fallbacks, and static `ui_weight`/`darkening` thickens 22px titles by the same or larger percentage as 13px body text. Only a patched Skrifa darkener can scale by ppem. |
| `FREETYPE_PROPERTIES` in Chromium/Electron | Chromium 158 (>139) | Ignored since FreeType was removed (`FontationsLinuxSystemFonts` flag deleted). Still active in FreeType apps (Firefox, GTK, Qt and terminals). |
| `ui_weight 450` + `darkening >= 0.05`, or `gamma >= 1.3` at `ui_weight 450` | Chromium 158, 12–16px Inter (2026-11-26) | w450 stems measure ~1.45px at 14px; any added ink or edge brightening tips them over the 1.5px cliff: `bld3 44.4–50.4%` (vs 32–34% at w430) with 'm'/'n' counters closing. |
| Chromium `gamma > 1.2` (incl. Experiment 5's `g1.6`) | User's eye on screen, Brave, 2026-11-27 | Scored closest to the Windows screenshots by pixel L1, but on the real screen the user finds it awful: text "pops out" and looks 3D (reported several times). Not color fringes: with the box filter, fringe saturation is lower at `g1.6` than at `g1.2` on all surfaces. It shifts ink (dark-on-light heavier, light-on-dark thinner). Keep `gamma=1.2`. |
| `sf_weight 475` with `hinting=slight` | Chromium 158, 12–16px SF Pro Text (2026-11-26) | SF Pro Text 475 stems measure ~1.55px at 14px: `bld3 53–57%` 3-column bleed even at `g=1.2`. SF stays clean at 450 or below (28.1% at 14px). |
| Matching 2x/3x Retina Apple screenshots on 1x 109 PPI | 27" 1440p (`109 PPI`) vs `1206x1470` iPhone shot | The Retina shot has `51px` cap height and `6–7px` stems vs `~11px` and `1.3–1.5px` at 109 PPI. |
| "Subpixel text is softer than grayscale" *in the framebuffer* (Chromium `rgb` + box filter) | Grim captures (the user's and Experiment 10's), Brave Wayland window, 2026-11-29 | Same ink, same luma edge steepness: LCD `vSteep 133–136`, forced grayscale `130–142` on the same page. Only the stock Skia filter is soft (`111`). Softness seen on the glass is past the framebuffer, and not the DP link (Experiment 10). |
| Judging 1px detail in omaview (omarchy-imageview) | Experiment 10 | GTK4 draws a picture at a half-pixel offset when its margin is odd and bilinear-filters it: one of two side-by-side captures came out at `fx = -0.5` (residue `0.01/255` after a bilinear half-pixel shift), the other pixel-exact. The viewer made "only one of them clear". Judge in a browser at 100% instead. |
| Size-aware darkening via Blink synthetic bold (thinned outlines + OS/2 weight 150) | Experiment 11 | Ink tapers right (+14% at 14px, stock at 36px+), but Skia strokes after hinting, so horizontal edges sit ~0.3-0.5px off grid: blurry, clearest at 32px. |
| `font-variation-settings` / auto `opsz` on fontconfig system fonts | Experiment 11, 2026-11-22 scratch test | Ignored, pixel-identical. Only `@font-face` web fonts get variations. |
| Fontconfig `pixelsize` family/`FC_MATRIX`/`FC_EMBOLDEN` selection in Chromium | Experiment 12, 2026-11-30 | Typeface matching has no size, so size rules only reach render params (hintstyle/rgba); Fontations ignores `FC_MATRIX` and `FC_EMBOLDEN` for the matched face. Use a `prep` CVT taper plus a size-dependent hintstyle, and a glyph-program `SHPIX` waiver for x stems. |
| Mask coverage lift (`chromium_darkening` light/medium/strong, `STEM_DARKEN`, 2026-12-01 to 2026-12-05) | Experiment 15, user's eye | Lifts partial coverage (`a + k*a*(1-a)`), so edge pixels get brighter instead of stems getting wider: the user saw it as bolder but blurrier. Replaced by outline darkening, which lowers the partial-pixel share instead. |
| Grayscale-only gamma/contrast (`GRAY_GAMMA`, `GRAY_CONTRAST`) on Chromium 158 | Experiment 15 | On Brave 158.1.100.62 the hooked function is the member `SkScalerContext::generateImageFromPath(const SkGlyph&, ...)`, not the static `GenerateImageFromPath(SkMaskBuilder&, ...)` the hook assumed, so these hooks read the wrong arguments. Removed with subpixel support. |
| `FREETYPE_PROPERTIES` interpreter version 35 vs 40 in Firefox | Experiment 15, headless Zen 1.25b | Pixel-identical at hintslight on Inter: hintslight sends TrueType fonts through the autofitter, which never runs the bytecode interpreter. |
| Post-hint x-only outline widening in `generateImageFromPath` (Experiment 15/16) | Experiment 17, Brave 158 vs Zen 1.25b | 6–14 of 31 glyphs overflow Skia's pre-sized undarkened mask and clip or shift sideways; `-amount/2` centering smears left stem edges; +43% X over-widening compensates for 0% Y darkening; hardcoded `STEM_PER_1000=90` under-darkens JetBrains Mono (`0.89x`, `relL1 0.22`) and Liberation Serif (`0.97x`, `relL1 0.15`). Replaced by real `libfreetype.so.6` inside `SkFontationsScalerContext`. |

## Experiment 1 (2026-11-23): Google Search title weight flip (`google-sans-titles`)

- **Setup**: Headless Chromium 158 + CDP `CSS.getPlatformFontsForNode`, 30-site survey.
- **Finding**: Fresh address-bar Google searches omit the Google Sans `@font-face` and fall back to `sans-serif` (fontlab's heavier Inter), while in-page navigation loads Google's Google Sans webfont (~102% of stock Inter ink at 22px). Only Google sites flipped weight on the same titles.
- **Fix**: Added optional `googlesans` package (stock upstream `Google Sans Flex` variable font, no weights or darkening) plus `prepend+strong` aliases for `"Google Sans"`, `"Google Sans Text"`, and `"Google Sans Display"` in `70-fontlab-render.conf`, so they also work under `web_fonts=system` and `windows`. Verified `0` differing pixels at 400/500/700 against Google's web font.

## Experiment 2 (2026-11-25): Chromium 158 Fontations multi-surface sweep (340+ configs)

- **Environment**: Arch Linux, Hyprland, 27" 1440p `scale=1` (109 PPI), Chromium `158.0.8127.88` (Fontations + `fontlab-text-shim.so`), `12px–16px`.
- **Surfaces**: `#ffffff` on `#000000`, `#ffffff` on `#121723` (Messenger dark navy), `#e6e6e6` on `#24272e` (dark UI), `#ffffff` on `#49659e` (Messenger blue bubble), and `#1a1a1a` on `#ffffff` (light).
- **Metrics**: Physical linear-light ink weight (`sRGB -> linear` luminance relative to stock Linux `w400 d0.00 slight c0.2 g1.2 = 1.00x`), `dblW` (% adjacent horizontal pixel pairs both >=72% white on dark, catching glowing/doubled white stems), `bld3` (% vertical stems spanning >=3px), `vSteep`/`hSteep` edge steepness, `dw` (max width shift vs stock across 12–16px), plus 1x and 3x visual inspection on prose, stems (`HIIIllnnmm`), and diagonals (`wwvvkkxxzz`).

### Main takeaways

1. **Use one primary weight lever.** Pick mild `ui_weight=430` + `g=1.4`, or `w400` + `darkening 0.25–0.35` + `g=1.1–1.2`, or stock `w400 d0.00` + `c=1.0 g=1.6`. Combining two levers double-thickens dark mode.
2. **Under `slight` hinting, `darkening` blurs vertical stems less than `ui_weight` at equal ink.** `DARKEN_Y_EM = 1.25 * DARKEN_X_EM` puts more weight onto vertically-hinted horizontal strokes while leaving glyph advances unchanged (`dw = 0px`).
3. **True `wght=430` (`d=0.00`) stays below the 1.5px 3-column blur cliff** and keeps cleaner diagonal vertices (`w, v, k, x`) than `darken.py`.

### Top multi-surface configs (all `antialias=grayscale`)

| Rank | Archetype | Font & weight | `darkening` | `hinting` | `c` / `g` | Phys (Navy / Blue / Light) | dblW | bld3 | vS / hS | dw | Notes |
|---:|---|---|---:|---|---|---|---:|---:|---|---:|---|
| 1 | Android `g=1.4` + real `wght` | `inter 430` | `0.00` | `slight` | `0.6 / 1.4` | `1.13x / 1.11x / 1.07x` | 14.6% | 32.1% | 0.63 / 0.62 | 2px | Cleanest diagonals, real weight, zero bloom; applies to GTK/Qt too. |
| 2 | Linux `g=1.2` + darken | `inter 400` | `0.35` | `slight` | `0.4 / 1.2` | `1.14x / 1.17x / 1.14x` | 14.3% | 34.2% | 0.63 / 0.62 | 0px | Matched dark/light weight, no high-gamma feel, `dw=0`. |
| 3 | Windows `d=0` (capped) | `inter 400` | `0.00` | `slight` | `1.0 / 1.6` | `1.13x / 1.12x / 1.07x` | 15.9% | 29.2% | 0.64 / 0.64 | 0px | Lowest blur at `~1.13x`; stock Inter 400 (Chromium-only effect). |
| 4 | Moderate `g=1.4` + light darken | `inter 400` | `0.25` | `slight` | `0.4 / 1.4` | `1.15x / 1.13x / 1.05x` | 15.7% | 32.5% | 0.62 / 0.61 | 0px | Zero-drift sibling of #1. |
| 5 | Zero-shim Linux default | `inter 400` | `0.25` | `slight` | `0.2 / 1.2` | `1.08x / 1.07x / 1.05x` | 13.3% | 30.0% | 0.63 / 0.62 | 0px | No shim needed; Chromium matches native GTK/Qt and Flatpaks. |
| 6 | Pure moderate gamma | `inter 400` | `0.00` | `slight` | `0.6 / 1.4` | `1.07x / 1.06x / 1.03x` | 13.5% | 27.4% | 0.63 / 0.62 | 0px | Subtle, crisp step up from stock. |
| 7 | macOS font family | `sf 450` | `0.00` | `slight` | `0.4 / 1.4` | `1.12x / 1.11x / 1.03x` | 15.3% | 32.3% | 0.63 / 0.62 | 0px | Best non-Inter option (`sf_weight=450`). |
| 8 | Skrifa 2px full autohint | `inter 500` | `0.00` | `full` | `0.2 / 1.2` | `1.25x / 1.21x / 1.13x` | 19.5% | 29.7% | 0.67 / 0.62 | 22px | Hard 2px snapped stems at 14–16px, zero shim; wide tracking jump (`+22–37px`). |

## Experiment 3 (2026-11-25): Firefox 161 (FreeType) vs. Chromium 158 (Fontations) pixel twins

- **Setup**: Rendered the same 5-surface Inter 400 page in headless Firefox `161.0` (`layout.css.devPixelsPerPx=1.0`, `MOZ_DISABLE_CONTENT_SANDBOX=1`) across 4 `FREETYPE_PROPERTIES` modes, then matched each against all 167 Chromium Fontations renders by minimum pixel-aligned L1 distance.
- **Finding**: FreeType's `all` and `strong` (lucidglyph) stem darkening are subtler than expected (`+3%–8%` dark, `+8%–12%` light vs stock Chromium) because Firefox/Cairo blends at `gamma=1.0` while Chromium defaults to `gamma=1.2`. Chromium Fontations can match FreeType closely (`L1 3.1–3.7 / 255`):

| Firefox (FreeType) reference | FF phys (N / B / L) | FF dblW / bld3 | Closest Chromium (Fontations) twin | Twin phys (N / B / L) | Pixel L1 |
|---|---|---:|---|---:|---:|
| FreeType `off` (stock FT) | `0.92x / 0.93x / 1.01x` | `9.7% / 23.2%` | `w400 d0.00 slight c0.2 g1.0` | `0.94x / 0.94x / 1.05x` | n/a |
| FreeType `all` (`cff` + `autofitter`) | `1.03x / 1.03x / 1.08x` | `11.7% / 32.2%` | `w400 d0.25 slight c0.2 g1.1` *(or `c0.0 g1.0`)* | `1.04x / 1.04x / 1.08x` | 3.24 |
| FreeType `strong` (lucidglyph) | `1.08x / 1.07x / 1.12x` | `13.2% / 35.3%` | `w430 d0.00 slight c0.4 g1.2` or `w400 d0.25 slight c0.4 g1.2` | `1.06–1.08x / 1.05–1.07x / 1.08–1.09x` | 3.74 |
| FreeType `v35 + full` (classic BCI) | `0.96x / 0.93x / 1.02x` | `10.4% / 21.4%` | `w400 d0.00 full` *(Inter 400 native v40 bytecode)* | `1.02x / 1.01x / 1.03x` | 5.14 |

## Adding new entries

Include these details when logging a new run:

1. Date, browser/engine versions, monitor scale/PPI, and surfaces/sizes tested.
2. Exact settings compared, including a stock baseline.
3. Both pixel metrics and visual notes from inspecting the PNGs.
4. Any dead ends added to the "Ruled out" table at the top.

## Experiment 4 (2026-11-26): bolder-than-1.13x sweep, 28 configs (Chromium 158)

- **Setup**: Same 5 surfaces, 12–16px, isolated `FONTCONFIG_FILE` + `fontlab-text-shim.so`, `/usr/bin/chromium --headless=new` full-page screenshots (1000x920, `force-device-scale-factor=1`). Inter weights from `sources/inter/<w>` (Regular only), darkened via `builders/run.py darken` into a temp dir (`~/.cache/fontlab` untouched), SF Pro Text from `sources/sf/<w>`. Anchors re-measured first: `e1r1` (log rank 1) came out `1.13/1.12/1.07` and `bld3 32.3%` vs the log's `1.13/1.11/1.07, 32.1%`; `w500 full` `1.23/1.20/1.11` vs `1.25/1.21/1.13`. `dblW` below uses a wider pair definition (~1.45x the Exp2 numbers): the Exp2 20% "doubled stems" cliff is ~29% here.
- **Metrics**: as in Exp2, plus per-stem alpha column profiles (one row of the first 'H' stem) and mean isolated-stem footprint. Full harness: `bench/` scripts in the 2026-11-26 scratch session; report at `out/report.html` there.

### Findings

1. **The crisp ceiling at 14px/109 PPI grayscale is ~1.21x ink.** Past that, stems either widen to 3 columns (`bld3 >= 40%`) or saturate their 2 columns (alpha `0.93/0.76`), which is the chalky/doubled look. All crisp configs keep the same pixel *structure* as stock (2-column stems, pure-black gaps); only the column density rises (`0.80/0.59` stock -> `0.89/0.71` at 1.21x).
2. **At equal boldness near the cliff, darkening is safer than weight.** `w430 d0.25` (phys N 1.21, `bld3 33.8%`, dw 1) vs `w450 d0.15` (1.22, `bld3 45.1%`): w450's fatter base stems cross the cliff with any addition. Also `w430 d0.25 c0.6 g1.4` beats the live `w450 c0.4 g1.2` on every crispness metric while being +0.12x bolder.
3. **`contrast=0.8` is the cheap light-mode lever**: `w430 d0.25 c0.8 g1.4` lifts light-mode phys to 1.15 (from 1.09 at c0.6) with zero effect on dark-mode doubling.
4. **Real 2px stems exist only via `w500 + full`** (vS 0.67, bld3 3.0%): sharpest edges measured, but dw 8px (22–37px on long lines, per Exp2) and 'm'/'n' counters pinch shut — the autohinter trades counters for stem snap.
5. **SF Pro cannot go bold at 1x**: 475 bleeds (53–57%), and reaching 1.17x needs `g=1.6`, which thins light mode to 1.05x. SF at 450 stays the cleanest *mild* option.

### Top configs (all `antialias=grayscale`, `slight` unless noted)

| Rank | Font & weight | `darkening` | `hinting` | `c` / `g` | Phys (N / B / L) | dblW | bld3 | vS | dw | Notes |
|---:|---|---:|---|---|---|---:|---:|---:|---:|---|
| 1 | `inter 430` | `0.25` | `slight` | `0.8 / 1.4` | `1.21x / 1.19x / 1.15x` | 28.2% | 33.8% | 0.62 | 1px | Bolder sweet spot: e1r1's crispness with +0.08x ink, both modes lifted. |
| 2 | `inter 430` | `0.25` | `slight` | `0.6 / 1.3` | `1.18x / 1.16x / 1.13x` | 26.7% | 33.8% | 0.62 | 1px | Same font, 2.5 points less doubling. |
| 3 | `inter 430` | `0.35` | `slight` | `0.4 / 1.2` | `1.17x / 1.16x / 1.15x` | 26.2% | 33.8% | 0.63 | 1px | All boldness from outlines, gamma at Chromium's own; most uniform across surfaces. |
| 4 | `inter 500` | `0.00` | `full` | `0.2 / 1.2` | `1.23x / 1.20x / 1.11x` | 28.6% | 3.0%* | 0.67 | 8px | Hard 2px stems, zero fuzz; *'m' counters pinch, spacing jumps at some sizes (Exp2 rank 8). |
| 5 | `sf 450` | `0.00` | `slight` | `0.8 / 1.6` | `1.17x / 1.16x / 1.05x` | 28.1% | 28.1% | 0.62 | 1px | macOS family at its 1x limit; dark-mode-first (light mode stays thin). |

Dead ends confirmed this run (see Ruled out): `w450 + d>=0.05`, `w450 + g>=1.3`, `sf 475 slight`, `w400 d0.45 + g1.4` (gray wispy diagonals), and the stacked `w450 d0.50 c0.0 g1.4` preset (`personal_lucidglyph`: phys 1.34x but dblW 36.5%, bld3 51.1%, stems `0.93/0.76` — the chalky look).

## Experiment 5 (2026-11-27): matching real Windows Chrome captures (ClearType)

- **Reference**: Windows 11, Chrome 150, ClearType on (RGB, default gamma, tuner never run), same monitor (Gigabyte M27Q3, 1440p, RGB stripe, 100% scale). Lossless 1:1 captures of a 6-surface test page (`s1`..`s6`, `s6` = Reddit dark `#d7dadc` on `#1a1a1b`), rows Segoe UI 12–20, Inter 12–20, Arial, Consolas. Files: `/mnt/storage/Claude/Work/windows-text-captures` (README + HANDOFF there; harness, sweeps, renders and 8x montages in `linux-bench/`).
- **Linux side**: Chromium 158 headless, `force-device-scale-factor=1`, isolated `compare_setup()` with `preview_dir` redirected to scratch (live config untouched). Rows cut by their labels on both sides.
- **Metric**: per-row pixel L1 to the Windows crop (best of ±2px shifts, first 150px: `HIIIllnnmm wwvvkkxxzz`), linear-light ink relative to Windows, chroma relative to Windows. Dark = mean of `s1–s4, s6`; light = `s5`.

### Findings

1. **Windows Chrome text is subpixel ClearType with subpixel positioning.** Every stem shows color fringes (chroma `0.42–0.47`), and stems differ from each other by phase. Grayscale can't reproduce it: the best grayscale config (`web_fonts=windows`, `slight`, `c0.6 g1.4`) sits at L1 `15.1 / 17.9` on Segoe UI 14px.
2. **Handoff tests A and B both lose to plain `slight`.** A (`medium`, grayscale, `c1.0 g1.6`) L1 `19.4 / 23.5`; B (`full`, `rgb`, `c1.0 g1.6`) `16.7 / 20.4` and 26% too heavy in light mode. `rgb` + `slight` + `c0.2 g1.5`: `9.5 / 9.8`, ink `0.94x / 1.05x`.
3. **The remaining gap is Skia's LCD filter, not settings.** Fontations glyphs go through `SkScalerContext::GenerateImageFromPath` → `pack4xHToMask`: 4 samples per pixel and a 12-tap Gaussian per channel (sigma 5/3 sample). That is wider than ClearType's, so stem cores are softer and chroma lower (`0.37`). It is a compiled-in table (`uint32[36]`, found once in `/usr/lib/chromium/chromium` at file offset `0x27187c4`); no flag or fontconfig setting reaches it.
4. **A 1-pixel box filter matches Windows.** Patching that table in a scratch copy of the binary (`lcdpatch.py box4`: each channel averages the 4 samples of a 1px window centered on its subpixel, sum `0x110` like stock) plus `rgb slight c0.2 g1.6`:

| Row | Grayscale best | `rgb` stock filter | `rgb` + `box4` filter |
|---|---|---|---|
| Segoe UI 14 (L1 dark / light) | `15.1 / 17.9` | `9.5 / 9.8` | `7.2 / 8.2` (4-row mean) |
| Segoe UI 16 | `13.0 / 15.3` | `7.6 / 7.9` | `5.2 / 5.6` |
| Segoe UI 20 | `12.0 / 13.1` | `5.9 / 5.8` | `3.9 / 4.2` |
| Inter 16 | `14.4 / 16.7` | `6.8 / 7.4` | `4.4 / 5.5` |
| Consolas 14 | `13.6 / 15.3` | `8.3 / 8.4` | `5.7 / 6.4` |
| Ink vs Windows (dark / light) | `0.88 / 1.10` | `0.95 / 1.06` | `1.00 / 1.00` |
| Chroma (Windows `0.41–0.47`) | `0.01` | `0.36–0.39` | `0.42–0.47` |

   Narrower Gaussians (sigma `1.25`, `1.0`, `0.8`) and boxes `3.5`, `4.5`, `5`, `6` were all worse than `box4`. Inter and Segoe UI behave the same, so the fix is the rasterizer, not the font.
5. **The live config (Inter 430, `d0.25`, `c0.8 g1.4`, grayscale) is L1 `18.1 / 25.3` on Inter 14** and 28% heavier than Windows in light mode.

### Not yet verified

- ~~On-screen rendering~~ Checked by eye 2026-11-27 with `linux-bench/view.py` (real Wayland windows, `stock` vs `box4` copies, same settings): the user sees the difference, and `box4` loses the blur that the stock filter has.
- ~~How to ship the filter~~ Shipped as a runtime patch: `chromium_lcd_filter=box` (see below).

### Runtime patch from the shim (2026-11-27)

- `chromium/text-shim.c` `patch_lcd_filter()` finds the stock table in the read-only segments of the running executable (or `libcef.so`) and overwrites it in memory before `main()`. Exactly one hit in Chromium 158 (`0x27187c4`), Vesktop (`0x24b7b64`) and Spotify `libcef.so` (`0x2246a70`), each inside a plain `R` `PT_LOAD` segment.
- Headless renders of `s5`/`s6` (`web_fonts=windows`, `rgb`, `slight`, `c0.2 g1.6`) with stock `/usr/lib/chromium/chromium` + shim + `LCD_FILTER=box`: 0 differing pixels against the patched binary copy and against `renders/f-box4-c0.2-g1.6`. Shim with the stock filter: 2400–2900 pixels differ.
- Which process matters: patching only the zygote reproduces the full `box` render (renderers fork from it and rasterize glyphs). Patching only the browser, a renderer exec path, or the GPU process gives the stock render. Headless has no GPU process; with `--ozone-platform=headless` every process type, the GPU process included, maps the shim.
- Cost: the scan reads about 50 MB of the executable per exec'd process, about 12 ms with cold pages and 1 ms warm. 17-process Chromium: PSS 690–700 MB either way; summed RSS +75 MB (shared file pages counted per process).

## Experiment 6 (2026-11-27): native FreeType text vs Windows Explorer (DirectWrite ClearType)

- **Reference**: `explorer-c-windows.png` from the Experiment 5 capture set: Segoe UI 12px (9pt at 96 DPI), `#ffffff` on `#191919`, 16 words (names, dates, `File folder`). Word widths match Linux Segoe UI 12px within 1px; Segoe UI Variable does not match.
- **Linux side**: `pango-view` (cairo 1.18.6 + FreeType 2.15.0, the GTK3 path) with an isolated `FONTCONFIG_FILE` holding only the Windows fonts and one render rule. 72 configs: `rgba` none/rgb × `lcdfilter` × `hintstyle` none/slight/medium/full × `FREETYPE_PROPERTIES` (none, v35, stem darkening). Harness in `/mnt/storage/Claude/Work/windows-text-captures/linux-bench/native/`.

| Config | L1 to Explorer | Ink vs Windows | Chroma (Windows `0.34`) |
|---|---:|---:|---:|
| `rgb` + `lcdlight` + `hintfull` (or `medium`) | `14.6` | `0.98` | `0.40` |
| `rgb` + `lcddefault` + `hintfull` | `14.7` | `0.95` | `0.35` |
| `rgb` + `lcdlegacy` + `hintfull` | `18.3` | `1.14` | `0.50` |
| grayscale + `hintfull` (best grayscale) | `20.8` | `1.01` | `0` |
| `rgb` + `lcdlight` + `hintslight` | `22.3` | `0.84` | `0.37` |
| grayscale + `hintslight` (+ stem darkening, like live) | `27.2` (`28.0`) | `0.87` (`1.00`) | `0` |

### Findings

1. **Native text needs the opposite hinting from Chromium.** Explorer runs Segoe UI's own hints (full grid fit), so `hintfull`/`medium` with FreeType's v40 interpreter wins, while Chromium needs `slight` (Experiment 5). Stem darkening and v35 change nothing at `full` on a hinted TrueType font.
2. **FreeType's own LCD filters are already close to ClearType**: no patch needed on this path, unlike Skia's.
3. **Full hinting only helps fonts that carry bytecode** (Segoe UI, Arial, Consolas, Inter 400 static). On unhinted fonts (Inter 430/450 instances, Adwaita Sans) `full` falls back to the autohinter and distorts (see Ruled out).
4. **Toolkit limits**: GTK3, Qt widgets and foot honor `rgba`; GTK4/libadwaita renders grayscale only; Qt Quick `QtRendering` (distance fields, used by most of the Omarchy shell) ignores hinting and subpixel. Not yet measured on screen.

## Experiment 7 (2026-11-27): live Wayland windows vs the Windows captures, and why the desktop still felt wrong

- **Setup**: the live `state.toml` (rgb, slight, lcdlight, `chromium_lcd_filter=box`, `contrast=0.2`, `gamma=1.2`, `web_fonts=windows`, session shim), Hyprland 0.57.2, NVIDIA 620.73.04, M27Q3 at 2560x1440@320 scale 1.
- **Method**: real (non-headless) Chromium window on `textpage.html?s=s6`, captured with `grim`, rows cut by the same label scan as the Windows reference (`linux-bench/rows.py`), compared to `chrome-testpage-s6.png`.

### Findings

1. **A live Chromium window now matches Windows.** Row L1 on the dark surface: `segoe-12` 6.7, `segoe-13` 6.3, `segoe-14` 5.9, `segoe-16` 4.5, `inter-14` 6.2, `consolas-14` 5.0; ink 1.00x. (Rows that cut 1px off compare badly — 20-28 — so only trust rows whose band scan matched; the 8x montage agrees.) In other words the shim + fontconfig combination reaches Windows quality *in the framebuffer*.
2. **Half of a real page is not subpixel at all.** In the same live Brave window on x.com, text bands alternate between `mean chroma 0.00` (grayscale) and 25-55 (subpixel): the sidebar/nav/right rail are composited layers without an opaque background, so Chromium disables LCD text there (`WidgetBase::ComputeLCDTextPreference`, crbug 537814750, Won't Fix). Windows loses LCD text in the same places, but Chromium's Linux fallback is thinner: `SkSurfaceProps` carries one contrast/gamma for every mask format, so grayscale cannot get Windows' 2.2/1.0 while LCD keeps 1.2/0.2.
3. **Electron apps can be 100% grayscale.** The T3Code window measured `chroma 0.0` over its whole text area while a Chromium window on the same page measured 16-55: a transparent/rounded toplevel gives every layer a non-opaque background.
4. **Native text was the weakest surface, and it is a one-setting fix.** Reproduced Experiment 6 with `pango-view` against `zoom/explorer-filelist-1x.png` (Segoe UI 12px, white on `#191919`): `hintslight` + `lcdlight` renders visibly lighter and softer than Explorer, `hintfull`/`hintmedium` (identical in FreeType) matches it. The same holds for the unhinted Adwaita Sans and Inter at 13px: `full` is crisper with no distortion, so no per-family exception is needed. Chromium needs the opposite, so `hinting` (native, now `full`) and `chromium_hinting` (slight, written into `chromium-fonts.conf` after the render conf) are separate settings.
5. **Terminal**: `foot` + JetBrainsMono Nerd Font 12px goes from thin 1px-ish stems at `mono_hinting=slight` to solid 2px stems at `full`, with no change in the cell grid. Verified on screen (`foot/live.png`), not only in `pango-view`.

### Closed: the display pipeline at 320Hz

Closed by Experiment 10: Windows ran this monitor at `2560x1440@320` too (an earlier version said 144-240Hz, which was never checked), and on Linux 240 Hz and 320 Hz look the same to the user, so the link is not the cause.

## Experiment 8 (2026-11-28): do renderers need FONTCONFIG_FILE?

The shim and `chromium-env.sh` used to leave `FONTCONFIG_FILE=~/.config/fontlab/chromium-fonts.conf` in the environment, so every program an Electron app started (a terminal in an editor or in T3 Code) used Chromium's private fontconfig. The fix drops it from every child of the Chromium process (`child_env()` in `text-shim.c`). This checks that web pages still get the private rules.

- **Setup**: fake `HOME` with a `chromium-fonts.conf` that includes `/etc/fonts/fonts.conf` and maps the family `FontlabProbe` to `Liberation Mono` (strong prepend). `/opt/brave-origin-bin/brave --headless=new` (Chromium is not installed on this machine any more, so `/usr/bin/chromium` in the render-benchmark skill no longer exists). The page measures `ctx.measureText('iiiiiiiiii')` at `40px` in a canvas (renderer process) and reports to a local HTTP server.
- **Brave quirk**: headless Brave never loads the start URL and never exits on `--dump-dom` or `--screenshot`. Open the page with `--remote-debugging-port=9333` and `curl -X PUT "http://127.0.0.1:9333/json/new?<url>"`.

| shim | `FontlabProbe` | `Liberation Mono` | `sans-serif` |
|---|---|---|---|
| none | 111.1 (fallback) | 240.0 | 96.9 |
| old (env kept in children) | 240.0 | 240.0 | 96.9 |
| new (env dropped from children) | 240.0 | 240.0 | 96.9 |

### Findings

1. Renderers resolve families through the browser process (font IPC), so the variable is only needed in the process that loaded the shim. Dropping it from children changes nothing in pages.
2. A fake Chromium app (a copy of `sh` next to empty `icudtl.dat` and `resources.pak`) sees the variable itself, and its `execve` children do not. A `FONTCONFIG_FILE` the user set is passed on unchanged. This is now `ShimEnvironmentTest`.

## Experiment 9 (2026-11-28): `web_fonts=windows` and Mac-only CSS names

The user saw Liberation Sans instead of Windows fonts on Reddit with `web_fonts=windows`. The previous session blamed `sans-serif`, using `fc-match sans-serif`. That command is wrong: `fc-match` parses `sans-serif` as family `sans` plus a size. Escaped (`fc-match 'sans\-serif'`), the private config already gave Arial.

- **Setup**: `chromium.fonts_conf()` with `web_fonts=windows` written to the scratchpad, `env -u LD_PRELOAD FONTCONFIG_FILE=<conf> /opt/brave-origin-bin/brave --headless=new`, page opened over CDP, family read with `CSS.getPlatformFontsForNode`. Each Mac-only name was tested as `<name>, Georgia`.

| CSS `font-family` | before | after | Chrome on Windows |
|---|---|---|---|
| `sans-serif` | Arial | Arial | Arial |
| `-apple-system, Georgia` | Liberation Sans | Georgia | Georgia |
| `BlinkMacSystemFont, Georgia` | Liberation Sans | Georgia | Georgia |
| `-apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif` | Liberation Sans | Segoe UI | Segoe UI |
| `-apple-system, sans-serif` | Liberation Sans | Arial | Arial |

### Findings

1. `50-omarchy.conf` aliases `-apple-system` and `BlinkMacSystemFont` to Liberation Sans with `<prefer>`. Chromium (Skia `SkFontConfigInterface_direct`) takes a font when its family equals the first family after substitution, whatever the binding, so the weak alias still wins and the rest of the CSS list is never tried.
2. Fix: in Windows mode, `chromium.windows_late_rules()` runs after the system confs and puts the requested name first again (`prepend_first`). No font has that name, so Chromium moves to the next family. `fc-match` still prints Liberation Sans for these names, because it always returns a fallback. Only the browser shows the fix.
3. `system-ui` stays Liberation Sans in headless Brave, because headless Chromium does not read the GTK font. In a normal window, `system_ui_rule()` maps the GTK font to Segoe UI.

## Experiment 10 (2026-11-29): why subpixel text looks blurrier than grayscale on this screen

The user finds `rgb` softer than `grayscale` by eye. Setup: Brave on Wayland, M27Q3 `2560x1440@320` scale 1, RTX 2060 (DP 1.4). Metrics as in Experiment 5 (`vSteep` on luminance, chroma, ink).

1. **The framebuffer is not softer.** The user's grim captures of the same README region give `vSteep 132.8` (rgb) vs `136.3` (grayscale), ink `177` vs `175`. In a real window (live config untouched via `preview.compare_setup()`), LCD text with the box filter measures `vSteep 133–136` against `130–142` for grayscale text on the same page. Only the stock Skia filter is soft (`111`).
2. **omaview blurs 1px detail.** GTK4 draws a picture at a half-pixel offset when its margin is odd and filters it bilinearly. Of two side-by-side captures, one matched its source only after a `-0.5` px shift. That was the "only one of them is clear" report. Judge in a browser at 100%.
3. **The DP link is not the cause.** 320 Hz needs 30.9 Gb/s against DP 1.4's 25.92, so it goes over the cable with DSC or YCbCr 4:2:2, which userspace cannot tell apart. But Windows ran the same mode with good ClearType, and 240 Hz (23.8 Gb/s, uncompressed) looks the same to the user as 320 Hz. Ruled out.
4. **Bench housekeeping**: `linux-bench/render.py` and `view.py` default to `/usr/bin/chromium`, which no longer exists. Set `CHROME=/opt/brave-origin-bin/brave` and open the URL over CDP (Experiment 8). A fresh Brave profile opens `chrome://brave-origin-startup/` first; close it over CDP.

## Experiment 11 (2026-11-30): size-aware darkening from font files alone

Goal: darkening that shrinks with size in Chromium, without rebuilding it. Brave Origin (Chromium 158 Fontations), isolated `FONTCONFIG_FILE`, `env -u LD_PRELOAD`, probe copies of Inter 4.1 Regular, 9-48px, `#d7dadc` on `#1a1a1b` and `#111` on `#fff`. Headless renders over CDP plus real windows on DP-1 captured with `grim`.

### Synthetic bold hijack (dead: blurs horizontal edges)

Blink adds synthetic bold to a system font when `requested weight > 200 + face weight`, and Skia's Fontations backend draws it as a stroke of `size * r(size)`, `r` 1/24 em at 9px to 1/32 em at 36px+ (`useStrokeForFakeBold()`). Probe: outlines thinned by `t` em (FreeType `EmboldenXY`, negative strength, segment-length clamp), OS/2 `usWeightClass` 150.

1. Synthetic bold triggers from the OS/2 weight only. A fontconfig `<match target="scan">` weight edit does nothing. Text widths stay identical (canvas `measureText`).
2. Ink tapers as intended with `t = 1/32`: `+14%` at 14px, `+12%` at 20px, `0.96-0.98x` at 36/48px. The browser UI (Views, "Adwaita Sans" mapped to the probe) also gets the synthetic bold: tab title ink `0.96x`, same at 8x.
3. **But the stroke is applied after hinting**, so every horizontal edge moves `size * r / 2` off the pixel grid the autohinter snapped it to (0.28px at 14px, ~0.5px at 32px). The 36px H crossbar goes from 3 solid rows to gray/solid/solid/gray; `hS` 0.75 -> 0.55 at 36px, 0.69 -> 0.60 at 14px. With hinting off for the face, `hS` is 0.68 at 36px (stock unhinted 0.68), still visibly softer than stock `slight`. The user saw both as blurry, clearest at 32px. Nothing in the font controls where the stroke lands.

### Explicit variations on a system font (dead)

`font-variation-settings: "wght" 800` and `"opsz" 32` on an installed InterVariable copy render pixel-identical to `normal`. The same file as an `@font-face` web font honors both and also gets auto `opsz` (ink `0.91x` at 32px). So darkening that happens before hinting, which is what FreeType does and what keeps edges snapped, can only reach Chromium through web fonts.

## Experiment 12 (2026-11-30): size-aware darkening from the font's own hinting

Goal: darkening that fades with ppem **and keeps the pixel grid**, inside the font, in Chromium without rebuilding it. Brave Origin (Chromium 158 Fontations), isolated `FONTCONFIG_FILE`, `env -u LD_PRELOAD`, Inter 4.1 Regular probe copies, 9–32px, `#d7dadc` on `#1a1a1b` and `#111` on `#fff`, headless CDP plus a real Wayland window captured with `grim`.

### The lever: a ppem taper in `prep`

ttfautohint scales the `cvt` width entries to pixels in `prep` before the glyph programs read them. Appending bytecode to `prep` that adds `max(0, (20 - ppem)) * k` (1/64 px) to every positive `cvt` entry with a compiled value in `40..300` gives a linear fade: `k=4` is `0.5px` at 12ppem, `0.25px` at 16, `0` at 20. The first 28 entries are ttfautohint runtime values; the small values after them are the per-style width arrays. The addition happens before hinting, so hinted horizontal edges stay snapped.

Pixel ink at 14px relative to stock, `hinting=medium` (one style, 7 letters):

| `k` | 12px | 14px | 16px | 20px+ |
|---:|---:|---:|---:|---:|
| 2 | +3.2% | +1.4% | +1.6% | 0% |
| 4 | +7.5% | +4.4% | +3.0% | 0% |
| 5 | +8.4% | +4.7% | +3.3% | 0% |

The curve is not smooth in output: 13px is a hinting cliff. With `k=4`, 13px measures +22% because the added width tips several lowercase curves into a 2px snap; stock 13px is already bolder than 12/14 for the same reason. Baked `darken.py` at 0.35 measures +9% at every size, including 20–32px, which is the complaint this experiment started from.

### Chromium only runs the taper at `medium`, not `slight`

`SkTypeface_fontations.cpp` forces `AutoHinting::ForceForGlyf` for `kSlight`, which is Skrifa's autohinter and ignores the bytecode entirely. The same probe font renders **pixel-identical** to stock at every size under `slight`; under `medium` the taper appears. `gfx::GetFontRenderParams` does pass the real `pixelsize` to fontconfig (`ui/gfx/font_render_params_linux.cc`), so a `target="font"` rule can switch only small text:

```xml
<match target="font">
  <test name="family"><string>Inter</string></test>
  <test name="pixelsize" compare="less"><double>20</double></test>
  <edit name="hinting"><bool>true</bool></edit>
  <edit name="hintstyle"><const>hintmedium</const></edit>
</match>
```

Measured in Chromium at 12/14/16/20/32: +7.5% / +4.4% / +3.0% / 0 / 0 ink, line width 1–2px off stock at 14–16px (normal rounds advances), and exactly stock at 20px+. A real 1200x650 Brave window on DP-1 showed the 13/14px body text darker and the 20px+ headings unchanged. The rule is only written when `fonts.plan()` gave Inter a real hint build; at `ui_weight > 400` weights.py drops the bytecode, so `hint_darkening` is locked and no rule is emitted.

### x-axis stems: the glyph-program waiver

The CVT taper cannot touch vertical stems: one CVT at a time (+1px, 130 probes) at 14px found only blue-zone entries (86 raises H/I height, 89 raises m/n, 95 raises e), and the `cvt` width entries ttfautohint reads (`CVT_VERT_*` in `tacvt.c`) are the y-axis widths. x stems are fitted from their outline points.

Ttfautohint will not generate x hints even with horizontal hinting enabled: `TA_hints_recorder()` starts with `if (dim == TA_DIMENSION_HORZ) return;` and the source's load flag is "vertical hinting only". Re-running it with `TA_HORIZONTAL_PPEM=20` (env patch to `taloader.c`/`talatin.c`) changed y hints only; `I` columns stayed identical.

The working lever is a **post-hint shift in each glyph program**:

1. `SHPIX` is ignored in backward-compatibility mode because `Move_Zp2_Point()` skips x when `backward_compatibility` is set. A glyph program can sign the native ClearType waiver with `INSTCTRL` selector 3 and `L=4` (`PUSHB 4 3 INSTCTRL`); FreeType and Skrifa then set `backward_compatibility = 0` for that glyph.
2. `SHPIX` takes **point then amount**, not amount then point. `SVTCA[x]` selects the x axis, `SZP2 1` selects the glyph zone.
3. For each simple glyph, `FT_Outline_EmboldenXY` with `xs=1, ys=1` gives the **x component of the normal** at each point, not just its sign. The appended program computes `max(0, (20-ppem)) * x_slope` in 1/64 px and scales it per point by `round(dx*64)` (`MUL`, then `SHPIX` point/amount). Straight stems get the full amount; curve tops and diagonals move less.

   The first sign-only version (`dx>0`/`dx<0` each moved by the full delta) made `S`, `s` and `a` uneven: their diagonal spines were shifted horizontally while the curve tops were not, so the stroke looked thin against the widened straight stems. The user saw exactly that at `strong`. Scaling by `dx` keeps the curve's normal thickness even; total ink stayed the same (medium: +14.2% at 14px vs +13.6% for sign-only) while the shape stopped looking pinched.

The x shift is also capped at `8/64 px` per side through 13ppem. Without that cap `strong` adds 0.5px total per glyph at 12px, which makes tight browser UI (tab titles, address bars) look crowded/merged. The cap leaves `medium` unchanged and makes `strong` start to differ at 14px.

`medium` (`y=4, x=1`) and `strong` (`y=5, x=2`) ink relative to stock:

| | 11px | 12px | 13px | 14px | 16px | 18px | 20px+ |
|---|---:|---:|---:|---:|---:|---:|---:|
| `medium` | +25.8% | +22.6% | +35.8% | +14.2% | +8.7% | +3.7% | 0% |
| `strong` | +26.2% | +23.4% | +32.3% | +23.9% | +14.6% | +6.3% | 0% |

The 13px jump is the same hinting cliff as the y taper (stock 13px is already bolder than 12/14); it is not an extra discontinuity. A real 1100x750 Brave window on DP-1 showed the 13/14/16px body text clearly darker and the 20px+ paragraph unchanged. It is intentionally post-hint, so the x edges are not snapped; the result is a heavier, still crisp stem, not the 3-column halo of the old outline dilation.

Cost: Inter-Regular grows from 412KB to 673KB (one `SHPIX` per affected point, plus the per-point weight and `MUL`). Acceptable for a desktop font; `medium` x-slope is 1, `strong` 2, `light` 1.

### Thin curves on `s`, `a`, `S`: the y taper, dropped (2026-11-30 evening)

User report on a real Brave window at `medium` and `strong`: the curved middle of `a`, `s`, `S` looks slimmer than the rest of the letter (URL bar, GitHub 14px description, 16px semibold title). Isolated CDP captures (Brave Origin headless with `--disable-extensions`, `env -u LD_PRELOAD`, private `FONTCONFIG_FILE` with only the test font dir and `hintmedium`, `#c9d1d9` on `#0d1117`), builds from `Inter-Regular`/`Inter-SemiBold` at HEAD `2fa4756`: `stock`, `y4` (prep only), `x1`, `medium` (y4+x1), `light` (y2+x1), `x2`, `x3`.

- Alpha dumps of `ss` at 13/14px: with any y taper, the top and bottom arcs gain a full bright row and the unhinted spine of `s` drops from one solid row (`#%#=` / `:#@+`) to a faint two-row smear (`++.` / `:*+`). `x1`/`x2`/`x3` keep the spine solid. The y taper is the cause; the two x-only fixes before this (`b0ca919` normal scaling, `2fa4756` 13ppem cap) could not change it.
- Ink vs stock (12/13/14/15/16px): `y4` +11.6/+6.4/+6.2/+6.0/+4.4%, `x1` +17.9/+12.9/+11.8/+8.5/+6.4%, `x2` +17.9/+14.7/+23.1/+17.3/+13.1%, `x3` +17.9/+14.7/+34.1/+25.6/+19.8%, old `medium` (y4+x1) +29.3/+19.2/+17.9/+14.6/+10.8%. At 12–13px x2/x3 equal x1 (the 8/64 px cap).
- Shipped: y slope 0 at every level, x `light`=1, `medium`=2, `strong`=3. `x2` gives about the old `medium` ink at 14–16px without the thin spine.
- Bench note: `brave --headless=new --screenshot` hangs on this machine (extensions load, no capture); drive it over CDP (`--remote-debugging-port`, `Page.captureScreenshot`) instead.

### What the x-only fix costs at 14px (2026-11-30 late)

User report after `539e30c`: the thin `s`/`a`/`S` spine is gone, but the address bar and body text now look blurry at `strong`. A/B on the same isolated CDP harness (Inter 4.1 Regular, `hintmedium` below 20px, grayscale, `#fff` on `#151515`, 14px URL and stem strings), against the exact build the live config installed (glyf byte-identical to the `y0x3` job):

| build | 14px ink vs stock | bld3 | vS |
|---|---:|---:|---:|
| `stock` | 1.000 | 0.191 | 0.605 |
| `y5x2` (pre-`539e30c` `strong`) | 1.234 | 0.293 | 0.618 |
| `y2x1` (pre-`539e30c` `light`) | 1.108 | 0.236 | 0.610 |
| `y4x1` (pre-`539e30c` `medium`) | 1.139 | 0.253 | 0.611 |
| `y0x1` | 1.089 | 0.212 | 0.613 |
| `y0x2` | 1.176 | 0.225 | 0.621 |
| `y0x3` (live `strong`) | 1.264 | 0.206 | 0.616 |

- The user's own before/after screenshots reproduce this pair: +2.2% ink (`y5x2`→`y0x3` predicts +2.4%), partial-coverage pixels in the 35–60 band `202 → 303` (+50%), gradient p90 `126 → 124`, p99 `215 → 211`. The final `l` stem goes from two columns (`161, 85`) to three (`36, 161, 100`).
- Edge steepness is basically flat, so this is not a return of the old outline-dilation blur. The soft reading comes from two things: (a) the y taper was the only grid-snapped thickening, so horizontal strokes are now stock weight while verticals carry all the extra ink; (b) at 14px `x3` moves both edges of every vertical stem 18/64 px (`0.28px`) after hinting, so each stem gets a faint extra column.
- `x2` (`medium`) is the cleanest balance: 12/64 px per side at 14px, +17.6% ink, visibly less fringe than `x3`. Through 13px the 8/64 cap makes `medium` and `strong` identical, so the difference only appears at 14px and above.

### Ruled out this run

| Hypothesis | Measured outcome |
|---|---|
| Fontconfig `pixelsize` family substitution (different Inter files per size) | Chromium's typeface match pattern has no size (`SkFontMgr_fontconfig` `onMatchFamilyStyle`), so at 12/14/16px it still picked static Inter and only the `fc-match` CLI changed. |
| `FC_MATRIX` x-scale per `pixelsize` | Fontations ignored it: rendered pixels and line widths identical at 14px with matrix `[1.05 0; 0 1]`. |
| `FC_EMBOLDEN` (fake bold) | Ignored by Chromium texts: `embolden=true` for Inter rendered pixel-identical to stock at 12–32px, with `target="font"` and `target="pattern"`. |
| `opsz`/`font-variation-settings` on installed Inter Variable | Pixel-identical to `none`, including `font-optical-sizing:auto` at 12/20/32px. Only `@font-face` honors it (Experiment 11). |
| Synthetic bold (OS/2 150 + stock outlines) | +50% ink at 11px, +41% at 32px: tapers only slightly, and Experiment 11's blurred horizontal edges remain. |
| `cvtl_stem_width_mode=1` (strong) + taper | Thinner at 13/14px and much stronger at 16px: worse than the smooth/quantized default. |
| ttfautohint with horizontal hinting enabled at small ppem | The recorder discards x edges (`if (dim == HORZ) return`) and the load flag is vertical-only; output `I` columns were identical to stock. |
| Post-hint `SHPIX` without the `INSTCTRL 3,4` waiver | FreeType/Skrifa `Move_Zp2_Point` skips x moves while backward compatibility is on; the glyph stayed pixel-identical. |
| Static outline darkening with hinting kept | Same +7.5% at 11–32px, no size taper. |

## Experiment 13 (2026-12-01): `hinting=none` vs `slight`, 5-tap ClearType FIR filters, composited LCD fallback, and Skia hook feasibility

- **Setup**: Isolated Brave Origin (Chromium 158 Fontations) via CDP, `GSETTINGS_BACKEND=keyfile` + temp `XDG_CONFIG_HOME` so live `gsettings`/`state.toml` stayed untouched (also uncovered that `preview.compare_setup()` did not isolate `gsettings`, so comparing an `rgb` preset while live desktop is `grayscale` silently rendered grayscale). Tested against the real Windows 11 Chrome 150 captures (`s1`, `s5`, `s6`, Inter 14px stems `x=0..150`, Inter 14px curves `x=150..380`, Segoe UI 14px) using a scratch copy of `text-shim.c` that loads custom signed `int32[36]` FIR tables into `pack4xHToMask`.
- **Disassembly check**: `pack4xHToMask` in `/opt/brave-origin-bin/brave` (`0x5bc2730`) and Electron `/tmp/.mount_T3-CodoKikDG/t3code` (`0x6d2f628`) uses signed arithmetic (`cmovns`, `sar $8`) and clamps cleanly to `[0, 255]`. Both binaries have exactly 1 `LCD_STOCK` table (`0x27c35a4` / `0x2497a00`) and 1 RIP-relative `LEA` pointing directly to `SkScalerContext::GenerateImageFromPath` (inlined in Brave at `0x5bc1ef0`; single direct caller `0x4724d82` in Electron), both using standard 20-byte position-independent SysV x86-64 prologues (`push %rbp; mov %rsp,%rbp; push %r15..%rbx; sub $imm32,%rsp`).

### Findings

1. **`chromium_hinting=none` cuts error to Windows Chrome by ~40–47% on Inter (and beats `slight` even on Segoe UI `s5` and in grayscale).**
   Windows DirectWrite (`NATURAL_SYMMETRIC`) does not run a vertical autohinter on unhinted fonts like Inter or modern web fonts; `slight` forces Skrifa's vertical autohinter, stretching cap height (`10.1px -> 11px`) and creating hard single-row bars with faint underside halos on `T`, `e`, `z`, `n`, `m`. `none` matches Windows row-for-row:

| Config | I14 `s6` | I14 `s5` | I14 curves | S14 `s6` | S14 `s5` | Ink dk / lt | Chroma (Win `0.415`) | maxRB (Win `151`) |
|---|---:|---:|---:|---:|---:|---|---:|---:|
| `slight` + `stock` + `g1.2` | 8.46 | 11.26 | 9.23 | 8.41 | 10.71 | `0.92 / 1.18` | 0.377 | 122 |
| `slight` + `box4` + `g1.6` (Exp 5 best) | 6.15 | 7.68 | 7.66 | 6.35 | 7.83 | `1.05 / 1.03` | 0.432 | 145 |
| **`none` + `box4` + `g1.6`** | **3.71** | **4.56** | **4.09** | **6.40** | **7.45** | **`1.00 / 1.01`** | **0.415** | 145 |
| **`none` + `ft_def` (5-tap) + `g1.6`** | **3.92** | **4.61** | **4.26** | 6.66 | 7.82 | **`1.00 / 1.01`** | 0.405 | 140 |
| `none` + `box4` + `g1.2` | 5.09 | 6.85 | 4.82 | 6.70 | 8.79 | `0.92 / 1.10` | 0.436 | 140 |
| `none` + `ct_tight` (`[1,3,4,3,1]/12`) + `g1.5` | 4.80 | 5.77 | 4.83 | 7.44 | 8.78 | `0.96 / 1.05` | 0.368 | **122** |
| `none` + `ct5` (`[1,2,3,2,1]/9`) + `g1.6` | 5.59 | 6.78 | 5.46 | 8.33 | 9.59 | `0.98 / 1.03` | 0.347 | 116 |
| `none` + `box4` (+10% gain, sum 300) + `g1.2` | 4.55 | 9.87 | 4.44 | 6.49 | 10.74 | `1.02 / 1.15` | 0.444 | 153 |
| `gray` + `slight` + `g1.2` (live stock) | 15.25 | 18.01 | 37.70 | 14.61 | 17.62 | `0.89 / 1.10` | 0.004 | 6 |
| `gray` + `none` + `c0.8 g1.8` | 12.90 | 15.54 | 36.78 | 14.08 | 17.25 | `0.97 / 1.08` | 0.004 | 6 |

2. **`--disable-prefer-compositing-to-lcd-text` and `--enable-lcd-text` do NOT restore LCD text on `will-change: transform` or `translateZ(0)` layers.** Even an opaque `will-change: transform` div (`background:#1a1a1b`) dropped to grayscale (`chroma 3.5`), and having `will-change`/`translateZ(0)` on the same page caused even plain opaque siblings to drop to grayscale. Plain opaque divs, `overflow:auto`, and `border-radius + overflow:hidden` kept LCD (`chroma 28.6–63.2`).
3. **Why Windows Chrome still looks crisp on grayscale layers:** Windows Chrome's own tab bar (`chrome-testpage-s6.png`) is grayscale (`chroma 2.3`), but runs at Windows' `gamma ~2.2 / contrast 1.0`. On Linux, fixing grayscale layers and Electron apps requires either separate `kA8` gamma/contrast or runtime mask-level darkening inside `SkScalerContext::GenerateImageFromPath`.
4. **Verified `GenerateImageFromPath` runtime hook (`chromium/text-shim.c`):**
   - **Split grayscale gamma/contrast (`GRAY_GAMMA=1.8 GRAY_CONTRAST=0.8`):** `0` differing pixels on LCD 14px (`ink 1.000x`, `chroma 77.2`), while `will-change: transform` grayscale dark 14px jumped `+10.2%` (`2315` px) and light 14px stayed balanced (`0.997x`).
   - **Size-aware all-fonts runtime darkening (`STEM_DARKEN=0.45`, taper `size_est` `10..15`):** `12px +18.7%`, `14px +14.1%`, `16px +10.9%`, `28px 0 differing pixels (1.000x)`. Grayscale 14px dark `+16.7%` with `bld3` barely moving (`11.1% -> 13.4%`), light `+9.1%`.
   - Verified clean attach + exit (`rc=0`) on both Brave Origin and Electron (`T3 Code`).

## Experiment 14 (2026-12-01): clarity-vs-boldness sweep of the post-`fd40093` levers

Goal: with the static `darken.py` and the Inter `prep`/`SHPIX` bytecode darkening gone, the remaining Chromium levers are `chromium_darkening` (runtime, size-aware), `contrast`, `gamma`, `chromium_gray_*`, `chromium_hinting` and `ui_weight`. The user reported "anything that makes text a little bolder also makes it slightly blurry", wants the crispest point that is still visibly heavier, and says recommendations look worse in Brave than in the benchmarks.

- **Setup**: Brave Origin `158.1.100.59` (Chromium 158, Fontations), 27" 1440p `scale=1`, 760x1400 page, isolated `FONTCONFIG_FILE` (Inter 4.1 Regular or instanced 430/450 only), isolated `gsettings` keyfile, `FONTLAB_TEXT_CONF` + shim built from HEAD, `env -u LD_PRELOAD`. Captures over CDP (`--screenshot` hangs, see Experiment 10), plus a real Wayland window on DP-1 captured with `grim` for four of the configs.
- **Sweep**: 62 configs: `w400/430/450` x `chromium_hinting none/slight` x `darkening off/0.25/0.45/0.70` x `contrast 0.2–0.8` x `gamma 1.2–1.4` x gray-only `match/(1.6,0.4)/(1.8,0.8)`, plus 5 `rgb` variants.
- **Metrics** (per text line, 11–16px body, 20–28px headings): linear-light ink vs stock; `vS`/`hS` edge steepness; `w10` stem width at 10% coverage; `bld3` share of 3-column stems; `bloom` share of bright pixels with a bright horizontal neighbour; `density` = stem mass per covered column. **Clarity index** = `sqrt(vS*hS) / sqrt((bld3/bld3_0)*(bloom/bloom_0))`, so `1.00` = stock.

### Findings

1. **A real Brave window is pixel-identical to the headless harness** for the same config (mean L1 `0.03/255`, max diff `2`, four configs, both grayscale hint styles). GPU raster and Wayland change nothing here, so the "recommendations look worse in Brave" reports are not a rasterizer difference. What the bench cannot show is **size**: the shim's ink gain is `+19–25%` at 11–13px, `+16%` at 14px, `+4%` at 20px and `0` at 28px. Small UI text and compact site text (11–13px) is exactly where that gain peaks, while the bench's 14–16px rows average it away — so a config tuned on body-size rows reads heavier in small UI text than the numbers suggest.
2. **`gamma 1.3` is the softness in the previous live config.** At identical outlines and darkening, `medium c0.4 g1.2` measures ink `1.150x` with clarity `0.804`; `medium c0.4 g1.3` measures `1.170x` with clarity `0.756` (dark ink `+20.6%`, small text `+22.5%`). The extra ink comes from lifting partial coverage everywhere, so edges stop being binary. Dropping gamma back to Chromium's own `1.2` is the cheapest clarity win available.
3. **Runtime darkening is the crisp boldening lever; real weight is not.** `darkening 0.45` adds `+15%` ink while stems grow `2.09 -> 2.19px` (`+4.8%`) and 3-column stems `18.8% -> 22.1%`. `ui_weight 450` adds only `+10%` ink but pushes stems to `2.21px` and 3-column stems to `24.9%` (`bloom 16.9% -> 18.6%`), so it spends more width per unit of ink; it also lifts headings by the same `+10%`. `ui_weight 430` is milder (`+6.7%`, `bld3 20.5%`) but still loses to `darkening 0.25` (`+8.8%`, `bld3 20.8%`).
4. **`contrast` is the cheapest lever in light mode.** At `darkening=off`, `contrast 0.8` gives `+3.6%` overall ink at clarity `0.995`, because it only touches dark-on-light text; it never affects white-on-dark.
5. **`chromium_hinting=slight` sharpens edges but widens stems.** At equal ink (`1.150x`) `slight` gives edge steepness `1.060` vs `1.035` for `none`, but `w10 2.25` vs `2.19` and `bld3 25.1%` vs `22.1%`. Line widths are identical (Skrifa keeps linear metrics at `kSlight`), and 20px+ text converges. On 1:1 crops at 11–13px the snapped bars read cleaner by eye; the metric composite still prefers `none`. Kept as an alternative preset rather than the default.
6. **The gray-only override stacks badly with darkening.** `GRAY_GAMMA=1.8 GRAY_CONTRAST=0.8` plus `darkening 0.45` is the chalkiest config measured: ink `1.284x`, clarity `0.622`, bloom `0.291`.
7. **Ceiling.** Every config above `~1.15x` ink buys the extra weight mostly as width and 3-column stems. `1.15x` (darkening `medium`, `g1.2`) is the practical crisp limit at 109 PPI; `1.10x` (`light`, `contrast 0.6`) is the limit if edge structure matters more than weight.

### Frontier (all grayscale, `chromium_hinting=none`, `w400`, `gamma 1.2` unless noted)

| Config | Ink dark / light | Small 11–13px | Headings | Clarity | `w10` | `bld3` | `bloom` |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| stock (`d0 c0.2 g1.2`) | `1.000 / 1.000` | `1.000` | `1.000` | `1.000` | `2.09` | `18.8%` | `16.9%` |
| `contrast 0.8` only | `1.000 / 1.112` | `1.028` | `1.021` | `0.995` | `2.09` | — | — |
| `darkening light c0.6` | `1.088 / 1.123` | `1.117` | `1.025` | `0.892` | `2.15` | `21.3%` | `19.7%` |
| `darkening light c0.8` | `1.088 / 1.156` | `1.125` | `1.031` | `0.893` | `2.16` | `21.5%` | `19.7%` |
| `Inter 430` | `1.067 / 1.041` | `1.066` | `1.058` | `0.926` | `2.13` | `20.5%` | `18.8%` |
| `darkening medium c0.4` | `1.163 / 1.123` | `1.192` | `1.026` | `0.804` | `2.19` | `22.1%` | `23.9%` |
| `medium c0.4 g1.3` (old live) | `1.206 / 1.101` | `1.225` | `1.039` | `0.756` | `2.21` | `23.5%` | `25.1%` |
| `darkening strong c0.4` | `1.265 / 1.163` | `1.303` | `1.037` | `0.748` | `2.22` | `23.6%` | `27.4%` |
| `slight + light c0.5` | `1.108 / 1.085` | `1.120` | `1.045` | `0.803` | `2.22` | `24.1%` | `22.5%` |
| `Inter 450` | `1.110 / 1.070` | `1.106` | `1.098` | `0.846` | `2.21` | `24.9%` | `18.6%` |
| `medium + gray 1.8/0.8` | `1.398 / 1.084` | `1.386` | `1.103` | `0.622` | `2.32` | `29.3%` | `29.1%` |

### Shipped as presets

`crisp_light` (`darkening light`, `contrast 0.6`, `gamma 1.2`), `crisp_bold` (`medium`, `contrast 0.4`, `gamma 1.2`), `crisp_snap` (`slight`, `light`, `contrast 0.5`). Compare without applying: `fontlab preview --compare crisp_light`.

### Ruled out this run

| Hypothesis | Measured outcome |
|---|---|
| `ui_weight 450` (or 430) as the boldness lever | Worse ink-per-clarity than darkening at every level: `+10%` ink for `+5.7%` stem width and 3-column stems at `24.9%`, versus `+8.8%` ink and `20.8%` for `darkening 0.25`. |
| `gamma 1.3–1.4` with darkening, at these sizes | Raises small-text ink to `+22–25%` while clarity drops `0.804 -> 0.756/0.68`; this is the "bolder but slightly blurry" report. |
| `GRAY_GAMMA 1.6–2.0` stacked with `chromium_darkening` | Ink `1.22–1.28x`, clarity `0.62–0.67`, bloom `0.27–0.29` and small text `+23–39%`: chalky white stems on navy/blue. |
| Judging "Brave renders differently" from screenshots | Real window vs headless is identical (`L1 0.03`); the difference is the 11–13px size band, not the raster path. |
| `rgb` subpixel configs in this comparison | `lcd` + `box4` + `light` measures `1.134x` ink, but a luminance-only `bld3` counts subpixel fringe columns as 3-column bleed, so the numbers are not comparable to the grayscale rows; the user also finds `rgb` softer by eye (Experiment 10). Left out of the ranking. |

## Experiment 15 (2026-12-05): FreeType stem darkening in Chromium by widening outlines

Goal: make Brave look like Zen (Firefox, FreeType) with the `/etc/environment` settings, in grayscale. The user finds Zen clear even where it is bolder, and Chromium flat. Windows captures are no longer a target (their alignment could not be trusted).

- **Setup**: Brave Origin `158.1.100.62` (Chromium 158, Fontations), Zen `1.25b` (WebRender glyphs through FreeType), 27" 1440p `scale=1`, Inter 4.1 from `~/.local/share/fonts/fontlab`. Headless: isolated `FONTCONFIG_FILE` with Inter prepended, grayscale `hintslight`, Wikipedia text plus glyph lines at 13, 14, 16, 16.8 and 17.5px, light (`#202122` on `#fff`) and dark (`#eaecf0` on `#101418`). Brave captured over CDP, Zen with `--screenshot`. Real windows: both browsers on workspace 6 at 125% zoom, captured with `grim`.
- **Metrics**: linear-light ink per size relative to Zen, edge steepness, and the partial-pixel share (covered pixels that are neither empty nor full: higher reads blurrier).

### Findings

1. **Zen's extra weight is FreeType stem darkening, not gamma.** Zen with darkening off has the same ink as Brave at `--text-gamma=1.0 --text-contrast=0` (`0.995/0.929` vs `0.996/0.934`, light/dark). Firefox blends coverage linearly; Chromium's Linux default `gamma 1.2, contrast 0.2` makes dark text slightly heavier and light text slightly thinner. With darkening (`all` or `strong`), Zen has `+6–10%` ink over stock Brave and a lower partial share (`0.381/0.605` vs `0.412/0.650`): its stems are wider, not softer.
2. **The live Zen session runs `all`, not `strong`.** The session started before `/etc/environment` changed, so `FREETYPE_PROPERTIES` in it is `cff:no-stem-darkening=0 autofitter:no-stem-darkening=0`. A new login picks up `strong`.
3. **Outline darkening reproduces it.** The shim now hooks `generateImageFromPath`, copies the glyph's path, widens it in x with a port of `FT_Outline_EmboldenXY`, and lets Skia rasterize the copy. The amount follows FreeType's `af_loader_compute_darkening`: `width px = A * curve(90 * ppem) / 400 * ppem / 16`, with Inter's stems (`180/2048` em, so `90` per 1000) and FreeType's curve or `darkening-parameters`. The outline grows by half on each side, inside the mask Skia already sized (shifted when it would clip; about 6% of glyphs touch an edge). FreeType darkens before hinting and in y too; x only, after Skrifa's hinting, measured the same on `e` crossbars.
4. **`A = 0.28` matches Zen within 2% at every size** (gamma 1.0, contrast 0): light `0.988–1.008`, dark `0.985–1.020` against Zen `all`; the same `A` with the lucidglyph curve matches Zen `strong`. Partial share stays at Zen's level (`0.396/0.624` vs `0.392/0.616`), while stock Brave measures `0.417/0.657`.
5. **Real windows agree.** Same Wikipedia block on workspace 6: stock Brave `-6.4%` ink vs Zen `all`; Brave with the shim `-0.9%`. With fontlab's own `match` conf against Zen `strong`: ink ratio `0.998`, and 1:1 crops look the same.
6. **Electron and CEF**: Vesktop (Chromium 156) has the member signature and gets darkened. Antigravity (Chromium 152) still has the static signature; the vtable check passes it through untouched. Spotify (CEF, Chromium 151): the hook is not placed. No crashes in any of them.
7. A first version rejected glyphs whose mask pointer was not 8-byte aligned. A8 masks are byte-aligned, so some glyphs were skipped; fixed before the numbers above.

### Shipped

`chromium_darkening = off | match | freetype | lucidglyph` (`match` follows `freetype_darkening`, reading `/etc/environment` for `keep`). Pair it with `gamma 1.0` and `contrast 0.0`. Subpixel text, the LCD filters, the grayscale-only gamma/contrast, the mask lift and the Windows fonts package are gone.

## Experiment 16 (2026-12-05): thicker browser UI text through the browser process

Goal: the user finds Brave's address bar and tabs thin and choppy next to Zen even with `chromium_darkening=match`. Zen's toolbar CSS sets Inter Medium; Brave draws its UI in the GTK font, Adwaita Sans 11 (variable, Regular at `wght 400`), and gets the same darkening as web pages.

- **Where UI glyphs are made**: Brave's tabs, omnibox and menus are drawn by the browser process (no `--type=`), which rasterizes their glyph masks through its own Skia. Renderers (web pages, WebUI) are separate processes. So a darkening amount read only in the browser process thickens the UI and nothing else.
- **Calibration (headless Brave 158 over CDP, `#e6e6e6` on `#141414`, `gamma 1.0`, `contrast 0.0`, lucidglyph curve)**: linear ink of Adwaita Sans 400 at 13, 14, 15px against Adwaita Sans 500 and Inter Medium, both at the live page amount `0.28`. Medium has `1.18–1.19x` the ink of Regular at the same amount.

| Adwaita 400 at amount | vs Adwaita 500 @0.28 | vs Inter Medium @0.28 |
|---|---|---|
| `0` | `0.77` | `0.77` |
| `0.28` (live) | `0.84` | `0.84` |
| `0.5` | `0.95` | `0.94` |
| `0.6` | `0.99` | `0.99` |
| `0.7` | `1.04` | `1.04` |

  With page darkening off, Regular needs about `0.47` to match Medium at `0` (`0.35` gives `0.94`).
- **Shipped**: `browser_ui_darkening = off | medium`. `medium` writes `UI_DARKEN=0.34` to `chromium-text.conf`; the shim adds it, on the lucidglyph curve, to the page amount only in a `BROWSER_EXES` process started without `--type=` (from the constructor's `argv`). Total `0.62` with `match`/`strong`; with page darkening off it lands at about 94% of Medium.
- **Real window check**: Brave 158 with a temp profile in a nested headless sway (`WLR_BACKENDS=headless`), captured with `grim`. With `UI_DARKEN=0.34` over the live conf: address bar text `+14%` ink, tab titles `+10%`, web page pixels identical (max diff `0`). By eye at 3x it reads as Medium-weight without blobs.
- **Note**: Brave Origin's headless `--screenshot` now hangs on its `chrome://brave-origin-startup/` page; capture over CDP instead, and seed a temp profile's `Local State` with `{"brave":{"origin":{"free_tier_accepted":true}}}` for a headful window.

## Experiment 17 (2026-12-06): real FreeType (`libfreetype.so.6`) inside Chromium's `SkFontationsScalerContext`

Goal: eliminate the choppiness, clipping, thin small sizes, and per-font inconsistency of Experiment 15/16's post-hint x-only outline widening, and match Zen (FreeType) pixel-for-pixel across fonts, sizes, surfaces, and browser UI.

- **Setup**: Brave Origin `158.1.100.62` (Chromium 158), Zen `1.25b` (FreeType), 27" 1440p `scale=1`, isolated `FONTCONFIG_FILE` and `gsettings`, `env -u LD_PRELOAD` (or pointed at the new shim with `FONTLAB_TEXT_CONF`). Tested across 5 surfaces (`#fff/#000`, `#fff/#121723`, `#e6e6e6/#24272e`, `#fff/#49659e`, `#1a1a1a/#fff`), 11–24px, all 4 subpixel phases (`0.00, 0.25, 0.50, 0.75`), static fonts (`Inter 400/700`, `Liberation Serif`, `JetBrainsMono Nerd Font`), `@font-face` web font, variable font (`Adwaita Sans` 300/400/500/700 + italic), color emoji (`🚀🎉🔥`), `hintfull` + `truetype:interpreter-version=35`, real Wayland Brave browser chrome in nested headless `sway` (`grim`), and Electron (`t3code`) smoke test.

### Findings

1. **GPU OOP-R was not the gap.** In nested headless `sway`, GPU OOP-R and `--disable-gpu-rasterization` produced `L1 = 0.0` at both `gamma=1.0` and `gamma=2.2`: Chromium's renderer applies `SkMaskGamma::PreBlend` before uploading masks.
2. **Why Experiment 15/16's outline hook still read choppy and thin next to Zen:**
   - Widening in `generateImageFromPath` ran *after* `GenerateMetricsFromPath` locked the mask box to the undarkened glyph: 6–14 of 31 glyphs at 12–24px clipped or shifted by arbitrary `dx`.
   - Centering (`pts[i].x -= amount/2`) smeared left stem edges that FreeType's `FT_Outline_EmboldenXY` leaves pinned (`xMin` identical to `1/64 px`).
   - X-only darkening needed `+0.247px` at 14px (crossing the 1.50px 3-column blur cliff) vs. FreeType's `+0.173px` X + pre-hint Y darkening with blue-zone downscaling.
   - Hardcoding `STEM_PER_1000=90` left JetBrains Mono at `0.888–0.896x` of Zen (`relL1 0.22`) and Liberation Serif at `0.969–0.982x` (`relL1 0.15`), while over-darkening Bold.
   - Even with darkening off (`brave-lin` vs. `zen-none`), Skia's `SkScan::AntiFillPath` quantized horizontal bars to `0.25` steps and rendered asymmetric curves (`0` bottom arc ~30% dimmer than top; `relL1 0.049`).
3. **Real `libfreetype.so.6` inside `SkFontationsScalerContext` matches Zen `0.0000`:**
   - `/usr/lib/libfreetype.so.6` is already linked into Brave, Electron (`t3code`), and CEF (`libcef.so`). `text-shim.c` loads its symbols with `dlopen("libfreetype.so.6", RTLD_LAZY | RTLD_LOCAL)` in Chromium processes only (no compile-time FreeType headers or `-lfreetype` linkage).
   - At startup in `patch_skia()`, the shim finds `SkFontationsScalerContext`'s vtable via the tail-caller of `generateImageFromPath` (falling back to lazy discovery on the first `SkScalerContext::getImage` call) and installs CFI-safe inline trampolines on `generateMetrics` and `generateImage`.
   - Font bytes `(data, len, ttc_index)` are read zero-copy from `fBridgeFontRef` (`ctx + 0xb8`), normalized variable-font axes (`F2Dot14`) from `fBridgeNormalizedCoords` (`ctx + 0xc0`) and passed to `FT_Set_Var_Blend_Coordinates`. `FT_Face` handles live in a bounded LRU cache keyed by `(data, len, ttc, header/tail FNV-1a hash)` with a 1-slot bitmap bridge from `generateMetrics` → `generateImage`. Non-A8/COLR/bitmap/stroked/rotated/huge (`>128px`) glyphs pass straight through to Fontations.
   - `FT_Init_FreeType` inherits `FREETYPE_PROPERTIES` (including `truetype:interpreter-version=35`), and `FT_Property_Set` applies `DARKEN_PARAMS`. `fPreBlend.fG` LUT still applies whenever `gamma != 1.0` or `contrast != 0.0`.
4. **Measured results (new shim vs. Zen):**
   - **Inter 11–24px (all 31 glyphs × all 9 sizes × all 4 subpixel phases `0, 0.25, 0.5, 0.75`):** `relL1 = 0.0000`, `shapeDiff = 0`, `inkRatio = 1.0000` (down from `0.107–0.153`, `3–14` shape diffs).
   - **Multi-font dark & light prose:** JetBrains Mono `1.000x / relL1 0.0000` (was `0.89x / 0.220`), Liberation Serif `1.000x / 0.0000` (was `0.97x / 0.154`), Inter 400/700 `1.000x` (`0.005–0.039` from Blink vs. Gecko line kerning).
   - **5-surface linear ink vs. Zen `lucidglyph`:** `1.002 / 1.001 / 1.001 / 1.001 / 0.999`, `part 0.692` (Zen `0.692`), `sol 0.232` (Zen `0.231`), color emoji untouched (`chroma 255.0`).
   - **Variable font (`Adwaita Sans` 14px, 300/400/500/700 + italic):** `1.000` exact ink ratio to Zen on all 5 styles.
   - **`hintfull` + `truetype:interpreter-version=35` on Liberation Serif:** `L1 = 0.00` to Zen (`v40` differs by `639.62`).
   - **`strong_small` (`500,500,1000,500,2500,400,4000,0`):** matches Zen at `1.038/1.036/1.035/1.032/1.020` with *lower* partial-pixel blur (`0.684` vs. `0.692`) and *more* solid pixels (`0.242` vs. `0.231`), tapering to `+0.1%` on Bold.
   - **Real Wayland Brave UI (headless `sway` + `grim`):** `browser_ui_darkening=medium` (`UI_WEIGHT=500`) promotes Regular variable UI fonts (`Adwaita Sans`) to real `wght=500` via `FT_Get_MM_Var` + `FT_Set_Var_Blend_Coordinates`, removing the choppiness of the old `UI_DARKEN=0.34` (omnibox partial share `0.803` vs. `0.807`, clean native Medium look).
   - **Electron (`t3code --version`):** clean attach and exit (`rc=0`).

### Shipped

`chromium/text-shim.c` now delegates `SkFontationsScalerContext` to `libfreetype.so.6` (`FREETYPE=1`, `DARKEN_PARAMS=...`, `UI_WEIGHT=500`). Added `strong_small` (`500,500,1000,500,2500,400,4000,0`) to both `chromium_darkening` and `freetype_darkening`.
