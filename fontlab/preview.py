"""Chromium windows with a test page.

The live window shows the applied settings and is restarted after every apply. It gets
the shim like any other Chromium launch (preloaded here too, in case fontlab runs in a
login from before the shim was installed), so it gets the text flags and private fonts.

The comparison window shows a saved preset without applying it. It starts the browser
(chromium, or the first other one in chromium.BROWSERS) with its own fontconfig file:
the preset's render rules and font files, the user's other fontconfig files, fontlab's
installed fonts hidden, plus an isolated GLib keyfile so GTK/Chromium reads the preset's
antialiasing and hinting. When the preset changes Chromium text flags or hooks, the shim
reads the preset's values instead, stem darkening included.

Each window has its own profile under ~/.cache/fontlab/preview, so it never touches the
main browser session and the two windows are separate Chromium processes.
"""

from __future__ import annotations

import os
import re
import shutil
import signal
import subprocess
from html import escape
from pathlib import Path

from . import chromium, fontconfig, fonts, paths
from .availability import Context
from .fsutil import write_if_changed
from .settings import SETTINGS
from .state import State

SAMPLE = ("The quick brown fox jumps over the lazy dog. Sphinx of black quartz, judge my vow. "
          "il1I| 0Oo rn m cl d 1234567890")
GLYPHS = "abcdefghijklmnopqrstuvwxyz ABCDEFGHIJKLMNOPQRSTUVWXYZ &@#%*(){}[]"
ROWS = [("s11", "sans-serif 11px"), ("s12", "sans-serif 12px"), ("s13", "sans-serif 13px"),
        ("s14", "sans-serif 14px"), ("s16", "sans-serif 16px"), ("s20", "sans-serif 20px"),
        ("s14 ui", "system-ui 14px"), ("s14 arial", "Arial 14px"),
        ("s14 serif", "serif 14px"), ("s13 mono", "monospace 13px")]
BACKGROUNDS = [("black", "black #000"), ("dark", "dark grey #24272e"),
               ("white", "white #fff"), ("grey", "light grey #f0f0f0")]


def page(state: State, label: str = "current settings") -> str:
    settings = "   ".join(f"{s.key}={state[s.key]}" for s in SETTINGS)
    rows = "".join(f'<p class="{cls}" title="{label}">{escape(SAMPLE)}</p>' for cls, label in ROWS)
    rows += f'<p class="glyphs">{escape(GLYPHS)}</p>'
    panels = "".join(f'<section class="{cls}"><h2>{label}</h2>{rows}</section>'
                     for cls, label in BACKGROUNDS)
    template = (paths.DATA_DIR / "preview.html").read_text()
    return (template.replace("{{LABEL}}", escape(label)).replace("{{SETTINGS}}", escape(settings))
            .replace("{{PANELS}}", panels))


def compare_setup(state: State) -> dict[str, str]:
    """Files for showing `state` without applying it: the browser's environment.
    Builds weighted fonts if the cache does not have them, so it can take a while."""
    ctx = Context.detect()
    state, _ = ctx.effective(state)
    d = paths.P.preview_dir / "compare"
    font_dir = d / "fonts"
    shutil.rmtree(font_dir, ignore_errors=True)
    font_dir.mkdir(parents=True)

    sets = [fs for fs in fonts.plan(state) if not fs.empty]
    for family, files in fonts.realize(sets).items():
        (font_dir / family).mkdir()
        for f in files:
            (font_dir / family / f.name).symlink_to(f)

    # The user's own fontconfig files stay; fontlab's two are swapped for the preset's.
    p = paths.P
    render, web = fontconfig.confs(state, sets)
    ours = {p.render_conf.name: d / "render.conf"}
    write_if_changed(ours[p.render_conf.name], render)
    if web:
        write_if_changed(d / "web.conf", web)
        ours[p.web_conf.name] = d / "web.conf"
    own = {f.name: f for f in sorted(p.fontconfig_dir.glob("*.conf"))
           if f.name not in (p.render_conf.name, p.web_conf.name)}
    user = [path for _, path in sorted({**own, **ours}.items())]
    user_fonts_conf = p.fontconfig_dir.parent / "fonts.conf"
    if user_fonts_conf.is_file():
        # Strip any <include> of conf.d so live 70/71-fontlab-*.conf cannot override the preset.
        raw = user_fonts_conf.read_text(errors="replace")
        cleaned = re.sub(r"<include\b[^>]*>[^<]*conf\.d[^<]*</include>", "", raw)
        if cleaned != raw:
            sanitized = d / "user-fonts.conf"
            write_if_changed(sanitized, cleaned)
            user.append(sanitized)
        else:
            user.append(user_fonts_conf)
    conf = d / "fonts.conf"
    write_if_changed(conf, chromium.private_fonts_conf(
        chromium.grayscale_rule(state) + chromium.hint_rule(state) + chromium.system_ui_rule(state),
        user_confs=user, preview_fonts=font_dir))
    env = dict(os.environ, FONTCONFIG_FILE=str(conf))
    subprocess.run(["fc-cache", str(font_dir)], env=env, check=False,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    # Isolate gsettings via GLib's keyfile backend so Chromium reads the preset's
    # grayscale antialiasing and hinting instead of the live desktop's dconf (Experiment 13).
    xdg = d / "xdg"
    keyfile = xdg / "glib-2.0/settings/keyfile"
    keyfile.parent.mkdir(parents=True, exist_ok=True)
    keyfile.write_text(f"[org/gnome/desktop/interface]\n"
                       f"font-antialiasing='grayscale'\n"
                       f"font-hinting='{state['chromium_hinting']}'\n"
                       f"font-rendering='manual'\n")
    env["GSETTINGS_BACKEND"] = "keyfile"
    env["XDG_CONFIG_HOME"] = str(xdg)
    env["GTK_USE_PORTAL"] = "0"

    for key in ("LD_PRELOAD", "FONTLAB_TEXT_CONF"):
        env.pop(key, None)
    text = chromium.text_conf(state) if ctx.shim else None
    if text:                       # the shim adds the preset's flags (browser and renderers)
        (d / "chromium-text.conf").write_text(text)
        env["FONTLAB_TEXT_CONF"] = str(d / "chromium-text.conf")
        env["LD_PRELOAD"] = str(paths.P.shim)
    return env


class Preview:
    def __init__(self, name: str = "preview") -> None:
        self.name = name                  # profile folder, page file and window class
        self._proc: subprocess.Popen | None = None

    @property
    def profile(self) -> Path:
        d = paths.P.preview_dir
        return d / "profile" if self.name == "preview" else d / f"{self.name}-profile"

    @property
    def running(self) -> bool:
        return self._proc is not None and self._proc.poll() is None

    def show(self, state: State, label: str = "current settings",
             env: dict[str, str] | None = None) -> str | None:
        """(Re)start the window. Returns an error message or None. Without env it gets the
        live settings: the shim is preloaded."""
        browser = chromium.browser()
        if not browser:
            return "no Chromium-based browser found (" + ", ".join(chromium.BROWSERS) + ")"
        if env is None:
            env = dict(os.environ)
            for key in ("FONTLAB_TEXT_CONF", "FONTCONFIG_FILE"):
                env.pop(key, None)
            if paths.P.shim.exists():
                env["LD_PRELOAD"] = chromium.merged_ld_preload(os.environ.get("LD_PRELOAD"),
                                                               str(paths.P.shim))
        d = paths.P.preview_dir
        d.mkdir(parents=True, exist_ok=True)
        html = d / f"{self.name}.html"
        html.write_text(page(state, label))
        self.stop()
        self._proc = subprocess.Popen(
            [browser, f"--user-data-dir={self.profile}", "--no-first-run",
             "--no-default-browser-check", f"--class=fontlab-{self.name}", f"--app=file://{html}"],
            env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True)
        return None

    def compare(self, state: State, label: str) -> str | None:
        """Show a state that is not applied (a saved preset). Returns an error or None."""
        return self.show(state, label, env=compare_setup(state))

    def stop(self) -> None:
        if not self.running:
            self._proc = None
            return
        assert self._proc is not None
        try:
            os.killpg(self._proc.pid, signal.SIGTERM)
            self._proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            os.killpg(self._proc.pid, signal.SIGKILL)
            self._proc.wait()
        except ProcessLookupError:
            pass
        self._proc = None
