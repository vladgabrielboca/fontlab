# fontlab

Real FreeType font rendering inside Chromium, Electron and CEF apps on Linux, plus one place to manage the rest of your desktop's font config.

Chromium removed FreeType on Linux in version 139 and switched to Fontations (Skrifa). Since then, `FREETYPE_PROPERTIES` does nothing in Chrome, Brave, Vivaldi, Edge, VS Code, Discord, Obsidian, Slack, Spotify, or any other Electron/CEF app. Text in those apps renders without stem darkening and ignores classic FreeType settings, leaving it thinner and rougher than Firefox, Zen, GTK, Qt, and your terminal.

`fontlab` fixes this without patching or rebuilding your apps. It builds a small `LD_PRELOAD` library that routes Chromium's grayscale outline glyphs straight through your system's `libfreetype.so.6`. Local fonts, `@font-face` web fonts and variable fonts all get real FreeType hinting, stem darkening and your `FREETYPE_PROPERTIES` (including `truetype:interpreter-version=35`), matching Firefox and Zen pixel-for-pixel. Everything else (`fontconfig`, GNOME `gsettings`, font packages, presets and `/etc/environment`) is controlled from the same screen. Text is grayscale only.

![fontlab Settings tab](docs/assets/tui-settings.png)

![fontlab Fonts tab](docs/assets/tui-fonts.png)

![fontlab Apps tab](docs/assets/tui-apps.png)

## What you get

- **Real FreeType inside Chromium-based apps:** hooks `SkFontationsScalerContext` in memory (x86-64 Linux) and rasterizes glyphs with your system `libfreetype.so.6`. Verified on Brave (Chromium 158/159), Vesktop, Antigravity, T3 Code (Electron AppImage) and Spotify (`libcef.so`). Color emoji, bitmap fonts, rotated text and unrecognized binaries pass through untouched.
- **Per-font stem darkening without blur:** choose `match` (follows `/etc/environment`), `freetype`, `lucidglyph` or `strong_small` (raises small sizes to FreeType's 500 cap while keeping lucidglyph's taper). Pair with `gamma=1.0` and `contrast=0.0` to match Firefox/Zen 1:1.
- **Cleaner browser UI text:** `browser_ui_darkening` (`subtle`, `medium`, `strong`) lifts Regular variable UI fonts (like Adwaita Sans) and Inter (via `InterVariable.ttf`) to true optical `wght=475/500/550` (without double-darkening) in tabs and the address bar without touching web pages or Electron apps.
- **Works across Linux desktops:** preloads through standard `~/.config/environment.d/90-fontlab.conf` (systemd user sessions on GNOME, KDE, Sway, Hyprland, Niri and others), plus `~/.config/uwsm/env` when UWSM is present.
- **Built-in verification:** `fontlab doctor` probes installed Chromium, Electron and CEF binaries read-only and reports live per-app status for every running app — showing whether it is actively rendering with **FreeType** or falling back to **Skia (Fontations)**, with live glyph counts and restart warnings.

## Install

```bash
git clone https://github.com/vladgabrielboca/fontlab
cd fontlab
./install.sh
```

Then run `fontlab` for the TUI, or use the CLI directly.

Requirements: Python 3.11+ and `fontconfig`. Optional tools:

- `gcc` (or `cc`): builds the Chromium/Electron/CEF FreeType shim (`chromium/fontlab-text-shim.so`). Without it, Chromium settings stay disabled.
- `uv` or `python-fonttools`: only needed if you build heavier static font weights (`ui_weight` / `mono_weight` above 400). If neither is installed, `fontlab` creates a private venv on first use.

Log out and back in once after the first install so your graphical session picks up `LD_PRELOAD` for every app you launch. To update later, run `fontlab update` or press `u` in the TUI (it fast-forward pulls `master`, rebuilds the shim atomically by rename if `chromium/text-shim.c` changed, and runs `fontlab apply`). Any local edit to `chromium/text-shim.c` is also rebuilt automatically on the next `fontlab apply`.

### Recommended starting point (match Firefox / Zen)

```bash
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=lucidglyph browser_ui_darkening=medium
fontlab doctor
```

Use `chromium_darkening=strong_small` if 11 to 14px text still feels thin on a 1x monitor, or `chromium_darkening=match` to mirror whatever `FREETYPE_PROPERTIES` you set in `/etc/environment`.

## Use

The TUI has three tabs: **Settings**, **Fonts**, and **Apps** (exclude specific Chromium/Electron/CEF apps from the shim). Settings save to `~/.config/fontlab/state.toml` and apply right away; app exclusions save to `~/.config/fontlab/chromium-exclude` (untouched by presets).

| Key | Action |
|---|---|
| `Tab` / `Shift+Tab` | Switch between Settings, Fonts, and Apps |
| `↑` `↓` | Move |
| `←` `→` | Change value |
| `Enter` / `Space` | Pick from a list, install/update/remove a font, or toggle an app exclusion |
| `a` | Add a custom executable name or path on the Apps tab |
| `r` | Reset setting to default, or rescan apps on the Apps tab |
| `x` | Remove a font package or app exclusion |
| `p` | Open a Chromium preview window that reloads on every change |
| `c` | Open a second window with a saved preset side by side (`c` again closes it) |
| `s` / `o` | Save or load a preset |
| `b` | Restart the Omarchy shell after font files change (shown only when installed) |
| `u` | Pull the latest `master`, rebuild the shim if needed, apply, and reload |
| `!` | Apply `/etc/environment` changes via `sudo` |
| `q` | Quit |

CLI examples:

```bash
fontlab status                     # show current settings
fontlab list                       # show all choices and descriptions
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=strong_small
fontlab exclude add 1password      # opt a specific app out of the shim (name or full path)
fontlab exclude                    # list excluded apps
fontlab exclude remove 1password
fontlab fonts                      # list available font packages
fontlab fonts install inter
fontlab preset save freetype-match
fontlab preset load freetype-match
fontlab preview --compare freetype-match
fontlab doctor                     # check session preload, hookability, and live FreeType vs Skia status
fontlab update                     # fast-forward pull master, rebuild shim if changed, and apply
fontlab update --check             # check whether origin/master has new commits without pulling
```

Most apps read font settings on startup. Restart an app after changing settings (or open a new terminal window for terminal fonts).

## Settings

| Setting | Label | What it does |
|---|---|---|
| `hinting` | Desktop hinting | Grid fitting for GTK, Qt, terminals, and Firefox (`none`, `slight`, `medium`, `full`). Chromium uses `chromium_hinting` |
| `mono_hinting` | Monospace hinting | Separate hinting for monospace fonts so terminal cell widths stay stable |
| `small_bold` | GTK fake bold (<14px) | Fontconfig synthetic bold below 14px (GTK/Pango only; Chromium and Qt ignore it) |
| `qml_native_text` | Qt Quick native text | Sets `QML_DISABLE_DISTANCEFIELD=1` and `QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough` in your session environment so Qt Quick / QML apps draw native FreeType outlines instead of blurry distance fields |
| `ui_weight` | Inter weight | Static weight built for Inter Regular and Italic (`400` stock up to `500`) |
| `mono_weight` | JetBrains Mono weight | Static weight built for JetBrains Mono Regular and Italic |
| `web_fonts` | Default sans/web font | Maps `sans-serif`, `system-ui`, Arial, Helvetica, and Segoe UI to `system` (distro default) or `inter` |
| `vencord_fonts` | Discord font (Vencord) | Replaces Discord's `gg sans` with your `sans-serif` and `monospace` via a marked block in Vencord/Vesktop/Equibop `quickCss.css` |
| `chromium_hinting` | Chromium hinting | Grid fitting inside Chromium, Electron, and CEF (`none`, `slight`, `medium`, `full`; default `slight`) |
| `contrast`, `gamma` | Contrast / Gamma | Skia `--text-contrast` and `--text-gamma` injected into browser UI and renderers. Defaults `0.2` / `1.2` match stock Linux Chromium; `0.0` / `1.0` blend linearly like Firefox |
| `chromium_darkening` | Stem darkening | Routes Chromium, Electron, and CEF glyphs through system `libfreetype.so.6` with the chosen curve (`off`, `match`, `freetype`, `lucidglyph`, `strong_small`). Pair with `gamma=1.0` and `contrast=0.0` |
| `browser_ui_darkening` | Browser UI darkening | Makes a browser's own tabs, address bar, and menus heavier (`off`, `subtle`, `medium`, `strong`) using real optical weight (`475`/`500`/`550`, without stacking stem darkening) on variable UI fonts and Inter, or `strong_small` + X-only emboldening on other static UI fonts. Leaves web pages and Electron apps alone |
| `freetype_darkening` | FreeType stem darkening | `FREETYPE_PROPERTIES` in `/etc/environment` for native apps (`keep`, `off`, `cff`, `all`, `strong`, `strong_small`). `strong` uses [lucidglyph](https://github.com/maximilionus/lucidglyph)'s curve; `strong_small` raises small sizes to FreeType's 500 cap. Needs `sudo` (`!`) and a new login |
| `qt_no_synth_bold` | Qt disable fake bold | Sets `QT_NO_SYNTHESIZED_BOLD=1` in `/etc/environment` for Qt versions that over-bold variable fonts. Same `sudo` and login rules |

When `freetype_darkening` is `all`, `strong`, or `strong_small` (or `small_bold` is `on`), `fontlab` turns hinting and emboldening off for icon fonts (Font Awesome, Nerd Font symbols, Material Symbols, codicon, and fonts lacking common script codepoints) and hides Droid Sans Fallback so CJK text falls back cleanly to Noto CJK.

## How the Chromium / Electron / CEF shim works

1. **Session preload:** `fontlab apply` writes `~/.config/environment.d/90-fontlab.conf` (and a marked block in `~/.config/uwsm/env` if UWSM is present) and updates `systemctl --user`. Any Chromium, Electron, or CEF app you open gets the shim, whether started from a launcher, keybind, terminal, or AppImage. Non-Chromium processes check for `icudtl.dat` next to their binary and exit the constructor immediately without loading FreeType.
2. **Skia hook:** Inside Chromium-family processes (x86-64), the shim loads `/usr/lib/libfreetype.so.6` with `dlopen(RTLD_LAZY | RTLD_LOCAL)`, locates `SkFontationsScalerContext`'s vtable at startup via a 1 to 3 hop call-graph walk from Skia's LCD table, auto-detects the `fBridgeFontRef` and `fBridgeNormalizedCoords` struct offsets, and places inline trampolines on `generateMetrics` and `generateImage`.
3. **Sandbox-safe rasterization:** Font bytes and variable-font axes are read straight from memory (zero disk I/O inside renderer sandboxes), rasterized with `FT_Load_Glyph` + `FT_Render_Glyph` using your `DARKEN_PARAMS` and `FREETYPE_PROPERTIES`, and returned with FreeType's exact bitmap bounds.
4. **Private fontconfig isolation:** When `web_fonts != "system"` or `chromium_hinting` differs from desktop hinting, the shim points `FONTCONFIG_FILE` at `~/.config/fontlab/chromium-fonts.conf` inside Chromium only and strips it from every child process (`exec*` / `posix_spawn`), so terminals opened inside VS Code or Electron apps keep your normal desktop fontconfig.

**Known limits:**

- **x86-64 Linux only** for the FreeType hook (contrast/gamma and private fontconfig work on any Linux arch).
- **Flatpak and Snap apps** run in sandboxes that ignore host `LD_PRELOAD`, so `fontlab` cannot reach them.
- **32-bit programs** (such as Wine or Steam's 32-bit helpers) cannot load a 64-bit `LD_PRELOAD` library and may log a harmless `wrong ELF class` line on stderr.
- At Chromium's defaults (`contrast=0.2`, `gamma=1.2`, `chromium_darkening=off`, `browser_ui_darkening=off`), no `chromium-text.conf` is written and the shim changes nothing.

## Fonts

The repo ships no font binaries. `fontlab` downloads stock releases (pinned by SHA-256) on demand:

| Font | Source |
|---|---|
| Inter | Downloaded from `github.com/rsms/inter` |
| JetBrains Mono | Downloaded from `github.com/JetBrains/JetBrainsMono`, grafted onto your installed JetBrains Mono or Nerd Font copy when building heavier weights so icons stay intact |
| Google Sans Flex | Optional, downloaded from `github.com/google/fonts`. Kept at stock weight and aliased for `Google Sans`, `Google Sans Text`, and `Google Sans Display` so Google search titles stop flipping weight when Google omits its `@font-face` |

## What it changes

From `~/.config/fontlab/state.toml`, `fontlab` manages:

- `~/.local/share/fonts/fontlab/` (installed font families)
- `~/.config/fontconfig/conf.d/70-fontlab-render.conf` and `71-fontlab-web.conf`
- `~/.config/fontlab/chromium-text.conf`, `chromium-fonts.conf`, and `chromium-exclude`
- `~/.config/environment.d/90-fontlab.conf` (and a marked block in `~/.config/uwsm/env` when UWSM is present)
- GNOME `org.gnome.desktop.interface` font keys (`font-antialiasing`, `font-hinting`, `font-rendering=manual`) when `gsettings` is available, plus matching font keys in `~/.config/gtk-4.0/settings.ini`
- A marked block in Vencord/Vesktop/Equibop `quickCss.css`, only for installed clients
- `/etc/environment`, only when you explicitly apply `freetype_darkening` or `qt_no_synth_bold` with `sudo` (`--system` or `!`)

It never modifies files in `/usr/share`. Replaced system fonts are hidden through `<rejectfont>` in fontconfig, and distro `sans-serif` overrides (such as Omarchy's `50-omarchy.conf`) are detected automatically.

## Uninstall

```bash
./uninstall.sh
```

Removes everything `fontlab` generated while keeping downloaded fonts, presets, and `state.toml`. Pass `--purge` to delete those as well. `/etc/environment` is left untouched; to clear it first, run:

```bash
fontlab set freetype_darkening=off qt_no_synth_bold=off
fontlab apply --system
```

## Credits

The `strong` FreeType darkening parameters, icon font exclusions, and Droid Sans Fallback rule follow [lucidglyph](https://github.com/maximilionus/lucidglyph). Inter is by Rasmus Andersson, JetBrains Mono is by JetBrains, and Google Sans Flex is by Google, all under the SIL Open Font License.

## License

MIT
