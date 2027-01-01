"""Unit tests. Everything runs inside a temporary home directory; nothing here calls
gsettings, fc-cache, sudo, the network or the font builders (TempHome.fake_builder
stands in for builders/run.py)."""

from __future__ import annotations

import ctypes
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from fontlab import chromium, desktop, fontconfig, fonts, packages, paths, vencord
from fontlab import state as statefile
from fontlab.availability import Context
from fontlab.packages import BY_ID, Package, PackageError
from fontlab.settings import BY_KEY, DEFAULTS, SETTINGS


class TempHome(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.home = Path(self._tmp.name)
        paths.configure(self.home)
        self.system_fonts = self.home / "usr/share/fonts"
        self.builds: list[list[dict]] = []
        for patch in (mock.patch.object(packages, "SYSTEM_FONT_DIRS", (self.system_fonts,)),
                      mock.patch.object(fonts, "run_builder", self.fake_builder),
                      mock.patch.object(paths, "ENVIRONMENT_FILE", self.home / "etc/environment")):
            patch.start()
            self.addCleanup(patch.stop)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def fake_builder(self, stdin: str) -> None:
        """builders/run.py: "<weight> <name>" for a rebuilt face."""
        jobs = [json.loads(line) for line in (stdin or "").splitlines()]
        for j in jobs:
            text = f"{int(j['wght'])} {Path(j['src']).name}"
            Path(j["out"]).write_text(text)
        self.builds.append(jobs)

    def fake_jbm_system(self) -> Path:
        """The installed JetBrains Mono Nerd Font that jbm builds on. Returns the Regular."""
        d = self.system_fonts / "TTF"
        for name in ("JetBrainsMonoNerdFont-Regular.ttf", "JetBrainsMonoNerdFont-Italic.ttf"):
            self.fake_font(d / name, f"400 {name}")
        return d / "JetBrainsMonoNerdFont-Regular.ttf"

    def fake_font(self, path: Path, content: str = "") -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content or path.name)

    def fake_package(self, pid: str, files: list[str] = (), version="1", variable=True) -> None:
        """files go in 400/. variable: also the variable fonts heavier weights need."""
        root = paths.P.sources / pid
        for name in files:
            self.fake_font(root / "400" / name, f"400 {name}")
        if variable:
            for name in BY_ID[pid].VARIABLE:
                self.fake_font(root / "variable" / name)
        root.mkdir(parents=True, exist_ok=True)
        (root / "manifest.json").write_text(json.dumps({"version": version}))


class SettingsTest(unittest.TestCase):
    def test_defaults_are_valid_choices(self) -> None:
        for s in SETTINGS:
            self.assertIn(s.default, s.choices, s.key)


class SharedTablesTest(unittest.TestCase):
    def test_package_links(self) -> None:
        from fontlab.availability import needs, unlocks
        from fontlab.packages import unlocking
        self.assertEqual([p.id for p in unlocking("ui_weight")], ["inter"])
        self.assertEqual(needs(BY_KEY["mono_weight"]), ("jbm",))
        self.assertEqual(needs(BY_KEY["gamma"]), ("shim",))
        self.assertEqual(needs(BY_KEY["chromium_darkening"]), ("shim",))
        self.assertEqual(unlocks(BY_ID["inter"]), ["Inter weight", "web font inter"])
        self.assertEqual([p.id for p in fonts.families()], ["inter", "jbm", "googlesans"])

    def test_replace_block(self) -> None:
        import re
        from fontlab.fsutil import replace_block
        pat = re.compile(r"\n?# s\n.*?# e\n?", re.S)
        self.assertEqual(replace_block("", pat, "# s\nX\n# e\n"), "# s\nX\n# e\n")
        self.assertEqual(replace_block("a\n# s\nX\n# e\nb\n", pat, "# s\nY\n# e\n"), "a\nb\n\n# s\nY\n# e\n")
        self.assertEqual(replace_block("a\n# s\nX\n# e\n", pat, None), "a\n")
        self.assertEqual(replace_block("# s\nX\n# e\n", pat, None), "")


class StateTest(TempHome):
    def test_round_trip(self) -> None:
        st = dict(DEFAULTS, gamma="1.8", hinting="none")
        statefile.save(st)
        self.assertEqual(statefile.load(), st)

    def test_missing_file_gives_defaults(self) -> None:
        self.assertEqual(statefile.load(), DEFAULTS)

    def test_normalize_numbers(self) -> None:
        self.assertEqual(statefile.normalize("contrast", "1"), "1.0")
        self.assertEqual(statefile.normalize("gamma", "2"), "2.0")

    def test_rejects_bad_values(self) -> None:
        with self.assertRaises(statefile.StateError):
            statefile.validate("gamma", "9")
        with self.assertRaises(statefile.StateError):
            statefile.validate("nope", "1")

    def test_removed_settings_are_dropped(self) -> None:
        f = paths.P.state_file
        self.fake_font(f, 'session_shim = "on"\nsf_weight = "450"\ndarkening = "0.35"\n'
                          'hint_darkening = "medium"\nweb_fonts = "ubuntu"\ngamma = "1.3"\n'
                          'antialias = "rgb"\nlcdfilter = "light"\nchromium_lcd_filter = "box"\n'
                          'chromium_gray_gamma = "1.8"\nchromium_gray_contrast = "0.8"\n'
                          'chromium_darkening = "medium"\n')
        self.assertEqual(statefile.load(), dict(DEFAULTS, gamma="1.3"))
        statefile.save(statefile.load())
        saved = f.read_text()
        for old in statefile.REMOVED:
            self.assertNotIn(f"\n{old} =", saved)

    def test_removed_choices_load_as_their_replacement(self) -> None:
        self.assertEqual(statefile.normalize("web_fonts", "windows"), "inter")
        self.assertEqual(statefile.normalize("web_fonts", "sf"), "system")
        for old in ("light", "medium", "strong"):        # the old mask lift, not a curve
            self.assertEqual(statefile.normalize("chromium_darkening", old), "off")

    def test_presets(self) -> None:
        st = dict(DEFAULTS, gamma="1.6")
        statefile.save_preset("mac-ish", st)
        self.assertEqual(statefile.list_presets(), ["mac-ish"])
        self.assertEqual(statefile.load_preset("mac-ish"), st)
        with self.assertRaises(statefile.StateError):
            statefile.save_preset("../evil", st)


class AvailabilityTest(TempHome):
    def test_fresh_machine(self) -> None:
        ctx = Context.detect()
        self.assertEqual(ctx.setting_blocker(BY_KEY["hinting"]), None)
        self.assertIn("Inter", ctx.setting_blocker(BY_KEY["ui_weight"]))
        self.assertIn("shim", ctx.setting_blocker(BY_KEY["gamma"]))
        self.assertIn("shim", ctx.setting_blocker(BY_KEY["chromium_hinting"]))
        self.assertEqual(ctx.choices(BY_KEY["web_fonts"]), ["system"])

    def test_preset_from_another_machine_falls_back(self) -> None:
        st, notices = Context.detect().effective(dict(DEFAULTS, web_fonts="inter", ui_weight="450", hinting="full"))
        self.assertEqual((st["web_fonts"], st["ui_weight"], st["hinting"]), ("system", "400", "full"))
        self.assertEqual(len(notices), 2)

    def test_vencord_needs_a_client(self) -> None:
        self.assertIn("Vencord", Context.detect().setting_blocker(BY_KEY["vencord_fonts"]))
        (self.home / ".config/vesktop/settings").mkdir(parents=True)
        self.assertIsNone(Context.detect().setting_blocker(BY_KEY["vencord_fonts"]))

    def test_weight_choices_follow_package(self) -> None:
        ctx = Context.detect()
        self.assertEqual(ctx.choices(BY_KEY["ui_weight"]), ["400"])
        self.assertIn("Inter", ctx.choice_blocker(BY_KEY["ui_weight"], "450"))
        self.fake_package("inter", ["Inter-Regular.ttf"])
        ctx = Context.detect()
        self.assertEqual(ctx.choices(BY_KEY["ui_weight"]), list(BY_KEY["ui_weight"].choices))
        self.assertIn("inter", ctx.choices(BY_KEY["web_fonts"]))

    def test_old_manifest_still_loads(self) -> None:
        self.fake_package("inter", ["Inter-Regular.ttf"], variable=False)
        f = paths.P.sources / "inter/manifest.json"
        f.write_text(json.dumps({"version": "4.1", "weights": ["400", "450"], "replaces": [], "build": 0,
                                 "inputs": {}}))
        self.assertEqual(BY_ID["inter"].manifest(), "4.1")


class FontsTest(TempHome):
    def setUp(self) -> None:
        super().setUp()
        self.fake_package("inter", ["Inter-Regular.ttf", "Inter-Italic.ttf", "Inter-Bold.ttf"])
        self.jbm = str(self.fake_jbm_system())
        self.fake_package("jbm")
        self.fake_package("googlesans", ["GoogleSansFlex.ttf"])

    def installed(self, rel: str) -> Path:
        return paths.P.installed_fonts / rel

    def test_weight_rebuilds_regular_and_italic_only(self) -> None:
        inter = next(fs for fs in fonts.plan(dict(DEFAULTS, ui_weight="450")) if fs.family.id == "inter")
        self.assertEqual([p.name for p in inter.sources], ["Inter-Bold.ttf"])
        self.assertEqual([f.base.name for f in inter.faces], ["Inter-Regular.ttf", "Inter-Italic.ttf"])
        self.assertEqual(inter.faces[0].axes, (("opsz", 14.0),))
        stock = next(fs for fs in fonts.plan(dict(DEFAULTS)) if fs.family.id == "inter")
        self.assertEqual((len(stock.sources), stock.faces, stock.builds), (3, (), False))

    def test_one_builder_run_for_every_family(self) -> None:
        fonts.install(dict(DEFAULTS, ui_weight="450", mono_weight="475"))
        self.assertEqual(len(self.builds), 1)
        jobs = {Path(j["out"]).name: j for j in self.builds[0]}
        self.assertEqual(sorted(jobs), ["Inter-Italic.ttf", "Inter-Regular.ttf",
                                        "JetBrainsMonoNerdFont-Italic.ttf", "JetBrainsMonoNerdFont-Regular.ttf"])
        self.assertEqual(jobs["JetBrainsMonoNerdFont-Regular.ttf"]["method"], "graft")
        self.assertEqual(self.installed("inter/Inter-Bold.ttf").read_text(), "400 Inter-Bold.ttf")
        self.assertEqual(self.installed("inter/Inter-Regular.ttf").read_text(), "450 Inter-Regular.ttf")

    def test_builds_are_cached(self) -> None:
        st = dict(DEFAULTS, ui_weight="450")
        fonts.install(st)
        fonts.install(dict(DEFAULTS))
        fonts.install(st)                                   # back to 450: cached, nothing built
        self.assertEqual(len(self.builds), 1)
        self.assertEqual(self.installed("inter/Inter-Regular.ttf").read_text(), "450 Inter-Regular.ttf")

    def test_missing_package_installs_nothing(self) -> None:
        shutil.rmtree(paths.P.sources / "googlesans")
        fonts.install(dict(DEFAULTS))
        self.assertFalse(self.installed("googlesans").exists())

    def test_system_copy_installed_later_is_hidden(self) -> None:
        ttc = self.system_fonts / "inter/Inter.ttc"
        sets = fonts.install(dict(DEFAULTS))[1]
        self.assertNotIn(str(ttc), [g for fs in sets for g in fs.rejects])
        self.fake_font(ttc)                               # the distro's Inter, after fontlab's
        sets = fonts.plan(dict(DEFAULTS))
        self.assertIn(str(ttc), [g for fs in sets for g in fs.rejects])

    def test_install_replaces_whole_family(self) -> None:
        st = dict(DEFAULTS, ui_weight="450", mono_weight="475")
        changed, sets = fonts.install(st)
        self.assertTrue(changed)
        self.assertEqual(self.installed("inter/Inter-Regular.ttf").read_text(), "450 Inter-Regular.ttf")
        self.assertEqual(self.installed("inter/Inter-Bold.ttf").read_text(), "400 Inter-Bold.ttf")
        rejects = [g for fs in sets for g in fs.rejects]
        self.assertIn(self.jbm, rejects)
        self.assertEqual(self.installed("jbm/JetBrainsMonoNerdFont-Regular.ttf").read_text(),
                         "475 JetBrainsMonoNerdFont-Regular.ttf")
        self.assertFalse(fonts.install(st)[0])            # same state again: nothing to do

        changed, sets = fonts.install(dict(DEFAULTS))     # back to stock
        self.assertTrue(changed)
        self.assertEqual(self.installed("inter/Inter-Regular.ttf").read_text(), "400 Inter-Regular.ttf")
        self.assertEqual(list(self.installed("jbm").iterdir()), [])  # system font is the base: no files, no reject
        self.assertNotIn(self.jbm, [g for fs in sets for g in fs.rejects])

    def test_removing_a_package_removes_its_fonts(self) -> None:
        fonts.install(dict(DEFAULTS))
        self.assertTrue(self.installed("googlesans").exists())
        BY_ID["googlesans"].remove()
        fonts.install(dict(DEFAULTS))
        self.assertEqual(list(self.installed("googlesans").iterdir()), [])

    def test_folder_mtime_leaves_the_cached_second(self) -> None:
        # fontconfig keeps a cache while the folder mtime's whole second is unchanged.
        st = dict(DEFAULTS, ui_weight="450", mono_weight="475")
        fonts.install(st)
        dirs = [paths.P.installed_fonts, self.installed("jbm"), self.installed("inter")]
        before = {d: d.stat().st_mtime_ns // 10**9 for d in dirs}
        fonts.install(dict(DEFAULTS))                 # right away, same second
        for d in dirs:
            self.assertNotEqual(d.stat().st_mtime_ns // 10**9, before[d], d)

    def test_folders_of_dropped_packages_are_removed(self) -> None:
        fonts.install(dict(DEFAULTS))
        self.fake_font(self.installed("roboto/Roboto-Regular.ttf"))
        self.assertTrue(fonts.install(dict(DEFAULTS))[0])
        self.assertFalse(self.installed("roboto").exists())
        self.assertFalse(fonts.install(dict(DEFAULTS))[0])

    def test_google_sans_stays_stock(self) -> None:
        sets = fonts.plan(dict(DEFAULTS, ui_weight="450"))
        gs = next(fs for fs in sets if fs.family.id == "googlesans")
        self.assertEqual(gs.weight, "400")
        self.assertEqual([p.parent.name for p in gs.sources], ["400"])
        self.assertFalse(gs.empty)
        self.assertFalse(gs.builds)

    def test_reinstalled_package_is_reinstalled(self) -> None:
        fonts.install(dict(DEFAULTS))
        shutil.rmtree(paths.P.sources / "inter")
        self.fake_package("inter", ["Inter-Regular.ttf"], version="2")          # new files, new inodes
        self.assertTrue(fonts.install(dict(DEFAULTS))[0])


class LocalPackage(Package):
    id, name = "local", "Local"
    fail = False

    def build(self, stage, work, progress):
        (stage / "400").mkdir()
        (stage / "400" / "A.ttf").write_text("a")
        if self.fail:
            raise PackageError("broken")
        return "1"


class PackagesTest(TempHome):
    def test_install_is_atomic_and_read_only(self) -> None:
        pkg = LocalPackage()
        self.assertEqual(pkg.install(lambda _m: None), "1")
        self.assertEqual(pkg.base_files(), [pkg.root / "400/A.ttf"])
        self.assertEqual((pkg.root / "400/A.ttf").stat().st_mode & 0o222, 0)
        self.assertFalse((paths.P.sources / ".local.stage").exists())
        pkg.fail = True
        with self.assertRaises(PackageError):
            pkg.install(lambda _m: None)
        self.assertEqual(pkg.manifest(), "1")                        # the old install is untouched
        self.assertFalse((paths.P.sources / ".local.stage").exists())


class FontconfigTest(TempHome):
    def test_render_conf(self) -> None:
        st = dict(DEFAULTS, hinting="none", mono_hinting="slight")
        xml = fontconfig.render_conf(st, ["/x/A&B.ttf"])
        self.assertIn('<edit name="rgba" mode="assign"><const>none</const>', xml)   # always grayscale
        self.assertNotIn("lcdfilter", xml)
        self.assertIn('<bool>false</bool></edit>\n    <edit name="hintstyle" mode="assign"><const>hintnone', xml)
        self.assertIn("<const>hintslight</const>", xml)
        self.assertIn("<glob>/x/A&amp;B.ttf</glob>", xml)
        self.assertNotIn("embolden", xml)
        self.assertNotIn("Droid", xml)

    def test_darkening_rules(self) -> None:
        xml = fontconfig.render_conf(dict(DEFAULTS, freetype_darkening="strong"), [])
        self.assertIn("Font Awesome", xml)
        self.assertIn("Droid Sans Fallback", xml)
        bold = fontconfig.render_conf(dict(DEFAULTS, small_bold="on"), [])
        # fake bold comes before the icon rules, so icons win
        self.assertLess(bold.index("pixelsize"), bold.index("Icon fonts"))

    def test_google_sans_aliases(self) -> None:
        self.assertNotIn("Google Sans", fontconfig.render_conf(dict(DEFAULTS), []))
        xml = fontconfig.render_conf(dict(DEFAULTS), [], google_sans=True)
        for name in fontconfig.GOOGLE_SANS_NAMES:
            self.assertIn(f"<string>{name}</string>", xml)
        self.assertIn('binding="strong"><string>Google Sans Flex</string>', xml)

    def test_web_conf(self) -> None:
        self.assertIsNone(fontconfig.web_conf(dict(DEFAULTS)))
        self.assertIn("<string>Inter</string>", fontconfig.web_conf(dict(DEFAULTS, web_fonts="inter")))
        self.assertIn("<string>Roboto</string>", fontconfig.web_conf(dict(DEFAULTS, web_fonts="inter")))

    def test_system_rewrites_are_detected(self) -> None:
        confd = self.home / "conf.d"
        confd.mkdir()
        (confd / "50-distro.conf").write_text("""<fontconfig><match target="pattern">
          <test name="family" qual="any"><string>sans-serif</string></test>
          <edit name="family" mode="assign" binding="strong"><string>Liberation Sans</string></edit>
        </match></fontconfig>""")
        old = paths.SYSTEM_FONTCONFIG_DIR
        paths.SYSTEM_FONTCONFIG_DIR = confd
        try:
            self.assertEqual(fontconfig.system_sans_rewrites(), ["Liberation Sans"])
        finally:
            paths.SYSTEM_FONTCONFIG_DIR = old

    def test_system_rewrites_see_an_edit_behind_a_symlink(self) -> None:
        """conf.d holds symlinks: editing the target leaves the folder's mtime alone."""
        confd, avail = self.home / "conf.d", self.home / "conf.avail"
        confd.mkdir()
        avail.mkdir()
        rule = """<fontconfig><match target="pattern">
          <test name="family" qual="any"><string>sans-serif</string></test>
          <edit name="family" mode="assign" binding="strong"><string>{}</string></edit>
        </match></fontconfig>"""
        target = avail / "50-distro.conf"
        target.write_text(rule.format("Liberation Sans"))
        (confd / "50-distro.conf").symlink_to(target)
        old = paths.SYSTEM_FONTCONFIG_DIR
        paths.SYSTEM_FONTCONFIG_DIR = confd
        try:
            self.assertEqual(fontconfig.system_sans_rewrites(), ["Liberation Sans"])
            target.write_text(rule.format("Noto Sans"))
            os.utime(target, ns=(1, 1))
            self.assertEqual(fontconfig.system_sans_rewrites(), ["Noto Sans"])
        finally:
            paths.SYSTEM_FONTCONFIG_DIR = old


class ChromiumTest(TempHome):
    def ui_font(self, family: str | None):
        return mock.patch.object(chromium, "gtk_ui_family", return_value=family)

    def test_system_ui_follows_web_fonts(self) -> None:
        plain = dict(DEFAULTS)
        with self.ui_font("Adwaita Sans"):
            self.assertIsNone(chromium.fonts_conf(plain))                   # system: desktop decides
            xml = chromium.fonts_conf(dict(plain, web_fonts="inter"))
            self.assertIn("<string>Adwaita Sans</string>", xml)
            self.assertIn('binding="strong"><string>Inter</string>', xml)
            # The desktop's own config, read live, then fontlab's rules after it.
            self.assertIn(f"<include ignore_missing=\"yes\">{paths.SYSTEM_FONTCONFIG_DIR.parent}/fonts.conf</include>", xml)
            self.assertLess(xml.index("fonts.conf"), xml.index("Adwaita Sans"))
            self.assertNotIn("conf.d", xml)
        with self.ui_font("Inter"):                                         # already the web font
            self.assertIsNone(chromium.fonts_conf(dict(plain, web_fonts="inter")))
        with self.ui_font(None):                                            # no gsettings
            self.assertIsNone(chromium.fonts_conf(dict(plain, web_fonts="inter")))

    def test_chromium_hinting_can_differ(self) -> None:
        """FreeType wants full, Chromium wants slight; the second rule must win for Chromium only."""
        plain = dict(DEFAULTS)
        self.assertEqual(chromium.hint_rule(plain), "")                # defaults agree: nothing to add
        full = dict(plain, hinting="full")                             # chromium_hinting stays slight
        self.assertIn("hintslight", chromium.hint_rule(full))
        for choice in ("system", "inter"):
            xml = chromium.fonts_conf(dict(full, web_fonts=choice))
            self.assertIn("<const>hintslight</const>", xml, choice)    # override is present
        # The native side keeps its own value in 70-fontlab-render.conf (mono keeps mono_hinting).
        native = fontconfig.render_conf(dict(full), [])
        self.assertIn("<const>hintfull</const>", native)
        self.assertIn("<const>hintslight</const>", native)             # the mono rule, unchanged
        none = chromium.hint_rule(dict(plain, hinting="full", chromium_hinting="none"))
        self.assertIn('<bool>false</bool>', none)
        # Monospace in Chromium follows chromium_hinting whatever hinting is.
        mono = dict(plain, mono_hinting="full")
        self.assertIn("<const>hintslight</const>", chromium.hint_rule(mono))
        self.assertIn("<const>hintslight</const>", chromium.hint_rule(dict(mono, hinting="full")))
        # Icon fonts stay unhinted when darkening is on: their rules come after the override.
        dark = chromium.hint_rule(dict(full, freetype_darkening="all"))
        self.assertLess(dark.index("hintslight"), dark.index("Font Awesome"))
        self.assertNotIn("Font Awesome", chromium.hint_rule(full))

    def test_session_shim_env_drop_in(self) -> None:
        env_d = paths.P.environment_d_conf
        conf = paths.P.session_env_conf
        self.assertIsNone(chromium.session_env_text(False))
        self.assertIsNone(chromium.environment_d_text(False))
        self.assertFalse(chromium.apply_session_env(False))
        self.assertFalse(env_d.exists())
        self.assertFalse(conf.exists())
        # Non-UWSM Linux desktop: only ~/.config/environment.d/90-fontlab.conf is written.
        with mock.patch.object(chromium.shutil, "which", return_value=None):
            self.assertTrue(chromium.apply_session_env(True))
            self.assertTrue(env_d.exists())
            self.assertIn("fontlab-text-shim.so", env_d.read_text())
            self.assertFalse(conf.exists())
            self.assertTrue(chromium.session_env_enabled())
            self.assertFalse(chromium.apply_session_env(True))
            self.assertTrue(chromium.apply_session_env(False))
            self.assertFalse(env_d.exists())
            self.assertFalse(chromium.session_env_enabled())
        # UWSM desktop (~/.config/uwsm exists): both environment.d and uwsm/env are managed.
        conf.parent.mkdir(parents=True)
        conf.write_text("export FOO=1\n")
        self.assertTrue(chromium.apply_session_env(True))
        self.assertTrue(env_d.exists())
        text = conf.read_text()
        self.assertTrue(text.startswith("export FOO=1\n"))
        self.assertIn("fontlab-text-shim.so", text)
        self.assertTrue(chromium.session_env_enabled())
        self.assertTrue(chromium.uwsm_env_enabled())
        self.assertFalse(chromium.apply_session_env(True))
        old_block = text.replace(chromium.SESSION_START, "# fontlab start: an older first line")
        conf.write_text(old_block)                              # written by an older fontlab
        self.assertTrue(chromium.uwsm_env_enabled())
        self.assertTrue(chromium.apply_session_env(True))       # replaced, not added twice
        self.assertEqual(conf.read_text(), text)
        # The block adds the shim once, also when LD_PRELOAD already has it.
        shim = str(paths.P.runtime_dir / "fontlab-text-shim.so")
        for before, after in (("", shim), ("/o.so", f"{shim}:/o.so"), (f"{shim}:/o.so", f"{shim}:/o.so")):
            env = {"PATH": os.environ["PATH"]} | ({"LD_PRELOAD": before} if before else {})
            out = subprocess.run(["sh", "-c", f'. "{conf}"; printf %s "$LD_PRELOAD"'],
                                 env=env, capture_output=True, text=True, check=True).stdout
            self.assertEqual(out, after)
        self.assertTrue(chromium.apply_session_env(False))
        self.assertFalse(env_d.exists())
        self.assertEqual(conf.read_text(), "export FOO=1\n")
        self.assertFalse(chromium.session_env_enabled())
        conf.write_text("")
        chromium.apply_session_env(True)
        self.assertTrue(chromium.apply_session_env(False))
        self.assertFalse(conf.exists())
        self.assertFalse(env_d.exists())
        self.assertEqual(chromium.merged_ld_preload(None, "/a/fontlab-text-shim.so"), "/a/fontlab-text-shim.so")
        self.assertEqual(chromium.merged_ld_preload("/other.so", "/a/fontlab-text-shim.so"),
                         "/a/fontlab-text-shim.so:/other.so")
        self.assertEqual(chromium.merged_ld_preload("/a/fontlab-text-shim.so:/other.so", None), "/other.so")
        self.assertIsNone(chromium.merged_ld_preload("/a/fontlab-text-shim.so", None))


class ChromiumApplyTest(TempHome):
    def test_session_block_follows_the_shim(self) -> None:
        env_d = paths.P.environment_d_conf
        conf = paths.P.session_env_conf
        self.assertFalse(chromium.apply(dict(DEFAULTS), shim=False))
        self.assertFalse(env_d.exists())
        self.assertFalse(conf.exists())
        self.fake_font(paths.P.shim)
        self.assertTrue(chromium.apply(dict(DEFAULTS), shim=True))     # at the defaults too
        self.assertIn(str(paths.P.shim), env_d.read_text())
        self.assertFalse(paths.P.chromium_text_conf.exists())          # but nothing for it to add
        self.assertFalse(chromium.apply(dict(DEFAULTS), shim=True))
        self.assertTrue(chromium.apply(dict(DEFAULTS), shim=False))
        self.assertFalse(env_d.exists())
        self.assertFalse(conf.exists())

    def test_discover_apps_finds_cef_and_electron_layouts(self) -> None:
        opt = self.home / "opt"
        cef = opt / "spotify"
        cef.mkdir(parents=True)
        (cef / "icudtl.dat").write_text("")
        (cef / "libcef.so").write_bytes(b"\x7fELF" + b"\0" * 64)
        (cef / "spotify").write_bytes(b"\x7fELF" + b"\0" * 64)
        non_app = opt / "other"
        non_app.mkdir()
        (non_app / "tool").write_bytes(b"\x7fELF" + b"\0" * 64)
        found = chromium.discover_apps(roots=(opt,))
        self.assertEqual(found, [("spotify", cef / "libcef.so")])


class CompareTest(TempHome):
    def test_preset_window_uses_its_own_files(self) -> None:
        from fontlab import preview
        self.fake_package("inter", ["Inter-Regular.ttf", "Inter-Bold.ttf"])
        self.fake_font(paths.P.shim)
        self.fake_font(paths.P.fontconfig_dir / "10-mine.conf")
        self.fake_font(paths.P.web_conf)
        st = dict(DEFAULTS, ui_weight="450", web_fonts="inter", contrast="0.5")
        with mock.patch.object(preview.subprocess, "run"), \
                mock.patch.object(chromium, "gtk_ui_family", return_value="Adwaita Sans"):
            env = preview.compare_setup(st)
        d = paths.P.preview_dir / "compare"
        linked = sorted(f.name for f in (d / "fonts/inter").iterdir())
        self.assertEqual(linked, ["Inter-Bold.ttf", "Inter-Regular.ttf"])
        self.assertEqual((d / "fonts/inter/Inter-Regular.ttf").read_text(), "450 Inter-Regular.ttf")
        conf = (d / "fonts.conf").read_text()
        self.assertIn(f"<glob>{paths.P.installed_fonts}/*</glob>", conf)
        self.assertIn(f"<dir>{d / 'fonts'}</dir>", conf)
        self.assertIn(str(d / "web.conf"), conf)
        self.assertNotIn(str(paths.P.render_conf), conf)
        self.assertNotIn(str(paths.P.web_conf), conf)
        self.assertIn(str(paths.P.fontconfig_dir / "10-mine.conf"), conf)
        self.assertIn("<string>Adwaita Sans</string>", conf)               # CSS system-ui -> Inter
        self.assertEqual(env["FONTCONFIG_FILE"], str(d / "fonts.conf"))
        self.assertEqual(env["GSETTINGS_BACKEND"], "keyfile")
        self.assertEqual(env["XDG_CONFIG_HOME"], str(d / "xdg"))
        keyfile_text = (d / "xdg/glib-2.0/settings/keyfile").read_text()
        self.assertIn("font-antialiasing='grayscale'", keyfile_text)
        self.assertIn("font-rendering='manual'", keyfile_text)
        self.assertIn("CONTRAST=0.5", Path(env["FONTLAB_TEXT_CONF"]).read_text())
        self.assertEqual(env["LD_PRELOAD"], str(paths.P.shim))

    def test_default_text_values_skip_the_shim(self) -> None:
        from fontlab import preview
        with mock.patch.object(preview.subprocess, "run"), \
                mock.patch.dict(os.environ, {"LD_PRELOAD": "x.so", "FONTLAB_TEXT_CONF": "y"}):
            env = preview.compare_setup(dict(DEFAULTS))
        self.assertNotIn("LD_PRELOAD", env)
        self.assertNotIn("FONTLAB_TEXT_CONF", env)


class ShellNoticeTest(TempHome):
    def test_font_change_asks_for_a_shell_restart(self) -> None:
        from fontlab import apply as applymod
        self.fake_jbm_system()
        self.fake_package("jbm")
        with mock.patch.object(applymod, "fc_cache"), \
                mock.patch.object(applymod.chromium, "apply", return_value=False), \
                mock.patch.object(desktop, "apply_gsettings", return_value=False), \
                mock.patch.object(desktop, "environment_pending", return_value=False), \
                mock.patch.object(desktop, "shell_restart_available", return_value=True):
            report = applymod.apply(dict(DEFAULTS, mono_weight="475"))
            self.assertIn(desktop.SHELL_NOTICE, report.notices)
            report = applymod.apply(dict(DEFAULTS, mono_weight="475"))     # nothing changed
            self.assertNotIn(desktop.SHELL_NOTICE, report.notices)


class ChromiumDefaultsTest(TempHome):
    def test_chromium_values_add_nothing(self) -> None:
        self.assertIsNone(chromium.text_conf(dict(DEFAULTS)))
        self.assertIsNone(chromium.fonts_conf(dict(DEFAULTS)))
        self.assertIn("GAMMA=1.4", chromium.text_conf(dict(DEFAULTS, gamma="1.4")))

    def env(self, freetype: str | None):
        values = {"FREETYPE_PROPERTIES": freetype} if freetype else {}
        return mock.patch.object(desktop, "current_environment", return_value=values)

    def test_darkening_writes_the_curve(self) -> None:
        self.assertEqual(chromium.text_conf(dict(DEFAULTS, chromium_darkening="freetype")),
                         "CONTRAST=0.2\nGAMMA=1.2\nFREETYPE=1\nDARKEN_PARAMS=500,400,1000,275,1667,275,2333,0\n")
        self.assertIn("DARKEN_PARAMS=500,400,1000,400,2500,400,4000,0\n",
                      chromium.text_conf(dict(DEFAULTS, chromium_darkening="lucidglyph", gamma="1.0")))
        self.assertIn("DARKEN_PARAMS=500,500,1000,500,2500,400,4000,0\n",
                      chromium.text_conf(dict(DEFAULTS, chromium_darkening="strong_small", gamma="1.0")))

    def test_browser_ui_darkening_alone_writes_the_conf(self) -> None:
        self.assertEqual(chromium.text_conf(dict(DEFAULTS, browser_ui_darkening="subtle")),
                         "CONTRAST=0.2\nGAMMA=1.2\nUI_WEIGHT=475\n")
        self.assertEqual(chromium.text_conf(dict(DEFAULTS, browser_ui_darkening="medium")),
                         "CONTRAST=0.2\nGAMMA=1.2\nUI_WEIGHT=500\n")
        self.assertEqual(chromium.text_conf(dict(DEFAULTS, browser_ui_darkening="strong")),
                         "CONTRAST=0.2\nGAMMA=1.2\nUI_WEIGHT=550\n")
        self.assertTrue(chromium.text_conf(dict(DEFAULTS, chromium_darkening="lucidglyph",
                                                browser_ui_darkening="medium")).endswith(
            "DARKEN_PARAMS=500,400,1000,400,2500,400,4000,0\nUI_WEIGHT=500\n"))

    def test_browser_ui_darkening_emits_ui_var_font_for_inter(self) -> None:
        self.fake_package("inter")
        var = paths.P.sources / "inter" / "variable" / "InterVariable.ttf"
        conf = chromium.text_conf(dict(DEFAULTS, web_fonts="inter", browser_ui_darkening="subtle"))
        self.assertIn("UI_WEIGHT=475\n", conf)
        self.assertIn(f"UI_VAR_FONT={var}\n", conf)
        # Off never emits UI_VAR_FONT, even when web_fonts="inter" and chromium_darkening is on.
        off_conf = chromium.text_conf(dict(DEFAULTS, web_fonts="inter", chromium_darkening="freetype"))
        self.assertNotIn("UI_VAR_FONT=", off_conf)
        # system web_fonts never emits UI_VAR_FONT.
        sys_conf = chromium.text_conf(dict(DEFAULTS, web_fonts="system", browser_ui_darkening="medium"))
        self.assertNotIn("UI_VAR_FONT=", sys_conf)

    def test_match_follows_freetype_darkening(self) -> None:
        match = dict(DEFAULTS, chromium_darkening="match")
        strong = desktop.FREETYPE["strong"]
        with self.env(strong):
            self.assertIn("DARKEN_PARAMS=500,400,1000,400,2500,400,4000,0", chromium.text_conf(match))  # keep
            self.assertIn("DARKEN_PARAMS=500,500,1000,500,2500,400,4000,0",
                          chromium.text_conf(dict(match, freetype_darkening="strong_small")))
            self.assertIn("DARKEN_PARAMS=500,400,1000,275,1667,275,2333,0",
                          chromium.text_conf(dict(match, freetype_darkening="all")))
            self.assertIsNone(chromium.text_conf(dict(match, freetype_darkening="cff")))   # TrueType: none
            self.assertIsNone(chromium.text_conf(dict(match, freetype_darkening="off")))
        with self.env(None):
            self.assertIsNone(chromium.text_conf(match))                  # FreeType's default: off
        with self.env("autofitter:no-stem-darkening=0 autofitter:darkening-parameters=1,2"):
            self.assertIn("DARKEN_PARAMS=500,400,1000,275", chromium.text_conf(match))   # bad list

    def test_shim_default_curve_is_freetypes(self) -> None:
        import re
        from fontlab.settings import DARKEN_CURVES
        src = (Path(__file__).resolve().parent.parent / "chromium/text-shim.c").read_text()
        body = re.search(r"darken_params\[8\] = {(.*?)};", src).group(1)
        self.assertEqual(tuple(int(x) for x in body.split(",")), DARKEN_CURVES["freetype"])


class VencordTest(TempHome):
    def test_block_added_and_removed_keeping_user_css(self) -> None:
        css = self.home / ".config/vesktop/settings/quickCss.css"
        css.parent.mkdir(parents=True)
        css.write_text(".mine { color: red; }\n")
        self.assertTrue(vencord.apply({"vencord_fonts": "on"}))
        self.assertIn("--font-primary: sans-serif", css.read_text())
        self.assertIn(".mine", css.read_text())
        self.assertFalse(vencord.apply({"vencord_fonts": "on"}))      # no duplicate block
        self.assertEqual(css.read_text().count("fontlab start"), 1)
        self.assertTrue(vencord.apply({"vencord_fonts": "off"}))
        self.assertEqual(css.read_text(), ".mine { color: red; }\n")

    def test_missing_client_is_left_alone(self) -> None:
        self.assertFalse(vencord.apply({"vencord_fonts": "on"}))
        self.assertFalse((self.home / ".config/vesktop").exists())

    def test_off_never_creates_a_file(self) -> None:
        (self.home / ".config/Vencord/settings").mkdir(parents=True)
        self.assertFalse(vencord.apply({"vencord_fonts": "off"}))
        self.assertFalse((self.home / ".config/Vencord/settings/quickCss.css").exists())


class EnvironmentTest(unittest.TestCase):
    def test_only_stem_darkening_properties_change(self) -> None:
        cur = 'EDITOR=nvim\nFREETYPE_PROPERTIES="truetype:interpreter-version=35 cff:no-stem-darkening=0"\n'
        self.assertEqual(desktop.environment_text(cur, dict(DEFAULTS, freetype_darkening="off")),
                         'EDITOR=nvim\nFREETYPE_PROPERTIES="truetype:interpreter-version=35"\n')
        self.assertIn("autofitter:no-stem-darkening=0",
                      desktop.environment_text(cur, dict(DEFAULTS, freetype_darkening="all")))
        self.assertEqual(desktop.environment_text("", dict(DEFAULTS, freetype_darkening="off")), "")

    def test_strong_replaces_all_and_back(self) -> None:
        cur = 'FREETYPE_PROPERTIES="truetype:interpreter-version=35"\n'
        strong = desktop.environment_text(cur, dict(DEFAULTS, freetype_darkening="strong"))
        self.assertIn("darkening-parameters=500,400,1000,400,2500,400,4000,0", strong)
        self.assertIn("t1cid:no-stem-darkening=0", strong)
        strong_small = desktop.environment_text(cur, dict(DEFAULTS, freetype_darkening="strong_small"))
        self.assertIn("darkening-parameters=500,500,1000,500,2500,400,4000,0", strong_small)
        self.assertTrue(fontconfig.darkening_on(dict(DEFAULTS, freetype_darkening="strong_small")))
        back = desktop.environment_text(strong, dict(DEFAULTS, freetype_darkening="all"))
        self.assertEqual(back, 'FREETYPE_PROPERTIES="truetype:interpreter-version=35 '
                               'cff:no-stem-darkening=0 autofitter:no-stem-darkening=0"\n')

    def test_qt_variable(self) -> None:
        cur = 'EDITOR=nvim\nFREETYPE_PROPERTIES="x:y=1"\n'
        on = desktop.environment_text(cur, dict(DEFAULTS, qt_no_synth_bold="on"))
        self.assertEqual(on, cur + 'QT_NO_SYNTHESIZED_BOLD="1"\n')
        self.assertEqual(desktop.environment_text(on, dict(DEFAULTS, qt_no_synth_bold="keep")), on)
        self.assertEqual(desktop.environment_text(on, dict(DEFAULTS, qt_no_synth_bold="off")), cur)

    def test_keep_never_touches_the_file(self) -> None:
        self.assertFalse(desktop.environment_pending(dict(DEFAULTS)))


class SystemUpdateTest(TempHome):
    """jbm is built on the installed font when settings are applied. A system update
    gives that file a new fingerprint, and the next apply builds again."""

    def setUp(self) -> None:
        super().setUp()
        self.system = self.fake_jbm_system()
        self.fake_package("jbm")
        self.state = dict(DEFAULTS, mono_weight="475")

    def test_system_update_rebuilds(self) -> None:
        self.assertTrue(fonts.install(self.state)[0])
        self.assertFalse(fonts.install(self.state)[0])
        self.system.unlink()                     # pacman writes a new file
        self.fake_font(self.system, "v2, longer")
        self.assertTrue(fonts.install(self.state)[0])
        self.assertEqual(len(self.builds), 2)

    def test_missing_system_font_installs_nothing(self) -> None:
        shutil.rmtree(self.system_fonts)
        jbm = next(fs for fs in fonts.plan(self.state) if fs.family.id == "jbm")
        self.assertTrue(jbm.empty)
        self.assertEqual(jbm.rejects, ())


class ShimEnvironmentTest(TempHome):
    """FONTCONFIG_FILE pointing at chromium-fonts.conf is for the Chromium process only."""

    REPO = Path(__file__).resolve().parent.parent

    def setUp(self) -> None:
        super().setUp()
        self.conf = self.home / ".config/fontlab/chromium-fonts.conf"
        self.fake_font(self.conf, "<fontconfig/>")

    def env(self, **extra: str) -> dict[str, str]:
        env = {k: v for k, v in os.environ.items()
               if k not in ("FONTCONFIG_FILE", "LD_PRELOAD", "XDG_CONFIG_HOME")}
        return env | {"HOME": str(self.home)} | extra

    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_children_do_not_inherit_private_fontconfig(self) -> None:
        so = self.home / "shim.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(so),
                        str(self.REPO / "chromium/text-shim.c"), "-ldl"], check=True)
        app = self.home / "app"                  # looks like a Chromium install to the shim
        app.mkdir()
        shutil.copy2(shutil.which("sh"), app / "app")
        for n in ("icudtl.dat", "resources.pak"):
            (app / n).write_text("")
        script = ('printf "%s|" "${FONTCONFIG_FILE-unset}"; '
                  'env | grep -c "^FONTCONFIG_FILE=" || true')
        def run(**extra: str) -> str:
            r = subprocess.run([str(app / "app"), "-c", script], env=self.env(LD_PRELOAD=str(so), **extra),
                               capture_output=True, text=True)
            return r.stdout.strip()

        self.assertEqual(run(), f"{self.conf}|0")                    # app has it, child does not
        self.assertEqual(run(FONTCONFIG_FILE="/mine.conf"), "/mine.conf|1")   # user's own value stays
        xdg = self.home / "custom-xdg"
        xdg_conf = xdg / "fontlab/chromium-fonts.conf"
        self.fake_font(xdg_conf, "<fontconfig/>")
        self.assertEqual(run(XDG_CONFIG_HOME=str(xdg)), f"{xdg_conf}|0")

    @unittest.skipUnless(shutil.which("cc") and os.uname().machine == "x86_64", "needs a C compiler on x86-64")
    def test_prologue_after_a_tail_call_is_found(self) -> None:
        src, so = self.home / "t.c", self.home / "t.so"
        src.write_text(f'#include "{self.REPO / "chromium/text-shim.c"}"\n'
                       "long find(uintptr_t start, uintptr_t end, uintptr_t pc) {\n"
                       "  uint8_t *p = find_enclosing_prologue(start, end, pc);\n"
                       "  return p ? (long)((uintptr_t)p - start) : -1;\n}\n")
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(so), str(src), "-ldl"], check=True)
        find = ctypes.CDLL(str(so)).find
        find.argtypes, find.restype = [ctypes.c_size_t, ctypes.c_size_t, ctypes.c_size_t], ctypes.c_long

        def run(before: bytes, start: int = 0) -> int:
            """A function at offset 32 with `before` in front of it, looked up from inside it."""
            buf = ctypes.create_string_buffer(128)
            base = (ctypes.addressof(buf) + 15) & ~15
            ctypes.memmove(base + 32 - len(before), before + b"\x55\x48\x89\xe5", len(before) + 4)
            return find(base + start, base + 96, base + 48)

        self.assertEqual(run(b"\xcc"), 32)                      # padding
        self.assertEqual(run(b"\xe9\x10\x20\x30\x40"), 32)      # jmp rel32, no padding
        self.assertEqual(run(b"\xe8\x10\x20\x30\x40"), -1)      # neither
        self.assertEqual(run(b"\xe9\x10\x20\x30\x40", start=28), -1)   # the jmp opcode is before the segment

    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_cef_folder_counts_only_beside_its_own_app(self) -> None:
        so = self.home / "fontlab-text-shim.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(so),
                        str(self.REPO / "chromium/text-shim.c"), "-ldl"], check=True)
        d = self.home / "app"
        (d / "cef").mkdir(parents=True)
        shutil.copy2(shutil.which("env"), d / "app")
        for n in ("icudtl.dat", "libcef.so"):
            (d / "cef" / n).write_text("")
        out = subprocess.run([str(d / "app")], env=self.env(LD_PRELOAD=str(so)),
                             capture_output=True, text=True, check=True).stdout
        self.assertIn(f"FONTCONFIG_FILE={self.conf}", out)
        self.assertTrue(chromium._chromium_dir(d))
        with mock.patch.object(chromium, "SHARED_DIRS", frozenset({d})):
            self.assertFalse(chromium._chromium_dir(d))
        # The shim's own list has the same folders.
        src = (self.REPO / "chromium/text-shim.c").read_text()
        body = src.split("static int shared_dir(")[1].split("};")[0]
        self.assertEqual(set(re.findall(r'"(/[^"]+)"', body)), {str(p) for p in chromium.SHARED_DIRS})

    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_browser_gets_flags_on_its_own_command_line(self) -> None:
        so = self.home / "shim.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(so),
                        str(self.REPO / "chromium/text-shim.c"), "-ldl"], check=True)
        d = self.home / "browser"
        d.mkdir()
        for name in ("chromium", "electronapp"):          # echo, laid out like a Chromium install
            shutil.copy2(shutil.which("echo"), d / name)
        for n in ("icudtl.dat", "resources.pak"):
            (d / n).write_text("")
        text = self.home / "text.conf"
        text.write_text("CONTRAST=0.5\nGAMMA=1.3\n")
        flags = "--text-contrast=0.5 --text-gamma=1.3"

        def run(prog: str, *args: str, conf: bool = True) -> str:
            extra = {"FONTLAB_TEXT_CONF": str(text)} if conf else {}
            return subprocess.run([str(d / prog), *args], env=self.env(LD_PRELOAD=str(so), **extra),
                                  capture_output=True, text=True, check=True).stdout.strip()

        self.assertEqual(run("chromium", "a", "b"), f"a b {flags}")
        self.assertEqual(run("chromium", "a", "--", "b"), f"a {flags} -- b")      # switches end at --
        self.assertEqual(run("chromium", "--type=zygote"), "--type=zygote")      # child processes
        self.assertEqual(run("chromium", "--text-contrast=1"), "--text-contrast=1")
        self.assertEqual(run("electronapp", "a"), "a")                          # not a browser
        self.assertEqual(run("chromium", "a", conf=False), "a")                 # nothing to add
        # fontlab_probe_elf rejects non-Chromium binaries cleanly without crashing.
        ok, detail = chromium.probe_app(d / "chromium", shim_path=so)
        self.assertFalse(ok)
        self.assertIn("LCD table", detail)


class AuditFixesTest(TempHome):
    def test_prune_drops_tmp_dirs_and_does_not_count_them(self) -> None:
        b = paths.P.builds_dir
        for i in range(fonts.KEEP_BUILDS):
            (b / f"x-{i}").mkdir(parents=True)
        for i in range(3):
            (b / f"y-{i}.tmp").mkdir()
        fonts._prune_builds()
        names = sorted(d.name for d in b.iterdir())
        self.assertEqual(len(names), fonts.KEEP_BUILDS)
        self.assertFalse(any(n.endswith(".tmp") for n in names))

    def test_gsettings_skips_a_missing_key_and_sets_the_rest(self) -> None:
        calls = []
        def run(cmd, **_kw):
            calls.append(cmd[1:4])
            if cmd[1] == "get":
                ok = cmd[3] != "font-antialiasing"              # this key is not in the schema
                return subprocess.CompletedProcess(cmd, 0 if ok else 1, "'none'\n" if ok else "", "")
            return subprocess.CompletedProcess(cmd, 0, "", "")
        with mock.patch.object(desktop.shutil, "which", return_value="/usr/bin/gsettings"), \
                mock.patch.object(desktop.subprocess, "run", side_effect=run):
            self.assertTrue(desktop.apply_gsettings(dict(DEFAULTS, hinting="slight")))
        self.assertIn(["set", desktop.SCHEMA, "font-hinting"], calls)
        self.assertNotIn(["set", desktop.SCHEMA, "font-antialiasing"], calls)

    def test_gsettings_failure_is_a_desktop_error(self) -> None:
        def run(cmd, **_kw):
            if cmd[1] == "get":
                return subprocess.CompletedProcess(cmd, 0, "'rgba'\n", "")
            return subprocess.CompletedProcess(cmd, 1, "", "dconf is read-only")
        with mock.patch.object(desktop.shutil, "which", return_value="/usr/bin/gsettings"), \
                mock.patch.object(desktop.subprocess, "run", side_effect=run):
            with self.assertRaises(desktop.DesktopError):
                desktop.apply_gsettings(DEFAULTS)

    def test_small_bold_alone_does_not_reject_droid_sans(self) -> None:
        xml = fontconfig.render_conf(dict(DEFAULTS, small_bold="on"), [])
        self.assertIn("Icon fonts", xml)
        self.assertNotIn("Droid Sans Fallback", xml)
        self.assertNotIn("Droid Sans Japanese", xml)

    def test_fontset_key_includes_method_and_axes(self) -> None:
        self.fake_package("inter", ["Inter-Regular.ttf", "Inter-Italic.ttf", "Inter-Bold.ttf"])
        st = dict(DEFAULTS, ui_weight="450")
        k1 = next(fs for fs in fonts.plan(st) if fs.family.id == "inter").key
        orig = BY_ID["inter"].weight_faces
        alt = [packages.WeightFace(f.base, f.variable, f.method, (("opsz", 20.0),)) for f in orig()]
        with mock.patch.object(BY_ID["inter"], "weight_faces", return_value=alt):
            k2 = next(fs for fs in fonts.plan(st) if fs.family.id == "inter").key
        self.assertNotEqual(k1, k2)

    def test_install_restores_missing_font_files(self) -> None:
        self.fake_package("inter", ["Inter-Regular.ttf", "Inter-Bold.ttf"])
        st = dict(DEFAULTS)
        self.assertTrue(fonts.install(st)[0])
        self.assertFalse(fonts.install(st)[0])
        (paths.P.installed_fonts / "inter/Inter-Regular.ttf").unlink()
        self.assertTrue(fonts.install(st)[0])
        self.assertTrue((paths.P.installed_fonts / "inter/Inter-Regular.ttf").exists())

    def test_compare_strips_confd_include_from_user_fonts_conf(self) -> None:
        from fontlab import preview
        user_fc = paths.P.fontconfig_dir.parent / "fonts.conf"
        self.fake_font(user_fc, '<fontconfig><include ignore_missing="yes">conf.d</include><alias/></fontconfig>')
        with mock.patch.object(preview.subprocess, "run"):
            preview.compare_setup(dict(DEFAULTS))
        d = paths.P.preview_dir / "compare"
        self.assertTrue((d / "user-fonts.conf").exists())
        sanitized = (d / "user-fonts.conf").read_text()
        self.assertNotIn("conf.d", sanitized)
        self.assertIn("<alias/>", sanitized)

    def test_xdg_env_vars_redirect_paths_and_vencord(self) -> None:
        cfg, data, cache = self.home / "xdg-cfg", self.home / "xdg-data", self.home / "xdg-cache"
        with mock.patch.dict(os.environ, {"HOME": str(self.home), "XDG_CONFIG_HOME": str(cfg),
                                          "XDG_DATA_HOME": str(data), "XDG_CACHE_HOME": str(cache)}):
            p = paths.Paths.from_env()
        self.assertEqual(p.fontconfig_dir, cfg / "fontconfig/conf.d")
        self.assertEqual(p.environment_d_conf, cfg / "environment.d/90-fontlab.conf")
        self.assertEqual(p.installed_fonts, data / "fonts/fontlab")
        self.assertEqual(p.shim, data / "fontlab/runtime/fontlab-text-shim.so")
        self.assertEqual(p.builds_dir, cache / "fontlab/builds")
        paths.configure(self.home, config_home=cfg, data_home=data, cache_home=cache)
        (cfg / "vesktop/settings").mkdir(parents=True)
        self.assertEqual(vencord.css_files(), [cfg / "vesktop/settings/quickCss.css"])
        xdg_font = data / "fonts/JetBrainsMono-Regular.ttf"
        self.fake_font(xdg_font)
        self.assertIn(xdg_font, packages.find_fonts("JetBrainsMono-Regular.ttf"))

    def test_environment_parses_spaces_around_equals(self) -> None:
        cur = 'EDITOR=nvim\nFREETYPE_PROPERTIES = "cff:no-stem-darkening=0"\n'
        out = desktop.environment_text(cur, dict(DEFAULTS, freetype_darkening="off"))
        self.assertEqual(out, "EDITOR=nvim\n")

    def test_icon_rules_do_not_match_subset_latin_or_sinhala(self) -> None:
        rules = fontconfig.icon_rules()
        self.assertNotIn("0x0026", rules)
        self.assertIn("0x0041", rules)   # Latin A
        self.assertIn("0x0061", rules)   # Latin a
        self.assertIn("0x0030", rules)   # Digit 0
        self.assertIn("0x0D85", rules)   # Sinhala

    def test_chromium_fonts_conf_enforces_grayscale_when_shim_darkens(self) -> None:
        self.assertIsNone(chromium.fonts_conf(dict(DEFAULTS)))
        xml = chromium.fonts_conf(dict(DEFAULTS, chromium_darkening="freetype"))
        self.assertIsNotNone(xml)
        self.assertIn('<edit name="antialias" mode="assign"><bool>true</bool></edit>', xml)
        self.assertIn('<edit name="rgba" mode="assign"><const>none</const></edit>', xml)

    def test_chromium_darkening_emits_icon_and_droid_shields_with_keep(self) -> None:
        xml = chromium.fonts_conf(dict(DEFAULTS, freetype_darkening="keep", chromium_darkening="lucidglyph"))
        self.assertIsNotNone(xml)
        self.assertIn("Icon fonts", xml)
        self.assertIn("Material Symbols", xml)
        self.assertIn("Droid Sans Fallback", xml)
        # Also when chromium_hinting differs from desktop hinting.
        xml2 = chromium.fonts_conf(dict(DEFAULTS, freetype_darkening="keep",
                                        chromium_darkening="lucidglyph", chromium_hinting="none"))
        self.assertIn("Icon fonts", xml2)
        self.assertIn("Droid Sans Fallback", xml2)

    def test_keep_with_existing_env_darkening_emits_icon_and_droid_shields(self) -> None:
        self.fake_font(paths.ENVIRONMENT_FILE, 'FREETYPE_PROPERTIES="autofitter:no-stem-darkening=0"\n')
        self.assertTrue(fontconfig.freetype_darkening_on(dict(DEFAULTS, freetype_darkening="keep")))
        xml = fontconfig.render_conf(dict(DEFAULTS, freetype_darkening="keep"), [])
        self.assertIn("Icon fonts", xml)
        self.assertIn("Droid Sans Fallback", xml)

    def test_icon_families_use_contains_matching(self) -> None:
        rules = fontconfig.icon_rules()
        for fam in ("Symbols Nerd Font", "Material Symbols", "Material Icons", "Google Symbols"):
            self.assertIn(f'compare="contains"><string>{fam}</string>', rules)

    def test_non_x86_64_blocks_freetype_shim_hooks(self) -> None:
        self.fake_font(paths.P.shim, "so")
        with mock.patch("fontlab.availability.platform.machine", return_value="aarch64"):
            ctx = Context.detect()
        self.assertIsNone(ctx.setting_blocker(BY_KEY["gamma"]))
        self.assertIn("x86_64", ctx.setting_blocker(BY_KEY["chromium_darkening"]))
        self.assertIn("x86_64", ctx.setting_blocker(BY_KEY["browser_ui_darkening"]))
        eff, notices = ctx.effective(dict(DEFAULTS, chromium_darkening="lucidglyph", browser_ui_darkening="medium"))
        self.assertEqual(eff["chromium_darkening"], "off")
        self.assertEqual(eff["browser_ui_darkening"], "off")
        self.assertEqual(len(notices), 2)

    def test_strong_sets_cff_type1_t1cid_darkening_parameters(self) -> None:
        out = desktop.environment_text("", dict(DEFAULTS, freetype_darkening="strong"))
        for drv in ("autofitter", "cff", "type1", "t1cid"):
            self.assertIn(f"{drv}:darkening-parameters=500,400,1000,400,2500,400,4000,0", out)
        # Switching back to off removes all driver darkening-parameters.
        self.assertEqual(desktop.environment_text(out, dict(DEFAULTS, freetype_darkening="off")), "")

    def test_jbm_grafts_and_hides_all_installed_pairs(self) -> None:
        self.fake_jbm_system()
        d = self.system_fonts / "TTF"
        for name in ("JetBrainsMono-Regular.ttf", "JetBrainsMono-Italic.ttf"):
            self.fake_font(d / name, f"400 {name}")
        self.fake_package("jbm")
        jbm = next(fs for fs in fonts.plan(dict(DEFAULTS, mono_weight="475")) if fs.family.id == "jbm")
        face_names = sorted(f.base.name for f in jbm.faces)
        self.assertEqual(face_names, [
            "JetBrainsMono-Italic.ttf", "JetBrainsMono-Regular.ttf",
            "JetBrainsMonoNerdFont-Italic.ttf", "JetBrainsMonoNerdFont-Regular.ttf",
        ])
        self.assertEqual(len(jbm.rejects), 4)

    def test_realize_rebuilds_when_cached_output_missing(self) -> None:
        self.fake_package("inter", ["Inter-Regular.ttf", "Inter-Italic.ttf"])
        st = dict(DEFAULTS, ui_weight="450")
        fonts.install(st)
        self.assertEqual(len(self.builds), 1)
        # Delete the built font file while leaving .fontlab-key marker behind.
        for d in paths.P.builds_dir.iterdir():
            for f in d.glob("*.ttf"):
                f.unlink()
        shutil.rmtree(paths.P.installed_fonts)
        fonts.install(st)
        self.assertEqual(len(self.builds), 2)

    def test_system_sans_rewrites_takes_first_assigned_family_only(self) -> None:
        confd = self.home / "conf.d"
        confd.mkdir()
        (confd / "50-distro.conf").write_text("""<fontconfig><match target="pattern">
          <test name="family" qual="any"><string>sans-serif</string></test>
          <edit name="family" mode="assign" binding="strong">
            <string>Adwaita Sans</string>
            <string>DejaVu Sans</string>
          </edit>
        </match></fontconfig>""")
        with mock.patch.object(paths, "SYSTEM_FONTCONFIG_DIR", confd):
            self.assertEqual(fontconfig.system_sans_rewrites(), ["Adwaita Sans"])

    def test_gtk_ui_family_falls_back_to_gtk_settings_ini(self) -> None:
        ini = paths.P.config_root / "gtk-3.0/settings.ini"
        self.fake_font(ini, "[Settings]\ngtk-font-name=Adwaita Sans 11\n")
        with mock.patch.object(desktop, "gsettings_get", return_value=None):
            self.assertEqual(chromium.gtk_ui_family(), "Adwaita Sans")

    def test_live_preview_strips_stale_fontconfig_and_text_conf(self) -> None:
        from fontlab import preview
        self.fake_font(paths.P.shim, "so")
        captured = {}
        def fake_popen(cmd, env=None, **_kw):
            captured["env"] = env
            return mock.MagicMock(poll=lambda: None)
        with mock.patch.dict(os.environ, {"FONTLAB_TEXT_CONF": "/stale/text.conf",
                                          "FONTCONFIG_FILE": "/stale/fonts.conf"}), \
                mock.patch.object(chromium, "browser", return_value="/usr/bin/chromium"), \
                mock.patch.object(preview.subprocess, "Popen", side_effect=fake_popen):
            err = preview.Preview().show(dict(DEFAULTS))
        self.assertIsNone(err)
        self.assertNotIn("FONTLAB_TEXT_CONF", captured["env"])
        self.assertNotIn("FONTCONFIG_FILE", captured["env"])
        self.assertIn(str(paths.P.shim), captured["env"]["LD_PRELOAD"])

    def test_apply_warns_on_non_slight_hinting_and_missing_weight_sources(self) -> None:
        from fontlab import apply as applymod
        self.fake_font(paths.P.shim, "so")
        self.fake_package("inter", ["Inter-Regular.ttf"], variable=False)
        with mock.patch.object(applymod, "fc_cache"), \
                mock.patch.object(desktop, "apply_gsettings", return_value=False), \
                mock.patch.object(desktop, "environment_pending", return_value=False), \
                mock.patch.object(desktop, "shell_restart_available", return_value=False):
            report = applymod.apply(dict(DEFAULTS, ui_weight="450", hinting="full",
                                         freetype_darkening="strong",
                                         chromium_darkening="lucidglyph", chromium_hinting="none"))
        joined = "\n".join(report.notices)
        self.assertIn("ui_weight=450 could not be built", joined)
        self.assertIn("FreeType autofitter stem darkening only applies at slight hinting", joined)
        self.assertIn("chromium_darkening forces slight hinting", joined)
        self.assertIn("chromium_darkening stacks with Skia gamma/contrast", joined)
        # Pairing chromium_darkening with gamma=1.0 contrast=0.0 clears the stacking notice.
        with mock.patch.object(applymod, "fc_cache"), \
                mock.patch.object(desktop, "apply_gsettings", return_value=False), \
                mock.patch.object(desktop, "environment_pending", return_value=False), \
                mock.patch.object(desktop, "shell_restart_available", return_value=False):
            clean = applymod.apply(dict(DEFAULTS, chromium_darkening="lucidglyph", gamma="1.0", contrast="0.0"))
        self.assertNotIn("stacks with Skia gamma/contrast", "\n".join(clean.notices))

    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_shim_skips_when_text_gamma_passed_and_rejects_malformed_conf(self) -> None:
        repo = Path(__file__).resolve().parent.parent
        so = self.home / "shim.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(so),
                        str(repo / "chromium/text-shim.c"), "-ldl"], check=True)
        d = self.home / "browser"
        d.mkdir()
        shutil.copy2(shutil.which("echo"), d / "chromium")
        for n in ("icudtl.dat", "resources.pak"):
            (d / n).write_text("")
        text = self.home / "text.conf"
        text.write_text("CONTRAST=0.5\nGAMMA=1.3\n")
        base_env = {k: v for k, v in os.environ.items() if k not in ("LD_PRELOAD", "FONTCONFIG_FILE")}
        base_env.update(HOME=str(self.home), LD_PRELOAD=str(so), FONTLAB_TEXT_CONF=str(text))
        # Passing --text-gamma alone does not inject duplicate --text-gamma.
        out = subprocess.run([str(d / "chromium"), "--text-gamma=1.0"], env=base_env,
                             capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(out, "--text-gamma=1.0")
        # Malformed CONTRAST=1.2.3 is rejected.
        text.write_text("CONTRAST=1.2.3\nGAMMA=1.3\n")
        out2 = subprocess.run([str(d / "chromium"), "a"], env=base_env,
                              capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(out2, "a")


class RunningAppsStatusTest(TempHome):
    def _write_status(self, sdir: Path, proc: Path, pid: int, *, exe: str, role: str,
                      hooked: int = 1, use_ft: int = 1, ft_darken: int = 1, nc_layout: int = 1,
                      ui_weight: int = 0, bref_off: int = 0xb8, ncoords_off: int = 0xc0,
                      nc_base: int = 0x18, ft_glyphs: int = 0, skia_fallback: int = 0,
                      ui_var_glyphs: int = 0, passthrough: int = 0,
                      alive: bool = True, maps: str = "/home/u/.local/share/fontlab/runtime/fontlab-text-shim.so\n") -> Path:
        sdir.mkdir(parents=True, exist_ok=True)
        p = sdir / f"status-{pid}.bin"
        p.write_bytes(chromium._STATUS_STRUCT.pack(
            b"FLST", 1, pid, hooked, use_ft, ft_darken, nc_layout,
            ui_weight, bref_off, ncoords_off, nc_base,
            exe.encode().ljust(32, b"\0"), role.encode().ljust(16, b"\0"),
            ft_glyphs, skia_fallback, ui_var_glyphs, passthrough,
        ))
        if alive:
            pdir = proc / str(pid)
            pdir.mkdir(parents=True, exist_ok=True)
            target = self.home / "opt" / exe / exe
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("")
            (target.parent / "icudtl.dat").write_text("")
            exe_link = pdir / "exe"
            if exe_link.is_symlink() or exe_link.exists():
                exe_link.unlink()
            exe_link.symlink_to(target)
            (pdir / "maps").write_text(maps)
            (pdir / "cmdline").write_bytes(f"{target}\0".encode())
        return p

    def test_running_apps_reports_freetype_fallback_and_prunes_dead_pids(self) -> None:
        sdir = self.home / "status"
        proc = self.home / "proc"
        # Brave: browser + zygote active on FreeType
        self._write_status(sdir, proc, 100, exe="brave", role="browser", ui_weight=550,
                           ft_glyphs=412, ui_var_glyphs=198)
        self._write_status(sdir, proc, 101, exe="brave", role="zygote", ft_glyphs=2841)
        # Vesktop: hooked, but falling back to Skia (ABI mismatch)
        self._write_status(sdir, proc, 200, exe="vesktop", role="zygote", nc_layout=0, nc_base=0,
                           ft_glyphs=0, skia_fallback=318)
        # Dead PID: should be pruned
        dead = self._write_status(sdir, proc, 999, exe="oldapp", role="browser", alive=False)
        # Untracked app running without shim
        pdir = proc / "300"
        pdir.mkdir(parents=True)
        spot = self.home / "opt/spotify/spotify"
        spot.parent.mkdir(parents=True)
        spot.write_text("")
        (spot.parent / "icudtl.dat").write_text("")
        (pdir / "exe").symlink_to(spot)
        (pdir / "maps").write_text("/usr/lib/libc.so.6\n")
        (pdir / "cmdline").write_bytes(b"/opt/spotify/spotify\0")

        live = {r.name: r for r in chromium.running_apps(ft_expected=True, ui_expected=True,
                                                         status_dir=sdir, proc_root=proc)}
        self.assertFalse(dead.exists())
        self.assertTrue(live["brave"].ok)
        self.assertIn("FreeType active", live["brave"].detail)
        self.assertIn("UI: 412 glyphs (weight 550: 198)", live["brave"].detail)
        self.assertIn("pages: 2,841 glyphs", live["brave"].detail)
        self.assertIn("[smallvec+0x18]", live["brave"].detail)

        self.assertFalse(live["vesktop"].ok)
        self.assertIn("Skia (Fontations) fallback", live["vesktop"].detail)
        self.assertIn("318 fallback glyphs", live["vesktop"].detail)

        self.assertFalse(live["spotify"].ok)
        self.assertIn("shim not loaded", live["spotify"].detail)

    def test_running_apps_reports_off_and_stale_shim(self) -> None:
        sdir = self.home / "status"
        proc = self.home / "proc"
        self._write_status(sdir, proc, 110, exe="brave", role="browser", hooked=0, use_ft=0, ft_darken=0)
        live = chromium.running_apps(ft_expected=False, ui_expected=False, status_dir=sdir, proc_root=proc)
        self.assertEqual(len(live), 1)
        self.assertTrue(live[0].ok)
        self.assertIn("FreeType is off", live[0].detail)

        self._write_status(sdir, proc, 110, exe="brave", role="browser", hooked=1, use_ft=1, ft_glyphs=50,
                           maps="/home/u/.local/share/fontlab/runtime/fontlab-text-shim.so (deleted)\n")
        live2 = chromium.running_apps(ft_expected=True, ui_expected=False, status_dir=sdir, proc_root=proc)
        self.assertFalse(live2[0].ok)
        self.assertIn("older shim mapped", live2[0].detail)


class BrowserTest(unittest.TestCase):
    def pick(self, in_usr_bin: set[str], which: dict[str, str]):
        with mock.patch.object(Path, "exists", lambda p: str(p).startswith("/usr/bin/") and p.name in in_usr_bin), \
                mock.patch.object(chromium.shutil, "which", lambda a: which.get(a)):
            return chromium.browser()

    def test_usr_bin_first_then_path(self) -> None:
        self.assertEqual(self.pick({"brave-origin"}, {"chromium": "/opt/bin/chromium"}), "/usr/bin/brave-origin")
        self.assertEqual(self.pick(set(), {"vivaldi-stable": "/opt/bin/vivaldi-stable"}), "/opt/bin/vivaldi-stable")
        self.assertIsNone(self.pick(set(), {}))


class ExcludeAppsTest(TempHome):
    REPO = Path(__file__).resolve().parent.parent

    def test_load_save_toggle_and_match_exclusions(self) -> None:
        self.assertEqual(chromium.load_excluded(), [])
        self.assertTrue(chromium.add_excluded("1password"))
        self.assertFalse(chromium.add_excluded("1password"))
        self.assertTrue(paths.P.chromium_exclude.exists())
        self.assertTrue(chromium.is_excluded("1password", Path("/opt/1Password/1password")))
        self.assertFalse(chromium.is_excluded("brave", Path("/opt/brave-origin-bin/brave")))
        # Full path matching (and libcef.so sibling exe path matching)
        self.assertTrue(chromium.add_excluded("/opt/spotify/spotify"))
        self.assertTrue(chromium.is_excluded("spotify", Path("/opt/spotify/libcef.so")))
        # Toggling off removes whichever matching entry (basename or path) applies
        self.assertFalse(chromium.toggle_excluded("spotify", Path("/opt/spotify/libcef.so")))
        self.assertEqual(chromium.load_excluded(), ["1password"])
        # Removing the last entry deletes chromium-exclude
        self.assertTrue(chromium.remove_excluded("1password"))
        self.assertFalse(paths.P.chromium_exclude.exists())
        with self.assertRaises(ValueError):
            chromium.add_excluded("relative/path")
        with self.assertRaises(ValueError):
            chromium.add_excluded("#comment")

    def test_cli_exclude_and_doctor_reporting(self) -> None:
        import io
        from contextlib import redirect_stdout
        from fontlab import cli
        buf = io.StringIO()
        with redirect_stdout(buf):
            self.assertEqual(cli.main(["exclude", "add", "1password"]), 0)
        self.assertIn("excluded: 1password", buf.getvalue())
        buf = io.StringIO()
        with redirect_stdout(buf):
            self.assertEqual(cli.main(["exclude"]), 0)
        self.assertEqual(buf.getvalue().strip(), "1password")
        buf = io.StringIO()
        with redirect_stdout(buf):
            self.assertEqual(cli.main(["status"]), 0)
        self.assertIn("excluded apps", buf.getvalue())
        self.assertIn("1password", buf.getvalue())

        # Running excluded app without status file is reported ok as excluded (even if main maps shim)
        sdir = self.home / "status"
        proc = self.home / "proc"
        pdir = proc / "400"
        pdir.mkdir(parents=True)
        onep = self.home / "opt/1Password/1password"
        onep.parent.mkdir(parents=True)
        onep.write_text("")
        (onep.parent / "icudtl.dat").write_text("")
        (pdir / "exe").symlink_to(onep)
        (pdir / "maps").write_text("/home/u/.local/share/fontlab/runtime/fontlab-text-shim.so\n")
        (pdir / "cmdline").write_bytes(b"/opt/1Password/1password\0")

        live = {r.name: r for r in chromium.running_apps(ft_expected=True, ui_expected=False,
                                                         status_dir=sdir, proc_root=proc)}
        self.assertTrue(live["1password"].ok)
        self.assertIn("excluded", live["1password"].detail)

        buf = io.StringIO()
        with redirect_stdout(buf):
            self.assertEqual(cli.main(["exclude", "remove", "1password"]), 0)
        self.assertEqual(chromium.load_excluded(), [])

    def test_discover_apps_skips_chromedriver_and_crashpad(self) -> None:
        opt = self.home / "opt/helium"
        opt.mkdir(parents=True)
        (opt / "icudtl.dat").write_text("")
        # Create fake >20MB sparse ELF files
        for name in ("helium", "chromedriver", "helium_crashpad_handler"):
            p = opt / name
            with p.open("wb") as f:
                f.write(b"\x7fELF")
                f.seek(21 * 1024 * 1024)
                f.write(b"\0")
        found = chromium.discover_apps(roots=(self.home / "opt",))
        self.assertEqual(found, [("helium", opt / "helium")])

    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_shim_excludes_matching_apps_and_strips_ld_preload(self) -> None:
        so = self.home / "fontlab-text-shim.so"
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(so),
                        str(self.REPO / "chromium/text-shim.c"), "-ldl"], check=True)
        self.fake_font(paths.P.chromium_fonts_conf, "<fontconfig/>")
        text = self.home / "text.conf"
        text.write_text("CONTRAST=0.5\nGAMMA=1.3\nFREETYPE=1\n")
        d = self.home / "app"
        d.mkdir()
        # Use Python (not bash, which interposes getenv() before main()) as the fake Chromium binary.
        shutil.copy2(sys.executable, d / "chromium")
        shutil.copy2(sys.executable, d / "helium_crashpad_handler")
        for n in ("icudtl.dat", "resources.pak"):
            (d / n).write_text("")
        sdir = self.home / "status"
        sdir.mkdir()
        env = {k: v for k, v in os.environ.items()
               if k not in ("FONTCONFIG_FILE", "LD_PRELOAD", "XDG_CONFIG_HOME", "FONTLAB_STATUS_DIR")}
        env.update(HOME=str(self.home), LD_PRELOAD=str(so),
                   FONTLAB_TEXT_CONF=str(text), FONTLAB_STATUS_DIR=str(sdir))
        code = ('import os, sys; print("|".join(['
                'os.environ.get("FONTCONFIG_FILE", "unset"), '
                'os.environ.get("LD_PRELOAD", "unset"), '
                '" ".join(sys.argv[1:])]))')

        # Not excluded: gets FONTCONFIG_FILE, keeps LD_PRELOAD (FREETYPE=1), gets browser flags, writes status
        out_active = subprocess.run([str(d / "chromium"), "-c", code, "arg"], env=env,
                                    capture_output=True, text=True, check=True).stdout.strip()
        self.assertIn(str(paths.P.chromium_fonts_conf), out_active)
        self.assertIn("fontlab-text-shim.so", out_active)
        self.assertIn("--text-contrast=0.5", out_active)
        self.assertTrue(list(sdir.glob("status-*.bin")))
        for f in sdir.glob("status-*.bin"):
            f.unlink()

        # Excluded by basename: no FONTCONFIG_FILE, LD_PRELOAD stripped for children, no flags, no status file
        chromium.add_excluded("chromium")
        out_excl = subprocess.run([str(d / "chromium"), "-c", code, "arg"], env=env,
                                  capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(out_excl, "unset|unset|arg")
        self.assertEqual(list(sdir.glob("status-*.bin")), [])

        # Excluded by full path
        chromium.save_excluded([str(d / "chromium")])
        out_path = subprocess.run([str(d / "chromium"), "-c", code, "arg"], env=env,
                                  capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(out_path, "unset|unset|arg")
        self.assertEqual(list(sdir.glob("status-*.bin")), [])

        # Crashpad helper (helium_crashpad_handler) is always skipped even with empty exclude list
        chromium.save_excluded([])
        out_helper = subprocess.run([str(d / "helium_crashpad_handler"), "-c", code, "arg"], env=env,
                                    capture_output=True, text=True, check=True).stdout.strip()
        self.assertEqual(out_helper, "unset|unset|arg")
        self.assertEqual(list(sdir.glob("status-*.bin")), [])

        # Non-rendering Chromium subprocesses (--type=crashpad-handler, network --type=utility) are skipped;
        # print compositor utility subprocesses remain active.
        for extra_args in (("--type=crashpad-handler",),
                           ("--type=utility", "--utility-sub-type=network.mojom.NetworkService")):
            out_skip = subprocess.run([str(d / "chromium"), "-c", code, *extra_args], env=env,
                                      capture_output=True, text=True, check=True).stdout.strip()
            self.assertEqual(out_skip, f"unset|unset|{' '.join(extra_args)}")
            self.assertEqual(list(sdir.glob("status-*.bin")), [])
        out_print = subprocess.run(
            [str(d / "chromium"), "-c", code, "--type=utility",
             "--utility-sub-type=printing.mojom.PrintCompositor"],
            env=env, capture_output=True, text=True, check=True).stdout.strip()
        self.assertIn(str(paths.P.chromium_fonts_conf), out_print)
        self.assertTrue(list(sdir.glob("status-*.bin")))
        for f in sdir.glob("status-*.bin"):
            f.unlink()

        # ELECTRON_RUN_AS_NODE=1 skips Electron binaries (resources/app.asar) without stripping LD_PRELOAD,
        # while browsers (BROWSER_EXES) still hook even if ELECTRON_RUN_AS_NODE=1 is in the environment.
        elec = self.home / "elec"
        (elec / "resources").mkdir(parents=True)
        shutil.copy2(sys.executable, elec / "myelectron")
        for n in ("icudtl.dat", "resources.pak", "resources/app.asar"):
            (elec / n).write_text("")
        env_node = dict(env, ELECTRON_RUN_AS_NODE="1")
        out_node = subprocess.run([str(elec / "myelectron"), "-c", code, "arg"], env=env_node,
                                  capture_output=True, text=True, check=True).stdout.strip()
        self.assertTrue(out_node.startswith("unset|"))
        self.assertIn("fontlab-text-shim.so", out_node)
        self.assertEqual(list(sdir.glob("status-*.bin")), [])
        out_browser_in_node = subprocess.run([str(d / "chromium"), "-c", code, "arg"], env=env_node,
                                             capture_output=True, text=True, check=True).stdout.strip()
        self.assertIn(str(paths.P.chromium_fonts_conf), out_browser_in_node)
        self.assertTrue(list(sdir.glob("status-*.bin")))

    @unittest.skipUnless(shutil.which("cc") and os.uname().machine == "x86_64", "needs a C compiler on x86-64")
    def test_shim_rva_cache_round_trip_and_invalidation(self) -> None:
        src, so = self.home / "cache_test.c", self.home / "cache_test.so"
        src.write_text(f'#include "{self.REPO / "chromium/text-shim.c"}"\n'
                       "int test_cache(const char *dir) {\n"
                       "  setenv(\"FONTLAB_SHIM_CACHE_DIR\", dir, 1);\n"
                       "  ObjIdentity id = { SHIM_ID_BUILD_ID, 20, {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20} };\n"
                       "  ctx_bref_off = 0xb8; ctx_ncoords_off = 0xc0; ctx_nc_layout = NC_LAYOUT_SMALLVEC; ctx_nc_base = 0x18;\n"
                       "  ShimCacheEntry ent;\n"
                       "  if (read_shim_cache(&id, 0x100000, &ent)) return -1;\n"
                       "  write_shim_cache(&id, 0x100000, 2, 0x12340, 0x23450, 0x34560);\n"
                       "  if (!read_shim_cache(&id, 0x100000, &ent)) return -2;\n"
                       "  if (ent.hop != 2 || ent.gm_rva != 0x12340 || ent.gi_rva != 0x23450 || ent.vtbl_rva != 0x34560) return -3;\n"
                       "  if (ent.bref_off != 0xb8 || ent.ncoords_off != 0xc0 || ent.nc_layout != 1 || ent.nc_base != 0x18) return -4;\n"
                       "  if (read_shim_cache(&id, 0x200000, &ent)) return -5;\n"
                       "  id.bytes[0] = 99;\n"
                       "  if (read_shim_cache(&id, 0x100000, &ent)) return -6;\n"
                       "  return 0;\n"
                       "}\n")
        subprocess.run(["cc", "-O2", "-shared", "-fPIC", "-o", str(so), str(src), "-ldl"], check=True)
        fn = ctypes.CDLL(str(so)).test_cache
        fn.argtypes, fn.restype = [ctypes.c_char_p], ctypes.c_int
        cdir = self.home / "shim-cache"
        self.assertEqual(fn(os.fsencode(cdir)), 0)
        # Corrupting the cache file must fail closed cleanly.
        files = list(cdir.glob("v1-*.bin"))
        self.assertEqual(len(files), 1)
        files[0].write_bytes(b"BAD!" * 10)
        self.assertEqual(fn(os.fsencode(cdir)), 0)

    def test_tui_apps_tab_state_and_toggling(self) -> None:
        from fontlab import tui
        fake_scr = mock.MagicMock()
        scr = tui.Screen.__new__(tui.Screen)
        scr.scr = fake_scr
        scr.discovered_apps = [("brave", Path("/opt/brave/brave")), ("1password", Path("/opt/1Password/1password"))]
        scr.excluded = []
        scr.apps_loaded = True
        scr.apps_scanning = False
        scr._apps_scan_result = None
        scr.tabs = [[], [], []]
        scr.tab = 2
        scr.cursors = [1, 1, 0]
        scr.tops = [0, 0, 0]
        scr.message = ""
        scr.rebuild_apps_tab()
        self.assertEqual(len(scr.tabs[2]), 3)  # heading + 2 apps
        self.assertEqual(scr.cursor, 1)
        self.assertEqual(scr.row.name, "brave")
        scr.toggle_app(scr.row)
        self.assertEqual(chromium.load_excluded(), ["brave"])
        self.assertIn("excluded 'brave'", scr.message)
        scr.toggle_app(scr.row)
        self.assertEqual(chromium.load_excluded(), [])
        # Custom entry not in discovered apps appears under Custom exclusions
        chromium.add_excluded("custom-app")
        scr.excluded = chromium.load_excluded()
        scr.rebuild_apps_tab(select_key="custom-app")
        self.assertEqual(scr.row.name, "custom-app")
        self.assertTrue(scr.row.custom)
        scr.toggle_app(scr.row)
        self.assertEqual(chromium.load_excluded(), [])


class ClearstemImprovementsTest(TempHome):
    REPO = Path(__file__).resolve().parent.parent

    def test_qml_native_text_session_env_with_and_without_shim(self) -> None:
        env_d = paths.P.environment_d_conf
        uwsm = paths.P.session_env_conf
        uwsm.parent.mkdir(parents=True)
        uwsm.write_text("export FOO=1\n")

        # Without shim, qml_native_text=on still writes Qt Quick vars (and no LD_PRELOAD).
        st_on = dict(DEFAULTS, qml_native_text="on")
        self.assertTrue(chromium.apply(st_on, shim=False))
        self.assertFalse(chromium.session_env_enabled())
        self.assertTrue(chromium.session_qml_env_enabled())
        text = env_d.read_text()
        self.assertNotIn("LD_PRELOAD=", text)
        self.assertIn("QML_DISABLE_DISTANCEFIELD=1\n", text)
        self.assertIn("QT_SCALE_FACTOR_ROUNDING_POLICY=PassThrough\n", text)
        self.assertIn('export QML_DISABLE_DISTANCEFIELD="1"\n', uwsm.read_text())
        self.assertFalse(chromium.apply(st_on, shim=False))   # idempotent

        # With shim also installed, both LD_PRELOAD and Qt Quick vars coexist in one file/block.
        self.fake_font(paths.P.shim)
        self.assertTrue(chromium.apply(st_on, shim=True))
        self.assertTrue(chromium.session_env_enabled())
        self.assertTrue(chromium.session_qml_env_enabled())
        self.assertIn("LD_PRELOAD=", env_d.read_text())
        self.assertIn("QML_DISABLE_DISTANCEFIELD=1\n", env_d.read_text())

        # Turning qml_native_text back off keeps LD_PRELOAD and drops Qt Quick vars.
        self.assertTrue(chromium.apply(dict(DEFAULTS), shim=True))
        self.assertTrue(chromium.session_env_enabled())
        self.assertFalse(chromium.session_qml_env_enabled())
        self.assertIn("LD_PRELOAD=", env_d.read_text())
        self.assertNotIn("QML_DISABLE_DISTANCEFIELD", env_d.read_text())
        self.assertNotIn("QML_DISABLE_DISTANCEFIELD", uwsm.read_text())

        # remove_all removes everything while preserving unrelated uwsm lines.
        self.assertTrue(chromium.remove_all())
        self.assertFalse(env_d.exists())
        self.assertEqual(uwsm.read_text(), "export FOO=1\n")

    def test_gtk4_settings_ini_merge_apply_and_reset(self) -> None:
        ini = paths.P.gtk4_settings
        ini.parent.mkdir(parents=True)
        ini.write_text("[Settings]\ngtk-theme-name=Adwaita-dark\ngtk-xft-hintstyle=hintfull\n\n[Other]\nfoo=bar\n")

        self.assertTrue(desktop.apply_gtk4_settings(dict(DEFAULTS, hinting="slight")))
        content = ini.read_text()
        self.assertIn("gtk-theme-name=Adwaita-dark\n", content)
        self.assertIn("gtk-font-rendering=manual\n", content)
        self.assertIn("gtk-xft-antialias=1\n", content)
        self.assertIn("gtk-xft-hinting=1\n", content)
        self.assertIn("gtk-xft-hintstyle=hintslight\n", content)
        self.assertIn("gtk-xft-rgba=none\n", content)
        self.assertIn("[Other]\nfoo=bar\n", content)
        self.assertFalse(desktop.apply_gtk4_settings(dict(DEFAULTS, hinting="slight")))   # idempotent

        self.assertTrue(desktop.apply_gtk4_settings(dict(DEFAULTS, hinting="none")))
        self.assertIn("gtk-xft-hinting=0\n", ini.read_text())
        self.assertIn("gtk-xft-hintstyle=hintnone\n", ini.read_text())

        # Reset removes only fontlab's keys, keeping user theme and other sections.
        self.assertTrue(desktop.reset_gtk4_settings())
        after = ini.read_text()
        self.assertIn("gtk-theme-name=Adwaita-dark\n", after)
        self.assertIn("[Other]\nfoo=bar\n", after)
        for key in desktop.GTK4_MANAGED_KEYS:
            self.assertNotIn(key, after)
        self.assertFalse(desktop.reset_gtk4_settings())

        # When fontlab created the file from scratch, reset deletes it cleanly.
        ini.unlink()
        self.assertTrue(desktop.apply_gtk4_settings(dict(DEFAULTS)))
        self.assertTrue(ini.exists())
        self.assertTrue(desktop.reset_gtk4_settings())
        self.assertFalse(ini.exists())

    def test_gsettings_sets_font_rendering_manual(self) -> None:
        vals = desktop.gsettings_values(dict(DEFAULTS, hinting="slight"))
        self.assertEqual(vals["font-rendering"], "manual")
        self.assertEqual(vals["font-hinting"], "slight")
        self.assertEqual(vals["font-antialiasing"], "grayscale")

    @unittest.skipUnless(shutil.which("cc") and os.uname().machine == "x86_64", "needs a C compiler on x86-64")
    def test_trampoline_preserves_endbr64_and_uses_direct_return(self) -> None:
        src, so = self.home / "cet_test.c", self.home / "cet_test.so"
        src.write_text(f'#include "{self.REPO / "chromium/text-shim.c"}"\n'
                       "typedef int (*fn_t)(int);\n"
                       "static fn_t orig_fn = NULL;\n"
                       "static int hook_calls = 0;\n"
                       "static int my_hook(int x) { hook_calls++; return orig_fn(x) + 10; }\n"
                       "int test_cet(void) {\n"
                       "  /* Reject short endbr64 prologue (<18 bytes). */\n"
                       "  static const uint8_t short_eb[] = { 0xf3,0x0f,0x1e,0xfa, 0x55, 0x48,0x89,0xe5, 0x48,0x83,0xec,0x10, 0xc3 };\n"
                       "  if (safe_prologue_len(short_eb) != 0) return -1;\n"
                       "  /* Synthetic endbr64 target function: returns arg + 5. */\n"
                       "  static const uint8_t body[] = {\n"
                       "    0xf3,0x0f,0x1e,0xfa,       /* endbr64 (4) */\n"
                       "    0x55,                       /* push %rbp (1) */\n"
                       "    0x48,0x89,0xe5,             /* mov %rsp, %rbp (3) */\n"
                       "    0x41,0x57,                  /* push %r15 (2) */\n"
                       "    0x41,0x56,                  /* push %r14 (2) */\n"
                       "    0x41,0x55,                  /* push %r13 (2) */\n"
                       "    0x41,0x54,                  /* push %r12 (2) */\n"
                       "    0x53,                       /* push %rbx (1) */\n"
                       "    0x48,0x83,0xec,0x08,        /* sub $8, %rsp (4) -> total 21 >= 18 */\n"
                       "    0x8d,0x47,0x05,             /* lea 5(%rdi), %eax */\n"
                       "    0x48,0x83,0xc4,0x08,        /* add $8, %rsp */\n"
                       "    0x5b, 0x41,0x5c, 0x41,0x5d, 0x41,0x5e, 0x41,0x5f, 0x5d, 0xc3\n"
                       "  };\n"
                       "  size_t plen = safe_prologue_len(body);\n"
                       "  if (plen != 21) return -2;\n"
                       "  long pg = sysconf(_SC_PAGESIZE);\n"
                       "  uint8_t *code = mmap(NULL, (size_t)pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);\n"
                       "  if (code == MAP_FAILED) return -3;\n"
                       "  memcpy(code, body, sizeof body);\n"
                       "  if (mprotect(code, (size_t)pg, PROT_READ | PROT_EXEC) != 0) return -4;\n"
                       "  uint8_t *tramp = (uint8_t *)install_trampoline(code, (void *)&my_hook, (void **)&orig_fn);\n"
                       "  if (!tramp) return -5;\n"
                       "  /* endbr64 must remain intact at code[0..3] and jump start at code[4]. */\n"
                       "  if (!has_endbr64(code)) return -6;\n"
                       "  if (code[4] != 0xff || code[5] != 0x25) return -7;\n"
                       "  /* Trampoline must keep endbr64 at tramp[0..3] and return via direct jmp rel32. */\n"
                       "  if (!has_endbr64(tramp)) return -8;\n"
                       "  if (tramp[plen] != 0xe9) return -9;\n"
                       "  /* Invoking patched code runs my_hook -> orig_fn(7) + 10 == 22. */\n"
                       "  int res = ((fn_t)code)(7);\n"
                       "  munmap(tramp, (size_t)pg);\n"
                       "  munmap(code, (size_t)pg);\n"
                       "  if (hook_calls != 1 || res != 22) return -10;\n"
                       "  return 0;\n"
                       "}\n")
        subprocess.run(["cc", "-O2", "-fcf-protection=branch", "-shared", "-fPIC", "-o", str(so), str(src), "-ldl"],
                       check=True)
        fn = ctypes.CDLL(str(so)).test_cet
        fn.argtypes, fn.restype = [], ctypes.c_int
        self.assertEqual(fn(), 0)


class ShimAutoRebuildTest(TempHome):
    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_build_shim_is_atomic_idempotent_and_detects_source_edits(self) -> None:
        src = self.home / "chromium-src"
        src.mkdir()
        c_file = src / "text-shim.c"
        c_file.write_text("int fontlab_dummy(void) { return 1; }\n")

        # Not installed yet -> shim_stale is False.
        self.assertFalse(chromium.shim_stale(src))

        # Initial build installs .so and source hash stamp.
        self.assertTrue(chromium.build_shim(src))
        self.assertTrue(paths.P.shim.exists())
        self.assertTrue(paths.P.shim_stamp.exists())
        self.assertFalse(chromium.shim_stale(src))
        self.assertFalse(chromium.build_shim(src))

        # Editing the C source marks it stale; rebuild replaces by rename (new inode).
        old_ino = paths.P.shim.stat().st_ino
        c_file.write_text("int fontlab_dummy(void) { return 2; }\n")
        self.assertTrue(chromium.shim_stale(src))
        self.assertTrue(chromium.build_shim(src))
        self.assertNotEqual(paths.P.shim.stat().st_ino, old_ino)
        self.assertFalse(chromium.shim_stale(src))

        # Without stamp (installed by an older install.sh), mtime comparison catches newer source.
        paths.P.shim_stamp.unlink()
        self.assertFalse(chromium.shim_stale(src))
        later = paths.P.shim.stat().st_mtime_ns + 5_000_000_000
        os.utime(c_file, ns=(later, later))
        self.assertTrue(chromium.shim_stale(src))

    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_apply_auto_rebuilds_stale_shim_and_stays_idempotent(self) -> None:
        from fontlab import apply as applymod
        src = self.home / "chromium-src"
        src.mkdir()
        c_file = src / "text-shim.c"
        c_file.write_text("int fontlab_dummy(void) { return 1; }\n")
        chromium.build_shim(src)
        c_file.write_text("int fontlab_dummy(void) { return 2; }\n")

        with mock.patch.object(paths, "CHROMIUM_SRC_DIR", src), \
                mock.patch.object(applymod, "fc_cache"), \
                mock.patch.object(applymod.chromium, "apply", return_value=False), \
                mock.patch.object(desktop, "apply_gsettings", return_value=False), \
                mock.patch.object(desktop, "environment_pending", return_value=False), \
                mock.patch.object(desktop, "shell_restart_available", return_value=False):
            r1 = applymod.apply(dict(DEFAULTS))
            self.assertIn("shim", r1.changed)
            self.assertTrue(any("Chromium shim rebuilt" in n for n in r1.notices))
            r2 = applymod.apply(dict(DEFAULTS))
            self.assertEqual(r2.changed, [])
            self.assertEqual(r2.summary(), "already applied")


class UpdateTest(TempHome):
    def _git(self, repo: Path, *args: str) -> str:
        env = dict(os.environ,
                   GIT_AUTHOR_NAME="Test", GIT_AUTHOR_EMAIL="t@example.com",
                   GIT_COMMITTER_NAME="Test", GIT_COMMITTER_EMAIL="t@example.com")
        r = subprocess.run(["git", "-C", str(repo), *args], capture_output=True, text=True, check=True, env=env)
        return r.stdout.strip()

    def _make_repos(self) -> tuple[Path, Path, Path]:
        """Return (bare_origin, upstream_work, local_clone) all on master."""
        bare = self.home / "origin.git"
        up = self.home / "upstream"
        local = self.home / "local"
        bare.mkdir()
        self._git(bare, "init", "--bare", "-b", "master")
        up.mkdir()
        self._git(up, "init", "-b", "master")
        self._git(up, "remote", "add", "origin", str(bare))
        (up / "a.txt").write_text("v1\n")
        self._git(up, "add", "a.txt")
        self._git(up, "commit", "-m", "initial")
        self._git(up, "push", "-u", "origin", "master")
        subprocess.run(["git", "clone", "-q", str(bare), str(local)], check=True)
        return bare, up, local

    @unittest.skipUnless(shutil.which("git"), "needs git")
    def test_check_cache_ahead_and_pull_fast_forward(self) -> None:
        from fontlab import update
        _, up, local = self._make_repos()

        # Up to date initially; writes 24h cache.
        st1 = update.check_for_update(repo=local, now=1000.0)
        self.assertIsNotNone(st1)
        self.assertFalse(st1.available)
        self.assertFalse(st1.from_cache)
        self.assertTrue(paths.P.update_cache.exists())

        # Push a new commit upstream.
        (up / "a.txt").write_text("v2\n")
        self._git(up, "commit", "-am", "second commit")
        self._git(up, "push", "-q", "origin", "master")
        remote_sha = self._git(up, "rev-parse", "HEAD")

        # Within 24h TTL, passive check uses cache; force or expired TTL sees the new commit.
        cached = update.check_for_update(repo=local, now=1000.0 + 60.0)
        self.assertTrue(cached.from_cache)
        self.assertFalse(cached.available)

        forced = update.check_for_update(force=True, repo=local, now=1000.0 + 60.0)
        self.assertFalse(forced.from_cache)
        self.assertTrue(forced.available)
        self.assertEqual(forced.remote_sha, remote_sha)
        self.assertIn("press u to update", forced.notice)

        expired = update.check_for_update(repo=local, now=1000.0 + 60.0 + update.CHECK_TTL + 1.0)
        self.assertFalse(expired.from_cache)
        self.assertTrue(expired.available)

        # Dirty working tree refuses to pull.
        (local / "a.txt").write_text("dirty\n")
        with self.assertRaisesRegex(update.UpdateError, "local changes"):
            update.pull_update(repo=local)
        self._git(local, "checkout", "--", "a.txt")

        # Non-master branch refuses to pull.
        self._git(local, "checkout", "-q", "-b", "feat")
        with self.assertRaisesRegex(update.UpdateError, "branch 'feat'"):
            update.pull_update(repo=local)
        self._git(local, "checkout", "-q", "master")

        # Clean fast-forward pull succeeds and reports commits.
        res = update.pull_update(repo=local)
        self.assertTrue(res.updated)
        self.assertEqual(res.new_sha, remote_sha)
        self.assertEqual(len(res.commits), 1)
        self.assertIn("second commit", res.commits[0])
        self.assertEqual((local / "a.txt").read_text(), "v2\n")

        # Pulling again is a clean no-op.
        res2 = update.pull_update(repo=local)
        self.assertFalse(res2.updated)

        # Local unpushed commit ahead of origin/master must NOT report update available.
        (local / "a.txt").write_text("local-ahead\n")
        self._git(local, "commit", "-am", "local unpushed")
        ahead = update.check_for_update(force=True, repo=local)
        self.assertFalse(ahead.available)

        # Diverged history (both local and remote moved) refuses fast-forward.
        (up / "b.txt").write_text("upstream-diverge\n")
        self._git(up, "add", "b.txt")
        self._git(up, "commit", "-m", "upstream diverge")
        self._git(up, "push", "-q", "origin", "master")
        with self.assertRaisesRegex(update.UpdateError, "fast-forward"):
            update.pull_update(repo=local)

    def test_non_git_checkout_is_silent_passively_and_errors_on_force(self) -> None:
        from fontlab import update
        plain = self.home / "plain"
        plain.mkdir()
        self.assertIsNone(update.check_for_update(repo=plain))
        with self.assertRaisesRegex(update.UpdateError, "not a git checkout"):
            update.check_for_update(force=True, repo=plain)
        with self.assertRaisesRegex(update.UpdateError, "not a git checkout"):
            update.pull_update(repo=plain)

    def test_cli_update_check_and_pull(self) -> None:
        import io
        from contextlib import redirect_stdout
        from fontlab import cli, update
        st = update.UpdateStatus(True, "1111111" + "0" * 33, "2222222" + "0" * 33, "master", 1000.0)
        buf = io.StringIO()
        with mock.patch.object(update, "check_for_update", return_value=st), redirect_stdout(buf):
            self.assertEqual(cli.main(["update", "--check"]), 0)
        self.assertIn("update available (1111111 -> 2222222)", buf.getvalue())

        pull_res = update.PullResult(True, st.local_sha, st.remote_sha, ["2222222 fix shim"])
        buf = io.StringIO()
        with mock.patch.object(update, "pull_update", return_value=pull_res), \
                mock.patch.object(cli.subprocess, "run",
                                  return_value=subprocess.CompletedProcess([], 0)) as m_run, \
                redirect_stdout(buf):
            self.assertEqual(cli.main(["update"]), 0)
        self.assertIn("updated 1111111 -> 2222222", buf.getvalue())
        self.assertIn("2222222 fix shim", buf.getvalue())
        self.assertEqual(m_run.call_args[0][0][-2:], [str(paths.REPO_DIR / "bin/fontlab"), "apply"])

    def test_tui_update_notice_and_keybind(self) -> None:
        from fontlab import tui, update
        scr = tui.Screen.__new__(tui.Screen)
        scr.state = dict(DEFAULTS)
        scr.message = ""
        scr.update_status = None
        scr._reload_message = None

        class InlineWorker:
            pending = False
            def task(self, _label, fn):
                fn(lambda _m: None)
            def request(self, _st):
                pass

        scr.worker = InlineWorker()

        # Non-master branch must not set update_status in the TUI.
        feat_status = update.UpdateStatus(True, "a" * 40, "b" * 40, "feat", 1000.0)
        with mock.patch.object(update, "check_for_update", return_value=feat_status):
            t = tui.threading.Thread
            with mock.patch.object(tui.threading, "Thread", side_effect=lambda target, daemon: mock.Mock(start=target)):
                scr.start_update_check()
        self.assertIsNone(scr.update_status)

        # Master branch with available update sets update_status.
        master_status = update.UpdateStatus(True, "a" * 40, "b" * 40, "master", 1000.0)
        with mock.patch.object(update, "check_for_update", return_value=master_status), \
                mock.patch.object(tui.threading, "Thread", side_effect=lambda target, daemon: mock.Mock(start=target)):
            scr.start_update_check()
        self.assertEqual(scr.update_status, master_status)

        # Pressing u when updated sets _reload_message and clears update_status.
        pull_res = update.PullResult(True, "a" * 40, "b" * 40, ["bbbbbbb fix one", "ccccccc fix two"])
        with mock.patch.object(update, "pull_update", return_value=pull_res):
            scr.update_fontlab()
        self.assertIsNone(scr.update_status)
        self.assertEqual(scr._reload_message, "updated aaaaaaa → bbbbbbb (2 commits)")

        # Pressing u when already up to date shows message and does not request reload.
        scr._reload_message = None
        noop = update.PullResult(False, "b" * 40, "b" * 40, [])
        with mock.patch.object(update, "pull_update", return_value=noop), \
                mock.patch.object(chromium, "shim_stale", return_value=False):
            scr.update_fontlab()
        self.assertIsNone(scr._reload_message)
        self.assertEqual(scr.message, "already up to date (bbbbbbb)")


if __name__ == "__main__":
    unittest.main()
