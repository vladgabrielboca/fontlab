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
CHROMIUM_DARKENING = {"off": None, "light": "0.25", "medium": "0.45", "strong": "0.70"}


@dataclass(frozen=True)
class WebFont:
    """One web_fonts choice."""
    family: str | None      # what sans-serif, Arial etc. become in fontconfig (None: no rule)
    system_ui: str | None   # what CSS system-ui becomes in Chromium (None: the GTK UI font)
    package: str | None     # font package it needs


WEB_FONTS: dict[str, WebFont] = {
    "system": WebFont(None, None, None),
    "inter": WebFont("Inter", "Inter", "inter"),
    "windows": WebFont(None, "Segoe UI", "windows"),   # Chromium only; other apps keep Inter
}


SUBPIXEL = (("antialias", ("rgb", "bgr")),)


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
    # Rendering: fontconfig (every app) and gsettings (GTK, Chromium UI).
    Setting("antialias", "Rendering", "Antialiasing", ("grayscale", "rgb", "bgr"), "grayscale",
            "grayscale: no colour fringes. rgb/bgr: subpixel text using the monitor's RGB/BGR stripes.",
            "every app"),
    Setting("hinting", "Rendering", "Desktop hinting", HINT_STYLES, "slight",
            "Grid fitting for native desktop apps (not Chromium). slight snaps vertically only. "
            "full snaps to whole pixels like Windows on hinted fonts.",
            "GTK, Qt, terminals, Firefox (Chromium uses its own below)"),
    Setting("mono_hinting", "Rendering", "Monospace hinting", HINT_STYLES, "slight",
            "Grid fitting for monospace fonts, kept apart so terminal cell widths stay stable.",
            "terminals and code editors (Chromium uses its own below)"),
    Setting("lcdfilter", "Rendering", "Desktop LCD filter", ("default", "light", "legacy", "none"), "light",
            "Subpixel fringe filter for native FreeType apps (Chromium ignores this). light: crisp "
            "with minimal fringes. none: sharpest, most fringes.",
            "GTK, Qt, terminals, Firefox (not Chromium)", active_when=SUBPIXEL),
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
            "default. inter: Inter. windows: Windows 11 fonts in Chromium, Inter elsewhere.",
            "web pages and apps asking for generic sans/system-ui"),
    Setting("vencord_fonts", "Fonts", "Discord font (Vencord)", ("off", "on"), "on",
            "on: replaces Discord's gg sans with your sans-serif and monospace via a marked block "
            "in Vencord's quickCss.css.",
            "Vesktop, Vencord, Equibop; restart the client", needs=("vencord",)),
    # Chromium & Electron: Skia text settings applied via the session preload shim.
    # Defaults match stock Linux Chromium (shim changes nothing when all are at default).
    Setting("chromium_hinting", "Chromium", "Chromium hinting", HINT_STYLES, "slight",
            "Grid fitting inside Chromium and Electron. none: smooth 2D AA matching Windows "
            "DirectWrite on Inter/web fonts. slight: snaps horizontal bars to 1px rows.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("chromium_lcd_filter", "Chromium", "Subpixel filter (RGB)", ("stock", "box", "ft-default", "cleartype"), "stock",
            "Skia's RGB subpixel filter (patched in memory). box: sharpest 1px box. ft-default: "
            "FreeType 5-tap, sharp with gentler fringes. cleartype: tight 5-tap, lowest fringe peak.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",), active_when=SUBPIXEL),
    Setting("contrast", "Chromium", "Contrast (all text)", steps(0, 1, 0.1, 1), "0.2",
            "Skia text contrast for both RGB and grayscale (mostly affects dark text on light "
            "backgrounds). 0.2 is Chromium's Linux default.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("gamma", "Chromium", "Gamma (all text)", steps(1, 2.2, 0.1, 1), "1.2",
            "Skia text gamma for both RGB and grayscale. Higher = heavier light-on-dark text, "
            "thinner dark-on-light. 1.2 is Chromium's Linux default.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("chromium_gray_gamma", "Chromium", "Grayscale-only gamma", ("match", "1.4", "1.6", "1.8", "2.0", "2.2"), "match",
            "Separate gamma for grayscale text ONLY (Electron apps and composited dark web layers), "
            "leaving RGB subpixel text untouched. 1.8 gives Windows-crisp dark mode with no fringes.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("chromium_gray_contrast", "Chromium", "Grayscale-only contrast", ("match", "0.2", "0.4", "0.6", "0.8", "1.0"), "match",
            "Separate contrast for grayscale text ONLY. Pair 0.8 with Grayscale-only gamma 1.8 "
            "so light-mode grayscale stays balanced while dark mode gets crisper.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    Setting("chromium_darkening", "Chromium", "Small-text darkening", tuple(CHROMIUM_DARKENING), "off",
            "Size-aware stem darkening in Skia for ALL fonts (including web fonts and Electron). "
            "Full at 12-14px, fading to 0 by 28px. Don't stack with high Grayscale-only gamma.",
            "Chromium browsers and Electron apps; restart the app", needs=("shim",)),
    # System: needs sudo and a new login.
    Setting("freetype_darkening", "System", "FreeType stem darkening", ("keep", "off", "cff", "all", "strong"),
            "keep", "FREETYPE_PROPERTIES in /etc/environment for native apps (ignored by Chromium). "
            "keep: leave alone. all: CFF + autofitter. strong: lucidglyph values.",
            "GTK, Qt, terminals, Firefox; needs sudo (!) and a new login"),
    Setting("qt_no_synth_bold", "System", "Qt disable fake bold", ("keep", "off", "on"), "keep",
            "QT_NO_SYNTHESIZED_BOLD=1 in /etc/environment. Fixes bold looking too heavy with "
            "variable fonts in some Qt versions. keep: leave alone.",
            "Qt apps; needs sudo (!) and a new login"),
)

BY_KEY: dict[str, Setting] = {s.key: s for s in SETTINGS}
DEFAULTS: dict[str, str] = {s.key: s.default for s in SETTINGS}
