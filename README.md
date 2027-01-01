# fontlab (experimental Blood + OS-wide proxy)

**Bring real FreeType font rendering back to Chromium, Electron, and CEF on Linux, with zero `LD_PRELOAD` overhead.**

Chromium 139 replaced FreeType with Fontations on Linux. Chrome, Brave, VS Code, Discord, Obsidian, and Spotify ignore `FREETYPE_PROPERTIES` and render without stem darkening, leaving text thinner than Firefox, GTK, and Qt.

This experimental branch rewrites `fontlab` in native [Blood](https://github.com/anomalyco/blood) (including a pure-Blood TTF variable font instancer/grafter, removing the Python and `fontTools` runtime dependency) and replaces session-wide `LD_PRELOAD` with a transparent OS-wide `libpango-1.0.so.0` ELF proxy.

## Performance vs. `master` (Python)

| Metric | Python (`master`) | Blood (`exp/os-wide-proxy`) |
| --- | ---: | ---: |
| Non-GUI CLI spawn tax (`/usr/bin/true`) | +105 us (`LD_PRELOAD`) | **~0 us** (OS-wide proxy, zero `LD_PRELOAD`) |
| `fontlab status` (median) | ~28 ms | **0.89 ms** |
| Cold 4-face TTF build + `apply` | ~2,500 ms | **~49 ms** |
| Idempotent `apply` (median) | ~125 ms | **5.17 ms** |
| `fontlab doctor` (8 real apps, warm) | ~1,800 ms | **11.57 ms** |

## What it does

- **Real FreeType in Chromium, Electron, and CEF:** hooks `SkFontationsScalerContext` in memory (x86-64 Linux) so local fonts, `@font-face` web fonts, and variable fonts render through system `libfreetype.so.6` with real hinting, stem darkening, and your `FREETYPE_PROPERTIES` (including `truetype:interpreter-version=35`). Matches Firefox and Zen pixel-for-pixel.
- **Zero-`LD_PRELOAD` OS-wide injection (`--system`):** installs `/usr/lib/fontlab/libpango-1.0.so.0` (`DT_NEEDED` -> real system `libpango-1.0.so.0`) via `/etc/ld.so.conf.d/00-fontlab.conf`. Every Chromium/Electron/CEF binary links `libpango-1.0.so.0` directly; CLI tools, shells, and compilers never load it, and non-Chromium Pango-linked apps/daemons exit `shim_init()` in microseconds without hooking. Survives `pacman -Syu` / `pango` upgrades, works under SUID `chrome-sandbox` (`AT_SECURE=1`), and needs no logout/login. Rootless `LD_PRELOAD` remains available as fallback.
- **Stem darkening at `slight` or `none`:** pick `lucidglyph`, `strong_small`, `freetype`, or `match` (follows `/etc/environment`), paired with linear blending (`gamma=1.0`, `contrast=0.0`). Supports both FreeType's `slight` autofitter darkening and hintless (`chromium_hinting=none`) weight-attenuated stem darkening.
- **Sharper browser UI text:** lifts Regular variable UI fonts (like Adwaita Sans and Inter) to optical `wght=475/500/550` in tabs and toolbars, without touching web pages or Electron apps.
- **One config for the whole desktop:** manages `fontconfig`, GNOME/GTK4, Qt Quick native text, static font weights, presets, and `/etc/environment` from `~/.config/fontlab/state.toml`.
- **Built-in verification:** `fontlab doctor` probes installed apps and reports live FreeType vs Skia (Fontations) status and glyph counts for every running window.

![fontlab Settings tab](docs/assets/tui-settings.png)

> Text is grayscale only. `fontlab` never modifies `/usr/share`. Root-owned files are only touched with `--system` (`/usr/lib/fontlab/libpango-1.0.so.0`, `/etc/ld.so.conf.d/00-fontlab.conf`, and `/etc/environment`).

## Install

### Prerequisites

- **fontconfig** (`fc-cache`)
- **`gcc` (or `cc`)** and **`make`**: compile `fontlab-text-shim.so` and `libpango-1.0.so.0` (and build `blood/fontlab`).
- **`curl`**: downloads optional font packages (`fontlab fonts install`).
- **[Blood](https://github.com/anomalyco/blood)** (`blood` compiler): builds native `blood/fontlab`.

### Setup

```bash
git clone -b exp/os-wide-proxy https://github.com/vladgabrielboca/fontlab
cd fontlab
./install.sh --system   # recommended: installs OS-wide libpango proxy (zero LD_PRELOAD, no logout)
```

For a rootless install without `sudo`, run `./install.sh` (uses `LD_PRELOAD` via `~/.config/environment.d/90-fontlab.conf`; log out and back in once). You can switch to the OS-wide proxy later at any time with `fontlab apply --system`.

### Recommended starting point (match Firefox / Zen)

```bash
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=lucidglyph browser_ui_darkening=medium
fontlab doctor
```

Use `chromium_darkening=strong_small` if 11-14px text still feels thin on a 1x monitor, or `chromium_darkening=match` to mirror `FREETYPE_PROPERTIES` from `/etc/environment`. Restart apps after changing settings.

## Usage

Run `fontlab` for the TUI (**Settings**, **Fonts**, and **Apps** tabs), or use the CLI:

```bash
fontlab status                     # show current settings
fontlab list                       # list all settings and choices
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=strong_small
fontlab apply --system             # install/update OS-wide proxy and /etc/environment
fontlab doctor                     # verify proxy/preload, hookable apps, and live FreeType status

fontlab exclude add 1password      # opt an app out (name or path)
fontlab fonts install inter        # download stock font packages
fontlab preset save freetype-match
fontlab preview --compare freetype-match
```

## How the Chromium FreeType hook works

Verified on Brave (Chromium 158/159), Chrome, Helium, Discord, Vesktop, Antigravity, T3 Code (Electron AppImage), and Spotify (`libcef.so`).

1. **OS-wide ELF proxy (zero CLI overhead):** `/usr/lib/fontlab/libpango-1.0.so.0` delegates all Pango symbols directly to `/usr/lib/libpango-1.0.so.0` via `DT_NEEDED`. Non-Chromium GUI apps exit `shim_init()` in microseconds; shells and CLI binaries never map it.
2. **Fast startup hooking:** Cached Skia RVAs (`~/.cache/fontlab/shim-cache/`, keyed by ELF `NT_GNU_BUILD_ID`) install CET/IBT-safe inline trampolines on `SkFontationsScalerContext::generateMetrics` and `generateImage` in ~30 us. Cold misses use AVX2/SSE2 scanning + 1-3 hop verification and fail closed if unmatched.
3. **Sandbox-safe zero-copy rasterization:** Reads font bytes (`fBridgeFontRef`) and variable axes (`fBridgeNormalizedCoords`) directly from memory and rasterizes with per-thread `libfreetype.so.6` (`FT_Load_Glyph` + `FT_Render_Glyph`). At `gamma=1.0, contrast=0.0`, skips Skia's preblend LUT and avoids argv/IPC pickle rewriting. Color emoji, bitmaps, strokes, and rotations pass through untouched.
4. **Isolated fontconfig:** Sets `FONTCONFIG_FILE` inside Chromium only and strips it from child processes (`exec*`/`posix_spawn`) so terminals inside Electron editors keep the desktop fontconfig.

See [docs/internals/architecture.md](docs/internals/architecture.md), [docs/internals/rendering-pipeline.md](docs/internals/rendering-pipeline.md), and [docs/internals/shim-maintenance.md](docs/internals/shim-maintenance.md) for full details.

### Limitations

- **x86-64 Linux only** for the FreeType hook.
- **Flatpak and Snap apps** mount their own runtime libraries and ignore host `/etc/ld.so.cache` and `LD_PRELOAD`.

## Uninstall

```bash
./uninstall.sh --system            # removes configs, fonts, user shim, and OS-wide proxy
./uninstall.sh --system --purge    # also deletes downloaded packages, presets, state, and cache
```

> Note: `uninstall.sh` does not modify `/etc/environment`; if you set `system_env` to a value other than `keep`, remove `FREETYPE_PROPERTIES` / `QT_NO_SYNTHESIZED_BOLD` from `/etc/environment` manually if desired.

## Credits & License

The `strong` FreeType darkening parameters, icon font exclusions, and Droid Sans Fallback rule follow [lucidglyph](https://github.com/maximilionus/lucidglyph). Inter (Rasmus Andersson), JetBrains Mono (JetBrains), and Google Sans Flex (Google) are downloaded on demand under the SIL Open Font License. MIT License.
