"""The settings fontlab controls. Every value is a string picked from a fixed list,
so the TUI (left/right), the CLI (key=value) and the state file all work the same way.
"""

from __future__ import annotations

from dataclasses import dataclass


def steps(start: float, stop: float, step: float, digits: int) -> tuple[str, ...]:
    count = round((stop - start) / step)
    return tuple(f"{start + i * step:.{digits}f}" for i in range(count + 1))


HINT_STYLES = ("none", "slight", "medium", "full")
WEIGHTS = ("400", "430", "450", "475", "500")     # packages build every weight above 400
# chromium_darkening: off, match (follow freetype_darkening), or a FreeType curve
# (darkening-parameters). The shim widens outlines by DARKEN_AMOUNT * curve (chromium.py).
DARKEN_CURVES = {
    "freetype": (500, 400, 1000, 275, 1667, 275, 2333, 0),     # FreeType's default
    "lucidglyph": (500, 400, 1000, 400, 2500, 400, 4000, 0),   # freetype_darkening "strong"
}
DARKEN_AMOUNT = "0.28"  # matches Firefox's ink on Inter at 13-17.5px within 2% (Experiment 15)
# browser_ui_darkening: extra amount (lucidglyph curve) in a browser's own process. 0.34 on
# top of DARKEN_AMOUNT gives Adwaita Sans Regular Medium's ink at 13-15px (Experiment 16).
UI_DARKEN = {"off": None, "medium": "0.34"}


@dataclass(frozen=True)
class WebFont:
    """One web_fonts choice."""
    family: str | None      # what sans-serif, Arial etc. become in fontconfig (None: no rule)
    system_ui: str | None   # what CSS system-ui becomes in Chromium (None: the GTK UI font)
    package: str | None     # font package it needs


WEB_FONTS: dict[str, WebFont] = {
    "system": WebFont(None, None, None),
    "inter": WebFont("Inter", "Inter", "inter"),
}


@dataclass(frozen=True)
class Setting:
    key: str
    group: str
    label: str
    choices: tuple[str, ...]
    default: str
    help: str               # what the choices do
    affects: str            # which apps see it, and what it takes to see a change
    needs: tuple[str, ...] = ()     # "shim" or "vencord". Font package needs come from
                                    # packages.py (weight_key).
    # The setting only does something when each (key, values) holds. Otherwise it is
    # locked and apply uses its default (availability.py).
    active_when: tuple[tuple[str, tuple[str, ...]], ...] = ()


SETTINGS: tuple[Setting, ...] = (
    # Rendering: fontconfig (every app) and gsettings (GTK, Chromium UI). Antialiasing is
    # always grayscale.
    Setting("hinting", "Rendering", "Desktop hinting", HINT_STYLES, "slight",
            "Grid fitting for native desktop apps (not Chromium). slight snaps vertically only. "
            "full snaps to whole pixels on hinted fonts.",
            "GTK, Qt, terminals, Firefox (Chromium uses its own below)"),
    Setting("mono_hinting", "Rendering", "Monospace hinting", HINT_STYLES, "slight",
            "Grid fitting for monospace fonts, kept apart so terminal cell widths stay stable.",
            "terminals and code editors (Chromium uses its own below)"),
    Setting("small_bold", "Rendering", "GTK fake bold (<14px)", ("off", "on"), "off",
            "fontconfig synthetic bold for text smaller than 14px. Icon fonts are excluded.",
            "GTK/Pango apps only (Chromium and Qt ignore it)"),
    # Fonts: families and weights installed into ~/.local/share/fonts/fontlab.
    Setting("ui_weight", "Fonts", "Inter weight", WEIGHTS, "400",
            "Static weight built for Inter Regular and Italic. 400 = stock.",
            "every app using Inter"),
    Setting("mono_weight", "Fonts", "JetBrains Mono weight", WEIGHTS, "400",
            "Static weight built for JetBrains Mono Regular and Italic. 400 = stock.",
            "JetBrains Mono; open a new terminal window to see it"),
    Setting("web_fonts", "Fonts", "Default sans/web font", tuple(WEB_FONTS), "system",
            "What sans-serif, system-ui, Arial, Helvetica and Segoe UI resolve to. system: distro "
            "default. inter: Inter.",
            "web pages and apps asking for generic sans/system-ui"),
    Setting("vencord_fonts", "Fonts", "Discord font (Vencord)", ("off", "on"), "on",
            "on: replaces Discord's gg sans with your sans-serif and monospace via a marked block "
            "in Vencord's quickCss.css.",
            "Vesktop, Vencord, Equibop; restart the client", needs=("vencord",)),
    # Chromium & Electron: Skia text settings applied via the session preload shim.
    # Defaults match stock Linux Chromium (shim changes nothing when all are at default).
    Setting("chromium_hinting", "Chromium", "Chromium hinting", HINT_STYLES, "slight",
            "Grid fitting inside Chromium and Electron. slight: snaps horizontal bars to 1px rows, "
            "like FreeType's slight. none: smooth, unsnapped outlines.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("contrast", "Chromium", "Contrast", steps(0, 1, 0.1, 1), "0.2",
            "Skia text contrast (mostly affects dark text on light backgrounds). 0.2 is "
            "Chromium's Linux default. 0.0 blends like Firefox.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("gamma", "Chromium", "Gamma", steps(1, 2.2, 0.1, 1), "1.2",
            "Skia text gamma. Higher = heavier light-on-dark text, thinner dark-on-light. 1.2 is "
            "Chromium's Linux default. 1.0 blends like Firefox.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("chromium_darkening", "Chromium", "Stem darkening", ("off", "match", *DARKEN_CURVES), "off",
            "FreeType-style stem darkening: glyph outlines get wider before Skia draws them, so "
            "small text gets bolder without blur. match: follow FreeType stem darkening below "
            "(off unless the autofitter darkens). freetype, lucidglyph: that size curve. Pair with gamma "
            "1.0 and contrast 0.0 to match Firefox.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("browser_ui_darkening", "Chromium", "Browser UI darkening", tuple(UI_DARKEN), "off",
            "Extra stem darkening in a browser's own process only: tabs, address bar, menus. Web "
            "pages keep Stem darkening above. medium: Regular gets about as thick as Medium "
            "(Firefox and Zen use Medium there). It is widened Regular, not Medium's design.",
            "Chromium browsers (not Electron apps); restart the browser", needs=("shim",)),
    # System: needs sudo and a new login.
    Setting("freetype_darkening", "System", "FreeType stem darkening", ("keep", "off", "cff", "all", "strong"),
            "keep", "FREETYPE_PROPERTIES in /etc/environment for native apps. Chromium ignores it, "
            "except through Stem darkening = match. keep: leave alone. all: CFF + autofitter. "
            "strong: lucidglyph values.",
            "GTK, Qt, terminals, Firefox; needs sudo (!) and a new login"),
    Setting("qt_no_synth_bold", "System", "Qt disable fake bold", ("keep", "off", "on"), "keep",
            "QT_NO_SYNTHESIZED_BOLD=1 in /etc/environment. Fixes bold looking too heavy with "
            "variable fonts in some Qt versions. keep: leave alone.",
            "Qt apps; needs sudo (!) and a new login"),
)

BY_KEY: dict[str, Setting] = {s.key: s for s in SETTINGS}
DEFAULTS: dict[str, str] = {s.key: s.default for s in SETTINGS}
