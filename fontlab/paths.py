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
REPO_DIR = PACKAGE_DIR.parent
CHROMIUM_SRC_DIR = REPO_DIR / "chromium"
DATA_DIR = PACKAGE_DIR / "data"


def _xdg(var: str, default: Path) -> Path:
    val = os.environ.get(var, "")
    return Path(val) if val.startswith("/") else default


@dataclass(frozen=True)
class Paths:
    home: Path
    config_home: Path | None = None
    data_home: Path | None = None
    cache_home: Path | None = None

    @classmethod
    def from_env(cls) -> Paths:
        home = Path(os.environ.get("HOME", str(Path.home())))
        return cls(
            home=home,
            config_home=_xdg("XDG_CONFIG_HOME", home / ".config"),
            data_home=_xdg("XDG_DATA_HOME", home / ".local/share"),
            cache_home=_xdg("XDG_CACHE_HOME", home / ".cache"),
        )

    @property
    def config_root(self) -> Path:
        return self.config_home if self.config_home is not None else self.home / ".config"

    @property
    def data_root(self) -> Path:
        return self.data_home if self.data_home is not None else self.home / ".local/share"

    @property
    def cache_root(self) -> Path:
        return self.cache_home if self.cache_home is not None else self.home / ".cache"

    # --- inputs -------------------------------------------------------------
    @property
    def sources(self) -> Path:
        """Unmodified font files, one folder per package: 400/ the stock family,
        variable/ the variable fonts heavier weights are made from (packages.py)."""
        return self.data_root / "fontlab/sources"

    # --- state --------------------------------------------------------------
    @property
    def config_dir(self) -> Path:
        return self.config_root / "fontlab"

    @property
    def state_file(self) -> Path:
        return self.config_dir / "state.toml"

    @property
    def presets_dir(self) -> Path:
        return self.config_dir / "presets"

    # --- outputs ------------------------------------------------------------
    @property
    def installed_fonts(self) -> Path:
        return self.data_root / "fonts/fontlab"

    @property
    def fontconfig_dir(self) -> Path:
        return self.config_root / "fontconfig/conf.d"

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
    def chromium_exclude(self) -> Path:
        """Optional list of Chromium/Electron/CEF executable names or full paths
        excluded from the LD_PRELOAD shim (one per line, # comments ignored)."""
        return self.config_dir / "chromium-exclude"

    @property
    def environment_d_conf(self) -> Path:
        """Standard systemd user session drop-in (systemd.environment-generator(7)),
        loaded at login on GNOME, KDE, Sway, Hyprland, Niri, Omarchy, etc."""
        return self.config_root / "environment.d/90-fontlab.conf"

    @property
    def session_env_conf(self) -> Path:
        """Optional UWSM env file (~/.config/uwsm/env), managed when UWSM is present.
        fontlab owns one marked block in it for session environment variables."""
        return self.config_root / "uwsm/env"

    @property
    def gtk4_settings(self) -> Path:
        """GTK4 settings.ini; fontlab updates only the font rendering keys in [Settings]."""
        return self.config_root / "gtk-4.0/settings.ini"

    @property
    def runtime_dir(self) -> Path:
        """The Chromium text shim, fontlab-text-shim.so, installed by install.sh."""
        return self.data_root / "fontlab/runtime"

    @property
    def shim(self) -> Path:
        return self.runtime_dir / "fontlab-text-shim.so"

    @property
    def shim_stamp(self) -> Path:
        """SHA-256 of chromium/text-shim.c + Makefile at the last shim build."""
        return self.runtime_dir / ".shim-source.sha256"

    @property
    def venv(self) -> Path:
        """Private Python with fontTools for the builders, made when the system Python has
        none and there is no uv (toolchain.py)."""
        return self.data_root / "fontlab/venv"

    # --- cache --------------------------------------------------------------
    @property
    def cache_dir(self) -> Path:
        return self.cache_root / "fontlab"

    @property
    def builds_dir(self) -> Path:
        return self.cache_dir / "builds"

    @property
    def preview_dir(self) -> Path:
        return self.cache_dir / "preview"

    @property
    def update_cache(self) -> Path:
        """Cached remote HEAD check for origin/master (24h TTL)."""
        return self.cache_dir / "update-check.json"


ENVIRONMENT_FILE = Path("/etc/environment")
SYSTEM_FONTCONFIG_DIR = Path("/etc/fonts/conf.d")

P = Paths.from_env()


def configure(home: Path, config_home: Path | None = None,
              data_home: Path | None = None, cache_home: Path | None = None) -> None:
    """Point fontlab at another home directory (tests)."""
    global P
    P = Paths(home, config_home=config_home, data_home=data_home, cache_home=cache_home)
