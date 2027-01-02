# FreeType Hook Gotchas

Found the hard way. Re-check on newer Chromium, FreeType, and glibc releases, but do not remove a safeguard without proving it is no longer needed.

## Injection & ELF proxy

- **Proxy `libpango-1.0.so.0`, not `libfreetype.so.6`.** Every Chromium, Electron, CEF (`libcef.so`), and AppImage binary lists `libpango-1.0.so.0` as a direct `DT_NEEDED` *before* `libc.so.6`, and Pango symbols are unversioned (`VERDEF` absent). `libfreetype.so.6` is pulled transitively *after* `libc.so.6`, so proxying it cannot interpose `__libc_start_main` or `sendmsg`.
- **If `libpango-1.0.so.0` ever breaks:** Both `libpango-1.0.so.0` and `fontlab-text-shim.so` compile from the same `chromium/text-shim.c`. `fontlab uninstall --system && fontlab apply` falls back to `LD_PRELOAD` immediately without losing FreeType routing; or retarget `chromium/Makefile` to another direct unversioned `DT_NEEDED` before `libc.so.6` (such as `libcairo.so.2`).
- **Keep `DT_NEEDED` pointing to `/usr/lib/libpango-1.0.so.0` (the SONAME symlink, not a micro-version).** That way `pacman -Syu` / distro Pango upgrades never break the proxy and no upstream Pango code is copied.
- **Never overwrite a mapped `.so` in place.** Both `fontlab-text-shim.so` and `/usr/lib/fontlab/libpango-1.0.so.0` are mapped into live processes; always write to a temp file and `mv -f` (`rename`), or running apps crash with `SIGBUS`.
- **Keep `SHIM_EXPORT int fontlab_shim_claimed = 0`.** During a transition login (after running `fontlab apply --system` without logging out), a process maps both `LD_PRELOAD` and `/usr/lib/fontlab/libpango-1.0.so.0`. Global symbol interposition resolves both to one address so only the first copy hooks Skia.
- **Ignore `cef/` inside shared system folders.** Arch's `cef` package installs `/usr/lib/cef`; `shared_dir()` must skip `/usr/lib`, `/usr/bin`, etc., or desktop portals and system tools get misidentified as CEF apps.

## Binary discovery & trampolines

- **Preserve `endbr64` (`f3 0f 1e fa`) for Intel CET/IBT.** Patch the 14-byte jump at `fn + 4` when `endbr64` is present, copy `endbr64` into the trampoline for indirect `orig()` calls, and return via a direct 5-byte `jmp rel32` from a near `mmap` page within +/-2 GiB.
- **Never patch `.text` lazily after `main()`.** Multi-threaded `mprotect(RW)` races with active threads and violates seccomp/MDWE. Hook strictly in `shim_init()` before threads spawn; fail closed on mismatch.
- **Accept tail-call boundaries (`p[-5] == 0xe9`).** Electron/VS Code builds can end the function before `generateImage` with a 5-byte `jmp rel32` instead of `int3`/`nop`/`ret`.
- **Support both `BridgeNormalizedCoords` layouts.** Chromium 159+ moved `skrifa::instance::Location` into a 24-byte `SmallVec` at `+0x18` (after `Vec<DesignCoord>`), while older Electron/CEF binaries still use the 32-byte `enum` at `+0x00`. LTO builds may inline `unhinted_advance_width_or_zero` into `generateMetrics`, so `detect_ctx_offsets_into()` scans both inline and the first `%rsi` callee.

## Sandbox, FreeType & rendering

- **Zero syscalls inside the renderer sandbox (`pid=1`).** Resolve `libfreetype.so.6` via `dlopen(RTLD_NOLOAD | RTLD_LAZY)` in `shim_init()` (before seccomp), pre-map `ShimStatus` (`MAP_SHARED`), and create per-thread `FT_Library` lazily on first glyph (`FT_Init_FreeType` and `FT_New_Memory_Face` make zero syscalls). Do not run a throwaway `FT_Init_FreeType`/`FT_Done_FreeType` probe in `shim_init()`.
- **Never call `FT_Set_Var_Blend_Coordinates(face, 0, NULL)`.** FreeType's `tt_set_mm_blend` clears `face->doblend` without zeroing `blend->normalizedcoords`, so the next non-zero call hits FreeType's "unchanged" early exit and renders the default weight (breaking `generateImage` width/height matches). Always pass explicit coords for all `e->naxis` axes, padded with zeros.
- **Do not stack stem darkening on lifted browser UI fonts.** Weight-lifted variable UI fonts (`Adwaita Sans`, `InterVariable.ttf` at `wght=475/500/550`) must open on `lib_nodark` (`no-stem-darkening=1`). Stacking autofitter darkening pushes 14px stems to ~1.73px and blurs gray UI text.
- **Shield icon fonts.** Never darken or hint known icon families or pure-PUA faces (first non-space cmap codepoint in `U+E000..U+F8FF`), or icons bloat and clip.
- **Do not trust `hint == 0` alone for hintless darkening.** Chromium forces `hint == 0` on HiDPI (`scale > 1`) and `text-rendering: geometricPrecision` even when `chromium_hinting=slight`. Only enter `FT_LOAD_NO_HINTING` + `compute_hintless_darken()` when `HINT_NONE=1` is explicitly written by `chromium_conf.blood`.
- **Direct identity LUT (`ft_identity_lut`) requires `FREETYPE=1` + `gamma=1.0` + `contrast=0.0`.** It skips `fPreBlend.fG` (`memcpy` only) and skips `__libc_start_main`/`sendmsg`/`exec*` argv rewriting. Keep `have_extra = 1` whenever `FREETYPE=0` or gamma/contrast differ from `1.0`/`0.0`.
- **Keep `exec*`/`posix_spawn` hooks async-signal-safe.** Chromium statically bundles `fontconfig`, so `FONTCONFIG_FILE` must be set inside Chromium only and stripped from children in `child_env()` using stack buffers (zero `malloc` between `fork()` and `exec*()`). Never export `FONTCONFIG_FILE` session-wide.
