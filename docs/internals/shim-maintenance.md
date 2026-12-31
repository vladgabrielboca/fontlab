# Chromium FreeType Shim Maintenance Guide

`chromium/text-shim.c` routes Skia's `SkFontationsScalerContext` grayscale outline glyphs to the system `libfreetype.so.6`. Because Rust/C++ internal structs in Skia and `skrifa` do not have a stable ABI, a major Chromium, Electron, or CEF update can shift a field offset or struct layout. When that happens, the shim fails closed and apps silently fall back to stock Skia/Fontations (thinner text, no crash).

This guide is a step-by-step playbook for diagnosing and fixing a breakage after a browser or Electron update.

## 1. Check whether FreeType or Skia is active

Run:

```bash
fontlab doctor
```

Look at the two Chromium sections:

- **Chromium/Electron/CEF apps (`N/M hookable`)**: static ELF probe (`fontlab_probe_elf()`) on installed binaries. Checks `LCD_STOCK`, unique RIP-relative `LEA`, 1–3 hop BFS to `SkFontationsScalerContext::generateImage`, and patchable prologue.
- **Running Chromium/Electron/CEF apps**: live runtime telemetry read from `$XDG_RUNTIME_DIR/fontlab/status-*.bin` (`ShimStatus` mapped `MAP_SHARED` in `shim_init()`, updated atomically with zero syscalls inside the renderer sandbox).
  - `FreeType active — UI: ..., pages: ... [smallvec+0x18] [os-proxy]` → working via the OS-wide `libpango-1.0.so.0` proxy (omit `[os-proxy]` for `LD_PRELOAD` fallback).
  - `Skia (Fontations) fallback — 0 FreeType, N fallback glyphs (ABI mismatch?)` → hook attached, but `ft_render_glyph_tls()` failed on every glyph (usually a struct layout shift in `BridgeFontRef`, `BridgeNormalizedCoords`, `SkScalerContextRec`, or `SkGlyph`).
  - `Skia (Fontations) — FreeType hook failed to attach` → startup discovery failed (`LCD_STOCK`, BFS, or `detect_ctx_offsets()`).
  - `older shim mapped — restart app` → `./install.sh` or `fontlab apply --system` replaced the `.so` on disk while the app was running.

## 2. Reproduce in headless Chromium with debug logs

Never launch a visible browser window or touch `~/.config/fontlab/state.toml`. Run headless with `FONTLAB_SHIM_DEBUG=1` and an isolated `--user-data-dir` (always kill the whole process group when done):

```bash
python3 -c '
import os, subprocess, time, signal, tempfile, shutil, json, urllib.request, base64, socket, struct
from pathlib import Path
from fontlab import chromium

tmp = Path(tempfile.mkdtemp(prefix="fl-dbg-", dir="/tmp"))
conf = tmp / "text.conf"
conf.write_text("CONTRAST=0.0\nGAMMA=1.0\nFREETYPE=1\nDARKEN_PARAMS=500,400,1000,275,1667,275,2333,0\n")
html = tmp / "p.html"
html.write_text("<!doctype html><html><body style=\"font-family:Inter;font-size:14px\">Hello 12345</body></html>")

env = os.environ.copy()
env.pop("LD_PRELOAD", None)
env.update(TMPDIR="/tmp", XDG_RUNTIME_DIR="/tmp", FONTLAB_SHIM_DEBUG="1",
           LD_PRELOAD=os.path.abspath("chromium/fontlab-text-shim.so"),
           FONTLAB_TEXT_CONF=str(conf), FONTLAB_STATUS_DIR=str(tmp / "status"))
p = subprocess.Popen(
    [chromium.browser(), "--headless=new", "--no-first-run", "--no-default-browser-check",
     "--disable-extensions", "--hide-scrollbars", "--force-device-scale-factor=1",
     "--window-size=400,160", f"--user-data-dir={tmp}/prof",
     "--remote-debugging-port=19399", "about:blank"],
    env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)
try:
    time.sleep(2.5)
    for st in chromium.read_status_files(status_dir=tmp / "status"):
        print("STATUS:", st)
finally:
    os.killpg(p.pid, signal.SIGTERM)
    _, err = p.communicate(timeout=5)
    for line in err.decode("utf-8", "replace").splitlines():
        if "fontlab" in line.lower():
            print("LOG:", line)
    shutil.rmtree(tmp, ignore_errors=True)
'
```

## 3. Symptom → Cause → Where to look

| Symptom in `doctor` or `FONTLAB_SHIM_DEBUG=1` | Likely cause | Function in `chromium/text-shim.c` |
|---|---|---|
| `skip: no unique LCD table found` | Binary name not in `skia_object()`, or Skia changed `LCD_STOCK` | `skia_object()`, `LCD_STOCK`, `scan_object()` |
| `skip: LCD LEA enclosing functions=0` (or `>1`) | Compiler changed LEA encoding or prologue pattern | `install_skia_hooks()`, `find_enclosing_prologue()` |
| `SkFontationsScalerContext::generateImage not matched at startup` | `SkGlyph::fScalerContextBits` offset (`+0x2a`) or compare instruction changed, or >3 inlining hops (fails closed; never patches `.text` post-startup) | `looks_like_fontations_gen_image()`, `scan_gen_img_topdown()`, BFS loop in `install_skia_hooks()` |
| `hooked ...` missing and `fallback` missing | `detect_ctx_offsets()` failed to find `fBridgeFontRef` in `generateMetrics`, or `safe_prologue_len()` rejected a new instruction | `detect_ctx_offsets()`, `safe_prologue_len()`, `hook_fontations_vtable()` |
| `hooked ...` prints, `skia_fallback > 0`, `ft_glyphs == 0` | `extract_font_ref()` (`BridgeFontRef` layout) or `read_norm_coords()` (`BridgeNormalizedCoords` layout) or `SkScalerContextRec` / `SkGlyph` offset shifted | `extract_font_ref()`, `read_norm_coords()`, `ft_render_glyph_locked()` |
| Static fonts work, variable fonts (e.g. `Google Sans Flex`, `InterVariable`) fall back | `BridgeNormalizedCoords` / `skrifa::instance::Location` layout changed | `detect_ctx_offsets()`, `read_norm_coords()`, `apply_var_coords_locked()` |
| Web pages work, browser UI (`browser_ui_darkening`) has no effect | Browser binary name not in `BROWSER_EXES`, or `UI_VAR_FONT` mismatch (`num_glyphs`/probes), or variable UI font failed `read_norm_coords()` | `BROWSER_EXES`, `load_ui_var_font()`, `get_face_locked()`, `apply_var_coords_locked()` |

## 4. Upstream source files to check

When a struct or function changes in a new Chromium/Skia release, check these exact upstream files (match the Chromium milestone in `brave://version` or `chrome://version` to Skia's `chrome/m<N>` branch):

| Component | Repository & file | What to inspect |
|---|---|---|
| Skia Fontations scaler | `google/skia` → `src/ports/SkTypeface_fontations.cpp` and `src/ports/SkTypeface_fontations_priv.h` | `SkFontationsScalerContext` fields (`fBridgeFontRef`, `fBridgeNormalizedCoords`), `generateMetrics()`, `generateImage()` |
| Skia Rust FFI structs | `google/skia` → `src/ports/fontations/src/ffi.rs` | `BridgeFontRef` (`data`, `len`, `ttc_index`), `BridgeNormalizedCoords`, `unhinted_advance_width_or_zero()` |
| Skrifa `Location` | `googlefonts/fontations` → `skrifa/src/instance.rs` | `Location` internal storage (enum vs `SmallVec`, inline cap, heap ptr/len) |
| Skia scaler base & rec | `google/skia` → `src/core/SkScalerContext.h` and `src/core/SkScalerContext.cpp` | `SkScalerContext` vtable order (`generateMetrics` = slot 2, `generateImage` = slot 3), `fRec` (`ctx + 8`), `fPathEffect` (`ctx + 0x48`), `fMaskFilter` (`ctx + 0x50`), `fPreBlend` (`ctx + 0x68`), `pack4xHToMask()` (`LCD_STOCK`) |
| Skia glyph & metrics | `google/skia` → `src/core/SkGlyph.h` | `SkGlyph` offsets (`fWidth`, `fHeight`, `fMaskFormat`, `fScalerContextBits`, `fID`), `SkScalerContext::GlyphMetrics` sret layout |
| Skia gamma/contrast | `google/skia` → `src/core/SkMaskGamma.cpp`, `chromium/chromium` → `skia/BUILD.gn` | `SK_GAMMA_EXPONENT`, `SK_GAMMA_CONTRAST`, `--text-contrast` / `--text-gamma` |

Direct links:

- Skia `SkTypeface_fontations.cpp`: https://github.com/google/skia/blob/main/src/ports/SkTypeface_fontations.cpp
- Skia `ffi.rs`: https://github.com/google/skia/blob/main/src/ports/fontations/src/ffi.rs
- Skrifa `instance.rs`: https://github.com/googlefonts/fontations/blob/main/skrifa/src/instance.rs
- Skia `SkScalerContext.h`: https://github.com/google/skia/blob/main/src/core/SkScalerContext.h
- Skia `SkGlyph.h`: https://github.com/google/skia/blob/main/src/core/SkGlyph.h

## 5. ABI assumptions in `chromium/text-shim.c`

| Target | Auto-detected or hardcoded | Current value / rule |
|---|---|---|
| `SkFontationsScalerContext::generateImage` | Auto-detected | 1–3 hop caller BFS from `LCD_STOCK` LEA, matched by `looks_like_fontations_gen_image()` (`0x2a(%rsi)` compared to `1`) |
| `SkFontationsScalerContext` vtable | Auto-detected | `vt[2]` = `generateMetrics`, `vt[3]` = `generateImage`, `vt[0..6]` all in `.text` |
| `ctx->fBridgeFontRef` (`ctx_bref_off`) | Auto-detected | First `mov disp32(%rsi/%r14), %rdi` in `generateMetrics` (`0x70..0x180`, 8-byte aligned; typically `+0xb8`) |
| `ctx->fBridgeNormalizedCoords` (`ctx_ncoords_off`) | Auto-detected | Smallest `mov disp32(%base), %dst` in the 900-byte scan within `+32` of `bref` (typically `+0xc0`) |
| `BridgeNormalizedCoords` layout (`ctx_nc_layout`, `ctx_nc_base`) | Auto-detected | Scans 900 bytes of `generateMetrics` for loads in `(bref, bref+32]`; checks inline (LTO) code right after the load and, when the pointer loads into `%rsi`, the first valid callee (`unhinted_advance_width_or_zero`) for `mov disp8(%reg), %r64; ...; cmp $9, %r64` → `NC_LAYOUT_SMALLVEC` at `disp8 - 0x10`; else `NC_LAYOUT_ENUM_V1` at `+0x0` |
| `BridgeFontRef` fields | Hardcoded | `data` at `+0`, `len` at `+8`, `ttc_index` (`u32`) at `+32` (`extract_font_ref()`) |
| `SkScalerContext` base fields | Hardcoded | `fRec` at `ctx + 8` (`textSize` +4, `preScaleX` +8, `preSkewX` +12, `post2x2` +16..+28, `frameWidth` +32, `maskFormat` +52, `flags` +54); `fPathEffect` at `ctx + 0x48`; `fMaskFilter` at `ctx + 0x50`; `fPreBlend.fG` at `ctx + 0x68` |
| `SkGlyph` fields | Hardcoded | `fWidth` at `+0`, `fHeight` at `+2`, `fMaskFormat` at `+0x28`, `fScalerContextBits` at `+0x2a`, `fID` (`SkPackedGlyphID`) at `+0x2c` |
| `GlyphMetrics` (sret of `generateMetrics`) | Hardcoded | `advance.x` at `+0x00`, `bounds` (`float[4]`) at `+0x08`, `maskFormat` at `+0x18`, `extraBits` at `+0x1a`, `computeFromPath` at `+0x1d` |
| `libfreetype.so.6` structs | Hardcoded | Stable x86-64 SysV ABI offsets (`FT_FACE_*`, `FT_SLOT_*`, `FT_BM_*`, `FT_MM_*`, `FT_AXIS_*`) |

## 6. Quick disassembly recipe (find new offsets in 30 seconds)

When `FONTLAB_SHIM_DEBUG=1` prints `hooked pid=... vt=... gm=0x... gi=0x...`, or when inspecting a binary on disk with `objdump`:

1. **Locate `generateImage` on disk** (pattern `0f b7 46 2a 66 83 f8 01` in the largest `PF_X` segment), or use `gm`/`gi` from `FONTLAB_SHIM_DEBUG=1` minus the binary's load base.
2. **Disassemble `generateMetrics` (`gm`)**:
   ```bash
   objdump -d --start-address=0x<gm_va> --stop-address=0x<gm_va+0xe0> /opt/brave-origin-bin/brave
   ```
   Look for the two loads before the first `call` (which is `unhinted_advance_width_or_zero(fBridgeFontRef, fBridgeNormalizedCoords, ...)`):
   - `mov 0xb8(%r14), %rdi` → `fBridgeFontRef` offset
   - `mov 0xc0(%r14), %rsi` → `fBridgeNormalizedCoords` offset
3. **Disassemble that first `call` target (`unhinted_advance_width_or_zero`)**:
   ```bash
   objdump -d --start-address=0x<callee_va> --stop-address=0x<callee_va+0x80> /opt/brave-origin-bin/brave
   ```
   Read how it decodes `(%rdi)` (`BridgeFontRef`) and `(%rsi)` (`BridgeNormalizedCoords`).

## 7. Worked example: Chromium 158 → 159 (`BridgeNormalizedCoords` shift)

- **Symptom:** After Brave updated to Chromium 159, `browser_ui_darkening` and variable web fonts (`Google Sans Flex`) stopped darkening, while static fonts still worked. `fontlab doctor` would now report `Skia (Fontations) fallback` on variable fonts.
- **Root cause:** In Skia for Chromium 159, `BridgeNormalizedCoords` changed from a 32-byte `skrifa::instance::Location` enum at `+0x00` to a 48-byte struct with `Vec<DesignCoord>` at `+0x00..+0x18` and a 24-byte `SmallVec`-style `Location` at `+0x18..+0x30`:
  ```asm
  mov    0x28(%rsi), %rbx      ; SmallVec capacity (inline if < 9, heap if >= 9)
  cmp    $0x9, %rbx
  jae    heap_branch
  add    $0x18, %r15           ; inline data at nc + 0x18 (len = cap = %rbx)
  jmp    done
  heap_branch:
  mov    0x20(%r15), %rbx      ; heap len at nc + 0x20
  mov    0x18(%r15), %r15      ; heap ptr at nc + 0x18
  ```
  For static fonts, the empty `Vec` at `+0x00` held `{cap=0, ptr=0x4, len=0}`, which the old enum decoder misread as `tag=0, len=4`, tripping `n > e->naxis` (`4 > 2`) on `InterVariable.ttf`.
- **Fix:** `detect_ctx_offsets()` scans a 900-byte window of `generateMetrics` for candidate `fBridgeNormalizedCoords` loads (smallest offset in `(bref, bref + 32]`), then checks for `mov disp8(%reg), %r64; ...; cmp $9, %r64` inline after the load (LTO builds that inline `unhinted_advance_width_or_zero`) or in its first valid `%rsi` callee (non-LTO builds). A match sets `ctx_nc_layout = NC_LAYOUT_SMALLVEC`, `ctx_nc_base = disp8 - 0x10`, keeping `NC_LAYOUT_ENUM_V1` for older Electron/CEF binaries (like Vesktop).

## 8. Verification checklist after patching `chromium/text-shim.c`

1. `make -B -C chromium` — builds both `fontlab-text-shim.so` and `libpango-1.0.so.0` with 0 warnings.
2. `make -C blood test && make -C blood` (and `python3 -m unittest discover -s tests -v`) — all tests pass.
3. Verify web pages (static + variable + `@font-face`) in headless Chromium via CDP using `LD_LIBRARY_PATH=$PWD/chromium` (with `LD_PRELOAD` unset) to test the `libpango-1.0.so.0` proxy, confirming pixel ink increases vs stock and `ShimStatus` reports `ft_glyphs > 0`, `skia_fallback == 0`.
4. Verify browser UI (`browser_ui_darkening`) in headless `sway` + `grim` (confirming omnibox/toolbar ink increases with `0` diff on page content).
5. Run `./install.sh --system` (or `./install.sh`), restart the browser, and run `fontlab doctor` to confirm `FreeType active` with `0` fallback.
