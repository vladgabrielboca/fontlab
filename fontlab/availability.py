"""What can be used on this machine right now.

A setting or a choice can depend on a font package (installed with `fontlab fonts`), on
the Chromium shim (installed by install.sh) or on a Vencord client. Unavailable things
are shown greyed out, refused by `fontlab set`, and replaced by their default when a
state or preset from another machine is applied.
"""

from __future__ import annotations

from dataclasses import dataclass
import platform

from . import paths, vencord
from .packages import BY_ID, Package, unlocking
from .settings import BY_KEY, SETTINGS, WEB_FONTS, Setting
from .state import State

NAMES = {"shim": "the Chromium shim (run install.sh)",
         "vencord": "a Vencord client (Vesktop, Vencord or Equibop)"}


def needs(s: Setting) -> tuple[str, ...]:
    """What a setting needs, any one of: font package ids, "shim" or "vencord"."""
    return s.needs or tuple(p.id for p in unlocking(s.key))


X86_64_ONLY = frozenset({"chromium_darkening", "browser_ui_darkening"})


@dataclass(frozen=True)
class Context:
    manifests: dict[str, str]     # installed package id -> version
    shim: bool
    vencord: bool = False
    x86_64: bool = True

    @classmethod
    def detect(cls) -> Context:
        manifests = {p.id: m for p in BY_ID.values() if (m := p.manifest())}
        shim = paths.P.shim.exists()
        return cls(manifests, shim, bool(vencord.css_files()), platform.machine() == "x86_64")

    def has(self, need: str) -> bool:
        if need in ("shim", "vencord"):
            return getattr(self, need)
        return need in self.manifests

    @staticmethod
    def _name(need: str) -> str:
        return NAMES.get(need) or BY_ID[need].name

    def setting_blocker(self, s: Setting) -> str | None:
        if s.key in X86_64_ONLY and not self.x86_64:
            return "needs x86_64 (FreeType shim hook is x86-64 only)"
        wanted = needs(s)
        if not wanted or any(self.has(n) for n in wanted):
            return None
        return "needs " + " or ".join(self._name(n) for n in wanted)

    def choice_blocker(self, s: Setting, choice: str) -> str | None:
        if choice == s.default:
            return None
        if s.key == "web_fonts" and (need := WEB_FONTS[choice].package):
            return None if self.has(need) else f"needs {self._name(need)}"
        return self.setting_blocker(s)

    def blocker(self, key: str, value: str) -> str | None:
        s = BY_KEY[key]
        return self.setting_blocker(s) or self.choice_blocker(s, value)

    def choices(self, s: Setting) -> list[str]:
        return [c for c in s.choices if not self.choice_blocker(s, c)]

    def effective(self, state: State) -> tuple[State, list[str]]:
        """The state apply uses: unavailable values replaced by their default (with a notice)."""
        out, notices = dict(state), []
        for key, value in state.items():
            if value != BY_KEY[key].default and (reason := self.blocker(key, value)):
                out[key] = BY_KEY[key].default
                notices.append(f"{key}={value} skipped ({reason}), using {BY_KEY[key].default}")
        return out, notices


def unlocks(package: Package) -> list[str]:
    """What installing a package makes available, for the Fonts tab."""
    out = [s.label for s in SETTINGS if package in unlocking(s.key)]
    return out + [f"web font {c}" for c, w in WEB_FONTS.items() if w.package == package.id]
