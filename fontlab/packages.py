"""Font packages: where each family's source files come from.

A package fills ~/.local/share/fontlab/sources/<id>/ and writes manifest.json there:

    400/        the full stock family (absent when the system font is the base)
    variable/   variable fonts that heavier Regular/Italic faces are made from

Packages only fetch stock files. fonts.py builds the chosen weight from them when
settings are applied, and caches the result.
Installs build into a stage folder and swap it in at the end, so a failed install
leaves the previous one untouched.
"""

from __future__ import annotations

import fnmatch
import json
import os
import shutil
import tempfile
import zipfile
from dataclasses import dataclass
from pathlib import Path

from . import paths
from .download import fetch
from .fsutil import replace_dir
from .toolchain import Progress
SYSTEM_FONT_DIRS = (Path("/usr/share/fonts"), Path("/usr/local/share/fonts"))


class PackageError(RuntimeError):
    pass


@dataclass(frozen=True)
class WeightFace:
    """A stock face rebuilt at the chosen weight from a variable font. The result keeps
    the base file's name. method "instance": a static instance named like the base.
    "graft": the base file with the instance's outlines (keeps Nerd Font icons)."""
    base: Path
    variable: Path
    method: str = "instance"
    axes: tuple[tuple[str, float], ...] = ()    # other axes pinned, e.g. opsz


def fingerprint(path: Path) -> str:
    """Changes whenever a package manager replaces the file (new inode, size or mtime)."""
    try:
        st = path.stat()
    except OSError:
        return ""
    return f"{st.st_ino}:{st.st_size}:{st.st_mtime_ns}"


def font_dirs() -> list[Path]:
    """System and user font folders, never fontlab's own output."""
    home = paths.P.home
    dirs = [*SYSTEM_FONT_DIRS, paths.P.data_root / "fonts", home / ".local/share/fonts", home / ".fonts"]
    return list(dict.fromkeys(dirs))


def find_fonts(*patterns: str) -> list[Path]:
    """Font files matching any of the glob patterns in any font folder, fontlab's output
    excluded. One walk for all patterns, pruning fontlab's own output directory."""
    own = paths.P.installed_fonts
    own_str = str(own)
    found: list[Path] = []
    for d in font_dirs():
        if not d.is_dir():
            continue
        for dirpath, dirnames, filenames in os.walk(d):
            if dirpath == own_str:
                dirnames[:] = []
                continue
            if dirnames:
                dirnames[:] = [dn for dn in dirnames if os.path.join(dirpath, dn) != own_str]
            for name in filenames:
                if any(fnmatch.fnmatchcase(name, pat) for pat in patterns):
                    found.append(Path(dirpath, name))
    return sorted(found)


def _extract_zip(archive: Path, dest: Path) -> Path:
    with zipfile.ZipFile(archive) as z:
        z.extractall(dest)
    return dest


class Package:
    id: str = ""
    name: str = ""
    summary: str = ""
    optional: bool = False
    weight_key: str | None = None       # setting that picks the weight; None = always 400
    VARIABLE: tuple[str, ...] = ()      # files in variable/ that heavier weights are made from

    @property
    def root(self) -> Path:
        return paths.P.sources / self.id

    def manifest(self) -> str | None:
        """The installed version, or None. Keys from older layouts in the file are ignored."""
        f = self.root / "manifest.json"
        return json.loads(f.read_text())["version"] if f.exists() else None

    @property
    def installed(self) -> bool:
        return self.manifest() is not None

    def base_files(self) -> list[Path]:
        """The stock files installed at weight 400 (none when the base is the system's copy)."""
        return sorted((self.root / "400").glob("*.[ot]tf"))

    def weight_faces(self) -> list[WeightFace]:
        """The faces that change with the weight setting. Empty when it cannot."""
        return []

    def replaces(self) -> list[str]:
        """System files hidden while this package's files are installed. Looked up at
        every apply, so a system copy installed later is hidden too."""
        return []

    def blocker(self) -> str | None:
        """Why this package cannot be installed here, or None."""
        return None

    def build(self, stage: Path, work: Path, progress: Progress) -> str:
        """Fills stage/ and returns the version string for manifest.json."""
        raise NotImplementedError

    def install(self, progress: Progress) -> str:
        reason = self.blocker()
        if reason:
            raise PackageError(f"{self.name}: {reason}")
        paths.P.sources.mkdir(parents=True, exist_ok=True)
        stage = paths.P.sources / f".{self.id}.stage"
        shutil.rmtree(stage, ignore_errors=True)
        stage.mkdir()
        paths.P.cache_dir.mkdir(parents=True, exist_ok=True)
        try:
            with tempfile.TemporaryDirectory(dir=paths.P.cache_dir, prefix=f"{self.id}-") as work:
                version = self.build(stage, Path(work), progress)
        except BaseException:
            shutil.rmtree(stage, ignore_errors=True)
            raise
        (stage / "manifest.json").write_text(json.dumps({"version": version}, indent=2) + "\n")
        for f in stage.rglob("*"):
            if f.is_file():
                f.chmod(0o444)      # installs hard-link these files; nothing may write into them
        replace_dir(stage, self.root)
        return version

    def remove(self) -> None:
        shutil.rmtree(self.root, ignore_errors=True)


class Inter(Package):
    id, name = "inter", "Inter"
    weight_key = "ui_weight"
    summary = "UI and web font, with heavier weights. Downloaded from github.com/rsms/inter."
    VERSION = "4.1"
    URL = f"https://github.com/rsms/inter/releases/download/v{VERSION}/Inter-{VERSION}.zip"
    SHA256 = "9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e"
    VARIABLE = ("InterVariable.ttf", "InterVariable-Italic.ttf")

    def build(self, stage, work, progress):
        release = _extract_zip(fetch(self.URL, work / "inter.zip", progress, self.SHA256), work / "inter")
        (stage / "400").mkdir()
        for f in (release / "extras/ttf").glob("Inter-*.ttf"):
            shutil.copy2(f, stage / "400" / f.name)
        (stage / "variable").mkdir()
        for v in self.VARIABLE:
            shutil.copy2(release / v, stage / "variable" / v)
        shutil.copy2(release / "LICENSE.txt", stage / "LICENSE.txt")
        return self.VERSION

    def weight_faces(self):
        var, opsz = self.root / "variable", (("opsz", 14.0),)
        faces = [WeightFace(self.root / "400" / "Inter-Regular.ttf", var / "InterVariable.ttf", axes=opsz),
                 WeightFace(self.root / "400" / "Inter-Italic.ttf", var / "InterVariable-Italic.ttf", axes=opsz)]
        return [f for f in faces if f.base.exists() and f.variable.exists()]

    def replaces(self):
        return [str(p) for p in find_fonts("Inter-*.[ot]tf", "InterVariable*.ttf", "Inter.ttc", "Inter.var.ttf")]


class JetBrainsMono(Package):
    id, name = "jbm", "JetBrains Mono"
    weight_key = "mono_weight"
    summary = "Heavier JetBrains Mono (or its Nerd Font) built on your installed copy."
    VERSION = "2.304"
    URL = f"https://github.com/JetBrains/JetBrainsMono/releases/download/v{VERSION}/JetBrainsMono-{VERSION}.zip"
    SHA256 = "6f6376c6ed2960ea8a963cd7387ec9d76e3f629125bc33d1fdcd7eb7012f7bbf"
    VARIABLE = ("JetBrainsMono[wght].ttf", "JetBrainsMono-Italic[wght].ttf")
    BASES = (("JetBrainsMonoNerdFont-Regular.ttf", "JetBrainsMonoNerdFont-Italic.ttf"),
             ("JetBrainsMono-Regular.ttf", "JetBrainsMono-Italic.ttf"))

    def system_file_pairs(self) -> list[tuple[Path, Path]]:
        """All installed (Regular, Italic) pairs across Nerd Font and plain JetBrains Mono."""
        italic_for = dict(self.BASES)
        by_name: dict[str, list[Path]] = {reg: [] for reg, _ in self.BASES}
        for regular in find_fonts(*italic_for):
            by_name[regular.name].append(regular)
        pairs: list[tuple[Path, Path]] = []
        for regular_name, italic_name in self.BASES:
            for regular in by_name[regular_name]:
                italic = regular.parent / italic_name
                if italic.exists():
                    pairs.append((regular, italic))
        return pairs

    def system_files(self) -> tuple[Path, Path] | None:
        pairs = self.system_file_pairs()
        return pairs[0] if pairs else None

    def blocker(self):
        return None if self.system_files() else "JetBrains Mono (static Regular/Italic) is not installed"

    def build(self, stage, work, progress):
        release = _extract_zip(fetch(self.URL, work / "jbm.zip", progress, self.SHA256), work / "jbm")
        (stage / "variable").mkdir()
        for v in self.VARIABLE:
            shutil.copy2(release / "fonts/variable" / v, stage / "variable" / v)
        if (release / "OFL.txt").exists():
            shutil.copy2(release / "OFL.txt", stage / "OFL.txt")
        return self.VERSION

    def weight_faces(self):
        """Grafted onto every installed copy (Nerd Font and plain), read when settings are
        applied: a system update changes its fingerprint, and fontlab rebuilds on the next apply."""
        var = self.root / "variable"
        seen: set[str] = set()
        faces: list[WeightFace] = []
        for pair in self.system_file_pairs():
            if pair[0].name in seen:
                continue
            seen.add(pair[0].name)
            for base, v in zip(pair, self.VARIABLE):
                vf = var / v
                if vf.exists():
                    faces.append(WeightFace(base, vf, "graft"))
        return faces

    def replaces(self):
        return [str(f) for pair in self.system_file_pairs() for f in pair]


class GoogleSansFlex(Package):
    id, name = "googlesans", "Google Sans Flex"
    summary = ("Fills in for Google Sans when Google's pages don't load it (search titles). "
               "Stock weight. Downloaded from github.com/google/fonts.")
    optional = True
    COMMIT = "fa826bb2a3e26df8c1bee99351fc0d039aeed7d2"
    BASE = f"https://raw.githubusercontent.com/google/fonts/{COMMIT}/ofl/googlesansflex"
    FONT = "GoogleSansFlex[ROND,opsz,slnt,wdth,wght].ttf"
    URL = f"{BASE}/GoogleSansFlex%5BROND,opsz,slnt,wdth,wght%5D.ttf"
    SHA256 = "a9ac770798857d5e8ac593ced42b22e40a7c08cec98319f92b0eccc2783a77ba"
    OFL_URL = f"{BASE}/OFL.txt"
    OFL_SHA256 = "fc13d69f63e36d284b6e383d4d1463d8ad404f0aa065e57cf961252d51063137"

    def build(self, stage, work, progress):
        # One variable font, shipped as is. Its named instances match Google's web font,
        # so a fresh load (local copy) and an in-page load (web font) look the same.
        # Weight is left out on purpose: Google's web font is always stock.
        (stage / "400").mkdir()
        fetch(self.URL, stage / "400" / self.FONT, progress, self.SHA256)
        fetch(self.OFL_URL, stage / "OFL.txt", progress, self.OFL_SHA256)
        return "5.000 " + self.COMMIT[:7]


PACKAGES: tuple[Package, ...] = (Inter(), JetBrainsMono(), GoogleSansFlex())
BY_ID: dict[str, Package] = {p.id: p for p in PACKAGES}


def unlocking(key: str) -> list[Package]:
    """Packages that give a setting something to act on (weights)."""
    return [p for p in PACKAGES if p.weight_key == key]
