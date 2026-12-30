"""Desktop-wide settings outside fontconfig.

gsettings & GTK4 settings.ini: GTK and the Chromium UI read antialiasing (always grayscale),
hinting, and font-rendering=manual from here (GNOME schema skipped where not installed).
/etc/environment: FREETYPE_PROPERTIES for FreeType apps, QT_NO_SYNTHESIZED_BOLD for Qt. Root-owned and read at
login, so changing it needs sudo and a new login.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile

from . import paths
from .fsutil import remove, write_if_changed
from .state import State

SCHEMA = "org.gnome.desktop.interface"


class DesktopError(RuntimeError):
    pass


FREETYPE = {      # "keep" is not here: fontlab then never touches /etc/environment
    "off": None,
    "cff": "cff:no-stem-darkening=0",
    "all": "cff:no-stem-darkening=0 autofitter:no-stem-darkening=0",
    # lucidglyph's line: darkening stays at 0.4 px up to 2500 and fades out by 4000,
    # where FreeType's default (…,1667,275,2333,0) fades out much sooner.
    "strong": "autofitter:no-stem-darkening=0 autofitter:darkening-parameters=500,400,1000,400,2500,400,4000,0 "
              "cff:no-stem-darkening=0 cff:darkening-parameters=500,400,1000,400,2500,400,4000,0 "
              "type1:no-stem-darkening=0 type1:darkening-parameters=500,400,1000,400,2500,400,4000,0 "
              "t1cid:no-stem-darkening=0 t1cid:darkening-parameters=500,400,1000,400,2500,400,4000,0",
    # FreeType's built-in 500 cap at small sizes (<=1000) with lucidglyph's taper.
    "strong_small": "autofitter:no-stem-darkening=0 autofitter:darkening-parameters=500,500,1000,500,2500,400,4000,0 "
                    "cff:no-stem-darkening=0 cff:darkening-parameters=500,500,1000,500,2500,400,4000,0 "
                    "type1:no-stem-darkening=0 type1:darkening-parameters=500,500,1000,500,2500,400,4000,0 "
                    "t1cid:no-stem-darkening=0 t1cid:darkening-parameters=500,500,1000,500,2500,400,4000,0",
}


# Qt apps read the font list once at start. After fontlab replaces or removes a font file,
# a long-running one (the Omarchy shell) draws that font's text with the wrong glyphs or a
# fallback (Arabic, on Omarchy) until it restarts.
SHELL_RESTART = "omarchy-restart-shell"
SHELL_NOTICE = "font files changed: press b in fontlab to restart the Omarchy shell (or: omarchy restart shell)"


def shell_restart_available() -> bool:
    return shutil.which(SHELL_RESTART) is not None


def restart_shell() -> None:
    """Raises RuntimeError with the script's message when the restart fails."""
    r = subprocess.run([SHELL_RESTART], capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        lines = (r.stderr or r.stdout).strip().splitlines()
        raise RuntimeError(lines[-1] if lines else f"{SHELL_RESTART} failed")


def gsettings_values(state: State) -> dict[str, str]:
    return {
        "font-antialiasing": "grayscale",
        "font-hinting": state["hinting"],
        "font-rendering": "manual",
    }


def gsettings_available() -> bool:
    if not shutil.which("gsettings"):
        return False
    r = subprocess.run(["gsettings", "list-keys", SCHEMA], capture_output=True, text=True)
    return r.returncode == 0 and "font-hinting" in r.stdout


def gsettings_get(key: str) -> str | None:
    """A key's value, or None when gsettings or the schema is missing."""
    if not shutil.which("gsettings"):
        return None
    r = subprocess.run(["gsettings", "get", SCHEMA, key], capture_output=True, text=True)
    return r.stdout.strip().strip("'") if r.returncode == 0 else None


def apply_gsettings(state: State) -> bool:
    """No-op on systems without GNOME's interface schema."""
    changed = False
    for key, value in gsettings_values(state).items():
        current = gsettings_get(key)
        if current is None:     # gsettings or this key is missing here
            continue
        if current != value:
            r = subprocess.run(["gsettings", "set", SCHEMA, key, value], capture_output=True, text=True)
            if r.returncode:
                raise DesktopError(f"gsettings set {SCHEMA} {key} {value} failed: "
                                   + (r.stderr.strip() or f"exit {r.returncode}"))
            changed = True
    return changed


def reset_gsettings() -> None:
    if gsettings_available():
        for key in ("font-antialiasing", "font-rgba-order", "font-hinting", "font-rendering"):
            subprocess.run(["gsettings", "reset", SCHEMA, key], check=False)


GTK4_MANAGED_KEYS = (
    "gtk-font-rendering",
    "gtk-xft-antialias",
    "gtk-xft-hinting",
    "gtk-xft-hintstyle",
    "gtk-xft-rgba",
)


def gtk4_settings_values(state: State) -> dict[str, str]:
    hinting = state["hinting"]
    return {
        "gtk-font-rendering": "manual",
        "gtk-xft-antialias": "1",
        "gtk-xft-hinting": "0" if hinting == "none" else "1",
        "gtk-xft-hintstyle": f"hint{hinting}",
        "gtk-xft-rgba": "none",
    }


def merge_gtk4_settings(current: str, values: dict[str, str] | None) -> str:
    """Update or remove fontlab's font rendering keys in [Settings] of gtk-4.0/settings.ini,
    preserving existing themes, icons, dark-mode, comments, and other sections."""
    lines = current.splitlines()
    start: int | None = None
    end = len(lines)
    for i, line in enumerate(lines):
        s = line.strip()
        if s == "[Settings]":
            start = i
        elif start is not None and s.startswith("[") and s.endswith("]"):
            end = i
            break

    if values is None:
        if start is None:
            return current
        managed = set(GTK4_MANAGED_KEYS)
        section = [
            ln for ln in lines[start + 1 : end]
            if ln.partition("=")[0].strip() not in managed
        ]
        before, after = lines[:start], lines[end:]
        if not any(ln.strip() for ln in section):
            out = before + after
        else:
            out = before + ["[Settings]"] + section + after
        if not any(ln.strip() for ln in out):
            return ""
        return "\n".join(out).rstrip() + "\n"

    if start is None:
        if lines and lines[-1].strip():
            lines.append("")
        lines.append("[Settings]")
        start = len(lines) - 1
        end = len(lines)

    section = list(lines[start + 1 : end])
    for key, val in values.items():
        pat = re.compile(rf"^\s*{re.escape(key)}\s*=")
        for idx, line in enumerate(section):
            if pat.match(line):
                section[idx] = f"{key}={val}"
                break
        else:
            section.append(f"{key}={val}")

    out = lines[: start + 1] + section + lines[end:]
    return "\n".join(out).rstrip() + "\n"


def apply_gtk4_settings(state: State) -> bool:
    """Keep ~/.config/gtk-4.0/settings.ini aligned with desktop hinting/grayscale AA and
    gtk-font-rendering=manual (GTK 4.16+ otherwise defaults to automatic/unhinted)."""
    p = paths.P.gtk4_settings
    cur = p.read_text(errors="replace") if p.exists() else ""
    new = merge_gtk4_settings(cur, gtk4_settings_values(state))
    return write_if_changed(p, new)


def reset_gtk4_settings() -> bool:
    """Remove only fontlab's font rendering keys from ~/.config/gtk-4.0/settings.ini."""
    p = paths.P.gtk4_settings
    if not p.exists():
        return False
    cur = p.read_text(errors="replace")
    new = merge_gtk4_settings(cur, None)
    if not new:
        return remove(p)
    return write_if_changed(p, new)


# Every property any FREETYPE choice sets, so switching choices removes the old ones.
OWN_PROPERTIES = ("cff:no-stem-darkening=", "cff:darkening-parameters=",
                  "autofitter:no-stem-darkening=", "autofitter:darkening-parameters=",
                  "type1:no-stem-darkening=", "type1:darkening-parameters=",
                  "t1cid:no-stem-darkening=", "t1cid:darkening-parameters=")


def merged_freetype(current: str | None, state: State) -> str | None:
    """FREETYPE_PROPERTIES with fontlab's properties set and every other one kept."""
    tokens = [t for t in (current or "").split() if not t.startswith(OWN_PROPERTIES)]
    tokens += (FREETYPE[state["freetype_darkening"]] or "").split()
    return " ".join(tokens) or None


def _desired(var: str, current: str | None, state: State) -> str | None:
    if var == "FREETYPE_PROPERTIES":
        return current if state["freetype_darkening"] == "keep" else merged_freetype(current, state)
    choice = state["qt_no_synth_bold"]
    return current if choice == "keep" else ("1" if choice == "on" else None)


MANAGED = ("FREETYPE_PROPERTIES", "QT_NO_SYNTHESIZED_BOLD")


def _parse(text: str) -> dict[str, str]:
    values = {}
    for line in text.splitlines():
        key, eq, value = line.partition("=")
        key = key.strip()
        if eq and key in MANAGED:
            values[key] = value.strip().strip('"\'')
    return values


def current_environment() -> dict[str, str]:
    """fontlab's variables in /etc/environment, without quotes."""
    if not paths.ENVIRONMENT_FILE.exists():
        return {}
    return _parse(paths.ENVIRONMENT_FILE.read_text())


def freetype_properties(state: State) -> str | None:
    """FREETYPE_PROPERTIES as /etc/environment holds it once fontlab applies (keep: as now)."""
    current = current_environment().get("FREETYPE_PROPERTIES")
    return _desired("FREETYPE_PROPERTIES", " ".join(current.split()) if current else None, state)


def environment_text(current_text: str, state: State) -> str:
    """/etc/environment with only fontlab's lines updated. Other lines stay as they are."""
    old = _parse(current_text)
    lines = [ln for ln in current_text.splitlines() if ln.partition("=")[0].strip() not in MANAGED]
    for var in MANAGED:
        value = _desired(var, old.get(var), state)
        if value:
            lines.append(f'{var}="{value}"')
    return "\n".join(lines) + "\n" if lines else ""


def environment_pending(state: State) -> bool:
    current = {k: " ".join(v.split()) for k, v in current_environment().items()}
    return any(_desired(var, current.get(var), state) != current.get(var) for var in MANAGED)


def apply_environment(state: State, interactive: bool) -> bool:
    """Write /etc/environment through sudo. Without `interactive`, only works when sudo
    needs no password. Returns True when the file now matches."""
    if not environment_pending(state):
        return True
    current = paths.ENVIRONMENT_FILE.read_text() if paths.ENVIRONMENT_FILE.exists() else ""
    with tempfile.NamedTemporaryFile("w", suffix=".environment") as tmp:
        tmp.write(environment_text(current, state))
        tmp.flush()
        cmd = ["sudo"] + ([] if interactive else ["-n"]) + \
              ["install", "-m644", tmp.name, str(paths.ENVIRONMENT_FILE)]
        result = subprocess.run(cmd, capture_output=not interactive)
    return result.returncode == 0
