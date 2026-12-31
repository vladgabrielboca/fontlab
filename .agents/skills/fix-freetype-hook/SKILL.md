---
name: fix-freetype-hook
description: Diagnose and fix chromium/text-shim.c when a new Chromium, Electron, CEF, Skia, or skrifa update breaks FreeType glyph rasterization or hook discovery. Use when fontlab doctor shows Skia (Fontations) fallback, hook failed to attach, probe errors (-2..-5), variable font regressions, or after a browser/Electron release breaks stem darkening.
---

# Fix the Chromium FreeType Hook

Restore real `libfreetype.so.6` rendering inside Chromium, Electron, and CEF binaries after an upstream Skia, Fontations (`skrifa`), or compiler change.

## How the route to `libfreetype.so.6` works

Two independent layers live in the same `chromium/text-shim.c`:

1. **Injection layer (getting loaded before `main()`):**
   - **OS-wide proxy (default on `--system`):** `/usr/lib/fontlab/libpango-1.0.so.0` (`DT_NEEDED` → real `/usr/lib/libpango-1.0.so.0`) via `/etc/ld.so.conf.d/00-fontlab.conf`. Zero `LD_PRELOAD`, zero CLI overhead.
   - **Rootless fallback / escape hatch:** `fontlab-text-shim.so` via session `LD_PRELOAD`. If a future Chromium drops `libpango-1.0.so.0` or Pango adds symbol versions, revert immediately with `fontlab uninstall --system && fontlab apply` (restores `LD_PRELOAD` with zero code changes), or retarget the 3-line stub in `chromium/Makefile` to another direct unversioned `DT_NEEDED` library before `libc.so.6` (e.g. `libcairo.so.2`).
2. **Routing layer (Skia Fontations → `libfreetype.so.6`, identical in both binaries):**
   - **Resolve FreeType before seccomp:** `init_freetype()` calls `dlopen("libfreetype.so.6", RTLD_NOLOAD | RTLD_LAZY | RTLD_LOCAL)` (fallback `RTLD_LAZY | RTLD_LOCAL`) and `dlsym`s 17 `FT_*` functions, using stable x86-64 SysV struct offsets (no build-time `freetype2` headers). Per-thread `FT_Library` (`ThreadFT`) initializes lazily on first glyph inside renderers (zero syscalls in seccomp).
   - **Find and hook Skia before threads start:** Locate unique `LCD_STOCK` in `PF_R` → find `SkFontationsScalerContext::generateImage` (1–3 hops) and vtable (`vt[2]` = `generateMetrics`, `vt[3]` = `generateImage`) → auto-detect `fBridgeFontRef` and `fBridgeNormalizedCoords` → install CET/IBT-safe inline trampolines on both.
   - **Why BOTH `generateMetrics` and `generateImage` are hooked:** Skia allocates the glyph mask from `generateMetrics` bounds (hooking `generateImage` alone clips widened stems). `hook_gen_metrics()` calls `orig_gen_metrics()` first to filter grayscale outlines (`extra == 1 && mask_fmt == 1`; COLR/bitmaps pass through), reads font bytes (`fBridgeFontRef`) and variable axes (`fBridgeNormalizedCoords`) zero-copy from memory, renders via `FT_New_Memory_Face` + `FT_Load_Glyph` + `FT_Render_Glyph`, stores the bitmap in a per-thread 16-slot ring cache, returns FreeType's exact bounds with `computeFromPath = 0`, and tags `extraBits = FT_EXTRA_TAG (0x101)`. `hook_gen_image()` sees `0x101` and copies the cached bitmap into Skia's `img_buf` (skipping `fPreBlend.fG` at `gamma=1.0, contrast=0.0`).

## The repair loop

1. Classify the failure (`doctor` + `FONTLAB_SHIM_DEBUG=1`).
2. Locate the shifted symbol, pattern, or struct offset in the binary and upstream source.
3. Read `references/gotchas.md` before changing `chromium/text-shim.c`.
4. Patch cleanly (preserve backward compatibility for older Electron/CEF binaries when layouts diverge).
5. Verify with headless Brave CDP, `ShimStatus` (`skia_fallback == 0`), and all tests.
6. Log any new ABI shift or dead end.

References (read only what the failure needs):

- `docs/internals/shim-maintenance.md`: symptom table, upstream source URLs, ABI offset table, disassembly recipe.
- `references/gotchas.md`: hard-won constraints and why existing mechanisms stay the way they are.
- `docs/internals/rendering-pipeline.md`: Skia `SkMaskGamma`, hinting, and darkening rules.

## 0. Ground rules

1. **Never touch live user or system config** (`~/.config/fontlab/state.toml`, `/usr/lib/fontlab`, `/etc`).
2. **Never open a visible browser window.** Run headless in `/tmp` with `--user-data-dir=/tmp/<dir>`, `TMPDIR=/tmp XDG_RUNTIME_DIR=/tmp`, `start_new_session=True`, and kill the full process group (`os.killpg`).
3. **Fail closed.** Never patch `.text` after `main()` or post-sandbox. If discovery misses, leave Skia untouched.
4. **Keep older Electron/CEF working.** Browsers track Chromium HEAD; Electron and Spotify (`libcef.so`) lag by 5 to 15 milestones. Auto-detect old and new layouts instead of replacing one with the other.

## 1. Classify the failure

Run:

```bash
./blood/fontlab doctor
```

Match the failure to one of four buckets:

| Signal in `doctor` | Bucket | Go to |
|---|---|---|
| App probe `-2`, `-3`, `-4`, `-5` or `FreeType hook failed to attach` | **A. Discovery / prologue** | Step 2A |
| `hooked=1`, `0 FreeType, N fallback` | **B. Struct / ABI shift** | Step 2B |
| Static fonts work, variable fonts or browser UI fail | **C. `BridgeNormalizedCoords` / `UI_WEIGHT`** | Step 2B |
| `FreeType active`, wrong weight / blurry / clipped / double-darkened | **D. Render / LUT / hinting** | `docs/internals/rendering-pipeline.md` |

Reproduce in isolation with `FONTLAB_SHIM_DEBUG=1` and `LD_LIBRARY_PATH=$PWD/chromium` (tests the `libpango-1.0.so.0` proxy with `LD_PRELOAD` unset, or pass `LD_PRELOAD=$PWD/chromium/fontlab-text-shim.so`):

```bash
make -B -C chromium
python3 -c '
import os, subprocess, time, signal, tempfile, shutil, struct
from pathlib import Path

tmp = Path(tempfile.mkdtemp(prefix="fl-fix-", dir="/tmp"))
try:
    conf = tmp / "text.conf"
    conf.write_text("CONTRAST=0.0\nGAMMA=1.0\nFREETYPE=1\nDARKEN_PARAMS=500,400,1000,275,1667,275,2333,0\n")
    html = tmp / "p.html"
    html.write_text("<!doctype html><html><body style=\"font-family:Inter,sans-serif;font-size:14px\">Hello 12345</body></html>")
    st_dir = tmp / "status"; st_dir.mkdir()
    env = {k: v for k, v in os.environ.items() if k not in ("LD_PRELOAD", "LD_LIBRARY_PATH", "FONTLAB_TEXT_CONF")}
    env.update(TMPDIR="/tmp", XDG_RUNTIME_DIR="/tmp", LD_LIBRARY_PATH=os.path.abspath("chromium"),
               FONTLAB_TEXT_CONF=str(conf), FONTLAB_STATUS_DIR=str(st_dir), FONTLAB_SHIM_DEBUG="1")
    p = subprocess.Popen(
        ["/usr/bin/brave-origin", "--headless=new", "--no-first-run", "--no-default-browser-check",
         "--disable-extensions", "--hide-scrollbars", "--force-device-scale-factor=1",
         "--window-size=400,160", f"--user-data-dir={tmp}/prof", "--remote-debugging-port=19399", f"file://{html}"],
        env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
    try:
        time.sleep(2.5)
        for f in sorted(st_dir.glob("status-*.bin")):
            b = f.read_bytes()
            if len(b) == 104:
                ft, fb, ui, pt = struct.unpack("<QQQQ", b[72:104])
                print(f.name, f"hooked={b[12]} ft={ft} fb={fb} ui={ui} pt={pt} bref=+0x{struct.unpack(\"<H\",b[18:20])[0]:x} nc=+0x{struct.unpack(\"<H\",b[20:22])[0]:x} lay={b[15]}+0x{struct.unpack(\"<H\",b[22:24])[0]:x}")
    finally:
        os.killpg(p.pid, signal.SIGTERM)
        _, err = p.communicate(timeout=5)
        for ln in err.decode("utf-8", "replace").splitlines():
            if "fontlab" in ln.lower(): print("LOG:", ln)
finally:
    shutil.rmtree(tmp, ignore_errors=True)
'
```

Clear stale RVA cache when testing discovery fixes (`FONTLAB_NO_SHIM_CACHE=1`).

## 2. Inspect binary + upstream source

Match the browser's Chromium milestone (`brave --version` / `chrome --version`) to Skia's `chrome/m<N>` branch.

### Upstream files to check first

| Layer | File | What shifts |
|---|---|---|
| Skia Fontations scaler | `google/skia` → `src/ports/SkTypeface_fontations.cpp` & `_priv.h` | `fBridgeFontRef`, `fBridgeNormalizedCoords`, `generateMetrics`, `generateImage` |
| Skia Rust FFI | `google/skia` → `src/ports/fontations/src/ffi.rs` | `BridgeFontRef` (`data`, `len`, `ttc_index`), `BridgeNormalizedCoords` |
| Skrifa `Location` | `googlefonts/fontations` → `skrifa/src/instance.rs` | `Location` inline vs heap storage (`enum` vs `SmallVec`) |
| Skia base scaler | `google/skia` → `src/core/SkScalerContext.h` & `.cpp` | vtable slots (`[2]` metrics, `[3]` image), `fRec` (`+8`), `fPathEffect`, `fMaskFilter`, `fPreBlend`, `LCD_STOCK` |
| Skia glyph / metrics | `google/skia` → `src/core/SkGlyph.h` | `fWidth`, `fHeight`, `fMaskFormat`, `fScalerContextBits` (`+0x2a`), `fID` (`+0x2c`), `GlyphMetrics` sret |

### 2A. Discovery / prologue failure

1. Check `skia_object()` if a new app ships Skia in a differently named `.so`.
2. Verify `LCD_STOCK` (`3, 11, 28, 51, 64...`) still exists uniquely in `PF_R` (`pack4xHToMask()`).
3. Disassemble the candidate `generateImage` and `generateMetrics` in the target binary:
   ```bash
   objdump -d --start-address=0x<va> --stop-address=0x<va+0x100> /path/to/binary
   ```
   - If `looks_like_fontations_gen_image()` missed: check the new offset or compare encoding for `SkGlyph::fScalerContextBits == 1` (`PATH`).
   - If `find_enclosing_prologue()` missed: check alignment and preceding bytes (`cc`, `90`, `c3`, or tail-call `e9`).
   - If `safe_prologue_len()` returned 0: add decoding for the new position-independent prologue instruction (keep `endbr64` at `fn[0..3]` intact).
   - If `find_vtable_in_elf_rela()` missed: check `DT_RELA` vs `DT_RELR` (if a distro enables relative reloc packing `DT_RELR`, add a `DT_RELR` vtable reader).

### 2B. Struct / ABI shift

1. Take `gm` VA from `FONTLAB_SHIM_DEBUG=1` (subtract load base from `/proc/<pid>/maps` or `readelf -l`).
2. Disassemble `generateMetrics` (`gm .. gm+0xe0`):
   - First load from `ctx` into `%rdi` before the Rust FFI call → `ctx_bref_off` (`fBridgeFontRef`).
   - Next load from `ctx` into `%rsi` (or inlined) → `ctx_ncoords_off` (`fBridgeNormalizedCoords`).
3. Disassemble that first `call` target (`unhinted_advance_width_or_zero`, `+0x80` bytes):
   - Read how it indexes `(%rdi)` (`BridgeFontRef`) and `(%rsi)` (`BridgeNormalizedCoords`).
4. Check `extract_font_ref()`, `read_norm_coords()`, `ft_render_glyph_tls()`, and `detect_ctx_offsets_into()` against those exact instructions.
5. Bump `SHIM_CACHE_VERSION` in `chromium/text-shim.c` if `ShimCacheEntry` fields change.

## 3. Patch & verify

1. Build both artifacts with 0 warnings:
   ```bash
   make -B -C chromium
   ```
2. Run all unit tests:
   ```bash
   make -C blood test && make -C blood && python3 -m unittest discover -s tests -v
   ```
3. Run headless Brave CDP verification (proxy mode via `LD_LIBRARY_PATH=$PWD/chromium`, `LD_PRELOAD` unset):
   - `ft_glyphs > 0`, `skia_fallback == 0` across static font, variable font (`InterVariable` / `Google Sans Flex`), bold, dark/light surfaces, and color emoji (`chroma` intact).
   - Test with `FONTLAB_NO_SHIM_CACHE=1` (cold scan) AND warm cache hit.
   - Verify **every installed app** in `./blood/fontlab doctor` (with `FONTLAB_NO_SHIM_CACHE=1` once to prove cold probes still pass on older Electron/CEF binaries too).
   - Verify no orphaned `--headless` processes remain (`ps aux | grep headless`).
4. Update `docs/internals/shim-maintenance.md` (ABI table + short worked example) and `references/gotchas.md` if a new trap was discovered.
