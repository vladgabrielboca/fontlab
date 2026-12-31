# fontlab Documentation

- [README.md](../README.md): install, CLI/TUI usage, settings, and uninstall.
- [Architecture](internals/architecture.md): `apply()` pipeline, managed paths, pure-Blood TTF builds, and OS-wide `libpango-1.0.so.0` proxy vs `LD_PRELOAD`.
- [Rendering Pipeline](internals/rendering-pipeline.md): how real FreeType rendering works inside Chromium/Fontations, `SkMaskGamma`, stem darkening (`slight` and `none`), and fontconfig behavior.
- [Shim Maintenance](internals/shim-maintenance.md): diagnosing FreeType vs Skia fallback after Chromium/Skia updates, ABI offsets, and disassembly recipes.
- [Baseline and Experiments](research/experiments.md): pixel benchmarks across Chromium, Electron, CEF, and Firefox, plus ruled-out ideas.

Agent skills: [render-benchmark](../.agents/skills/render-benchmark/SKILL.md), [add-font-package](../.agents/skills/add-font-package/SKILL.md).
