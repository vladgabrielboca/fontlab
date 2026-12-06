"""Every file and directory fontlab reads or writes, in one place.

fontlab owns everything listed under "outputs" (in ~/.config/uwsm/env and Vencord's
quickCss.css, only its own marked block). Outside these it changes only the gsettings
font keys, and with sudo the FREETYPE_PROPERTIES and QT_NO_SYNTHESIZED_BOLD lines in
/etc/environment."""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path

PACKAGE_DIR = Path(__file__).resolve().parent
DATA_DIR = PACKAGE_DIR / "data"


@dataclass(frozen=True)
class Paths:
    home: Path

    # --- inputs -------------------------------------------------------------
    @property
    def sources(self) -> Path:
        """Unmodified font files, one folder per package: 400/ the stock family,
        variable/ the variable fonts heavier weights are made from (packages.py)."""
        return self.home / ".local/share/fontlab/sources"

    # --- state --------------------------------------------------------------
    @property
    def config_dir(self) -> Path:
        return self.home / ".config/fontlab"

    @property
    def state_file(self) -> Path:
        return self.config_dir / "state.toml"

    @property
    def presets_dir(self) -> Path:
        return self.config_dir / "presets"

    # --- outputs ------------------------------------------------------------
    @property
    def installed_fonts(self) -> Path:
        return self.home / ".local/share/fonts/fontlab"

    @property
    def fontconfig_dir(self) -> Path:
        return self.home / ".config/fontconfig/conf.d"

    @property
    def render_conf(self) -> Path:
        return self.fontconfig_dir / "70-fontlab-render.conf"

    @property
    def web_conf(self) -> Path:
        return self.fontconfig_dir / "71-fontlab-web.conf"

    @property
    def chromium_text_conf(self) -> Path:
        """Read by the LD_PRELOAD shim (chromium/text-shim.c)."""
        return self.config_dir / "chromium-text.conf"

    @property
    def chromium_fonts_conf(self) -> Path:
        """Private fontconfig for Chromium-family apps (see chromium.fonts_conf).
        The shim sets FONTCONFIG_FILE to it inside Chromium processes when it exists."""
        return self.config_dir / "chromium-fonts.conf"

    @property
    def environment_d_conf(self) -> Path:
        """Standard systemd user session drop-in (systemd.environment-generator(7)),
        loaded at login on GNOME, KDE, Sway, Hyprland, Niri, Omarchy, etc."""
        return self.home / ".config/environment.d/90-fontlab.conf"

    @property
    def session_env_conf(self) -> Path:
        """Optional UWSM env file (~/.config/uwsm/env), managed when UWSM is present.
        fontlab owns one marked block in it that adds the shim to LD_PRELOAD."""
        return self.home / ".config/uwsm/env"

    @property
    def runtime_dir(self) -> Path:
        """The Chromium text shim, fontlab-text-shim.so, installed by install.sh."""
        return self.home / ".local/share/fontlab/runtime"

    @property
    def shim(self) -> Path:
        return self.runtime_dir / "fontlab-text-shim.so"

    @property
    def venv(self) -> Path:
        """Private Python with fontTools for the builders, made when the system Python has
        none and there is no uv (toolchain.py)."""
        return self.home / ".local/share/fontlab/venv"

    # --- cache --------------------------------------------------------------
    @property
    def cache_dir(self) -> Path:
        return self.home / ".cache/fontlab"

    @property
    def builds_dir(self) -> Path:
        return self.cache_dir / "builds"

    @property
    def preview_dir(self) -> Path:
        return self.cache_dir / "preview"


ENVIRONMENT_FILE = Path("/etc/environment")
SYSTEM_FONTCONFIG_DIR = Path("/etc/fonts/conf.d")

P = Paths(Path(os.environ.get("HOME", str(Path.home()))))


def configure(home: Path) -> None:
    """Point fontlab at another home directory (tests)."""
    global P
    P = Paths(home)
