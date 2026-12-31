# fontlab

> [!NOTE]
> **Experimental native Blood rewrite ([`exp/os-wide-proxy`](https://github.com/vladgabrielboca/fontlab/tree/exp/os-wide-proxy)):** A much faster rewrite in [Blood](https://github.com/anomalyco/blood) is available for testing and is not merged into `master` yet. It fixes the biggest architectural limitations of this Python/`LD_PRELOAD` version:
> - **Zero `LD_PRELOAD` on non-GUI apps:** installs an OS-wide `libpango-1.0.so.0` ELF proxy (`/usr/lib/fontlab/libpango-1.0.so.0`) so shells, compilers, and CLI tools never map the shim (0 us spawn overhead instead of ~105 us, no logout/login required, works under SUID `chrome-sandbox`).
> - **Native speed with no Python or `fontTools` runtime:** pure-Blood TTF variable instancer/grafter (~49 ms vs ~2,500 ms), `fontlab status` in 0.89 ms (vs ~28 ms), idempotent `apply` in 5.17 ms (vs ~125 ms), and `fontlab doctor` in 11.57 ms (vs ~1,800 ms).
> - **Extra rendering features:** direct identity LUT fast path at `gamma=1.0, contrast=0.0` (skips Chromium argv/IPC pickle rewriting) and hintless (`chromium_hinting=none`) stem darkening.
>
> Try it with `git clone -b exp/os-wide-proxy https://github.com/vladgabrielboca/fontlab && cd fontlab && ./install.sh --system`.

**Bring real FreeType font rendering back to Chromium, Electron, and CEF on Linux.**

Chromium 139 replaced FreeType with Fontations on Linux. Chrome, Brave, VS Code, Discord, Obsidian, and Spotify now ignore `FREETYPE_PROPERTIES` and render without stem darkening, leaving text thinner than Firefox, GTK, and Qt.

`fontlab` routes their grayscale outline glyphs back through your system `libfreetype.so.6` at runtime, with no app patches or custom builds, and manages the rest of your desktop's font config from one TUI.

## What it does

- **Real FreeType in Chromium, Electron, and CEF:** hooks Skia in memory (`LD_PRELOAD` on x86-64 Linux) so local fonts, `@font-face` web fonts, and variable fonts get real FreeType hinting, stem darkening, and your `FREETYPE_PROPERTIES` (including `truetype:interpreter-version=35`). Matches Firefox and Zen pixel-for-pixel.
- **Stem darkening without blur:** pick `lucidglyph`, `strong_small`, `freetype`, or `match` (follows `/etc/environment`), paired with linear blending (`gamma=1.0`, `contrast=0.0`).
- **Sharper browser UI text:** lifts Regular variable UI fonts (like Adwaita Sans and Inter) to optical `wght=475/500/550` in tabs and toolbars, without touching web pages or Electron apps.
- **One config for the whole desktop:** manages `fontconfig`, GNOME/GTK, Qt Quick native text, Vencord/Vesktop CSS, static font weights, presets, and `/etc/environment` from `~/.config/fontlab/state.toml`.
- **Built-in verification:** `fontlab doctor` probes installed apps and reports live **FreeType** vs **Skia (Fontations)** status and glyph counts for every running window.

![fontlab Settings tab](docs/assets/tui-settings.png)

<details>
<summary>More screenshots (Fonts and Apps tabs)</summary>

![fontlab Fonts tab](docs/assets/tui-fonts.png)

![fontlab Apps tab](docs/assets/tui-apps.png)

</details>

> Text is grayscale only. `fontlab` never modifies `/usr/share` and only touches `/etc/environment` when you explicitly run `sudo` for system FreeType/Qt settings.

## Install

### Prerequisites

- **Python 3.11+** and **fontconfig**
- **`gcc` (or `cc`)** *(optional)*: compiles the Chromium/Electron/CEF FreeType shim. Without it, Chromium settings stay disabled.
- **`uv` or `python-fonttools`** *(optional)*: only needed if you build heavier static font weights (`ui_weight` / `mono_weight` above `400`). Otherwise `fontlab` creates a private venv on first use.

### Setup

```bash
git clone https://github.com/vladgabrielboca/fontlab
cd fontlab
./install.sh
```

Log out and back in once so your graphical session loads `LD_PRELOAD` (written to `~/.config/environment.d/90-fontlab.conf`, plus `~/.config/uwsm/env` when UWSM is present).

### Recommended starting point (match Firefox / Zen)

```bash
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=lucidglyph browser_ui_darkening=medium
fontlab doctor
```

Use `chromium_darkening=strong_small` if 11–14px text still feels thin on a 1x monitor, or `chromium_darkening=match` to mirror your `FREETYPE_PROPERTIES` from `/etc/environment`.

> Apps read font settings on startup. Restart an app after changing settings so it picks them up.

## Usage

Run `fontlab` to open the TUI (**Settings**, **Fonts**, and **Apps** tabs), or use the CLI directly:

```bash
fontlab status                     # show current settings
fontlab list                       # list all settings and choices
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=strong_small
fontlab doctor                     # verify preload, hookability, and live FreeType vs Skia status

fontlab exclude add 1password      # opt a specific app out of the shim (name or path)
fontlab exclude                    # list excluded apps
fontlab exclude remove 1password

fontlab fonts                      # list downloadable font packages
fontlab fonts install inter

fontlab preset save freetype-match
fontlab preset load freetype-match
fontlab preview --compare freetype-match

fontlab update                     # fast-forward pull master, rebuild shim if changed, and apply
fontlab update --check             # check for updates without pulling
```

<details>
<summary>TUI keybindings</summary>

| Key | Action |
|---|---|
| `Tab` / `Shift+Tab` | Switch between Settings, Fonts, and Apps |
| `↑` `↓` | Move |
| `←` `→` | Change value |
| `Enter` / `Space` | Pick from a list, install/update/remove a font, or toggle an app exclusion |
| `a` | Add a custom executable name or path on the Apps tab |
| `r` | Reset setting to default, or rescan apps on the Apps tab |
| `x` | Remove a font package or app exclusion |
| `p` | Open a live Chromium preview window that reloads on every change |
| `c` | Open a saved preset side by side (`c` again closes it) |
| `s` / `o` | Save or load a preset |
| `b` | Restart the Omarchy shell after font files change (shown when installed) |
| `u` | Pull latest `master`, rebuild the shim if needed, apply, and reload |
| `!` | Apply `/etc/environment` changes via `sudo` |
| `q` | Quit |

</details>

Settings save to `~/.config/fontlab/state.toml` and apply immediately. App exclusions live in `~/.config/fontlab/chromium-exclude` and are left untouched by presets.

## Settings

| Setting | What it does |
|---|---|
| `chromium_darkening` | Routes Chromium/Electron/CEF glyphs through `libfreetype.so.6` (`off`, `match`, `freetype`, `lucidglyph`, `strong_small`). Pair with `gamma=1.0` and `contrast=0.0`. |
| `contrast`, `gamma` | Skia `--text-contrast` and `--text-gamma` for browser UI and renderers. Stock Linux Chromium is `0.2` / `1.2`; `0.0` / `1.0` matches Firefox's linear blending. |
| `chromium_hinting` | Grid fitting inside Chromium, Electron, and CEF (`none`, `slight`, `medium`, `full`; default `slight`). |
| `browser_ui_darkening` | Makes browser tabs, menus, and toolbars heavier (`off`, `subtle`, `medium`, `strong`) via optical weight (`475`/`500`/`550`) on variable UI fonts and Inter, or X-only emboldening on static UI fonts. Leaves web pages and Electron apps alone. |
| `hinting` | Desktop grid fitting for GTK, Qt, terminals, and Firefox (`none`, `slight`, `medium`, `full`). |
| `mono_hinting` | Separate hinting for monospace fonts so terminal cell widths stay stable. |
| `small_bold` | Fontconfig synthetic bold below 14px (GTK/Pango only; Chromium and Qt ignore it). |
| `qml_native_text` | Sets `QML_DISABLE_DISTANCEFIELD=1` and `QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough` so Qt Quick apps draw native FreeType outlines instead of blurry distance fields. |
| `ui_weight`, `mono_weight` | Static weights (`400` to `500`) built for Inter and JetBrains Mono Regular/Italic. |
| `web_fonts` | Maps `sans-serif`, `system-ui`, Arial, Helvetica, and Segoe UI to `system` (distro default) or `inter`. |
| `vencord_fonts` | Replaces Discord's `gg sans` with your `sans-serif` and `monospace` via a marked block in Vencord/Vesktop/Equibop `quickCss.css`. |
| `freetype_darkening` | Sets `FREETYPE_PROPERTIES` in `/etc/environment` for native apps (`keep`, `off`, `cff`, `all`, `strong`, `strong_small`). `strong` uses [lucidglyph](https://github.com/maximilionus/lucidglyph)'s curve; `strong_small` raises small sizes to FreeType's 500 cap. Needs `sudo` (`!`) and a new login. |
| `qt_no_synth_bold` | Sets `QT_NO_SYNTHESIZED_BOLD=1` in `/etc/environment` for Qt versions that over-bold variable fonts. Needs `sudo` (`!`) and a new login. |

When `freetype_darkening` is `all`, `strong`, or `strong_small` (or `small_bold` is `on`), `fontlab` disables hinting and emboldening on icon fonts (Font Awesome, Nerd Font symbols, Material Symbols, codicon) and hides Droid Sans Fallback so CJK text falls back to Noto CJK.

## How the Chromium shim works

Verified on Brave (Chromium 158/159), Vesktop, Antigravity, T3 Code (Electron AppImage), and Spotify (`libcef.so`).

1. **Zero overhead on other apps:** every process checks for `icudtl.dat` next to its binary in the library constructor. Non-Chromium processes exit immediately without loading FreeType.
2. **In-memory Skia hook:** inside Chromium-family processes (x86-64), the shim loads `libfreetype.so.6`, walks Skia's call graph from the LCD table to locate `SkFontationsScalerContext`'s vtable, auto-detects `fBridgeFontRef` and `fBridgeNormalizedCoords` offsets, and hooks `generateMetrics` and `generateImage`.
3. **Sandbox-safe rasterization:** font bytes and variable-font axes are read straight from memory (no disk I/O inside renderer sandboxes) and rasterized with `FT_Load_Glyph` + `FT_Render_Glyph`. Color emoji, bitmap fonts, rotated text, and unrecognized binaries pass through untouched.
4. **Isolated fontconfig:** when `web_fonts` or `chromium_hinting` needs a private config, `FONTCONFIG_FILE` is set inside Chromium only and stripped from child processes (`exec*` / `posix_spawn`), so terminals inside VS Code or Electron apps keep your normal desktop fontconfig.

For full architecture and ABI details, see [docs/internals/architecture.md](docs/internals/architecture.md), [docs/internals/rendering-pipeline.md](docs/internals/rendering-pipeline.md), and [docs/internals/shim-maintenance.md](docs/internals/shim-maintenance.md).

### Limitations

- **x86-64 Linux only** for the FreeType hook (`contrast`/`gamma` and private fontconfig work on any Linux architecture).
- **Flatpak and Snap apps** run in sandboxes that ignore host `LD_PRELOAD`, so `fontlab` cannot reach them.
- **32-bit programs** (Wine, Steam's 32-bit helpers) cannot load a 64-bit `LD_PRELOAD` library and may print a harmless `wrong ELF class` line on stderr.
- At stock Chromium defaults (`contrast=0.2`, `gamma=1.2`, `chromium_darkening=off`, `browser_ui_darkening=off`), no `chromium-text.conf` is written and the shim is a no-op.

## Fonts

The repo ships no font binaries. `fontlab` downloads stock releases (verified by SHA-256) on demand:

| Font | Source |
|---|---|
| **Inter** | `github.com/rsms/inter` |
| **JetBrains Mono** | `github.com/JetBrains/JetBrainsMono` (grafted onto your installed JetBrains Mono or Nerd Font copy when building heavier weights so icons stay intact) |
| **Google Sans Flex** | Optional, from `github.com/google/fonts`. Aliased for `Google Sans`, `Google Sans Text`, and `Google Sans Display` so Google search titles stop flipping weight when Google omits `@font-face` |

<details>
<summary>Files managed by fontlab</summary>

From `~/.config/fontlab/state.toml`, `fontlab` writes only to:

- `~/.local/share/fonts/fontlab/` (installed font families)
- `~/.config/fontconfig/conf.d/70-fontlab-render.conf` and `71-fontlab-web.conf`
- `~/.config/fontlab/chromium-text.conf`, `chromium-fonts.conf`, and `chromium-exclude`
- `~/.config/environment.d/90-fontlab.conf` (and a marked block in `~/.config/uwsm/env` when UWSM is present)
- GNOME `org.gnome.desktop.interface` font keys (`gsettings`) and `~/.config/gtk-4.0/settings.ini`
- A marked block in Vencord/Vesktop/Equibop `quickCss.css` (only for installed clients)
- `/etc/environment`, only when explicitly applying `freetype_darkening` or `qt_no_synth_bold` with `sudo` (`--system` or `!`)

Replaced system fonts are hidden via `<rejectfont>` in fontconfig rather than editing `/usr/share`, and distro `sans-serif` overrides (such as Omarchy's `50-omarchy.conf`) are detected automatically.

</details>

## Update & Uninstall

Update to the latest `master` (rebuilds the shim atomically by rename if `chromium/text-shim.c` changed):

```bash
fontlab update
```

Remove everything `fontlab` generated (keeps downloaded fonts, presets, and `state.toml`; pass `--purge` to delete those too):

```bash
./uninstall.sh
```

`/etc/environment` is left untouched on uninstall. To clear it first:

```bash
fontlab set freetype_darkening=off qt_no_synth_bold=off
fontlab apply --system
```

## Credits

The `strong` FreeType darkening parameters, icon font exclusions, and Droid Sans Fallback rule follow [lucidglyph](https://github.com/maximilionus/lucidglyph). Inter is by Rasmus Andersson, JetBrains Mono is by JetBrains, and Google Sans Flex is by Google, all under the SIL Open Font License.

## License

MIT
