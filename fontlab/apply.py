"""Make the system match a state. Every step only writes when its output differs,
so applying the same state twice does nothing the second time."""

from __future__ import annotations

import shutil
import subprocess
from dataclasses import dataclass, field

from . import chromium, desktop, fontconfig, fonts, paths, vencord
from .availability import Context
from .fsutil import remove, write_if_changed
from .state import State
from .toolchain import Progress


@dataclass
class Report:
    changed: list[str] = field(default_factory=list)   # what was rewritten
    notices: list[str] = field(default_factory=list)   # what still needs the user

    def summary(self) -> str:
        return "applied: " + ", ".join(self.changed) if self.changed else "already applied"


def fc_cache() -> None:
    subprocess.run(["fc-cache", str(paths.P.installed_fonts.parent)], check=False)


def apply(state: State, *, system: bool = False, progress: Progress = lambda _msg: None) -> Report:
    """system=True also writes /etc/environment, asking for the sudo password."""
    report = Report()
    shim_rebuilt = False
    shim_no_cc = False
    if chromium.shim_stale():
        if shutil.which("cc"):
            progress("shim")
            chromium.build_shim()
            report.changed.append("shim")
            shim_rebuilt = True
        else:
            shim_no_cc = True
    ctx = Context.detect()
    state, report.notices = ctx.effective(state)
    if shim_rebuilt:
        report.notices.append("Chromium shim rebuilt: restart Chromium/Electron apps to load the new shim")
    elif shim_no_cc:
        report.notices.append("Chromium shim source changed, but no C compiler (cc) was found")

    progress("fonts")
    fonts_changed, sets = fonts.install(state, progress)
    if fonts_changed:
        report.changed.append("fonts")
    for fs in sets:
        wk = fs.family.weight_key
        if wk and fs.family.installed and state[wk] != "400" and not fs.faces:
            report.notices.append(
                f"{wk}={state[wk]} could not be built (missing source files for {fs.family.id}; "
                f"reinstall with: fontlab fonts install {fs.family.id})")

    progress("fontconfig")
    render, web = fontconfig.confs(state, sets)
    conf_changed = write_if_changed(paths.P.render_conf, render)
    conf_changed |= write_if_changed(paths.P.web_conf, web) if web else remove(paths.P.web_conf)
    if conf_changed:
        report.changed.append("fontconfig")
    if fonts_changed:
        progress("fc-cache")     # caches are per font file; conf rules are read live
        fc_cache()
    if fonts_changed and desktop.shell_restart_available():
        report.notices.append(desktop.SHELL_NOTICE)
    if fontconfig.freetype_darkening_on(state):
        non_slight = [k for k in ("hinting", "mono_hinting") if state[k] != "slight"]
        if non_slight:
            report.notices.append(
                "FreeType autofitter stem darkening only applies at slight hinting ("
                + ", ".join(f"{k}={state[k]}" for k in non_slight) + ")")
    if chromium.darkening_curve(state) is not None:
        if state["chromium_hinting"] != "slight":
            report.notices.append(
                f"chromium_darkening forces slight hinting in Chromium (overrides chromium_hinting={state['chromium_hinting']})")
        if state["gamma"] != "1.0" or state["contrast"] != "0.0":
            report.notices.append(
                f"chromium_darkening stacks with Skia gamma/contrast "
                f"(gamma={state['gamma']}, contrast={state['contrast']}); "
                f"set gamma=1.0 contrast=0.0 to match native FreeType")

    progress("chromium")
    had_session_env = chromium.session_env_enabled()
    had_qml_env = chromium.session_qml_env_enabled()
    if chromium.apply(state, ctx.shim):
        report.changed.append("chromium")
    if chromium.session_env_enabled() != had_session_env:
        report.notices.append("Chromium shim added to or removed from the session: log out and back in so every app gets it")
    if chromium.session_qml_env_enabled() != had_qml_env:
        report.notices.append("Qt Quick native text changed: restart Qt Quick / QML apps or log out and back in")

    progress("vencord")
    if vencord.apply(state):
        report.changed.append("vencord")

    progress("gsettings")
    if desktop.apply_gsettings(state):
        report.changed.append("gsettings")

    progress("gtk4")
    if desktop.apply_gtk4_settings(state):
        report.changed.append("gtk4")

    if desktop.environment_pending(state):
        if desktop.apply_environment(state, interactive=system):
            report.changed.append("/etc/environment")
            report.notices.append("/etc/environment changed: log out and back in to see it")
        else:
            report.notices.append("/etc/environment needs sudo: press ! in fontlab, "
                                  "or run: fontlab apply --system")
    return report


def uninstall(purge: bool = False) -> list[str]:
    """Remove every output fontlab wrote. purge also removes packages, state and cache.
    /etc/environment is left as it is; uninstall.sh also removes the command and the shim."""
    p = paths.P
    removed = []
    had_env_d = p.environment_d_conf.exists()
    had_uwsm = chromium.uwsm_env_enabled()
    chromium.remove_all()
    if had_env_d:
        removed.append(str(p.environment_d_conf))
    if had_uwsm:
        removed.append(f"fontlab block in {p.session_env_conf}")
    vencord.remove()
    for f in (p.render_conf, p.web_conf):
        if remove(f):
            removed.append(str(f))
    if p.installed_fonts.exists():
        shutil.rmtree(p.installed_fonts)
        removed.append(str(p.installed_fonts))
    desktop.reset_gsettings()
    if desktop.reset_gtk4_settings():
        removed.append(str(p.gtk4_settings) if not p.gtk4_settings.exists()
                       else f"fontlab keys in {p.gtk4_settings}")
    if purge:
        for d in (p.sources, p.cache_dir, p.config_dir, p.venv):
            if d.exists():
                shutil.rmtree(d)
                removed.append(str(d))
    fc_cache()
    return removed
