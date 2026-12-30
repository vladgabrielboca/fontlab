# Architecture

`fontlab` reads `~/.config/fontlab/state.toml` and updates every managed output from `fontlab/apply.py`. Running `apply()` twice with the same state makes no changes on the second pass.

## How `apply()` works

```text
~/.config/fontlab/state.toml
        │
        ▼
  state.load() ──▶ Context.detect().effective(state)   (defaults for unavailable choices)
        │
        ├──▶ 1. fonts.install(state)          ──▶ ~/.local/share/fonts/fontlab/<family>/
        │                                         (builds heavier weights from variable fonts, cached in ~/.cache/fontlab/builds/)
        ├──▶ 2. fontconfig.confs(state, sets) ──▶ ~/.config/fontconfig/conf.d/70-fontlab-render.conf
        │                                     ──▶ ~/.config/fontconfig/conf.d/71-fontlab-web.conf
        │       fc-cache (if font files changed; notices Omarchy shell restart then too)
        │
        ├──▶ 3. chromium.apply(state, shim)   ──▶ ~/.config/fontlab/chromium-text.conf
        │                                     ──▶ ~/.config/fontlab/chromium-fonts.conf
        │                                     ──▶ ~/.config/environment.d/90-fontlab.conf
        │                                         (+ ~/.config/uwsm/env when UWSM present, systemd --user LD_PRELOAD)
        │       (without the shim: chromium.remove_all() undoes all of step 3)
        │
        ├──▶ 4. vencord.apply(state)          ──▶ ~/.config/{vesktop,Vencord,equibop}/settings/quickCss.css
        │
        ├──▶ 5. desktop.apply_gsettings()     ──▶ GNOME org.gnome.desktop.interface keys (incl. font-rendering=manual)
        │       desktop.apply_gtk4_settings() ──▶ ~/.config/gtk-4.0/settings.ini (font keys only)
        │
        └──▶ 6. desktop.apply_environment()   ──▶ /etc/environment (only with --system / ! and != "keep")
```

## Settings and availability

- `settings.py` holds every setting (`Setting`: choices, default, `help`, `affects`, `needs`) and the `WEB_FONTS` table.
- `packages.py` says which setting each package feeds (`weight_key`). `availability.needs()` and `packages.unlocking()` derive setting needs from that, so there is no second list.
- `Context.effective(state)` swaps unavailable values for defaults (with a notice). `state.toml` keeps the user's value either way.

## Paths (`fontlab/paths.py`)

Every path `fontlab` reads or writes lives on `paths.P` (`Paths(home)`). Unit tests call `paths.configure(tmp_home)` to redirect all reads and writes into a temp directory.

| Category | Path | Notes |
|---|---|---|
| State | `~/.config/fontlab/state.toml` | Only source of truth. |
| Presets | `~/.config/fontlab/presets/<name>.toml` | Named snapshots (`fontlab preset save/load`). |
| Font sources | `~/.local/share/fontlab/sources/<pkg>/` | Unmodified packages and `manifest.json`; files `0o444` (hard-linked on install). |
| Installed fonts | `~/.local/share/fonts/fontlab/<pkg>/` | Active family folders with `.fontlab-key` marker; swapped atomically via `replace_dir()`. |
| Fontconfig | `~/.config/fontconfig/conf.d/70-fontlab-render.conf` | Grayscale AA (`rgba none`), hinting, mono hinting, `small_bold`, Google Sans aliases, icon-font darkening exclusions, `<rejectfont>` globs. |
| Fontconfig | `~/.config/fontconfig/conf.d/71-fontlab-web.conf` | `sans-serif`/`system-ui`/Arial aliases (`inter`; absent for `system`). |
| Chromium | `~/.config/fontlab/chromium-text.conf` | `CONTRAST=..`, `GAMMA=..`, plus `FREETYPE=1` and `DARKEN_PARAMS=<8 numbers>` when `chromium_darkening` resolves to a curve (`chromium.darkening_curve()`; `match` reads `FREETYPE_PROPERTIES` through `desktop.freetype_properties()`), and `UI_WEIGHT=475|500|550` (plus `UI_VAR_FONT=<path>` when `web_fonts` has a variable source like `InterVariable.ttf`) for `browser_ui_darkening` (read only by a browser's own process, `BROWSER_EXES` without `--type=`); removed when contrast and gamma are at their defaults and both darkenings are off. |
| Chromium | `~/.config/fontlab/chromium-fonts.conf` | Private `FONTCONFIG_FILE` for Chromium apps when `web_fonts != "system"` or `chromium_hinting` differs from `hinting`/`mono_hinting`. Maps the GTK UI font to the chosen web font so CSS `system-ui` follows `web_fonts`. It is `<include>/etc/fonts/fonts.conf</include>` plus those rules, read live, so it never goes stale. |
| Chromium | `~/.config/fontlab/chromium-exclude` | Optional list of executable basenames (e.g. `1password`) or full paths excluded from the shim (managed by `fontlab exclude` and the TUI `Apps` tab; untouched by presets). |
| Runtime | `~/.local/share/fontlab/runtime/fontlab-text-shim.so` | Built and installed by `install.sh` and rebuilt automatically by `apply()` when `chromium/text-shim.c` or `chromium/Makefile` changes (replaced by rename: every process in the session maps it; `.shim-source.sha256` tracks the built source hash). |
| Session env | `~/.config/environment.d/90-fontlab.conf` | Standard systemd user session drop-in adding the shim to `LD_PRELOAD` whenever installed, plus `QML_DISABLE_DISTANCEFIELD=1` and `QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough` when `qml_native_text=on` (also synced to `systemctl --user`, plus a marked block in `~/.config/uwsm/env` when UWSM is present). |
| GTK4 | `~/.config/gtk-4.0/settings.ini` | Updates only the `[Settings]` font rendering keys (`gtk-font-rendering=manual`, grayscale AA, hinting) while preserving themes, icons, dark mode, and other sections. |
| Cache | `~/.cache/fontlab/builds/` | `<family>-i-<key>/`: a face instanced or grafted at a weight. Pruned to the `KEEP_BUILDS = 32` most recent. |
| Cache | `~/.cache/fontlab/shim-cache/` | Per-binary verified Skia RVA cache keyed by ELF `NT_GNU_BUILD_ID` (fallback: `stat` fingerprint), so Chromium/Electron/CEF launches hook Skia in ~30 µs without rescanning `.rodata`/`.text`. |
| Cache | `~/.cache/fontlab/preview/` | Profiles and isolated comparison configs for `fontlab preview`. |
| Cache | `~/.cache/fontlab/update-check.json` | 24h-cached `git ls-remote` result for `origin/master` used by the TUI update notice (`u` / `fontlab update`). |
| System (sudo) | `/etc/environment` | Only `FREETYPE_PROPERTIES` and `QT_NO_SYNTHESIZED_BOLD` lines touched. |

## Font packages and builders

1. `packages.py` downloads stock files into a staging directory, writes `manifest.json`, sets files `0o444`, and swaps the directory into `~/.local/share/fontlab/sources/<id>/`. Nothing is built at install.
   - `<id>/400/` holds the stock static family (omitted for `jbm`, where the system font serves as the 400 base, so `base_files()` finds nothing).
   - `<id>/variable/` holds the variable fonts heavier weights are made from (`Package.VARIABLE`). A face whose variable file is missing is left out of `weight_faces()`, so that family stays at 400.
   - `manifest.json` holds only `version`; `Package.manifest()` returns that string and ignores keys from older layouts (`weights`, `replaces`, `inputs`, `build`).
   - `Package.weight_faces()` names the faces that change with the weight: `WeightFace(base, variable, method, axes)`. Inter: `Inter-Regular`/`Inter-Italic`, method `instance`, `opsz=14`. JetBrains Mono: the installed `JetBrainsMonoNerdFont-Regular`/`-Italic` (or plain JetBrains Mono), method `graft`, found when settings are applied.
   - `Package.replaces()` lists the system files to hide with `<rejectfont>`. It runs `find_fonts()` at every apply (about 1 ms), so a system copy installed after the package is hidden too.
2. `fonts.py` plans a `FontSet` per package in `fonts.families()`: the stock `sources` minus the rebuilt bases, plus the `faces` at the chosen weight (`googlesans` stays stock to match Google's web font). Each built face is cached under `<family>-i-<key>/` keyed on `BUILDER_VERSION`, method, axes, weight, and both input files' fingerprints (inode, size, mtime), so a reinstall or a system update of JetBrains Mono triggers a rebuild on the next apply. `realize()` sends everything missing to one `builders/run.py` call (JSON jobs on stdin, run in a `ProcessPoolExecutor`) through `toolchain.py`, which finds a Python with `fontTools` (system, `uv`, or a venv at `~/.local/share/fontlab/venv`). Results go to `~/.cache/fontlab/builds/` (pruned to `KEEP_BUILDS = 32`). Files that need no build are hard-linked from the sources. A weight change takes about 2.5 s (instancing Regular and Italic is the critical path).
   - `instance`: `weights.instance()` at `wght` plus the fixed axes, then `_take_identity()` copies the stock face's `name`, `usWeightClass`, `fsSelection`, `achVendID` and `macStyle` and drops `STAT`/`avar`, so apps treat it as weight `400`. A hinted variable font without `cvar` only has bytecode for its default master, so other instances lose it.
   - `graft`: the installed file stays the base (Nerd Font icons and patcher tables kept), glyphs the variable font also has get its outlines, and bytecode is stripped.
   - Bump `fonts.BUILDER_VERSION` whenever anything in `builders/` changes its output.
3. `fonts.install()` hard-links files into a staging directory, replaces `~/.local/share/fonts/fontlab/<family>` atomically, and calls `newer_than()` to push mtime past the current whole second so `fc-cache` does not skip back-to-back applies.

## Chromium text shim (`chromium/`)

Chromium only reads `--text-contrast` and `--text-gamma` from command-line flags and drops them when spawning renderer processes.

One route loads `fontlab-text-shim.so`: `LD_PRELOAD` for the whole login, from `~/.config/environment.d/90-fontlab.conf` (plus a marked block in `~/.config/uwsm/env` when UWSM is present, and `systemctl --user set-environment`, all managed by `chromium.apply_session_env()`), written whenever the shim is installed. Every process maps it, and all but Chromium's leave it after one `readlink` and `access()`. A new install or removal needs a new login.

Inside `chromium/text-shim.c`:

- `shim_init()` runs as a constructor, defers libc `dlsym()` off non-Chromium startups via `pthread_atfork()` (so non-Chromium processes exit after a single `readlink` and `access()` with zero `dlsym` calls and hit a zero-stack fast path in `exec*`/`posix_spawn*`), checks whether `/proc/self/exe`'s directory has `icudtl.dat` plus a Chromium/Electron/CEF marker (`resources.pak`, `v8_context_snapshot.bin`, `chrome_100_percent.pak`, or `libcef.so`), skips Electron `ELECTRON_RUN_AS_NODE=1` processes, crashpad/NaCl helpers, non-print utility/broker subprocesses, and any executable matching `~/.config/fontlab/chromium-exclude` (stripping `fontlab-text-shim.so` from `LD_PRELOAD` for helpers/excluded apps so child processes never map the `.so`), reads `FONTLAB_TEXT_CONF` (or `~/.config/fontlab/chromium-text.conf`), sets `FONTCONFIG_FILE` if unset and `~/.config/fontlab/chromium-fonts.conf` exists (remembering it in `fc_env`), and strips `fontlab-text-shim.so` from `LD_PRELOAD`. With `FREETYPE=1` set it keeps itself in `LD_PRELOAD` and runs `patch_skia()`, so every rendering Chromium process (browser, zygote, GPU, renderers) hooks its own Skia. With `UI_WEIGHT` alone, only the browser process (`BROWSER_EXES` without `--type=`) runs `patch_skia()` and children still drop the `.so`.
- Shared folders: an app may keep CEF in a `cef/` folder beside its executable, but `shared_dir()` (mirrored by `chromium.SHARED_DIRS`) ignores that folder in `/usr/lib`, `/usr/bin` and similar, where the distro's `cef` package would make every program there look like a CEF app.
- `patch_skia()` (x86-64): loads `libfreetype.so.6` via `dlopen(RTLD_LAZY | RTLD_LOCAL)` (zero compile-time FreeType dependency, never loaded by non-Chromium processes), checks `~/.cache/fontlab/shim-cache/` keyed by the binary's ELF `NT_GNU_BUILD_ID` (fallback: `stat` fingerprint) — on a hit, verifies `vt[2]`/`vt[3]`, `looks_like_fontations_gen_image()`, and prologues fail-closed and installs trampolines in ~30 µs (touching 3 pages). On a cold miss (first launch after a browser/app update), walks `dl_iterate_phdr()` (main exe, `libcef.so`, `libelectron*`, `libskia.so`) for Skia's `LCD_STOCK` anchor with AVX2/SSE2, runs a top-down AVX2/SSE2 `generateImage` pattern scan with 1–3 hop downward callee verification to `LCD_STOCK` (~5–12 ms; falls back to bottom-up SSE2 caller BFS), auto-detects `fBridgeFontRef`, `fBridgeNormalizedCoords`, and `BridgeNormalizedCoords` layout (`enum` vs `SmallVec`) from `generateMetrics` and its first Rust FFI callee, installs W^X Intel CET/IBT-safe inline trampolines (preserving leading `endbr64` and returning via direct `jmp rel32` from a near page) on `generateMetrics` and `generateImage` before threads spawn, and atomically writes the RVA cache before `main()` spawns zygote/child processes. If startup discovery does not match, it fails closed without patching `.text` at runtime. `init_status()` maps a 104-byte `ShimStatus` struct (`MAP_SHARED`) in `$XDG_RUNTIME_DIR/fontlab/status-*.bin` before seccomp starts so `fontlab doctor` can verify live FreeType vs Skia fallback counts with zero syscalls inside renderers. `fontlab_probe_elf()` shares the same RVA cache and AVX2/SSE2 discovery for `fontlab doctor`. See [Shim Maintenance](shim-maintenance.md) for ABI details and troubleshooting.
- `hook_gen_metrics()` and `hook_gen_image()` intercept grayscale A8 outline glyphs (`extraBits == 1`, `maskFormat == 1`, axis-aligned, `4..128px`, no path effect/mask filter/stroke) using lock-free thread-local FreeType contexts (`ThreadFT` via `pthread_key_t`, lazily initialized inside renderers on first glyph and freed on thread exit): read font bytes zero-copy from `fBridgeFontRef` and normalized variation coords from `fBridgeNormalizedCoords`, cache `FT_Face` per thread in a bounded LRU with an O(1) MRU fast path and 8-byte header/tail hashing, skip redundant `FT_Set_Char_Size` and `FT_Set_Transform` calls per face, render via `FT_Load_Glyph` + `FT_Render_Glyph`, return exact FreeType bounds (and hinted advance at `medium`/`full`), bridge rendered bitmaps to `hook_gen_image` via a per-thread 16-slot ring cache, and apply Skia's `fPreBlend.fG` LUT when non-NULL. In the browser process with `UI_WEIGHT`, Regular variable UI fonts (`Adwaita Sans`) and static `Inter` (routed lazily to `UI_VAR_FONT` when `num_glyphs` and family match) get true optical `wght=450/500/550` via `FT_Get_MM_Var` + `FT_Set_Var_Blend_Coordinates`; other static Regular UI fonts use a lazily created `strong_small` `FT_Library` plus gentle X-only `FT_Outline_EmboldenXY(xstr, 0)`. COLR emoji, bitmaps, and unrecognized layouts pass through untouched to Fontations (Experiment 17).
- Browser process: hooks `__libc_start_main()` and hands `main()` an argv with `--text-contrast`/`--text-gamma` added (before any `--`), for the browser UI. Only for `BROWSER_EXES` (`chrome`, `chromium`, `chromium-browser`, `brave`, `brave-browser`, `vivaldi-bin`, `msedge`, `opera`, `thorium`, `helium`) and only without `--type=`: Electron and CEF apps draw everything in renderers, and some treat unknown arguments as files to open. `/proc/<pid>/cmdline` still shows the original argv; `chrome://version` shows the one Chromium parsed.
- Zygote path: hooks `sendmsg()`, detects `base::Pickle` `"renderer"` fork messages, and splices `--text-contrast=...` and `--text-gamma=...` into the serialized argv.
- No-zygote path: hooks `execve`, `execv`, `execvp`, `execvpe`, `posix_spawn` and `posix_spawnp`, checks for `--type=renderer`, and appends the flags using a stack buffer (no heap allocation after `fork()`).
- `child_env()`: the same hooks drop the shim's own `FONTCONFIG_FILE=` entry from every child's environment (stack copy, up to `MAX_ENV` entries). Renderers get fonts from the browser process over IPC and do not need it, and anything else the app starts (an editor's terminal, `xdg-open`) keeps the desktop fontconfig. A `FONTCONFIG_FILE` the user set is passed on unchanged. With `FREETYPE=1` set, Chromium children load the shim again and set it for themselves. `system()` and `popen()` spawn inside glibc and are not covered.

## Isolated preview (`fontlab/preview.py`)

`compare_setup(state)` writes a separate fontconfig tree, symlinked font directory, isolated GLib GSettings keyfile (`GSETTINGS_BACKEND=keyfile`, `GTK_USE_PORTAL=0`), and `chromium-text.conf` under `~/.cache/fontlab/preview/compare/`. It hides `~/.local/share/fonts/fontlab` with `<rejectfont>` and launches the browser (`chromium.browser()`: the first of `chromium.BROWSERS`, `/usr/bin` first) with `LD_PRELOAD` removed, or pointed at the shim with `FONTLAB_TEXT_CONF` set to the preset's text conf. The live window preloads the shim explicitly, so it also works in a login that started before the shim was installed. Headless benchmarks follow the same isolation pattern (see `.agents/skills/render-benchmark/SKILL.md`).
