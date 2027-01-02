---
name: add-font-package
description: Add or modify a font package, weight/darkening builder, or rendering setting in fontlab. Use when adding a new font family, changing fontconfig alias rules, updating Chromium private fontconfig, or adding a setting to blood/src/settings.blood.
---

# Adding or Modifying a Font Package or Setting

Keep CLI, TUI, `apply()`, `preview.compare_setup()`, `availability.Context`, and tests in sync in `blood/src/`.

## Checklist

1. **TTF builder (`blood/src/ttf.blood`, `blood/src/fonts.blood`)** *(only for a new build method)*:
   - Pure Blood, no Python or `fontTools`.
   - On static instances (`instance`): strip `STAT`, `avar`, and `DSIG`; bake `MVAR` metrics when present; copy stock `name`, `OS/2.usWeightClass`, `OS/2.fsSelection`, and `head.macStyle` so apps treat heavier Regular/Italic faces as weight `400`.
   - When outlines change without matching hinting (`graft` or non-default instances), strip TrueType bytecode tables (`fpgm`, `prep`, `cvt `, `cvar`), per-glyph programs, and replace `gasp` with a single `0xFFFF -> 0x000A` entry.
   - Bump `fonts.BUILDER_VERSION` whenever builder output changes so caches rebuild on next `apply`.

2. **Package (`blood/src/packages.blood`)**:
   - Define `PackageInfo` (`id`, `name`, `summary`, `optional`, `weight_key`, `variable_files`) and wire its branches in `build_package()`, `weight_faces()`, and `replaces()`, adding `blocker()` only for special preinstalled-font requirements (`availability.needs()` derives automatically from `weight_key`).
   - Pin downloads by SHA-256. Store stock files in `400/` (omit when system font is the 400 base) and variable fonts in `variable/`. Use a PID-unique work dir during builds, mark staged files `0o444`, and swap atomically via `replace_dir()`.
   - Return replaced system font paths from `replaces()` so `70-fontlab-render.conf` hides them with `<rejectfont><glob>`.

3. **Fontconfig & Chromium (`blood/src/fontconfig.blood`, `blood/src/chromium_conf.blood`)**:
   - Use `mode="prepend" binding="strong"` for all family aliases (Chromium ignores weak matches).
   - Global aliases go in `70-fontlab-render.conf`; web-font-only aliases go in `71-fontlab-web.conf`.
   - A new `web_fonts` choice requires both a `web_font()` match arm and an entry in `web_font_keys()` in `blood/src/settings.blood`.

4. **Settings (`blood/src/settings.blood`, `blood/src/state.blood`)**:
   - Add fixed `choices`, a `default` inside `choices`, `help`, `affects`, and `needs` (`"shim"` for shim-gated settings). `state.normalize()` automatically matches trimmed numeric strings against numeric `choices`.

5. **Tests & docs (`blood/src/*_tests.blood`, `README.md`)**:
   - Test install/remove atomicity, `fonts.plan()`/`install()` caching, generated fontconfig XML, `Context.effective()` fallback, and `preview.compare_setup()`.
   - Update `README.md` and `docs/internals/architecture.md` if managed paths or `apply()` steps changed.

## Verification

```bash
make -C blood test && make -C blood
```

When changing glyphs or aliases in Chromium:
- Check `fc-match "<Family>"` resolves to `~/.local/share/fonts/fontlab/...`.
- Verify pixels in isolation with `.agents/skills/render-benchmark/SKILL.md`.
