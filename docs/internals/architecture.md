# Architecture

`fontlab` reads `~/.config/fontlab/state.toml` and reconciles all managed outputs in `blood/src/apply.blood`. Running `apply` twice with the same state makes no changes.

## `apply()` flow

```text
~/.config/fontlab/state.toml
        │
        ▼
  state.load() ──▶ availability.detect().effective(state)
        │
        ├──▶ (async) gsettings list-recursively (overlaps with font work)
        ├──▶ 1. shim/proxy rebuild if stale (make -C chromium; atomic rename)
        │       + if --system: install /usr/lib/fontlab/libpango-1.0.so.0 + ldconfig
        ├──▶ 2. fonts.install()        ──▶ ~/.local/share/fonts/fontlab/<family>/
        │                                  (pure-Blood TTF instancer/grafter, cached in ~/.cache/fontlab/builds/)
        ├──▶ 3. fontconfig.confs()     ──▶ ~/.config/fontconfig/conf.d/70-fontlab-render.conf
        │                              ──▶ ~/.config/fontconfig/conf.d/71-fontlab-web.conf
        │       fc-cache (only when font files changed)
        ├──▶ 4. chromium_conf.apply()  ──▶ ~/.config/fontlab/chromium-text.conf
        │                              ──▶ ~/.config/fontlab/chromium-fonts.conf
        │                              ──▶ session env (LD_PRELOAD removed when OS-wide proxy is active)
        ├──▶ 5. desktop.apply_gsettings() & apply_gtk4_settings()
        ├──▶ 6. warm ~/.cache/fontlab/shim-cache/ if shim/proxy changed
        └──▶ 7. desktop.apply_environment() ──▶ /etc/environment (only on --system and != "keep")
```

## Managed paths (`blood/src/paths.blood`)

All paths live on `Paths`. Unit tests call `paths.for_home(tmp_home)` to redirect both user and system paths into a temp directory.

| Category | Path | Notes |
|---|---|---|
| State & presets | `~/.config/fontlab/state.toml`, `presets/<name>.toml` | Single source of truth. |
| Font sources | `~/.local/share/fontlab/sources/<pkg>/` | Stock downloads + `manifest.json` (`0o444`, hard-linked on install). |
| Installed fonts | `~/.local/share/fonts/fontlab/<pkg>/` | Active families with `.fontlab-key`; swapped atomically via `replace_dir()`. |
| Fontconfig | `~/.config/fontconfig/conf.d/70-fontlab-render.conf`, `71-fontlab-web.conf` | Grayscale AA (`rgba none`), hinting, icon exclusions, `<rejectfont>` globs, web aliases. |
| Chromium config | `~/.config/fontlab/chromium-text.conf`, `chromium-fonts.conf`, `chromium-exclude` | Runtime settings, private `FONTCONFIG_FILE`, and opt-out list. |
| OS-wide proxy (`--system`) | `/usr/lib/fontlab/libpango-1.0.so.0`, `/etc/ld.so.conf.d/00-fontlab.conf` | Transparent ELF proxy (`DT_NEEDED` -> real system `libpango-1.0.so.0`). Zero `LD_PRELOAD` overhead. |
| User fallback shim | `~/.local/share/fontlab/runtime/fontlab-text-shim.so` | Rootless `LD_PRELOAD` fallback; also staged `libpango-1.0.so.0` and `.shim-source.sha256`. |
| Session env | `~/.config/environment.d/90-fontlab.conf`, `~/.config/uwsm/env` | Adds `LD_PRELOAD` only when OS-wide proxy is absent; sets Qt Quick vars when `qml_native_text=on`. |
| GTK4 | `~/.config/gtk-4.0/settings.ini` | Updates only `[Settings]` font keys (`gtk-font-rendering=manual`, grayscale AA, hinting). |
| Caches | `~/.cache/fontlab/builds/`, `shim-cache/`, `preview/` | Built TTFs (`KEEP_BUILDS=32`), verified Skia RVAs keyed by `NT_GNU_BUILD_ID`, preview profiles. |
| System env (`--system`) | `/etc/environment` | Only `FREETYPE_PROPERTIES` and `QT_NO_SYNTHESIZED_BOLD` lines touched. |

## Pure-Blood TTF builder (`blood/src/ttf.blood`, `fonts.blood`)

- `packages.blood` fetches stock archives (SHA-256 verified) into `~/.local/share/fontlab/sources/<id>/`.
- `fonts.realize()` runs `ttf.blood` builds in parallel via `std.tasks.par_map` with no Python or `fontTools` dependency:
  - `instance` (Inter): evaluates variable outlines (`gvar`/`fvar`/`avar`/`HVAR`) at target `wght` + fixed `opsz=14`, copies stock `name`/`OS/2` identity so apps treat it as weight `400`, drops stale hinting.
  - `graft` (JetBrains Mono): keeps the installed base face (preserving Nerd Font icons), grafts updated glyph outlines from the variable font, strips incompatible bytecode.
- Results cache under `~/.cache/fontlab/builds/<family>-i-<hash>/` keyed on `BUILDER_VERSION`, method, axes, weight, and input fingerprints. `fonts.newer_than()` bumps folder mtime past the current whole second so `fc-cache` sees rapid applies.

## Chromium FreeType hook (`chromium/text-shim.c`)

### Loading modes and transition safety

1. **OS-wide `libpango-1.0.so.0` ELF proxy (recommended, `fontlab apply --system`):**
   - Chromium, Electron, CEF (`libcef.so`), and AppImages all directly link `libpango-1.0.so.0` ahead of `libc.so.6`. CLI tools (`bash`, `git`, `cc`, `python3`) do not. Non-Chromium Pango-linked GUI apps/daemons (e.g. compositor, IME, GTK portals) map the proxy passively and return from `shim_init()` in microseconds without hooking or registering `pthread_atfork`.
   - `/usr/lib/fontlab/libpango-1.0.so.0` has `SONAME=libpango-1.0.so.0` and `DT_NEEDED=<real system libpango-1.0.so.0>` (detected automatically for Arch `/usr/lib`, Fedora/RHEL `/usr/lib64`, Debian/Ubuntu multiarch). `/etc/ld.so.conf.d/00-fontlab.conf` puts it first in `/etc/ld.so.cache`.
   - Survives distro `pango` upgrades (zero copied Pango code), works under SUID `chrome-sandbox` (`AT_SECURE=1`), takes effect immediately after `ldconfig`, and lets `apply` drop session `LD_PRELOAD` completely.
2. **User-space `LD_PRELOAD` fallback (rootless):**
   - Used automatically when `/usr/lib/fontlab/libpango-1.0.so.0` is not installed. Non-Chromium processes exit `shim_init()` after `readlink` + `access`.
3. **Transition safety:** `SHIM_EXPORT int fontlab_shim_claimed = 0;` resolves to one address across both `.so` copies via ELF interposition, so only the first copy claims the process if a login still exports `LD_PRELOAD` after installing the proxy.

### Inside Chromium processes

- **Process filtering:** checks for `icudtl.dat` + (`resources.pak` | `v8_context_snapshot.bin` | `chrome_100_percent.pak` | `libcef.so`), or `cef/icudtl.dat` + `cef/libcef.so` outside `shared_dir()`. Skips `ELECTRON_RUN_AS_NODE=1`, crashpad/NaCl helpers, non-print utility/broker processes, and `~/.config/fontlab/chromium-exclude`.
- **Skia discovery & trampolines (`patch_skia()`):** checks `~/.cache/fontlab/shim-cache/` first (~30 us hit). On miss, scans `dl_iterate_phdr()` for `LCD_STOCK` with AVX2/SSE2, locates `SkFontationsScalerContext::generateImage` and vtable (top-down scan + 1-3 hop callee verification, bottom-up BFS fallback), auto-detects `fBridgeFontRef` and `fBridgeNormalizedCoords` (`enum` vs `SmallVec`), installs W^X CET/IBT-safe inline trampolines (preserving `endbr64`, direct `jmp rel32` return from a near page), and writes the cache before threads/seccomp start.
- **Zero-copy FreeType rasterization:** resolves `libfreetype.so.6` via `dlopen(RTLD_NOLOAD | RTLD_LAZY)` and lazily initializes per-thread `ThreadFT` (`pthread_key_t`) on first glyph. Caches `FT_Face` per thread with an O(1) MRU path and 16-slot glyph bitmap ring cache. Maps a 104-byte `ShimStatus` (`MAP_SHARED`) in `$XDG_RUNTIME_DIR/fontlab/status-*.bin` for lock-free `fontlab doctor` telemetry.
- **Gamma/contrast & fontconfig:** at `FREETYPE=1` + `gamma=1.0, contrast=0.0`, `copy_mask_with_preblend()` skips Skia's `fPreBlend.fG` LUT (`memcpy` only) and disables `__libc_start_main`/`sendmsg`/`exec*` argv rewriting. For other gamma/contrast values, injects `--text-contrast`/`--text-gamma` via `__libc_start_main` (browser UI), `sendmsg` (`base::Pickle` zygote fork), and `exec*`/`posix_spawn`. Sets `FONTCONFIG_FILE` to `chromium-fonts.conf` inside Chromium only and strips it from children via `child_env()`.
- **App discovery & inspection (`blood/c/sys.c`):** `fontlab_discover_apps()` walks app roots in parallel pthreads (`fstatat` on `icudtl.dat` + `d_type` filtering); `fontlab_probe_shim_batch()` probes binaries in parallel via `fontlab_probe_elf()`; `fontlab_pid_maps_shim()` streams `/proc/<pid>/maps` with `memmem` to detect both `fontlab-text-shim.so` and `fontlab/libpango-1.0.so.0`.

## Performance: v1 (Python) vs. v2 (Blood)

| Metric | v1 (Python) | v2 (Blood) |
| --- | ---: | ---: |
| Non-GUI CLI spawn tax (`/usr/bin/true`) | +105 us (`LD_PRELOAD`) | **~0 us** (OS-wide proxy, zero `LD_PRELOAD`) |
| `fontlab status` (median) | ~28 ms | **0.89 ms** |
| Cold 4-face TTF build + `apply` | ~2,500 ms | **~49 ms** |
| Idempotent `apply` (median) | ~125 ms | **5.17 ms** |
| `fontlab doctor` (8 real apps, warm) | ~1,800 ms | **11.57 ms** |
