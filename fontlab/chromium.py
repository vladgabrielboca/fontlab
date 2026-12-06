"""Chromium-family apps: browsers, Electron and CEF apps.

The text shim (chromium/text-shim.c) is preloaded into the whole login session: a marked
block in ~/.config/uwsm/env adds it to LD_PRELOAD, and the running systemd --user manager
gets the same value. Every process loads it; all but Chromium's leave it after one check.
It is the only way fontlab reaches these apps, however they are started (app launcher,
keybind, terminal, AppImage). Flatpak and Snap apps run sandboxed and are out of reach.

Text contrast/gamma and stem darkening (chromium-text.conf): the shim adds
--text-contrast/--text-gamma to a browser's own command line (browser UI) and to every
renderer launch (web pages); Chromium does not forward these switches to renderers by
itself. With DARKEN it also widens glyph outlines inside Skia, like FreeType's stem
darkening. The file only exists when something differs from Chromium's own defaults, so at
the defaults every app renders as without fontlab.

Private fontconfig (chromium-fonts.conf), set as FONTCONFIG_FILE by the shim inside the
Chromium process only (children do not inherit it, see text-shim.c child_env), whenever
web_fonts is not "system" or chromium_hinting differs from the desktop's hinting:
- CSS system-ui: Chromium takes it from the GTK UI font (gsettings font-name, e.g.
  "Adwaita Sans 11") and never asks fontconfig for "system-ui", so the web font rules miss
  it. The private file maps that family to the web font, for Chromium apps only; GTK apps
  keep their font. Chromium's own tabs and menus use the web font too. The family is read
  when fontlab applies, so a changed GTK font needs another apply.
The file includes the desktop's own /etc/fonts/fonts.conf, then adds fontlab's rules for
Chromium. fontconfig reads it live, so a fontconfig or distro update needs no new apply.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
from html import escape
from pathlib import Path

from . import desktop, fontconfig, paths
from .fsutil import remove, replace_block, write_if_changed
from .settings import BY_KEY, DARKEN_AMOUNT, DARKEN_CURVES, UI_DARKEN, WEB_FONTS
from .state import State

# Browsers for the preview windows (they can show a test page with --app).
BROWSERS = ("chromium", "google-chrome-stable", "brave", "brave-browser", "brave-origin", "vivaldi-stable",
            "microsoft-edge-stable")


def browser() -> str | None:
    """The first of BROWSERS that is installed, /usr/bin first."""
    for app in BROWSERS:
        if Path(f"/usr/bin/{app}").exists():
            return f"/usr/bin/{app}"
    for app in BROWSERS:
        if found := shutil.which(app):
            return found
    return None


def freetype_curve(properties: str | None) -> tuple[int, ...] | None:
    """The darkening curve FreeType's autofitter uses with these FREETYPE_PROPERTIES, or
    None when it does not darken (its default). Inter and most web fonts are TrueType,
    which hintslight sends through the autofitter; CFF darkening does not reach them."""
    values = dict(t.split("=", 1) for t in (properties or "").split() if "=" in t)
    if values.get("autofitter:no-stem-darkening") != "0":
        return None
    try:
        curve = tuple(int(v) for v in values.get("autofitter:darkening-parameters", "").split(","))
    except ValueError:
        curve = ()
    return curve if len(curve) == 8 else DARKEN_CURVES["freetype"]


def darkening_curve(state: State) -> tuple[int, ...] | None:
    """The FreeType curve Chromium's stem darkening follows, or None for off. match reads
    FREETYPE_PROPERTIES as /etc/environment has it once fontlab applies."""
    choice = state["chromium_darkening"]
    if choice == "off":
        return None
    if choice == "match":
        return freetype_curve(desktop.freetype_properties(state))
    return DARKEN_CURVES[choice]


def text_conf(state: State) -> str | None:
    """None when contrast and gamma are at Chromium's own defaults and darkening is off:
    nothing to add. DARKEN also keeps the shim in LD_PRELOAD for Chromium's child processes,
    which each hook their own Skia (chromium/text-shim.c). UI_DARKEN is read by a browser's
    own process only."""
    curve = darkening_curve(state)
    ui = UI_DARKEN[state["browser_ui_darkening"]]
    if (state["contrast"] == BY_KEY["contrast"].default and state["gamma"] == BY_KEY["gamma"].default
            and curve is None and ui is None):
        return None
    lines = [f"CONTRAST={state['contrast']}", f"GAMMA={state['gamma']}"]
    if curve is not None:
        lines += [f"DARKEN={DARKEN_AMOUNT}", "DARKEN_PARAMS=" + ",".join(map(str, curve))]
    if ui is not None:
        lines.append(f"UI_DARKEN={ui}")
    return "\n".join(lines) + "\n"


def gtk_ui_family() -> str | None:
    """Family of the GTK UI font: gsettings font-name "Adwaita Sans 11" -> "Adwaita Sans"."""
    name = desktop.gsettings_get("font-name") or ""
    return re.sub(r"\s+[\d.]+$", "", name) or None


def system_ui_rule(state: State) -> str:
    """fontconfig rule sending the GTK UI font to the web font. Empty when there is nothing to do."""
    target = WEB_FONTS[state["web_fonts"]].system_ui
    ui = gtk_ui_family() if target else None
    if not ui or ui == target:
        return ""
    return (f"  <!-- CSS system-ui: Chromium asks for the GTK UI font, {escape(ui)}. -->\n"
            '  <match target="pattern">\n'
            f'    <test name="family" qual="any"><string>{escape(ui)}</string></test>\n'
            f'    <edit name="family" mode="prepend" binding="strong"><string>{escape(target)}</string></edit>\n'
            "  </match>\n")


def hint_rule(state: State) -> str:
    """fontconfig rule giving Chromium its own grid fitting (chromium_hinting).

    Chromium (Fontations) and FreeType hint differently: Fontations runs the bytecode
    interpreter for full and its own autohinter for slight. The rule comes after
    70-fontlab-render.conf, so it wins for Chromium only, monospace included.
    Empty when hinting and mono_hinting both equal chromium_hinting. With FreeType/GTK
    darkening on, the icon font rules are repeated after it so icon fonts stay unhinted."""
    style = state["chromium_hinting"]
    if style == state["hinting"] and style == state["mono_hinting"]:
        return ""
    out = ("  <!-- Chromium: grid fitting kept apart from the rest of the desktop. -->\n"
           '  <match target="font">\n' + fontconfig.hint_edits(style) + "  </match>\n")
    if fontconfig.darkening_on(state):
        out += fontconfig.icon_rules()
    return out


def fonts_conf(state: State) -> str | None:
    """The private fontconfig file, None when Chromium can use the normal one."""
    rules = hint_rule(state) + system_ui_rule(state)
    if not rules:
        return None
    return _document(f'  <include ignore_missing="yes">{escape(str(paths.SYSTEM_FONTCONFIG_DIR.parent / "fonts.conf"))}</include>\n'
                     + rules)


def _document(body: str) -> str:
    return ('<?xml version="1.0"?>\n<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">\n'
            "<!-- Generated by fontlab for Chromium-family apps. Do not edit; run fontlab. -->\n"
            f"<fontconfig>\n{body}</fontconfig>\n")


def private_fonts_conf(rules: str, user_confs: list[Path], preview_fonts: Path) -> str:
    """The system config with the user's conf.d swapped for user_confs, for the preset
    comparison window. rules (fontconfig XML) go right after user_confs. preview_fonts:
    the window's own font folder, scanned instead of ~/.local/share/fonts/fontlab."""
    p = paths.P
    includes: list[Path | str] = []          # str: inline rules
    for f in sorted(paths.SYSTEM_FONTCONFIG_DIR.glob("*.conf")):
        if f.name == "50-user.conf":
            includes += [*user_confs, rules]
        else:
            includes.append(f)
    if rules not in includes:
        includes.append(rules)
    body = "".join(f if isinstance(f, str) else f'  <include ignore_missing="yes">{escape(str(f))}</include>\n'
                   for f in includes)
    body += f"  <selectfont><rejectfont><glob>{escape(str(p.installed_fonts))}/*</glob></rejectfont></selectfont>\n"
    return _document("  <dir>/usr/share/fonts</dir>\n"
                     "  <dir>/usr/local/share/fonts</dir>\n"
                     '  <dir prefix="xdg">fonts</dir>\n'
                     f"  <dir>{escape(str(preview_fonts))}</dir>\n"
                     "  <cachedir>/var/cache/fontconfig</cachedir>\n"
                     '  <cachedir prefix="xdg">fontconfig</cachedir>\n'
                     + body)


SESSION_START = "# fontlab start: Chromium text shim for the whole session. Remove with: fontlab uninstall"
SESSION_END = "# fontlab end"
_SESSION_BLOCK = re.compile(r"\n?# fontlab start[^\n]*\n.*?# fontlab end\n?", re.S)


def session_env_text(on: bool) -> str | None:
    """fontlab's block for ~/.config/uwsm/env, or None when off. The shim goes first in
    LD_PRELOAD, once: the systemd user manager may already carry it from an earlier login
    or from sync_systemd_session_env."""
    if not on:
        return None
    shim = paths.P.shim
    return (f"{SESSION_START}\n"
            f'case ":${{LD_PRELOAD-}}:" in\n'
            f"  *:{shim}:*) ;;\n"
            f'  *) export LD_PRELOAD="{shim}${{LD_PRELOAD:+:$LD_PRELOAD}}" ;;\n'
            f"esac\n"
            f"{SESSION_END}\n")


def _systemd_ld_preload() -> str | None:
    if not shutil.which("systemctl"):
        return None
    r = subprocess.run(["systemctl", "--user", "show-environment"],
                       capture_output=True, text=True, check=False)
    if r.returncode != 0:
        return None
    for ln in r.stdout.splitlines():
        if ln.startswith("LD_PRELOAD="):
            val = ln.split("=", 1)[1]
            # systemctl --user show-environment uses $'...' shell quoting for some values.
            if val.startswith("$'") and val.endswith("'"):
                val = val[2:-1]
            return val
    return ""


def merged_ld_preload(current: str | None, shim: str | None) -> str | None:
    """LD_PRELOAD with fontlab's shim added (shim != None) or removed, keeping other entries."""
    items = [p for p in (current or "").split(":") if p and "fontlab-text-shim.so" not in p]
    if shim:
        items.insert(0, shim)
    return ":".join(items) or None


def sync_systemd_session_env(enabled: bool) -> bool:
    """Update the running systemd --user environment so UWSM/systemd-launched apps pick up
    LD_PRELOAD right away (systemd --user often stays alive across quick logouts).
    Skipped under fake test homes."""
    if paths.P.home != Path.home():
        return False
    cur = _systemd_ld_preload()
    if cur is None:
        return False
    shim = str(paths.P.shim) if enabled else None
    want = merged_ld_preload(cur, shim)
    if (cur or None) == want:
        return False
    cmd = ["systemctl", "--user", "set-environment", f"LD_PRELOAD={want}"] if want \
        else ["systemctl", "--user", "unset-environment", "LD_PRELOAD"]
    return subprocess.run(cmd, capture_output=True, check=False).returncode == 0


def _compositor_has_shim() -> bool:
    """Whether the running Hyprland inherited the shim in LD_PRELOAD. A shell started from
    a Chromium-based app (T3 Code, a VS Code terminal) has lost it from its own LD_PRELOAD,
    since the shim drops itself there, so its environment alone says nothing."""
    if not os.environ.get("HYPRLAND_INSTANCE_SIGNATURE"):
        return False
    r = subprocess.run(["pgrep", "-u", str(os.getuid()), "-x", "Hyprland"],
                       capture_output=True, text=True, check=False)
    for pid in r.stdout.split():
        try:
            env = Path(f"/proc/{pid}/environ").read_bytes().decode("utf-8", "replace")
        except OSError:
            continue
        if any(e.startswith("LD_PRELOAD=") and "fontlab-text-shim.so" in e for e in env.split("\0")):
            return True
    return False


def session_shim_active() -> bool:
    """Whether the shim is preloaded in the current graphical session."""
    return "fontlab-text-shim.so" in os.environ.get("LD_PRELOAD", "") or _compositor_has_shim()


def apply_session_env(on: bool) -> bool:
    """Add or remove fontlab's block in ~/.config/uwsm/env and sync systemd --user.
    Returns True when something changed."""
    p = paths.P.session_env_conf
    block = session_env_text(on)
    old = p.read_text() if p.exists() else ""
    new = replace_block(old, _SESSION_BLOCK, block)
    if new == old:
        changed = False
    elif new:
        changed = write_if_changed(p, new)
    else:
        changed = remove(p)
    changed |= sync_systemd_session_env(block is not None)
    return changed


def session_env_enabled() -> bool:
    """Whether ~/.config/uwsm/env holds fontlab's block."""
    p = paths.P.session_env_conf
    return p.exists() and _SESSION_BLOCK.search(p.read_text()) is not None


def remove_all() -> bool:
    """Undo everything: text and font confs, the session block."""
    p = paths.P
    changed = remove(p.chromium_text_conf) | remove(p.chromium_fonts_conf)
    return changed | apply_session_env(False)


def apply(state: State, shim: bool) -> bool:
    """Returns True when something changed. Without the shim nothing could read the
    files, and LD_PRELOAD must not name a missing .so, so everything is undone."""
    if not shim:
        return remove_all()
    p = paths.P
    text = text_conf(state)
    changed = write_if_changed(p.chromium_text_conf, text) if text else remove(p.chromium_text_conf)
    conf = fonts_conf(state)
    if conf is None:
        changed |= remove(p.chromium_fonts_conf)
    else:
        changed |= write_if_changed(p.chromium_fonts_conf, conf)
    changed |= apply_session_env(True)
    return changed
