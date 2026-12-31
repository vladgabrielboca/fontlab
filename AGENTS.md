# fontlab

Linux font rendering manager with a single source of truth (`~/.config/fontlab/state.toml`). The active implementation is native **Blood** (`blood/`) with a C runtime hook (`chromium/text-shim.c`) that routes Chromium, Electron, and CEF grayscale text back through system `libfreetype.so.6`. Legacy Python (`fontlab/`, `tests/`) stays in the repo for reference and fallback. Text is grayscale only.

## Docs (read only what your task needs)

- [docs/internals/architecture.md](docs/internals/architecture.md): `apply()` flow, managed paths, pure-Blood TTF builds, and the OS-wide `libpango-1.0.so.0` proxy vs `LD_PRELOAD`.
- [docs/internals/rendering-pipeline.md](docs/internals/rendering-pipeline.md): how real FreeType works inside Chromium/Fontations, `SkMaskGamma`, stem darkening (`slight` and `none`), and fontconfig rules.
- [docs/internals/shim-maintenance.md](docs/internals/shim-maintenance.md): fixing `chromium/text-shim.c` after Chromium/Skia/skrifa ABI shifts (upstream files, offset table, disassembly recipe).
- [docs/research/experiments.md](docs/research/experiments.md): pixel benchmarks and ruled-out ideas. Check before running new benchmarks.

Skills live in `.agents/skills/` (`render-benchmark`, `add-font-package`).

## Repo layout

```text
blood/
  package.blood              Blood package & FFI symbol allowlist
  Makefile                   Builds native blood/fontlab (--opt=z --lto=full)
  c/sys.c                    C helpers: ELF probe batch, parallel app discovery, /proc/maps scan, async gsettings, term/TTY
  src/
    main.blood / cli.blood / tui.blood    Entrypoint, subcommands, ANSI TUI
    settings.blood / state.blood          Setting registry and state.toml / presets
    paths.blood / availability.blood      All managed paths and dependency gating
    packages.blood / fonts.blood / ttf.blood / ziputil.blood
                                          Package fetch + pure-Blood TTF variable instancer/grafter
    fontconfig.blood / desktop.blood      70/71 fontconfig XML, gsettings, GTK4, /etc/environment
    chromium_conf.blood                   chromium-text.conf, chromium-fonts.conf, OS-wide libpango proxy & LD_PRELOAD session env
    chromium_inspect.blood                App discovery, ELF probe, live status-*.bin & /proc/<pid>/maps
    apply.blood / preview.blood / update.blood
chromium/
  text-shim.c                Skia Fontations -> libfreetype.so.6 hook (builds both libpango-1.0.so.0 proxy and fontlab-text-shim.so)
  Makefile
install.sh / uninstall.sh    Builds blood/fontlab + C shims, links ~/.local/bin/fontlab, runs apply
fontlab/ & tests/            Legacy Python implementation and unittest suite (kept intact)
```

## How FreeType actually works in Chromium

Chromium 139+ dropped FreeType on Linux and statically compiles Skia + Rust Fontations (`skrifa`) into each browser/Electron/`libcef.so` binary. Getting real FreeType back takes four pieces in `chromium/text-shim.c`:

1. **Injection without wrapping CLI apps:** Built as a transparent ELF proxy `/usr/lib/fontlab/libpango-1.0.so.0` (`SONAME=libpango-1.0.so.0`, `DT_NEEDED=<real system libpango-1.0.so.0>`) registered via `/etc/ld.so.conf.d/00-fontlab.conf`. Every Chromium/Electron/CEF binary directly links `libpango-1.0.so.0` before `libc.so.6`, while CLI tools never load it (0 ms overhead). Rootless fallback uses session `LD_PRELOAD` (`fontlab-text-shim.so`). An exported atomic sentinel `fontlab_shim_claimed` prevents double-hooking during transition logins.
2. **Startup hook (before threads/seccomp):** On a warm cache hit (`~/.cache/fontlab/shim-cache/`, keyed by ELF `NT_GNU_BUILD_ID`), verifies RVAs and installs CET/IBT-safe inline trampolines (preserving `endbr64`, returning via near `jmp rel32`) on `SkFontationsScalerContext::generateMetrics` and `generateImage` in ~30 us. On a cold miss, scans `dl_iterate_phdr()` for Skia's `LCD_STOCK` table, runs top-down AVX2/SSE2 scan + 1-3 hop verification, auto-detects `fBridgeFontRef` and `fBridgeNormalizedCoords` offsets, and writes the cache. Fails closed without touching `.text` if unmatched.
3. **Sandbox-safe zero-copy rasterization:** Resolves `libfreetype.so.6` via `dlopen(RTLD_NOLOAD | RTLD_LAZY)` (lazy per-thread `FT_Library` created on first glyph, zero syscalls inside seccomp). Reads font bytes from `fBridgeFontRef` and variation coords from `fBridgeNormalizedCoords`, renders with `FT_Load_Glyph` + `FT_Render_Glyph`, bridges bitmaps through a per-thread 16-slot ring cache, and returns exact FreeType bounds. COLR emoji, bitmaps, strokes, and rotations pass through untouched.
4. **Gamma/contrast fast path:** With `FREETYPE=1` and `gamma=1.0, contrast=0.0`, `copy_mask_with_preblend()` skips Skia's `fPreBlend.fG` LUT (`memcpy` only) and skips `__libc_start_main`/`sendmsg`/`exec*` argv rewriting altogether. Non-default gamma/contrast still injects `--text-contrast`/`--text-gamma` via `__libc_start_main` (browser UI), `sendmsg` (`base::Pickle` zygote fork), and `exec*`/`posix_spawn`.

## Commands

```bash
make -C chromium                            # build fontlab-text-shim.so + libpango-1.0.so.0
make -C blood test                          # check + run Blood unit tests
make -C blood                               # build native blood/fontlab binary
python3 -m unittest discover -s tests -v    # legacy Python test suite
./blood/fontlab doctor                      # check proxy/shim, hookable apps, live FreeType status
```

## Rules

1. **Never touch live user or system config during tests/research.**
   - Blood tests use `paths.for_home(tmp)`; Python tests use `paths.configure(tmp)`.
   - Never run `apply` against real `$HOME` or `/etc` during tests. For isolated CLI tests, override `HOME`, `XDG_*`, `GSETTINGS_BACKEND=keyfile`, and unset `DBUS_SESSION_BUS_ADDRESS` and `LD_PRELOAD`.

2. **Never open visible browser windows during tests.**
   - Use `/usr/bin/brave-origin --headless=new` with `--user-data-dir=/tmp/<dir>`, `TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp`, and `--remote-debugging-port=<port> about:blank` (Brave's `--screenshot` hangs on startup; capture via CDP with viewport height >= 120px).
   - To test the proxy without installing it system-wide, pass `LD_LIBRARY_PATH=$PWD/chromium` with `LD_PRELOAD` unset and `FONTLAB_TEXT_CONF=/tmp/.../text.conf`.
   - Launch with `start_new_session=True` and kill the entire process group (`os.killpg(..., SIGTERM)` -> `SIGKILL`), because `/usr/bin/brave-origin` is a wrapper script. Verify no `--headless` processes remain.

3. **Keep `apply()` idempotent and `state.toml` authoritative.**
   - Use `write_if_changed()` and atomic directory/file renames. Running `apply` twice must report `"already applied"`.
   - Any mapped `.so` (`fontlab-text-shim.so`, `/usr/lib/fontlab/libpango-1.0.so.0`) must be replaced by rename (`mv -f`), never overwritten in place, or running apps crash with `SIGBUS`.
   - `fc-cache` has 1-second mtime granularity: keep `fonts.newer_than()` on font directory swaps.

4. **Preserve fontconfig and shim invariants.**
   - Never edit `/usr/share` (hide replaced system fonts via `<rejectfont><glob>`). Root-owned files touched only on `--system`: `/usr/lib/fontlab/libpango-1.0.so.0`, `/etc/ld.so.conf.d/00-fontlab.conf`, and `/etc/environment`.
   - Chromium ignores weak fontconfig aliases: every family rewrite uses `mode="prepend" binding="strong"`.
   - `chromium/text-shim.c` must stay async-signal-safe between `fork()` and `exec*()`. `FONTCONFIG_FILE` is set inside Chromium only and stripped from children by `child_env()`. Never export `FONTCONFIG_FILE` session-wide.

5. **Run checks after edits and log benchmarks.**
   - Run `make -C chromium` after C changes and `make -C blood test && make -C blood` after Blood changes.
   - Append pixel benchmark outcomes (including dead ends) to [docs/research/experiments.md](docs/research/experiments.md).
