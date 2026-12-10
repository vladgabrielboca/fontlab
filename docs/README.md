# fontlab Documentation

## User guide

- [README.md](../README.md): install, CLI/TUI usage, settings and uninstall.

## Internals

- [Architecture](internals/architecture.md): how `apply()` works, managed paths, font builds and the Chromium `LD_PRELOAD` shim.
- [Rendering Pipeline](internals/rendering-pipeline.md): upstream Chromium/Fontations, Skia `SkMaskGamma`, FreeType stem darkening and Linux fontconfig behavior.
- [Shim Maintenance](internals/shim-maintenance.md): diagnosing FreeType vs Skia fallback after Chromium/Skia updates, upstream source files, ABI assumptions, and disassembly recipes.

## Research

- [Baseline and Experiments](research/experiments.md): current real-FreeType pixel baseline across Chromium, Electron, and CEF, plus ruled-out approaches.

## Agent skills

- [render-benchmark](../.agents/skills/render-benchmark/SKILL.md): run isolated headless Chromium and Firefox pixel comparisons.
- [add-font-package](../.agents/skills/add-font-package/SKILL.md): checklist for adding or updating a font package or setting.
