# fontlab Documentation

- [README.md](../README.md): install, CLI/TUI usage, settings, and uninstall.
- [Architecture](internals/architecture.md): `apply()` pipeline, managed paths, pure-Blood TTF builds, and OS-wide `libpango-1.0.so.0` proxy vs `LD_PRELOAD`.
- [Rendering Pipeline](internals/rendering-pipeline.md): how real FreeType rendering works inside Chromium/Fontations, `SkMaskGamma`, stem darkening (`slight` and `none`), and fontconfig rules.
- [Shim Maintenance](internals/shim-maintenance.md): symptom table, upstream Skia/Fontations source map, ABI offsets, and disassembly recipe.
- [Baseline and Experiments](research/experiments.md): pixel benchmarks and ruled-out ideas.

## Agent skills

- [fix-freetype-hook](../.agents/skills/fix-freetype-hook/SKILL.md): step-by-step recipe + [gotchas](../.agents/skills/fix-freetype-hook/references/gotchas.md) for fixing `chromium/text-shim.c` after browser/Skia updates.
- [render-benchmark](../.agents/skills/render-benchmark/SKILL.md): isolated headless Chromium and Firefox pixel comparisons.
- [add-font-package](../.agents/skills/add-font-package/SKILL.md): checklist for adding or updating a font package or setting.
