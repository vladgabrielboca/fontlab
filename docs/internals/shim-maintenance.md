# Chromium FreeType Shim Maintenance

Reference table for `chromium/text-shim.c`. For the full step-by-step repair loop and gotchas, follow `.agents/skills/fix-freetype-hook/SKILL.md`.

## Symptom → Cause → Function

| Symptom (`doctor` or `FONTLAB_SHIM_DEBUG=1`) | Likely cause | Where to look in `chromium/text-shim.c` |
|---|---|---|
| `skip: no unique LCD table found` | Binary name not in `skia_object()`, or Skia changed `LCD_STOCK` | `skia_object()`, `LCD_STOCK`, `scan_object()` |
| `LCD LEA enclosing functions != 1` | Compiler changed LEA encoding or prologue pattern | `scan_lea_lcd()`, `find_enclosing_prologue()` |
| `generateImage not matched at startup` | `SkGlyph::fScalerContextBits` (`+0x2a`) or compare changed, or >3 hops | `looks_like_fontations_gen_image()`, `scan_gen_img_topdown()`, `scan_gen_img_bottomup()` |
| `hooked` missing (no error) | `detect_ctx_offsets_into()` missed `fBridgeFontRef`, or `safe_prologue_len()` rejected an instruction | `detect_ctx_offsets_into()`, `safe_prologue_len()`, `hook_fontations_vtable()` |
| `hooked=1`, `ft_glyphs=0`, `skia_fallback > 0` | `BridgeFontRef`, `BridgeNormalizedCoords`, `SkScalerContextRec`, or `SkGlyph` shifted | `extract_font_ref()`, `read_norm_coords()`, `ft_render_glyph_tls()` |
| Static fonts work; variable fonts fall back | `BridgeNormalizedCoords` / `skrifa::instance::Location` changed | `scan_smallvec_access()`, `detect_ctx_offsets_into()`, `read_norm_coords()` |
| Pages work; `browser_ui_darkening` no-op | Browser not in `BROWSER_EXES`, `UI_VAR_FONT` mismatch, or var coords failed | `BROWSER_EXES`, `ensure_ui_var_font()`, `get_face_tls()`, `apply_var_coords_locked()` |

## Upstream source map

Match the browser's Chromium milestone (`brave --version` / `chrome --version`) to Skia's `chrome/m<N>` branch:

- **Skia Fontations scaler:** [`google/skia` `src/ports/SkTypeface_fontations.cpp`](https://github.com/google/skia/blob/main/src/ports/SkTypeface_fontations.cpp) (`fBridgeFontRef`, `fBridgeNormalizedCoords`, `generateMetrics`, `generateImage`)
- **Skia Rust FFI structs:** [`google/skia` `src/ports/fontations/src/ffi.rs`](https://github.com/google/skia/blob/main/src/ports/fontations/src/ffi.rs) (`BridgeFontRef`, `BridgeNormalizedCoords`, `unhinted_advance_width_or_zero`)
- **Skrifa `Location`:** [`googlefonts/fontations` `skrifa/src/instance.rs`](https://github.com/googlefonts/fontations/blob/main/skrifa/src/instance.rs)
- **Skia base scaler & rec:** [`google/skia` `src/core/SkScalerContext.h`](https://github.com/google/skia/blob/main/src/core/SkScalerContext.h) (vtable slots, `fRec`, `fPathEffect`, `fMaskFilter`, `fPreBlend`, `LCD_STOCK`)
- **Skia glyph & sret metrics:** [`google/skia` `src/core/SkGlyph.h`](https://github.com/google/skia/blob/main/src/core/SkGlyph.h)

## ABI assumptions

| Target | Mode | Current rule / offsets |
|---|---|---|
| `generateImage` | Auto | Top-down AVX2/SSE2 scan for `0x2a(%rsi)` vs `1` + 1-3 hop downward callee check to `LCD_STOCK` (bottom-up BFS fallback) |
| Fontations vtable | Auto | `vt[2]` = `generateMetrics`, `vt[3]` = `generateImage`, `vt[0..6]` in `.text` (and `DT_RELA` `R_X86_64_RELATIVE` on disk for cache warming) |
| `ctx->fBridgeFontRef` | Auto | First `mov disp32(%rsi/%r14), %rdi` in `generateMetrics` (`0x70..0x180`, 8-byte aligned; typically `+0xb8`) |
| `ctx->fBridgeNormalizedCoords` | Auto | Smallest `mov disp32(%base), %dst` in `(bref, bref+32]` within 900 bytes of `generateMetrics` (typically `+0xc0`) |
| `BridgeNormalizedCoords` layout | Auto | Inline (LTO) or first `%rsi` callee (`unhinted_advance_width_or_zero`): `mov disp8(%reg), %r64; ...; cmp $9, %r64` → `SmallVec` at `disp8 - 0x10`; else `enum` at `+0x0`. When `SmallVec` at `+0x18`, `read_design_coords()` also reads & tag-validates `filtered_user_coords: Vec<VariationSetting>` at `+0x00..+0x18` for exact `FT_Set_Var_Design_Coordinates()`, failing closed to `Location` + `FT_Set_Var_Blend_Coordinates()`. |
| `BridgeFontRef` | Fixed | `data` `+0`, `len` `+8`, `ttc_index` (`u32`) `+32` |
| `SkScalerContext` base | Fixed | `fRec` `+8` (`textSize` +4, `preScaleX` +8, `preSkewX` +12, `post2x2` +16..+28, `frameWidth` +32, `maskFormat` +52, `flags` +54); `fPathEffect` `+0x48`; `fMaskFilter` `+0x50`; `fPreBlend.fG` `+0x68` |
| `SkGlyph` | Fixed | `fWidth` `+0`, `fHeight` `+2`, `fMaskFormat` `+0x28`, `fScalerContextBits` `+0x2a`, `fID` `+0x2c` |
| `GlyphMetrics` (sret) | Fixed | `advance.x` `+0x00`, `bounds` (`float[4]`) `+0x08`, `maskFormat` `+0x18`, `extraBits` `+0x1a`, `computeFromPath` `+0x1d` |
| `libfreetype.so.6` | Fixed | Stable x86-64 SysV offsets (`FT_FACE_*`, `FT_SLOT_*`, `FT_BM_*`, `FT_MM_*`, `FT_AXIS_*`) |

## 30-second disassembly recipe

```bash
# 1. Inspect generateMetrics (gm_va from FONTLAB_SHIM_DEBUG=1 minus load base)
objdump -d --start-address=0x<gm_va> --stop-address=0x<gm_va+0xe0> /opt/brave-origin-bin/brave
# Look for: mov 0xb8(%r14), %rdi (fBridgeFontRef) and mov 0xc0(%r14), %rsi (fBridgeNormalizedCoords)

# 2. Inspect first Rust FFI callee (unhinted_advance_width_or_zero)
objdump -d --start-address=0x<callee_va> --stop-address=0x<callee_va+0x80> /opt/brave-origin-bin/brave
# Read how it decodes (%rdi) and (%rsi)
```

## Worked example: Chromium 158 → 159

- **Symptom:** Variable web fonts (`Google Sans Flex`) and `browser_ui_darkening` fell back to Skia; static fonts still rendered.
- **Cause:** `BridgeNormalizedCoords` changed from a 32-byte `Location` enum at `+0x00` to `Vec<DesignCoord>` (`+0x00..+0x18`) + a 24-byte `SmallVec` at `+0x18..+0x30` (`cap` at `+0x28`; `< 9` inline at `+0x18`, `>= 9` heap ptr `+0x18`, len `+0x20`).
- **Fix:** `detect_ctx_offsets_into()` detects `mov disp8(%reg), %r64; ...; cmp $9, %r64` both inline (LTO) and in the first `%rsi` callee, setting `NC_LAYOUT_SMALLVEC` at `disp8 - 0x10` while keeping `NC_LAYOUT_ENUM_V1` for older Electron/CEF binaries.
