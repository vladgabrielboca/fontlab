# fontlab

Linux font rendering manager driven by `~/.config/fontlab/state.toml`. Active code is native **Blood** (`blood/`) plus a C FreeType hook (`chromium/text-shim.c`) for Chromium, Electron, and CEF. Legacy Python (`fontlab/`, `tests/`) remains intact for reference. Text is grayscale only.

## Where to look (read only what your task needs)

- **FreeType broke on a new browser/Electron release:** `.agents/skills/fix-freetype-hook/SKILL.md` + `references/gotchas.md` + [docs/internals/shim-maintenance.md](docs/internals/shim-maintenance.md).
- **Architecture, paths, `apply()`, OS-wide `libpango-1.0.so.0` proxy:** [docs/internals/architecture.md](docs/internals/architecture.md).
- **Rendering rules (Skia `SkMaskGamma`, stem darkening, fontconfig):** [docs/internals/rendering-pipeline.md](docs/internals/rendering-pipeline.md).
- **Pixel benchmarks & ruled-out dead ends:** [docs/research/experiments.md](docs/research/experiments.md) + `.agents/skills/render-benchmark/SKILL.md`.
- **Adding a font package or setting:** `.agents/skills/add-font-package/SKILL.md`.

## Layout

```text
blood/                   Native Blood binary (Makefile, package.blood, c/sys.c, src/*.blood)
chromium/                text-shim.c + Makefile -> fontlab-text-shim.so (preload) & libpango-1.0.so.0 (OS-wide proxy)
install.sh/uninstall.sh  Build + install ~/.local/bin/fontlab, runtime shims, optional --system proxy
fontlab/ & tests/        Legacy Python implementation and unittest suite (kept intact)
```

## Core mechanism (how FreeType works in Chromium)

1. **Inject without wrapping CLI tools:** `/usr/lib/fontlab/libpango-1.0.so.0` (`SONAME=libpango-1.0.so.0`, `DT_NEEDED=<real system libpango-1.0.so.0>`) registered via `/etc/ld.so.conf.d/00-fontlab.conf`. Chromium/Electron/CEF link it ahead of `libc.so.6`; CLI tools never load it (0 ms overhead). Rootless fallback uses session `LD_PRELOAD` (`fontlab-text-shim.so`). Atomic sentinel `fontlab_shim_claimed` prevents double-hooking during transition logins.
2. **Hook at startup (before threads/seccomp):** Warm `shim-cache` (~30 us) or cold AVX2/SSE2 scan from `LCD_STOCK` installs CET/IBT-safe trampolines (preserving `endbr64`, returning via near `jmp rel32`) on `SkFontationsScalerContext::generateMetrics` and `generateImage`. Fails closed if unmatched.
3. **Rasterize zero-copy inside sandbox:** Resolves `libfreetype.so.6` via `dlopen(RTLD_NOLOAD | RTLD_LAZY)` with lazy per-thread `FT_Library` (zero syscalls in seccomp), reads `fBridgeFontRef` and `fBridgeNormalizedCoords` from memory, renders via `FT_Load_Glyph` + `FT_Render_Glyph`, and skips Skia's `fPreBlend.fG` LUT + argv/IPC pickle hooks at `FREETYPE=1`, `gamma=1.0`, `contrast=0.0`.

## Commands

```bash
make -C chromium                            # build fontlab-text-shim.so + libpango-1.0.so.0
make -C blood test && make -C blood         # check, run Blood tests, build blood/fontlab
python3 -m unittest discover -s tests -v    # legacy Python tests
./blood/fontlab doctor                      # verify proxy/shim, hookable apps, live FreeType status
```

## Non-negotiable rules

1. **Never touch live user or system config during tests/research.** Use `paths.for_home(tmp)` (Blood) / `paths.configure(tmp)` (Python). For isolated CLI tests, override `HOME`, `XDG_*`, `GSETTINGS_BACKEND=keyfile`, and unset `DBUS_SESSION_BUS_ADDRESS` and `LD_PRELOAD`.
2. **Never open visible browser windows during tests.** Run `/usr/bin/brave-origin --headless=new` with `--user-data-dir=/tmp/<dir>`, `TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp`, `--remote-debugging-port=<port> about:blank` (never `--screenshot`, which hangs). Test the proxy with `LD_LIBRARY_PATH=$PWD/chromium` and `LD_PRELOAD` unset. Launch with `start_new_session=True`, kill the full process group (`os.killpg`), and confirm no `--headless` processes remain.
3. **Keep `apply()` idempotent and `.so` updates atomic.** Use `write_if_changed()`, atomic `rename` (`mv -f` on mapped `.so` files to avoid `SIGBUS`), and `fonts.newer_than()` (1s `fc-cache` mtime granularity). Running `apply` twice must print `"already applied"`.
4. **Preserve fontconfig and shim invariants.** Never edit `/usr/share` (use `<rejectfont><glob>`). Root-owned files change only on `--system` (`/usr/lib/fontlab/libpango-1.0.so.0`, `/etc/ld.so.conf.d/00-fontlab.conf`, `/etc/environment`). Family aliases use `mode="prepend" binding="strong"`. Keep `exec*`/`posix_spawn` hooks async-signal-safe; never export `FONTCONFIG_FILE` session-wide.
5. **Verify before finishing.** Run `make -C chromium` after C edits, `make -C blood test && make -C blood` after Blood edits, and log pixel benchmarks (including dead ends) in [docs/research/experiments.md](docs/research/experiments.md).
