# fontlab

fontlab lets you change how fonts look on Linux from one screen. Pick a value with the
arrow keys and it applies right away. You can test hinting, font weight,
stem darkening and Chromium's text gamma until text looks clear on your monitor.
Text is always grayscale antialiased.

![fontlab Settings tab](docs/screenshot-settings.png)

![fontlab Fonts tab](docs/screenshot-fonts.png)

I built it on Omarchy (Arch Linux with Hyprland). It only needs Python and fontconfig,
so it should work on other distros too.

## Install

```
git clone https://github.com/vladgabrielboca/fontlab
cd fontlab
./install.sh
```

Then run `fontlab`.

You need Python 3.11 or newer and fontconfig. These are optional:

- `gcc` builds the small library fontlab loads into Chromium and Electron apps. It sets their text contrast, gamma, stem darkening and hinting, and their private font config (fontlab's font aliases and `system-ui` font). Without it, the Chromium settings are greyed out.
- `uv` or `python-fonttools` builds the heavier font weights. If you have neither, fontlab sets up its own copy the first time.

Log out and back in after the first install, so every app you start gets the Chromium
settings (see [Chromium and Electron apps](#chromium-and-electron-apps)).

Run `./install.sh` again after you `git pull`. If you installed fontlab before
2026-11-28, the next run asks for your password once to remove its old launch scripts
from `/usr/local/bin`.

## Use

The screen has two tabs: Settings and Fonts. The bottom panel explains the selected
row and which apps it affects. A setting that can't do anything right now is locked
(for example a Chromium setting before the shim is built): it keeps your value, fontlab
uses the default meanwhile, and your value comes back when the setting unlocks.

| key | does |
|---|---|
| Tab | switch between Settings and Fonts |
| ↑ ↓ | move |
| ← → | change the value |
| Enter | show all choices, or install, update or remove a font |
| r | reset to the default |
| x | remove a font |
| b | restart the Omarchy shell after font files changed |
| p | open a Chromium preview window that reloads on every change |
| c | open a second window with a saved preset next to it, to compare (c again closes it) |
| s / o | save or open a preset |
| ! | apply the setting that needs sudo |
| q | quit |

From a terminal or a script:

```
fontlab status                 show every setting
fontlab list                   show every choice
fontlab set gamma=1.4 hinting=slight
fontlab fonts                  show fonts you can install
fontlab fonts install inter
fontlab preset save clear-450
fontlab preset load clear-450
fontlab doctor                 check that everything works
```

Most apps read font settings when they start. Restart an app to see a change, and open
a new terminal window for terminal fonts.

## Settings

| setting | label | what it does |
|---|---|---|
| `hinting` | Desktop hinting | how hard letters snap to the pixel grid in GTK, Qt, terminals and Firefox (`none`, `slight`, `medium`, `full`). Chromium uses `chromium_hinting` instead |
| `mono_hinting` | Monospace hinting | the same, for monospace fonts in terminals and editors |
| `small_bold` | GTK fake bold (<14px) | fontconfig synthetic bold for text smaller than 14px. GTK/Pango apps use it; Chromium and Qt ignore it |
| `ui_weight` | Inter weight | static weight built for Inter Regular and Italic, from `400` (stock) to `500` |
| `mono_weight` | JetBrains Mono weight | static weight built for JetBrains Mono Regular and Italic |
| `web_fonts` | Default sans/web font | what `sans-serif`, `system-ui`, Arial and Segoe UI resolve to: `system` or `inter` |
| `vencord_fonts` | Discord font (Vencord) | `on` (default) replaces Discord's `gg sans` with your `sans-serif` and `monospace` in Vesktop/Vencord/Equibop. Restart the client after changing it |
| `chromium_hinting` | Chromium hinting | grid fitting inside Chromium and Electron (`none`, `slight`, `medium`, `full`; default `slight`). `slight` snaps horizontal strokes to whole pixel rows; `none` leaves outlines unsnapped |
| `contrast`, `gamma` | Contrast / Gamma | Skia `--text-contrast` and `--text-gamma` in Chromium and Electron. Higher gamma makes light text on dark backgrounds heavier. Defaults `0.2` and `1.2` match stock Linux Chromium; `0.0` and `1.0` blend like Firefox |
| `chromium_darkening` | Stem darkening | renders every font in Chromium and Electron (web fonts and variable fonts included) with system FreeType (`libfreetype.so.6`) and the chosen darkening curve, matching Firefox/Zen pixel-for-pixel. `match` follows `freetype_darkening`, `freetype`, `lucidglyph` and `strong_small` (FreeType's max 500 at small sizes) pick a curve, `off` is stock Fontations. Pair with `gamma 1.0` and `contrast 0.0` |
| `browser_ui_darkening` | Browser UI darkening | heavier text in a browser's own UI only (tabs, address bar, menus). Web pages and Electron apps keep `chromium_darkening`. `medium` promotes Regular variable UI fonts (like Adwaita Sans) to true `wght=500`, or uses `strong_small` darkening on static UI fonts. Restart the browser after changing it |
| `freetype_darkening` | FreeType stem darkening | FreeType's own darkening for GTK, Qt, terminals and Firefox (`keep`, `off`, `cff`, `all`, `strong`, `strong_small`). `strong` uses [lucidglyph](https://github.com/maximilionus/lucidglyph)'s values; `strong_small` raises small sizes to FreeType's 500 cap. Needs sudo (`!`) and a new login; `keep` leaves `/etc/environment` alone |
| `qt_no_synth_bold` | Qt disable fake bold | sets `QT_NO_SYNTHESIZED_BOLD=1` for Qt versions that draw bold variable fonts too heavy. Same sudo and login rules as above |

When `freetype_darkening` is `all`, `strong` or `strong_small`, or `small_bold` is on, fontlab also turns
hinting and fake bold off for icon fonts, so they don't get too bold, and hides Droid Sans
Fallback, whose Chinese and Japanese letters get too heavy. It finds icon fonts by name
(Font Awesome, Nerd Font symbols, Material Symbols, codicon) and by having no letters
from common scripts. FreeType still darkens CFF icon fonts like Font Awesome, because
it does that even without hinting.

If a setting needs a font you haven't installed, it is greyed out and tells you which one.

## Fonts

The repo has no font files in it. fontlab downloads or builds each one on your computer.

| font | where it comes from |
|---|---|
| Inter | downloaded from github.com/rsms/inter |
| JetBrains Mono | downloaded, then built on top of your installed JetBrains Mono or its Nerd Font version, so the icons still work |
| Google Sans Flex | downloaded from github.com/google/fonts, optional. Kept at its stock weight with no darkening, so it matches the web font Google sometimes sends. Google's pages ask for "Google Sans" by name but don't always load it, so without a local copy the same search titles switch between Inter and Google's font. fontlab points "Google Sans", "Google Sans Text" and "Google Sans Display" at it |

## What it changes

fontlab keeps your choices in `~/.config/fontlab/state.toml`. From that file it writes:

- font files in `~/.local/share/fonts/fontlab`
- fontconfig rules in `~/.config/fontconfig/conf.d/70-fontlab-render.conf` and `71-fontlab-web.conf`
- GNOME's font settings, if your desktop has them
- `/etc/environment`, only if you change `freetype_darkening` or `qt_no_synth_bold`
- a marked block in Vencord's `quickCss.css` (Vesktop, Vencord, Equibop), only for clients you have installed. The rest of the file stays yours
- a marked block in `~/.config/uwsm/env` that loads the Chromium shim into your login session (see below)

It never edits files in `/usr/share`. To hide a system font it replaces, it uses a
fontconfig rule.

Some distros force `sans-serif` to one font. Omarchy does this with Liberation Sans.
fontlab finds that rule and overrides it.

## Chromium and Electron apps

Chromium takes contrast and gamma only as launch flags, and it doesn't pass them on to
the processes that draw web pages. fontlab gets around this with a small library, the
shim, which `install.sh` builds. fontlab adds it to `LD_PRELOAD` for your whole login:
a marked block in `~/.config/uwsm/env`, which uwsm reads at every login, and the running
`systemd --user`. So every Chromium-based app gets your settings however you start it:
from the app launcher, a keybind, a terminal, or as an AppImage. Browsers, Electron apps
(VS Code, Discord, Obsidian, Slack) and Spotify all count.

Every program loads the shim, and every one that isn't Chromium stops using it after
one check. 32-bit programs can't load it and may print a harmless `wrong ELF class`
warning. While contrast, gamma, hinting and fonts are at Chromium's own values, the
shim changes nothing. Flatpak and Snap apps run in a sandbox that fontlab can't reach,
so they keep Chromium's values.

Chromium dropped FreeType in version 139, so `FREETYPE_PROPERTIES` no longer reaches it.
For `chromium_darkening`, the shim loads the system `libfreetype.so.6` inside Chromium
processes and routes `SkFontationsScalerContext` grayscale outline glyphs through real
FreeType (honoring `DARKEN_PARAMS` and `FREETYPE_PROPERTIES` such as
`truetype:interpreter-version=35`), matching Firefox and Zen pixel-for-pixel. Tested on
Brave (Chromium 158) and Electron (`t3code`); unrecognized layouts fall through untouched.

## Uninstall

```
./uninstall.sh
```

This removes everything fontlab wrote but keeps your fonts and presets. Add `--purge`
to delete those as well. `/etc/environment` stays as it is. To reset it first, run
`fontlab set freetype_darkening=off qt_no_synth_bold=off` and then `fontlab apply --system`.

## Credits

The `strong` FreeType values, the icon font rules and the Droid Sans rule follow
[lucidglyph](https://github.com/maximilionus/lucidglyph). Inter is by Rasmus Andersson,
JetBrains Mono is by JetBrains and Google Sans Flex is by Google, all under the SIL Open
Font License.

## License

MIT
