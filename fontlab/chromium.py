"""Chromium-family apps: browsers, Electron and CEF apps.

The text shim (chromium/text-shim.c) is preloaded into the whole login session via
~/.config/environment.d/90-fontlab.conf (standard systemd user session), a marked block in
~/.config/uwsm/env when UWSM is present, and the running systemd --user manager. Every
process loads it; all but Chromium's leave it after one access() check. It is the only way
fontlab reaches these apps, however they are started (app launcher, keybind, terminal,
AppImage). Flatpak and Snap apps run sandboxed and are out of reach.

Text contrast/gamma and stem darkening (chromium-text.conf): the shim adds
--text-contrast/--text-gamma to a browser's own command line (browser UI) and to every
renderer launch (web pages); Chromium does not forward these switches to renderers by
itself. With FREETYPE=1 (or UI_WEIGHT) it routes SkFontationsScalerContext grayscale outline
glyphs through the system libfreetype.so.6 so Chromium, Electron, and CEF apps match native
FreeType / Firefox rendering pixel-for-pixel. The file only exists when something differs
from Chromium's own defaults, so at the defaults every app renders as without fontlab.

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

import ctypes
import hashlib
import os
import platform
import re
import shutil
import struct
import subprocess
import tempfile
from dataclasses import dataclass
from html import escape
from pathlib import Path

from . import desktop, fontconfig, packages, paths
from .fsutil import remove, replace_block, write_if_changed
from .settings import BY_KEY, DARKEN_CURVES, UI_WEIGHT, WEB_FONTS
from .state import State

# Browsers for the preview windows (they can show a test page with --app).
BROWSERS = ("chromium", "chromium-browser", "google-chrome-stable", "google-chrome",
            "brave", "brave-browser", "brave-origin", "vivaldi-stable", "microsoft-edge-stable")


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


def ui_var_font(state: State) -> Path | None:
    """Variable font companion for static web_fonts families (e.g. Inter) used in the
    browser UI so UI_WEIGHT can render true optical weights instead of synthetic fallback."""
    wf = WEB_FONTS[state["web_fonts"]]
    if not wf.package:
        return None
    pkg = packages.BY_ID.get(wf.package)
    if not pkg or not pkg.VARIABLE:
        return None
    var = pkg.root / "variable" / pkg.VARIABLE[0]
    return var if var.exists() else None


def text_conf(state: State) -> str | None:
    """None when contrast and gamma are at Chromium's own defaults and darkening is off:
    nothing to add. FREETYPE=1 also keeps the shim in LD_PRELOAD for Chromium's child
    processes, which each hook their own Skia (chromium/text-shim.c). UI_WEIGHT and
    UI_VAR_FONT are read by a browser's own process only."""
    curve = darkening_curve(state)
    ui = UI_WEIGHT[state["browser_ui_darkening"]]
    if (state["contrast"] == BY_KEY["contrast"].default and state["gamma"] == BY_KEY["gamma"].default
            and curve is None and ui is None):
        return None
    lines = [f"CONTRAST={state['contrast']}", f"GAMMA={state['gamma']}"]
    if curve is not None:
        lines += ["FREETYPE=1", "DARKEN_PARAMS=" + ",".join(map(str, curve))]
    if ui is not None:
        lines.append(f"UI_WEIGHT={ui}")
        var = ui_var_font(state)
        if var is not None:
            lines.append(f"UI_VAR_FONT={var}")
    return "\n".join(lines) + "\n"


def _gtk_ini_font() -> str | None:
    """Fallback for non-GNOME desktops without gsettings: read gtk-font-name from settings.ini."""
    for ver in ("gtk-4.0", "gtk-3.0"):
        ini = paths.P.config_root / ver / "settings.ini"
        if not ini.is_file():
            continue
        try:
            for line in ini.read_text(errors="replace").splitlines():
                key, eq, val = line.partition("=")
                if eq and key.strip() == "gtk-font-name":
                    return val.strip().strip('"\'') or None
        except OSError:
            continue
    return None


def gtk_ui_family() -> str | None:
    """Family of the GTK UI font: gsettings font-name "Adwaita Sans 11" -> "Adwaita Sans"."""
    name = desktop.gsettings_get("font-name") or _gtk_ini_font() or ""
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
    if fontconfig.darkening_on(state) or darkening_curve(state) is not None:
        out += fontconfig.icon_rules()
    return out


def grayscale_rule(state: State) -> str:
    """Enforce grayscale A8 masks when the FreeType shim is active, so a user's
    ~/.config/fontconfig/fonts.conf or 99-*.conf setting rgba=rgb cannot bypass FreeType."""
    if darkening_curve(state) is None and UI_WEIGHT[state["browser_ui_darkening"]] is None:
        return ""
    return ('  <!-- FreeType shim requires grayscale A8 masks. -->\n'
            '  <match target="font">\n'
            '    <edit name="antialias" mode="assign"><bool>true</bool></edit>\n'
            '    <edit name="rgba" mode="assign"><const>none</const></edit>\n'
            '  </match>\n')


def darkening_shields(state: State) -> str:
    """Icon-font and Droid Sans shields for Chromium when the shim darkens, even if
    native freetype_darkening is 'keep' or 'off'."""
    if darkening_curve(state) is None:
        return ""
    return fontconfig.icon_rules() + fontconfig.darkening_rejects_xml()


def fonts_conf(state: State) -> str | None:
    """The private fontconfig file, None when Chromium can use the normal one."""
    hint = hint_rule(state)
    shields = "" if (hint and darkening_curve(state) is not None) else darkening_shields(state)
    # When hint_rule already emitted icon_rules(), still emit Droid Sans rejects if needed.
    if hint and darkening_curve(state) is not None:
        shields = fontconfig.darkening_rejects_xml()
    rules = grayscale_rule(state) + hint + shields + system_ui_rule(state)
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

QT_QML_ENV = (
    ("QML_DISABLE_DISTANCEFIELD", "1"),
    ("QT_SCALE_FACTOR_ROUNDING_POLICY", "PassThrough"),
)

COMPOSITOR_PROCS = frozenset({
    "Hyprland", "sway", "gnome-shell", "kwin_wayland", "kwin_x11",
    "niri", "river", "labwc", "wayfire", "xfwm4", "i3",
})


def environment_d_text(on: bool, *, qml_native: bool = False) -> str | None:
    """Standard systemd user session drop-in (~/.config/environment.d/90-fontlab.conf)."""
    if not on and not qml_native:
        return None
    lines = ["# Generated by fontlab. Remove with: fontlab uninstall\n"]
    if on:
        shim = paths.P.shim
        lines.append(f"LD_PRELOAD={shim}${{LD_PRELOAD:+:$LD_PRELOAD}}\n")
    if qml_native:
        for k, v in QT_QML_ENV:
            lines.append(f"{k}={v}\n")
    return "".join(lines)


def session_env_text(on: bool, *, qml_native: bool = False) -> str | None:
    """fontlab's block for ~/.config/uwsm/env, or None when off. The shim goes first in
    LD_PRELOAD, once: the systemd user manager may already carry it from environment.d,
    an earlier login, or sync_systemd_session_env."""
    if not on and not qml_native:
        return None
    lines = [f"{SESSION_START}\n"]
    if on:
        shim = paths.P.shim
        lines += [
            'case ":${LD_PRELOAD-}:" in\n',
            f"  *:{shim}:*) ;;\n",
            f'  *) export LD_PRELOAD="{shim}${{LD_PRELOAD:+:$LD_PRELOAD}}" ;;\n',
            "esac\n",
        ]
    if qml_native:
        for k, v in QT_QML_ENV:
            lines.append(f'export {k}="{v}"\n')
    lines.append(f"{SESSION_END}\n")
    return "".join(lines)


def _systemd_env() -> dict[str, str] | None:
    if not shutil.which("systemctl"):
        return None
    r = subprocess.run(["systemctl", "--user", "show-environment"],
                       capture_output=True, text=True, check=False)
    if r.returncode != 0:
        return None
    out: dict[str, str] = {}
    for ln in r.stdout.splitlines():
        key, eq, val = ln.partition("=")
        if not eq:
            continue
        # systemctl --user show-environment uses $'...' shell quoting for some values.
        if val.startswith("$'") and val.endswith("'"):
            val = val[2:-1]
        out[key] = val
    return out


def merged_ld_preload(current: str | None, shim: str | None) -> str | None:
    """LD_PRELOAD with fontlab's shim added (shim != None) or removed, keeping other entries."""
    items = [p for p in (current or "").split(":") if p and "fontlab-text-shim.so" not in p]
    if shim:
        items.insert(0, shim)
    return ":".join(items) or None


def sync_systemd_session_env(enabled: bool, *, qml_native: bool = False,
                             unset_qml: bool = False) -> bool:
    """Update the running systemd --user environment so UWSM/systemd-launched apps pick up
    session vars right away (systemd --user often stays alive across quick logouts).
    Skipped under fake test homes."""
    if paths.P.home != Path.home():
        return False
    env = _systemd_env()
    if env is None:
        return False
    to_set: list[str] = []
    to_unset: list[str] = []

    cur_lp = env.get("LD_PRELOAD", "")
    shim = str(paths.P.shim) if enabled else None
    want_lp = merged_ld_preload(cur_lp, shim)
    if (cur_lp or None) != want_lp:
        if want_lp:
            to_set.append(f"LD_PRELOAD={want_lp}")
        else:
            to_unset.append("LD_PRELOAD")

    if qml_native:
        for k, v in QT_QML_ENV:
            if env.get(k) != v:
                to_set.append(f"{k}={v}")
    elif unset_qml:
        for k, _ in QT_QML_ENV:
            if k in env:
                to_unset.append(k)

    changed = False
    if to_set:
        if subprocess.run(["systemctl", "--user", "set-environment", *to_set],
                          capture_output=True, check=False).returncode == 0:
            changed = True
    if to_unset:
        if subprocess.run(["systemctl", "--user", "unset-environment", *to_unset],
                          capture_output=True, check=False).returncode == 0:
            changed = True
    return changed


def _compositor_has_shim() -> bool:
    """Whether the running Wayland/X11 compositor inherited the shim in LD_PRELOAD.
    A shell started from a Chromium-based app (e.g. a VS Code terminal) may have dropped
    it from its own LD_PRELOAD, so the compositor's /proc/<pid>/environ is checked directly."""
    uid = os.getuid()
    proc = Path("/proc")
    if not proc.is_dir():
        return False
    for entry in proc.iterdir():
        if not entry.name.isdigit():
            continue
        try:
            if entry.stat().st_uid != uid:
                continue
            comm = (entry / "comm").read_text().strip()
            if comm not in COMPOSITOR_PROCS:
                continue
            env = (entry / "environ").read_bytes().decode("utf-8", "replace")
        except OSError:
            continue
        if any(e.startswith("LD_PRELOAD=") and "fontlab-text-shim.so" in e for e in env.split("\0")):
            return True
    return False


def session_shim_active() -> bool:
    """Whether the shim is preloaded in the current graphical session."""
    return "fontlab-text-shim.so" in os.environ.get("LD_PRELOAD", "") or _compositor_has_shim()


def _uwsm_present() -> bool:
    return paths.P.session_env_conf.parent.is_dir() or bool(shutil.which("uwsm"))


def _session_block_text() -> str:
    p = paths.P.session_env_conf
    if not p.exists():
        return ""
    m = _SESSION_BLOCK.search(p.read_text(errors="replace"))
    return m.group(0) if m else ""


def uwsm_env_enabled() -> bool:
    """Whether ~/.config/uwsm/env holds fontlab's marked block."""
    return bool(_session_block_text())


def session_qml_env_enabled() -> bool:
    """Whether QML_DISABLE_DISTANCEFIELD is managed in session env files."""
    env_d = paths.P.environment_d_conf
    if env_d.exists() and "QML_DISABLE_DISTANCEFIELD=" in env_d.read_text(errors="replace"):
        return True
    return "QML_DISABLE_DISTANCEFIELD=" in _session_block_text()


def apply_session_env(on: bool, *, qml_native: bool = False) -> bool:
    """Manage ~/.config/environment.d/90-fontlab.conf, plus the marked block in
    ~/.config/uwsm/env when UWSM is present, and sync systemd --user.
    Returns True when something changed."""
    had_qml = session_qml_env_enabled()
    env_d = paths.P.environment_d_conf
    env_text = environment_d_text(on, qml_native=qml_native)
    changed = write_if_changed(env_d, env_text) if env_text else remove(env_d)

    p = paths.P.session_env_conf
    block = session_env_text(on, qml_native=qml_native)
    if block and _uwsm_present():
        old = p.read_text() if p.exists() else ""
        new = replace_block(old, _SESSION_BLOCK, block)
        if new != old:
            changed |= write_if_changed(p, new)
    elif not block and p.exists():
        old = p.read_text()
        new = replace_block(old, _SESSION_BLOCK, None)
        if new != old:
            changed |= write_if_changed(p, new) if new else remove(p)

    changed |= sync_systemd_session_env(on, qml_native=qml_native, unset_qml=had_qml and not qml_native)
    return changed


def session_env_enabled() -> bool:
    """Whether the Chromium shim preload configuration is installed."""
    env_d = paths.P.environment_d_conf
    if env_d.exists() and "fontlab-text-shim.so" in env_d.read_text(errors="replace"):
        return True
    return "fontlab-text-shim.so" in _session_block_text()


# Directories that never contain Chromium/Electron/CEF installs; pruning them keeps
# discover_apps() (~20-40 ms) from walking huge icon/locale/kernel/profile-cache trees.
_SKIP_DISCOVER_DIRS = frozenset({
    "icons", "locale", "locales", "man", "doc", "docs", "info", "fonts", "terminfo",
    "zoneinfo", "modules", "firmware", "kbd", "i18n", "vim", "nvim", "help", "mime",
    "sounds", "themes", "backgrounds", "wallpapers", "texlive", "texmf", "gtk-doc",
    "gir-1.0", "gettext", "groff", "perl5", "ruby", "go", "rustlib", "gcc", "clang",
    "node_modules", "__pycache__", ".git", ".cache", "Trash",
    "Cache", "Code Cache", "GPUCache", "IndexedDB", "Local Storage", "Session Storage",
    "Service Worker", "blob_storage", "DawnCache", "GrShaderCache", "ShaderCache",
    "GraphiteDawnCache", "Extensions", "Crash Reports", "BrowserMetrics", "Safe Browsing",
    "Default", "Profile 1", "Profile 2", "SingletonSocket", "WidevineCdm",
})


def _skip_discover_dir(name: str) -> bool:
    return (name in _SKIP_DISCOVER_DIRS or name.startswith(("python", "perl", "gcc-", "llvm-")))


def discover_apps(roots: tuple[Path, ...] | None = None) -> list[tuple[str, Path]]:
    """Find installed Chromium/Electron/CEF binaries or libcef.so/libelectron*.so on disk.
    Read-only filesystem scan (never launches apps); deduplicated by real path."""
    if roots is None:
        home = paths.P.home
        raw_roots = (Path("/opt"), Path("/usr/lib"), Path("/usr/lib64"), Path("/usr/share"),
                     paths.P.data_root, paths.P.config_root, home / ".local/share", home / ".local/opt")
        tmp = Path("/tmp")
        if tmp.is_dir():
            raw_roots = (*raw_roots, *(p for p in sorted(tmp.glob(".mount_*")) if p.is_dir()))
        # Deduplicate symlinks/aliases (e.g. /usr/lib64 -> /usr/lib, data_root == ~/.local/share).
        deduped: list[Path] = []
        seen_roots: set[Path] = set()
        for r in raw_roots:
            if not r.is_dir():
                continue
            try:
                rr = r.resolve()
            except OSError:
                continue
            if rr not in seen_roots:
                seen_roots.add(rr)
                deduped.append(r)
        roots = tuple(deduped)

    found: list[tuple[str, Path]] = []
    seen_real: set[Path] = set()
    for root in roots:
        if not root.is_dir():
            continue
        base_depth = len(root.parts)
        max_depth = 2 if root in (Path("/usr/share"), Path("/usr/lib"), Path("/usr/lib64")) else 4
        for dirpath, dirnames, filenames in os.walk(root):
            depth = len(Path(dirpath).parts) - base_depth
            if depth >= max_depth:
                dirnames[:] = []
            elif dirnames:
                dirnames[:] = [dn for dn in dirnames if not _skip_discover_dir(dn)]
            if "icudtl.dat" not in filenames:
                continue
            d = Path(dirpath)
            # Prefer libcef.so / libelectron*.so if present (CEF/shared-lib Electron),
            # otherwise pick large ELF executables in this directory (Skia is > 20 MB).
            libs = [d / f for f in sorted(filenames)
                    if f.startswith(("libcef.so", "libelectron", "libskia.so"))]
            targets = [p for p in libs if p.is_file() and not p.is_symlink()]
            if not targets:
                for f in sorted(filenames):
                    if f == "chromedriver" or _is_helper_exe(f):
                        continue
                    p = d / f
                    if p.is_symlink() or not p.is_file():
                        continue
                    try:
                        if p.stat().st_size < 20 * 1024 * 1024:
                            continue
                        with p.open("rb") as fh:
                            if fh.read(4) == b"\x7fELF":
                                targets.append(p)
                    except OSError:
                        continue
            for p in targets:
                try:
                    rp = p.resolve()
                except OSError:
                    continue
                if rp in seen_real:
                    continue
                seen_real.add(rp)
                label = d.name if p.name.startswith("lib") else p.name
                found.append((label, p))
            dirnames[:] = []  # no nested Chromium installs inside an app folder
    return sorted(found, key=lambda x: (x[0].lower(), str(x[1])))


# Folders many unrelated programs share: a cef/ folder in one (Arch's cef package installs
# /usr/lib/cef) does not make its neighbours CEF apps. Keep in sync with shared_dir() in
# chromium/text-shim.c.
SHARED_DIRS = frozenset(map(Path, (
    "/usr/lib", "/usr/lib64", "/usr/lib32", "/usr/libexec", "/usr/bin",
    "/usr/local/lib", "/usr/local/lib64", "/usr/local/libexec", "/usr/local/bin")))


def _chromium_dir(d: Path) -> bool:
    return (d / "icudtl.dat").exists() or (d not in SHARED_DIRS and (d / "cef/icudtl.dat").exists())


_PROBE_ERRORS = {
    -1: "unreadable or not x86-64 ELF",
    -2: "Skia LCD table not found",
    -3: "Skia LCD table reference ambiguous",
    -4: "SkFontationsScalerContext::generateImage not found in 3 hops",
    -5: "SkFontationsScalerContext::generateImage prologue not patchable",
}


_PROBE_FN_CACHE: dict[tuple[str, int, int], object] = {}


def _probe_fn(so: Path):
    st = so.stat()
    key = (str(so), st.st_ino, st.st_mtime_ns)
    fn = _PROBE_FN_CACHE.get(key)
    if fn is None:
        lib = ctypes.CDLL(str(so))
        fn = lib.fontlab_probe_elf
        fn.argtypes = [ctypes.c_char_p]
        fn.restype = ctypes.c_int
        _PROBE_FN_CACHE[key] = fn
    return fn


def probe_app(binary: Path, shim_path: Path | None = None) -> tuple[bool, str]:
    """Check whether `binary` is hookable by fontlab-text-shim.so (read-only ELF probe).
    Uses fontlab_probe_elf() inside the compiled shim so doctor matches runtime 1:1."""
    so = shim_path or paths.P.shim
    if not so.exists():
        return False, "shim not installed"
    try:
        fn = _probe_fn(so)
    except AttributeError:
        return False, "rebuild shim with ./install.sh to probe apps"
    except OSError as e:
        return False, f"shim probe unavailable ({e})"
    rc = int(fn(os.fsencode(binary)))
    if rc > 0:
        return True, f"hookable, hop {rc}"
    return False, _PROBE_ERRORS.get(rc, f"probe failed ({rc})")


_STATUS_STRUCT = struct.Struct("<4sIiBBBBHHHH32s16sQQQQ")
_STATUS_MAGIC = b"FLST"
_STATUS_VERSION = 1


@dataclass(frozen=True)
class ShimStatus:
    pid: int
    hooked: bool
    use_ft: bool
    ft_darken: bool
    nc_layout: int
    ui_weight: int
    bref_off: int
    ncoords_off: int
    nc_base: int
    exe: str
    role: str
    ft_glyphs: int
    skia_fallback: int
    ui_var_glyphs: int
    passthrough: int
    stale_shim: bool = False


@dataclass(frozen=True)
class RunningApp:
    name: str
    ok: bool
    detail: str


def default_status_dir() -> Path | None:
    if override := os.environ.get("FONTLAB_STATUS_DIR"):
        return Path(override)
    if xdg := os.environ.get("XDG_RUNTIME_DIR"):
        return Path(xdg) / "fontlab"
    return None


def _pid_maps_shim(pid_dir: Path) -> tuple[bool, bool]:
    """Return (has_shim, deleted_shim) by inspecting /proc/<pid>/maps."""
    try:
        maps = (pid_dir / "maps").read_text(errors="replace")
    except OSError:
        return False, False
    has_shim = False
    deleted = False
    for line in maps.splitlines():
        if "fontlab-text-shim.so" in line:
            has_shim = True
            if "(deleted)" in line:
                deleted = True
    return has_shim, deleted


_HELPER_EXES = frozenset({"chrome_crashpad_handler", "nacl_helper", "nacl_helper_bootstrap"})


def _is_helper_exe(name: str) -> bool:
    return name in _HELPER_EXES or name.endswith("_crashpad_handler")


_EXCLUDE_HEADER = (
    "# Chromium/Electron/CEF apps excluded from the fontlab shim.\n"
    "# One executable name (e.g. 1password) or full path per line.\n"
)


def normalize_exclude_entry(entry: str) -> str:
    """Validate and trim a chromium-exclude entry (executable basename or absolute path)."""
    val = entry.strip()
    if not val or val.startswith("#") or any(c in val for c in ("\n", "\r", "\0")):
        raise ValueError(f"invalid exclude entry {entry!r}")
    if "/" in val and not val.startswith("/"):
        raise ValueError(f"exclude path must be an executable name or absolute path: {entry!r}")
    return val


def load_excluded() -> list[str]:
    """Read excluded executable names / full paths from ~/.config/fontlab/chromium-exclude."""
    p = paths.P.chromium_exclude
    if not p.is_file():
        return []
    out: list[str] = []
    seen: set[str] = set()
    for raw in p.read_text(errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or line in seen:
            continue
        seen.add(line)
        out.append(line)
    return out


def save_excluded(entries: list[str]) -> bool:
    """Write ~/.config/fontlab/chromium-exclude, removing it when empty."""
    cleaned: list[str] = []
    seen: set[str] = set()
    for e in entries:
        val = normalize_exclude_entry(e)
        if val not in seen:
            seen.add(val)
            cleaned.append(val)
    p = paths.P.chromium_exclude
    if not cleaned:
        return remove(p)
    return write_if_changed(p, _EXCLUDE_HEADER + "\n".join(cleaned) + "\n")


def add_excluded(entry: str) -> bool:
    val = normalize_exclude_entry(entry)
    entries = load_excluded()
    if val in entries:
        return False
    return save_excluded([*entries, val])


def remove_excluded(entry: str) -> bool:
    val = entry.strip()
    entries = load_excluded()
    kept = [e for e in entries if e != val]
    if len(kept) == len(entries):
        return False
    return save_excluded(kept)


def matching_exclude_entries(name: str, binary: Path | None = None,
                             excluded: list[str] | None = None) -> list[str]:
    """Return every entry in `excluded` that matches this app (by basename or full path)."""
    items = load_excluded() if excluded is None else excluded
    if not items:
        return []
    names = {name}
    full_paths: set[str] = set()
    if binary is not None:
        names.add(binary.name)
        full_paths.add(str(binary))
        try:
            full_paths.add(str(binary.resolve()))
        except OSError:
            pass
        if binary.name.startswith("lib"):
            full_paths.add(str(binary.parent / name))
    hits: list[str] = []
    for entry in items:
        if "/" in entry:
            if entry in full_paths:
                hits.append(entry)
        elif entry in names:
            hits.append(entry)
    return hits


def is_excluded(name: str, binary: Path | None = None,
                excluded: list[str] | None = None) -> bool:
    return bool(matching_exclude_entries(name, binary, excluded))


def toggle_excluded(name: str, binary: Path | None = None) -> bool:
    """Toggle exclusion for a discovered app. Returns True if now excluded, False if now active."""
    entries = load_excluded()
    matches = set(matching_exclude_entries(name, binary, entries))
    if matches:
        save_excluded([e for e in entries if e not in matches])
        return False
    save_excluded([*entries, normalize_exclude_entry(name)])
    return True


def read_status_files(status_dir: Path | None = None, proc_root: Path = Path("/proc")) -> list[ShimStatus]:
    """Read live ShimStatus telemetry files for currently running processes, pruning dead PIDs."""
    sdir = status_dir if status_dir is not None else default_status_dir()
    if not sdir or not sdir.is_dir():
        return []
    out: list[ShimStatus] = []
    ns_zygotes: list[tuple[Path, ShimStatus]] = []
    for path in sorted(sdir.glob("status-*.bin")):
        try:
            raw = path.read_bytes()
        except OSError:
            continue
        if len(raw) < _STATUS_STRUCT.size:
            continue
        (magic, ver, pid, hooked, use_ft, ft_darken, nc_layout,
         ui_weight, bref_off, ncoords_off, nc_base,
         exe_b, role_b, ft_glyphs, skia_fallback, ui_var_glyphs, passthrough) = _STATUS_STRUCT.unpack_from(raw)
        if magic != _STATUS_MAGIC or ver != _STATUS_VERSION or pid <= 0:
            continue
        exe = exe_b.split(b"\0", 1)[0].decode("utf-8", "replace")
        role = role_b.split(b"\0", 1)[0].decode("utf-8", "replace")
        if _is_helper_exe(exe):
            continue
        if pid == 1:
            # Sandboxed zygote running inside a PID namespace (getpid() == 1).
            # Keep only if a live host process for the same exe is present.
            ns_zygotes.append((path, ShimStatus(
                pid=pid, hooked=bool(hooked), use_ft=bool(use_ft), ft_darken=bool(ft_darken),
                nc_layout=nc_layout, ui_weight=ui_weight, bref_off=bref_off,
                ncoords_off=ncoords_off, nc_base=nc_base, exe=exe, role=role,
                ft_glyphs=ft_glyphs, skia_fallback=skia_fallback,
                ui_var_glyphs=ui_var_glyphs, passthrough=passthrough, stale_shim=False,
            )))
            continue
        pid_dir = proc_root / str(pid)
        if not pid_dir.is_dir():
            try:
                path.unlink()
            except OSError:
                pass
            continue
        try:
            real_exe = os.readlink(pid_dir / "exe").removesuffix(" (deleted)")
            if exe and Path(real_exe).name != exe:
                continue
        except OSError:
            pass
        _, stale = _pid_maps_shim(pid_dir)
        out.append(ShimStatus(
            pid=pid, hooked=bool(hooked), use_ft=bool(use_ft), ft_darken=bool(ft_darken),
            nc_layout=nc_layout, ui_weight=ui_weight, bref_off=bref_off,
            ncoords_off=ncoords_off, nc_base=nc_base, exe=exe, role=role,
            ft_glyphs=ft_glyphs, skia_fallback=skia_fallback,
            ui_var_glyphs=ui_var_glyphs, passthrough=passthrough, stale_shim=stale,
        ))
    live_exes = {s.exe for s in out}
    for path, st in ns_zygotes:
        if st.exe in live_exes:
            out.append(st)
        else:
            try:
                path.unlink()
            except OSError:
                pass
    return out


def _untracked_chromium_procs(tracked_exes: set[str], proc_root: Path) -> list[tuple[str, Path, bool, bool]]:
    """Find running Chromium/Electron/CEF main processes owned by this user that have no status file."""
    if not proc_root.is_dir():
        return []
    uid = os.getuid()
    found: dict[str, tuple[Path, bool, bool]] = {}
    for entry in proc_root.iterdir():
        if not entry.name.isdigit():
            continue
        try:
            if entry.stat().st_uid != uid:
                continue
            exe = Path(os.readlink(entry / "exe").removesuffix(" (deleted)"))
        except OSError:
            continue
        name = exe.name
        if _is_helper_exe(name) or name in tracked_exes or name in found:
            continue
        d = exe.parent
        if not _chromium_dir(d):
            continue
        try:
            cmdline = (entry / "cmdline").read_bytes().split(b"\0")
        except OSError:
            continue
        if any(arg.startswith(b"--type=") for arg in cmdline[1:]):
            continue
        has_shim, deleted = _pid_maps_shim(entry)
        found[name] = (exe, has_shim, deleted)
    return [(name, exe, has_shim, deleted)
            for name, (exe, has_shim, deleted) in sorted(found.items(), key=lambda x: x[0].lower())]


def _format_layout(items: list[ShimStatus]) -> str:
    for s in items:
        if s.hooked:
            kind = "smallvec" if s.nc_layout == 1 else "enum"
            return f" [{kind}+0x{s.nc_base:x}]"
    return ""


def running_apps(ft_expected: bool = True, ui_expected: bool = False,
                 status_dir: Path | None = None, proc_root: Path = Path("/proc"),
                 excluded: list[str] | None = None) -> list[RunningApp]:
    """Report whether currently running Chromium/Electron/CEF apps are rendering with FreeType or Skia."""
    excl = load_excluded() if excluded is None else excluded
    statuses = read_status_files(status_dir=status_dir, proc_root=proc_root)
    by_exe: dict[str, list[ShimStatus]] = {}
    exe_paths: dict[str, Path] = {}
    for s in statuses:
        key = s.exe or f"pid-{s.pid}"
        by_exe.setdefault(key, []).append(s)
        if key not in exe_paths and s.pid > 1:
            try:
                exe_paths[key] = Path(os.readlink(proc_root / str(s.pid) / "exe").removesuffix(" (deleted)"))
            except OSError:
                pass

    results: list[RunningApp] = []
    for exe in sorted(by_exe, key=str.lower):
        items = by_exe[exe]
        if is_excluded(exe, exe_paths.get(exe), excl):
            results.append(RunningApp(exe, False, "excluded — shim still active from before exclusion; restart app"))
            continue
        stale = any(s.stale_shim for s in items)
        any_use_ft = any(s.use_ft for s in items)
        any_ui = any(s.ui_weight > 0 for s in items)
        hooked_any = any(s.hooked for s in items)
        total_ft = sum(s.ft_glyphs for s in items)
        total_fb = sum(s.skia_fallback for s in items)
        layout = _format_layout(items)
        stale_note = "; older shim mapped — restart app" if stale else ""

        if not any_use_ft and not any_ui:
            if ft_expected or ui_expected:
                results.append(RunningApp(exe, False, f"Skia (Fontations) — started before FreeType was enabled; restart app{stale_note}"))
            else:
                results.append(RunningApp(exe, True, f"Skia (Fontations) — FreeType is off{stale_note}"))
            continue

        if not hooked_any:
            results.append(RunningApp(exe, False, f"Skia (Fontations) — FreeType hook failed to attach{stale_note}"))
            continue

        if total_ft == 0 and total_fb > 0:
            results.append(RunningApp(
                exe, False,
                f"Skia (Fontations) fallback — 0 FreeType, {total_fb:,} fallback glyphs (ABI mismatch?){layout}{stale_note}",
            ))
            continue

        browser_items = [s for s in items if s.role == "browser"]
        page_items = [s for s in items if s.role in ("zygote", "renderer")]
        if browser_items:
            ui_ft = sum(s.ft_glyphs for s in browser_items)
            ui_var = sum(s.ui_var_glyphs for s in browser_items)
            ui_w = max((s.ui_weight for s in browser_items), default=0)
            page_ft = sum(s.ft_glyphs for s in page_items)
            parts = []
            if ui_w > 0:
                parts.append(f"UI: {ui_ft:,} glyphs (weight {ui_w}: {ui_var:,})")
            else:
                parts.append(f"UI: {ui_ft:,} glyphs")
            if any_use_ft:
                parts.append(f"pages: {page_ft:,} glyphs")
            else:
                parts.append("pages: Skia (web darkening off)")
            counts = ", ".join(parts)
        else:
            counts = f"{total_ft:,} glyphs"

        partial = total_fb >= 10 and total_fb * 20 > max(total_ft, 1)
        if partial:
            results.append(RunningApp(
                exe, False,
                f"FreeType partial — {counts}, {total_fb:,} Skia fallback{layout}{stale_note}",
            ))
        elif total_ft == 0:
            results.append(RunningApp(
                exe, not stale,
                f"FreeType hooked (0 glyphs yet){layout}{stale_note}",
            ))
        else:
            fb_note = f", {total_fb:,} fallback" if total_fb else ""
            results.append(RunningApp(
                exe, not stale,
                f"FreeType active — {counts}{fb_note}{layout}{stale_note}",
            ))

    for name, exe, has_shim, deleted in _untracked_chromium_procs(set(by_exe), proc_root):
        if is_excluded(name, exe, excl):
            results.append(RunningApp(name, True, "excluded — shim inactive"))
        elif has_shim:
            reason = "older shim mapped — restart app for live status" if deleted else "older shim loaded — restart app for live status"
            results.append(RunningApp(name, False, reason))
        else:
            ok = not (ft_expected or ui_expected)
            msg = "Skia (Fontations) — shim not loaded (restart app, or Flatpak/Snap)"
            results.append(RunningApp(name, ok, msg))

    return sorted(results, key=lambda r: r.name.lower())


def remove_all() -> bool:
    """Undo everything: text and font confs, the session block."""
    p = paths.P
    changed = remove(p.chromium_text_conf) | remove(p.chromium_fonts_conf)
    return changed | apply_session_env(False, qml_native=False)


class ShimBuildError(RuntimeError):
    pass


def shim_source_hash(src_dir: Path | None = None) -> str | None:
    """SHA-256 of chromium/text-shim.c, Makefile, and machine arch, or None if sources are absent."""
    d = src_dir or paths.CHROMIUM_SRC_DIR
    c_file = d / "text-shim.c"
    if not c_file.is_file():
        return None
    h = hashlib.sha256()
    h.update(platform.machine().encode())
    h.update(b"\0")
    for name in ("text-shim.c", "Makefile"):
        f = d / name
        if f.is_file():
            h.update(name.encode())
            h.update(b"\0")
            h.update(f.read_bytes())
            h.update(b"\0")
    return h.hexdigest()


def shim_stale(src_dir: Path | None = None) -> bool:
    """True when an installed shim is out of date with chromium/text-shim.c or Makefile."""
    if not paths.P.shim.exists():
        return False
    d = src_dir or paths.CHROMIUM_SRC_DIR
    c_file = d / "text-shim.c"
    if not c_file.is_file():
        return False
    if paths.P.shim_stamp.is_file():
        want = shim_source_hash(d)
        cur = paths.P.shim_stamp.read_text(errors="replace").strip()
        return bool(want) and cur != want
    try:
        shim_mtime = paths.P.shim.stat().st_mtime_ns
        src_mtime = max(p.stat().st_mtime_ns for p in (c_file, d / "Makefile") if p.is_file())
    except OSError:
        return False
    return src_mtime > shim_mtime


def build_shim(src_dir: Path | None = None, *, force: bool = False) -> bool:
    """Compile chromium/text-shim.c and atomically replace paths.P.shim by rename.
    Never overwrites in place: running processes in the session have the old file mapped.
    Returns True if rebuilt, False if already up to date."""
    d = src_dir or paths.CHROMIUM_SRC_DIR
    c_file = d / "text-shim.c"
    if not c_file.is_file():
        raise ShimBuildError(f"shim source not found: {c_file}")
    if not force and paths.P.shim.exists() and not shim_stale(d):
        return False
    if not shutil.which("cc"):
        raise ShimBuildError("no C compiler (cc) found; install gcc and try again")

    paths.P.runtime_dir.mkdir(parents=True, exist_ok=True)
    fd, tmp_str = tempfile.mkstemp(prefix=".fontlab-text-shim.so.", dir=paths.P.runtime_dir)
    os.close(fd)
    tmp = Path(tmp_str)
    try:
        if shutil.which("make") and (d / "Makefile").is_file() and os.access(d, os.W_OK):
            r = subprocess.run(["make", "-B", "-s", "-C", str(d)], capture_output=True, text=True)
            if r.returncode != 0:
                lines = (r.stderr or r.stdout).strip().splitlines()
                raise ShimBuildError("shim build failed: " + (lines[-1] if lines else f"exit {r.returncode}"))
            shutil.copyfile(d / "fontlab-text-shim.so", tmp)
        else:
            cmd = ["cc", "-O2", "-Wall", "-Wextra"]
            if platform.machine() == "x86_64":
                cmd.append("-fcf-protection=branch")
            cmd += ["-shared", "-fPIC", "-Wl,--as-needed", "-Wl,-Bsymbolic-functions",
                    "-Wl,-z,lazy", "-s", "-o", str(tmp), str(c_file), "-ldl"]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                lines = (r.stderr or r.stdout).strip().splitlines()
                raise ShimBuildError("shim build failed: " + (lines[-1] if lines else f"exit {r.returncode}"))
        os.chmod(tmp, 0o755)
        os.replace(tmp, paths.P.shim)
    except Exception:
        tmp.unlink(missing_ok=True)
        raise

    if digest := shim_source_hash(d):
        write_if_changed(paths.P.shim_stamp, digest + "\n")
    return True


def apply(state: State, shim: bool) -> bool:
    """Returns True when something changed. Without the shim, Chromium confs and LD_PRELOAD
    are removed, while session QML env vars still follow qml_native_text."""
    qml_native = state["qml_native_text"] == "on"
    p = paths.P
    if not shim:
        changed = remove(p.chromium_text_conf) | remove(p.chromium_fonts_conf)
        return changed | apply_session_env(False, qml_native=qml_native)
    text = text_conf(state)
    changed = write_if_changed(p.chromium_text_conf, text) if text else remove(p.chromium_text_conf)
    conf = fonts_conf(state)
    if conf is None:
        changed |= remove(p.chromium_fonts_conf)
    else:
        changed |= write_if_changed(p.chromium_fonts_conf, conf)
    changed |= apply_session_env(True, qml_native=qml_native)
    return changed
