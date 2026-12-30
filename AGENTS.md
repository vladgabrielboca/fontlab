# fontlab

`fontlab` configures Linux font rendering from a single file (`~/.config/fontlab/state.toml`). It writes fontconfig rules, builds static weighted fonts, updates GNOME `gsettings` and Vencord/Vesktop QuickCSS, optionally edits `/etc/environment`, and injects Skia `--text-contrast`, `--text-gamma`, a private `FONTCONFIG_FILE`, and runtime FreeType (`libfreetype.so.6`) glyph rasterization/stem darkening into Chromium and Electron apps through `chromium/text-shim.c`. Text is grayscale only.

## Docs

Read only what applies to your task:

- [docs/README.md](docs/README.md): documentation index.
- [docs/internals/architecture.md](docs/internals/architecture.md): module layout, `apply()` flow, managed paths (`paths.py`), font package builds, and the Chromium shim.
- [docs/internals/rendering-pipeline.md](docs/internals/rendering-pipeline.md): upstream Chromium, Fontations, Skia (`SkMaskGamma`, `SkTypeface_Fontations`), and FreeType behavior. Read this before proposing new settings or changing defaults.
- [docs/internals/shim-maintenance.md](docs/internals/shim-maintenance.md): diagnosing and fixing `chromium/text-shim.c` after Chromium/Skia/skrifa updates (upstream source map, ABI offset table, disassembly recipe, and live `fontlab doctor` status checks).
- [docs/research/experiments.md](docs/research/experiments.md): pixel benchmarks already run in headless Chromium and Firefox, plus ruled-out ideas and Google Sans notes. Check this before running new benchmarks.

## Repo skills

Task skills live in `.agents/skills/` (also linked at `.claude/skills/`):

- `.agents/skills/render-benchmark/SKILL.md`: run isolated headless Chromium (Fontations) and Firefox (FreeType) pixel comparisons without touching live config, then log results in `docs/research/experiments.md`.
- `.agents/skills/add-font-package/SKILL.md`: checklist for adding or changing a font package or rendering setting across the codebase.

## Repo layout

```text
bin/fontlab                  Entrypoint script (linked to ~/.local/bin/fontlab by install.sh)
install.sh / uninstall.sh    Builds the C shim into ~/.local/share/fontlab/runtime, then runs fontlab apply
fontlab/
  settings.py                Fixed-choice setting registry (SETTINGS, BY_KEY, DEFAULTS)
  state.py                   state.toml and presets/<name>.toml read/write/normalize/validate
  paths.py                   Every input, output, and cache path on paths.P
  availability.py            Context.detect(): gates settings/choices on installed packages and shim
  packages.py                Download stock files and manifests (inter, jbm, googlesans)
  download.py                HTTPS fetch with progress and SHA-256 check
  toolchain.py               Finds a Python with fontTools and runs builders/run.py
  fsutil.py                  write_if_changed, replace_dir, marked-block and link helpers
  fonts.py                   Plans, builds and caches weighted faces, atomically installs into ~/.local/share/fonts/fontlab
  fontconfig.py              Generates 70-fontlab-render.conf and 71-fontlab-web.conf
  chromium.py                Generates chromium-text.conf, chromium-fonts.conf, environment.d/uwsm/systemd LD_PRELOAD, app discovery & ELF probe
  desktop.py                 gsettings, sudo /etc/environment, and Omarchy shell restart notice
  vencord.py                 Marked QuickCSS block for Vesktop/Vencord/Equibop
  apply.py                   Idempotent apply() and uninstall() orchestrator
  preview.py                 Live preview and isolated compare_setup() Chromium window
  update.py                  24h-cached origin/master update check and safe fast-forward pull
  cli.py / tui.py            CLI subcommands and curses TUI
  builders/                  Runs in isolated Python with fontTools (never imports fontlab)
    run.py                   JSON jobs on stdin, run in parallel (weight builds)
    weights.py               Heavier faces from variable fonts: instance or graft (fontTools)
    hinting.py               Drops TrueType hinting that no longer fits rebuilt outlines
chromium/
  text-shim.c                LD_PRELOAD shim (sendmsg zygote pickle + exec*/posix_spawn no-zygote)
  Makefile
tests/test_fontlab.py        Unit tests (stdlib unittest, fake HOME via paths.configure)
```

## Commands

```bash
# Run the test suite (stdlib only, uses a fake HOME)
python3 -m unittest discover -s tests -v

# Rebuild the C shim without sudo
make -C chromium

# Full local install/update (rebuilds the shim, runs fontlab apply)
./install.sh

# Inspect live system state
fontlab status
fontlab fonts
fontlab doctor
```

## Rules

1. **Leave the user's live config untouched during tests and research.**
   - Unit tests call `paths.configure(tmp_home)`.
   - Benchmarks run in temp directories with isolated `FONTCONFIG_FILE`, `FONTLAB_TEXT_CONF`, with `LD_PRELOAD` removed from the environment (the login session preloads the shim, which would read the live `chromium-text.conf`). Do not write to `~/.config/fontlab/state.toml` or fill `~/.cache/fontlab/builds` (`KEEP_BUILDS = 32`).

2. **Never open visible browser windows during tests — always run headless and isolated.**
   - Do **not** launch a GUI browser (`brave`, `brave-origin`, `firefox`, `zen`, or `fontlab preview`) on the user's desktop unless the user explicitly asks to see a live window.
   - Find the installed Chromium binary with `python3 -c 'from fontlab import chromium; print(chromium.browser())'` (on this machine `/usr/bin/brave-origin`; `/usr/bin/chromium` is not installed).
   - Always pass `--headless=new` and an isolated `--user-data-dir=/tmp/<dir>` (without `--user-data-dir`, Brave attaches to the user's live browser and opens tabs on their workspace), and set `TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp` (longer paths crash Chromium with `Socket path too long`).
   - **Never use Brave's `--screenshot` flag** — it hangs on `chrome://brave-origin-startup/`. Instead, launch with `--remote-debugging-port=<port> about:blank` and capture via CDP (`Page.navigate` + `Page.captureScreenshot`, viewport height `>= 120px`), or read stderr (`FONTLAB_SHIM_DEBUG=1`) when you only need shim logs:
     ```bash
     env -u LD_PRELOAD -u FONTLAB_TEXT_CONF TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp \
       /usr/bin/brave-origin --headless=new --no-first-run --no-default-browser-check \
       --disable-extensions --hide-scrollbars --force-device-scale-factor=1 \
       --window-size=640,460 --user-data-dir=/tmp/fontlab-test-profile \
       --remote-debugging-port=9222 about:blank
     ```
     To test the shim, pass `FONTLAB_TEXT_CONF=/tmp/.../chromium-text.conf` and `LD_PRELOAD=~/.local/share/fontlab/runtime/fontlab-text-shim.so` instead of unsetting them.
   - For Firefox/Zen, use `env -u LD_PRELOAD -u FONTLAB_TEXT_CONF MOZ_DISABLE_CONTENT_SANDBOX=1 /opt/zen-browser-bin/zen-bin --headless --no-remote --profile /tmp/fontlab-zen-profile --window-size=640,460 --screenshot=/tmp/out.png file:///tmp/test.html`.
   - **Always clean up the entire browser process group** and delete the temp profile when done: `/usr/bin/brave-origin` is a wrapper script, so `proc.terminate()` alone only kills the wrapper and leaks `/opt/brave-origin-bin/brave` processes in the background. Launch with `start_new_session=True` (or `setsid`) and terminate via `os.killpg(proc.pid, signal.SIGTERM)` (falling back to `SIGKILL` after a short timeout), and verify no orphaned `--headless` processes remain. See `.agents/skills/render-benchmark/SKILL.md` for full fontconfig isolation and pixel metrics.

3. **Keep `state.toml` as the single source of truth and `apply()` idempotent.**
   - Writers use `write_if_changed()` or atomic `replace_dir()`. Running `fontlab apply` twice must report `"already applied"` on the second run.
   - At Chromium's Linux defaults (`contrast=0.2`, `gamma=1.2`, `chromium_darkening=off`, `web_fonts=system`), `fontlab` writes no text conf. It writes `chromium-fonts.conf` only for a real reason: a differing `chromium_hinting` or `system-ui` remapping. `ChromiumDefaultsTest` covers this; the session `LD_PRELOAD` block is still written whenever the shim is installed, and the shim then changes nothing.

4. **Never edit `/usr/share`.**
   - Replaced system fonts are hidden through `<rejectfont><glob>` in `70-fontlab-render.conf`.
   - The only root-owned files `fontlab` touches are the `FREETYPE_PROPERTIES` / `QT_NO_SYNTHESIZED_BOLD` lines in `/etc/environment` (only on explicit `--system` or `!` with sudo, never when set to `"keep"`).

5. **Keep `fontlab/builders/` independent of `fontlab`.**
   - `toolchain.py` invokes `builders/run.py` under whichever Python has `fontTools` (system, `uv`, or `~/.local/share/fontlab/venv`). Never import `fontlab.*` inside `builders/`.

6. **Preserve fontconfig and C shim details.**
   - `fc-cache` has 1-second mtime granularity, so directory swaps must keep `fonts.newer_than()` to avoid skipped cache updates on rapid applies.
   - Chromium ignores weak fontconfig aliases. Every family rewrite in `fontconfig.py` and `chromium.py` uses `mode="prepend" binding="strong"`.
   - `chromium/text-shim.c` must stay async-signal-safe between `fork()` and `exec*()`. `FONTCONFIG_FILE` is set by the shim inside the Chromium process only and dropped from children (`child_env()`); never export it from the session environment, or every program an Electron app starts inherits Chromium's private fontconfig. The shim is the only route into Chromium apps (session `LD_PRELOAD` via `~/.config/environment.d/90-fontlab.conf`, plus `~/.config/uwsm/env` when UWSM is present); it adds the text flags to a browser's own argv in `__libc_start_main` (browsers only, `BROWSER_EXES`) and to renderers via `sendmsg`/`exec*`. Every process in the session maps it, so `install.sh` replaces the file by rename, never in place. Resolve `dlsym()` handles and read config files eagerly in `__attribute__((constructor)) shim_init()`, but call the real functions through `REAL()`, which resolves on first use: constructors of a program's own libraries run before `shim_init()` and may exec or spawn. Non-Chromium processes exit `shim_init()` right after checking for `icudtl.dat` plus a Chromium/Electron/CEF marker (never `dlopen`ing `libfreetype.so.6`), and Chromium strips `fontlab-text-shim.so` from `LD_PRELOAD` so child processes do not inherit it, except when `FREETYPE=1` (or `DARKEN`) is set, where every Chromium process keeps it and hooks Skia in its constructor via a 1–3 hop BFS from `LCD_STOCK` with auto-detected `fBridgeFontRef` offsets (never after `fork()`). `UI_WEIGHT` alone hooks only the browser process (a `BROWSER_EXES` binary without `--type=` in the constructor's `argv`) and still strips the .so for its children. The FreeType hook reads `fBridgeFontRef` and `fBridgeNormalizedCoords` read-only and passes through COLR/bitmap/stroked/unrecognized layouts untouched. `fontlab_probe_elf()` shares the same discovery logic for `fontlab doctor`.
   - `packages.py` marks files in `~/.local/share/fontlab/sources/` as `0o444` because `fonts.py` hard-links them into `~/.local/share/fonts/fontlab/`.

7. **Keep core `fontlab` stdlib-only.**
   - Core code targets Python 3.11+ stdlib (`tomllib`, `curses`, `xml.etree`). `fontTools` is confined to `builders/`.

8. **Run checks after edits.**
   - Run `python3 -m unittest discover -s tests -v` after Python changes, and `make -C chromium` after touching `chromium/text-shim.c`.

9. **Log rendering experiments.**
   - When you benchmark a font or rendering setting, append the outcome (including ruled-out ideas) to [docs/research/experiments.md](docs/research/experiments.md).
