"""Command line. With no arguments, opens the interactive screen."""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys

from . import chromium, desktop, fonts, paths, state as statefile, toolchain, update
from .apply import Report, apply, uninstall
from .availability import Context
from .download import DownloadError
from .packages import BY_ID, PACKAGES, PackageError
from .settings import BY_KEY, SETTINGS, UI_WEIGHT
from .state import StateError

EPILOG = """examples:
  fontlab                          open the interactive screen
  fontlab fonts                    font packages and whether they are installed
  fontlab fonts install inter
  fontlab set gamma=1.0 contrast=0.0 chromium_darkening=match
  fontlab exclude add 1password
  fontlab preset save mac-half
  fontlab preview --compare mac-half   live settings and a saved preset side by side
  fontlab doctor                   check this system
  fontlab update                   pull latest master, rebuild shim if needed, and apply
"""

ERRORS = (StateError, desktop.DesktopError, PackageError, DownloadError,
          toolchain.ToolError, chromium.ShimBuildError, update.UpdateError, OSError, UnicodeError)


def print_report(report: Report) -> None:
    print(report.summary())
    for notice in report.notices:
        print(f"! {notice}")
    if report.changed:
        print("Restart apps to see it (new terminal window for terminal fonts).")


def cmd_status(_args) -> None:
    st, ctx = statefile.load(), Context.detect()
    excluded = chromium.load_excluded()
    group = None
    for s in SETTINGS:
        if s.group != group:
            if group == "Chromium" and excluded:
                print(f"  {'excluded apps':<20} {', '.join(excluded)}")
            group = s.group
            print(f"\n{group}")
        if reason := ctx.blocker(s.key, st[s.key]):
            note = f"   (unavailable: {reason})"
        else:
            note = "" if st[s.key] == s.default else f"   (default {s.default})"
        print(f"  {s.key:<20} {st[s.key]}{note}")
    if group == "Chromium" and excluded:
        print(f"  {'excluded apps':<20} {', '.join(excluded)}")


def cmd_list(_args) -> None:
    ctx = Context.detect()
    for s in SETTINGS:
        usable = ctx.choices(s)
        shown = " ".join(c if c in usable else f"({c})" for c in s.choices)
        print(f"{s.key:<20} {shown}\n{'':<20} {s.help}\n{'':<20} Affects: {s.affects}.")
    print("\n(choice) = needs a font package or the Chromium shim, see: fontlab fonts")


def cmd_get(args) -> None:
    st = statefile.load()
    for key in args.keys:
        if key not in BY_KEY:
            raise StateError(f"unknown setting '{key}'")
        print(st[key])


def cmd_set(args) -> None:
    st, ctx = statefile.load(), Context.detect()
    for pair in args.pairs:
        key, sep, value = pair.partition("=")
        if not sep:
            raise StateError(f"expected key=value, got '{pair}'")
        value = statefile.normalize(key, value)
        statefile.validate(key, value)
        if reason := ctx.blocker(key, value):
            raise StateError(f"{key}={value}: {reason}. See: fontlab fonts")
        st[key] = value
    statefile.save(st)
    print_report(apply(st, system=args.system))


def cmd_apply(args) -> None:
    print_report(apply(statefile.load(), system=args.system))


def cmd_preset(args) -> None:
    if args.action == "list":
        print("\n".join(statefile.list_presets()) or "no presets")
        return
    if not args.name:
        raise StateError(f"preset {args.action} needs a name")
    if args.action == "save":
        statefile.save_preset(args.name, statefile.load())
        print(f"saved preset '{args.name}'")
    elif args.action == "delete":
        statefile.delete_preset(args.name)
        print(f"deleted preset '{args.name}'")
    else:
        st = statefile.load_preset(args.name)
        statefile.save(st)
        print_report(apply(st, system=args.system))


def cmd_fonts(args) -> None:
    if args.action is None:
        for p in PACKAGES:
            m = p.manifest()
            mark = "✓" if m else " "
            detail = m or p.blocker() or "not installed"
            kind = "optional" if p.optional else ""
            print(f" {mark} {p.id:<10} {p.name:<18} {kind:<9} {detail}")
            print(f"   {'':<10} {p.summary}")
        return
    if not args.package or args.package not in BY_ID:
        raise StateError(f"fonts {args.action} needs a package: {' '.join(BY_ID)}")
    pkg = BY_ID[args.package]
    if args.action == "remove":
        pkg.remove()
        print(f"removed {pkg.name}")
        print_report(apply(statefile.load()))
        return
    version = pkg.install(lambda msg: print(f"  {msg}", end="\r" if "%" in msg else "\n", flush=True))
    print(f"\ninstalled {pkg.name} ({version})")
    print_report(apply(statefile.load()))


def cmd_exclude(args) -> None:
    action = args.action or "list"
    if action == "list":
        entries = chromium.load_excluded()
        print("\n".join(entries) or "no excluded apps")
        return
    if not args.apps:
        raise StateError(f"exclude {action} needs at least one executable name or path")
    changed: list[str] = []
    if action == "add":
        for app in args.apps:
            try:
                if chromium.add_excluded(app):
                    changed.append(app.strip())
            except ValueError as e:
                raise StateError(str(e)) from e
        if changed:
            print("excluded: " + ", ".join(changed))
            print("Restart those apps to take effect.")
        else:
            print("already excluded")
    else:
        missing: list[str] = []
        for app in args.apps:
            if chromium.remove_excluded(app):
                changed.append(app.strip())
            else:
                missing.append(app.strip())
        if changed:
            print("removed from exclusions: " + ", ".join(changed))
            print("Restart those apps to take effect.")
        if missing and not changed:
            raise StateError("not excluded: " + ", ".join(missing))
        elif missing:
            print("not excluded: " + ", ".join(missing))


def cmd_doctor(_args) -> None:
    ok, warn = "✓", "!"

    def line(good: bool, text: str) -> None:
        print(f" {ok if good else warn} {text}")

    line(sys.version_info >= (3, 11), f"Python {sys.version.split()[0]}")
    line(bool(shutil.which("fc-cache")), "fontconfig (fc-cache)")
    line(True, f"fontTools: {toolchain.fonttools_source()}")
    line(desktop.gsettings_available(), "gsettings (GNOME interface schema; optional)")
    ctx = Context.detect()
    if ctx.shim and chromium.shim_stale():
        line(False, f"Chromium shim {paths.P.shim} is older than {paths.CHROMIUM_SRC_DIR / 'text-shim.c'}: run fontlab apply")
    else:
        line(ctx.shim, f"Chromium shim {paths.P.shim} (install.sh)")
    st = statefile.load()
    if ctx.shim:
        if not chromium.session_env_enabled():
            line(False, f"shim not in session env ({paths.P.environment_d_conf}): run fontlab apply")
        else:
            active = chromium.session_shim_active()
            line(active, "shim preloaded in this login" if active
                 else f"shim configured in {paths.P.environment_d_conf}: log out and back in")
            env_dir = paths.P.environment_d_conf.parent
            if env_dir.is_dir():
                later = [f.name for f in sorted(env_dir.glob("*.conf"))
                         if f.name > paths.P.environment_d_conf.name
                         and any(ln.strip().startswith("LD_PRELOAD=") for ln in f.read_text(errors="replace").splitlines())]
                if later:
                    line(False, f"later environment.d file sets LD_PRELOAD ({', '.join(later)}): may override {paths.P.environment_d_conf.name}")
        if fc := os.environ.get("FONTCONFIG_FILE"):
            line(False, f"FONTCONFIG_FILE is set ({fc}): bypasses fontlab's chromium-fonts.conf grayscale rule")
        excluded = chromium.load_excluded()
        apps = chromium.discover_apps()
        if apps:
            to_probe = [(i, binary) for i, (name, binary) in enumerate(apps)
                        if not chromium.is_excluded(name, binary, excluded)]
            probed: dict[int, tuple[bool, str]] = {}
            if len(to_probe) > 1:
                from concurrent.futures import ThreadPoolExecutor
                workers = min(len(to_probe), os.cpu_count() or 4)
                with ThreadPoolExecutor(max_workers=workers) as pool:
                    for i, res in zip((i for i, _ in to_probe),
                                      pool.map(chromium.probe_app, (b for _, b in to_probe))):
                        probed[i] = res
            elif to_probe:
                i, binary = to_probe[0]
                probed[i] = chromium.probe_app(binary)
            results = []
            for i, (name, binary) in enumerate(apps):
                if i not in probed:
                    results.append((name, binary, True, "excluded", True))
                else:
                    hooked, detail = probed[i]
                    results.append((name, binary, hooked, detail, False))
            active_apps = [r for r in results if not r[4]]
            n_excl = len(results) - len(active_apps)
            good = sum(1 for _, _, hooked, _, _ in active_apps if hooked)
            suffix = f", {n_excl} excluded" if n_excl else ""
            line(good == len(active_apps), f"Chromium/Electron/CEF apps ({good}/{len(active_apps)} hookable{suffix})")
            for name, binary, hooked, detail, _ in results:
                print(f"   {ok if hooked else warn} {name:<14} {binary} ({detail})")
        ft_on = chromium.darkening_curve(st) is not None
        ui_on = UI_WEIGHT[st["browser_ui_darkening"]] is not None
        live = chromium.running_apps(ft_expected=ft_on, ui_expected=ui_on, excluded=excluded)
        if live:
            good = sum(1 for r in live if r.ok)
            hdr = (f"Running Chromium/Electron/CEF apps ({good}/{len(live)} ok)"
                   if (ft_on or ui_on) else "Running Chromium/Electron/CEF apps (FreeType off in config)")
            line(good == len(live), hdr)
            for r in live:
                print(f"   {ok if r.ok else warn} {r.name:<14} {r.detail}")
    for p in PACKAGES:
        line(p.installed or p.optional, f"font package {p.id}: " + ("installed" if p.installed else "not installed"))
    line(not desktop.environment_pending(st),
         "/etc/environment matches the state")


def cmd_preview(args) -> None:
    from .preview import Preview
    error = Preview().show(statefile.load())
    if not error and args.compare:
        error = Preview("compare").compare(statefile.load_preset(args.compare), f"saved preset '{args.compare}'")
    if error:
        raise StateError(error)
    print("preview windows opened" if args.compare else "preview window opened")


def cmd_uninstall(args) -> None:
    for path in uninstall(purge=args.purge):
        print(f"removed {path}")
    print("Restart apps to see the change.")


def cmd_cache(_args) -> None:
    print(f"removed {fonts.clean_cache()} cached builds")


def cmd_update(args) -> None:
    if args.check:
        status = update.check_for_update(force=True)
        assert status is not None
        if status.available:
            print(f"update available ({status.local_sha[:7]} -> {status.remote_sha[:7]})")
            print("Run: fontlab update")
        else:
            print(f"up to date ({status.local_sha[:7]})")
        return

    res = update.pull_update(progress=lambda msg: print(msg, flush=True))
    if res.updated:
        print(f"updated {res.old_sha[:7]} -> {res.new_sha[:7]}")
        for commit in res.commits:
            print(f"  {commit}")
        # Re-exec the newly pulled entrypoint so any new apply/build logic runs.
        cmd = [sys.executable, str(paths.REPO_DIR / "bin/fontlab"), "apply"]
        if args.system:
            cmd.append("--system")
        r = subprocess.run(cmd)
        if r.returncode != 0:
            raise update.UpdateError(f"apply failed after update (exit {r.returncode})")
        return

    print(f"already up to date ({res.new_sha[:7]})")
    if chromium.shim_stale():
        print_report(apply(statefile.load(), system=args.system))


def parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="fontlab", description="Font rendering settings, one place.",
                                epilog=EPILOG, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="command")
    sub.add_parser("status", help="show every setting").set_defaults(func=cmd_status)
    sub.add_parser("list", help="show every setting's choices").set_defaults(func=cmd_list)
    g = sub.add_parser("get", help="print values")
    g.add_argument("keys", nargs="+")
    g.set_defaults(func=cmd_get)
    s = sub.add_parser("set", help="change settings and apply")
    s.add_argument("pairs", nargs="+", metavar="key=value")
    s.add_argument("--system", action="store_true", help="also write /etc/environment (sudo)")
    s.set_defaults(func=cmd_set)
    a = sub.add_parser("apply", help="make the system match state.toml")
    a.add_argument("--system", action="store_true", help="also write /etc/environment (sudo)")
    a.set_defaults(func=cmd_apply)
    pr = sub.add_parser("preset", help="save, load, list or delete named settings")
    pr.add_argument("action", choices=("save", "load", "list", "delete"))
    pr.add_argument("name", nargs="?")
    pr.add_argument("--system", action="store_true", help="also write /etc/environment (sudo)")
    pr.set_defaults(func=cmd_preset)
    f = sub.add_parser("fonts", help="list, install or remove font packages")
    f.add_argument("action", nargs="?", choices=("install", "remove"))
    f.add_argument("package", nargs="?")
    f.set_defaults(func=cmd_fonts)
    ex = sub.add_parser("exclude", help="list, add or remove apps excluded from the Chromium shim")
    ex.add_argument("action", nargs="?", choices=("list", "add", "remove"))
    ex.add_argument("apps", nargs="*", metavar="APP")
    ex.set_defaults(func=cmd_exclude)
    sub.add_parser("doctor", help="check this system").set_defaults(func=cmd_doctor)
    pv = sub.add_parser("preview", help="open the preview window once")
    pv.add_argument("--compare", metavar="PRESET", help="also open a window with this saved preset")
    pv.set_defaults(func=cmd_preview)
    u = sub.add_parser("uninstall", help="remove everything fontlab wrote (uninstall.sh also removes the command and the shim)")
    u.add_argument("--purge", action="store_true", help="also delete font packages, presets, state and cache")
    u.set_defaults(func=cmd_uninstall)
    sub.add_parser("clean-cache", help="delete cached font builds").set_defaults(func=cmd_cache)
    up = sub.add_parser("update", help="pull latest master, rebuild shim if needed, and apply")
    up.add_argument("--check", action="store_true", help="check origin/master without pulling")
    up.add_argument("--system", action="store_true", help="also write /etc/environment (sudo)")
    up.set_defaults(func=cmd_update)
    return p


def main(argv: list[str] | None = None) -> int:
    args = parser().parse_args(argv)
    if not args.command:
        from .tui import main as tui_main
        tui_main()
        return 0
    try:
        args.func(args)
    except ERRORS as e:
        print(f"fontlab: {e}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0
