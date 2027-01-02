<div align="center">

# fontlab

**Real FreeType font rendering for Chromium, Electron, and CEF on Linux.**

[What it does](#what-it-does) · [Install](#install) · [Usage](#usage) · [Docs](docs/README.md)

</div>

https://github.com/user-attachments/assets/59691333-a1ef-4047-a2c3-a89f069f7c29

Chromium 139 replaced FreeType with Fontations on Linux. Chrome, Brave, VS Code, Discord, Obsidian, and Spotify now ignore `FREETYPE_PROPERTIES` and draw thinner text than Firefox, GTK, and Qt. `fontlab` routes those apps back through system FreeType and keeps desktop font settings in one config.

![Stock Chromium vs fontlab FreeType rendering in Brave](docs/assets/comparison.png)

*Stock Chromium (Fontations) vs fontlab FreeType stem darkening in Brave, 1x and 4x zoom.*

![fontlab Settings tab](docs/assets/tui-settings.png)

## What it does

- Restores FreeType rendering in Chromium, Electron, and CEF apps, including web fonts and variable fonts. Rendering matches Firefox and Zen.
- System-wide setup (`--system`) is the recommended mode. No `LD_PRELOAD`, no startup cost for CLI tools, and only Chromium, Electron, and CEF apps activate the FreeType hook (other Pango-linked GUI apps map the proxy passively). Rootless `LD_PRELOAD` is a fallback that maps the shim into every process and can fail on some apps.
- Stem darkening for `slight` and `none` hinting, with `lucidglyph`, `freetype`, `strong_small`, and `match` presets.
- Heavier regular variable UI fonts in browser tabs and toolbars, without changing web page text.
- One config for fontconfig, GNOME/GTK4, Qt Quick, static font weights, presets, and `/etc/environment`.
- TUI and CLI, plus `fontlab doctor` to check live FreeType status and `fontlab preview` to compare settings.

`--system` is the only mode that writes root-owned files: `/usr/lib/fontlab/libpango-1.0.so.0`, `/etc/ld.so.conf.d/00-fontlab.conf`, and `/etc/environment`. Text is grayscale only, and `fontlab` never modifies `/usr/share`.

## Requirements

- Linux x86-64 for the Chromium FreeType hook.
- `fontconfig`, `gcc` (or `cc`), `make`, `curl`, `tar`, and `sha256sum`.
- [Blood](https://github.com/anomalyco/blood) compiler only if building from source (prebuilt x86-64 binaries are on [Releases](https://github.com/vladgabrielboca/fontlab/releases)).
- Flatpak and Snap apps use their own runtime libraries and ignore the hook.

## Install

Download the latest `fontlab-v*-linux-x86_64.tar.gz` from [Releases](https://github.com/vladgabrielboca/fontlab/releases), extract it, and run:

```bash
./install.sh --system
```

Or install from a git checkout (downloads the matching release binary automatically if `blood` is not installed, or builds from source if it is):

```bash
git clone https://github.com/vladgabrielboca/fontlab
cd fontlab
./install.sh --system
```

`--system` is the recommended install. It is faster and cheaper than `LD_PRELOAD`: only Chromium-family apps activate the FreeType hook, and CLI tools pay no startup cost. It needs sudo once and no logout or login.

For a rootless install:

```bash
./install.sh
```

This fallback uses `LD_PRELOAD` from `~/.config/environment.d/90-fontlab.conf`. It maps the shim into every process, including apps that should never load it, and it can fail on some apps. Log out and back in once. You can switch to the system-wide proxy later:

```bash
fontlab apply --system
```

To upgrade later, extract the new release archive (or run `git pull`) and re-run `./install.sh --system`.

### Start with Firefox/Zen-like rendering

```bash
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=lucidglyph browser_ui_darkening=medium
fontlab doctor
```

Use `chromium_darkening=strong_small` if 11-14px text still looks thin on a 1x display. Use `chromium_darkening=match` to follow `FREETYPE_PROPERTIES` from `/etc/environment`. Restart apps after changing settings.

## Usage

Run `fontlab` for the TUI (Settings, Fonts, and Apps tabs), or use the CLI:

```bash
fontlab status                     # show current settings
fontlab list                       # list settings and choices
fontlab set gamma=1.0 contrast=0.0 chromium_darkening=strong_small
fontlab apply --system             # install or update the system-wide proxy
fontlab doctor                     # check proxy/preload, apps, and live FreeType status

fontlab exclude add 1password      # opt an app out by name or path
fontlab fonts install inter        # download stock font packages
fontlab preset save freetype-match
fontlab preview --compare freetype-match
```

## Details

Tested on Brave, Chrome, Helium, Discord, Vesktop, Antigravity, T3 Code (Electron AppImage), and Spotify.

For how it works, ABI notes, maintenance steps, and benchmark data, see [docs/](docs/README.md).

## Uninstall

```bash
./uninstall.sh --system            # remove configs, fonts, user shim, and system proxy
./uninstall.sh --system --purge    # also delete downloaded packages, presets, state, and cache
```

`uninstall.sh` does not modify `/etc/environment`. If `freetype_darkening` or `qt_no_synth_bold` is not `keep`, remove the `FREETYPE_PROPERTIES` and `QT_NO_SYNTHESIZED_BOLD` lines yourself.

## Credits & License

The `strong` FreeType darkening parameters, icon font exclusions, and Droid Sans Fallback rule follow [lucidglyph](https://github.com/maximilionus/lucidglyph). Inter (Rasmus Andersson), JetBrains Mono (JetBrains), and Google Sans Flex (Google) are downloaded on demand under the SIL Open Font License. MIT License.
