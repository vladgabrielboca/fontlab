"""Check for and pull updates from origin/master.

Checks are passive and cached for 24 hours (~/.cache/fontlab/update-check.json), using
`git ls-remote` so no objects are fetched and no background service is ever needed.
Updates refuse dirty checkouts or non-master branches and only ever fast-forward.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import time
from dataclasses import dataclass
from pathlib import Path

from . import paths
from .fsutil import write_if_changed
from .toolchain import Progress

UPSTREAM_REMOTE = "origin"
UPSTREAM_BRANCH = "master"
CHECK_TTL = 24 * 3600
CHECK_TIMEOUT = 15
PULL_TIMEOUT = 60


class UpdateError(RuntimeError):
    pass


@dataclass(frozen=True)
class UpdateStatus:
    available: bool
    local_sha: str
    remote_sha: str
    branch: str
    checked_at: float
    from_cache: bool = False

    @property
    def notice(self) -> str:
        return f"update available ({self.local_sha[:7]} → {self.remote_sha[:7]}): press u to update"


@dataclass(frozen=True)
class PullResult:
    updated: bool
    old_sha: str
    new_sha: str
    commits: list[str]


def _is_hex_sha(value: str) -> bool:
    return len(value) == 40 and all(c in "0123456789abcdefABCDEF" for c in value)


def _git(repo: Path, *args: str, timeout: int = CHECK_TIMEOUT) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ, GIT_TERMINAL_PROMPT="0")
    return subprocess.run(
        ["git", "-C", str(repo), *args],
        capture_output=True,
        text=True,
        timeout=timeout,
        env=env,
    )


def _error_detail(proc: subprocess.CompletedProcess[str]) -> str:
    lines = (proc.stderr or proc.stdout).strip().splitlines()
    return lines[-1] if lines else f"exit {proc.returncode}"


def _has_commit(repo: Path, sha: str) -> bool:
    try:
        r = _git(repo, "merge-base", "--is-ancestor", sha, "HEAD", timeout=5)
    except (OSError, subprocess.TimeoutExpired):
        return False
    return r.returncode == 0


def _read_cache(repo: Path, now: float) -> tuple[str, float] | None:
    p = paths.P.update_cache
    if not p.is_file():
        return None
    try:
        data = json.loads(p.read_text(errors="replace"))
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict):
        return None
    if data.get("repo") != str(repo):
        return None
    remote_sha = data.get("remote_sha")
    checked_at = data.get("checked_at")
    if not isinstance(remote_sha, str) or not _is_hex_sha(remote_sha):
        return None
    if not isinstance(checked_at, (int, float)):
        return None
    age = now - float(checked_at)
    if age < 0 or age >= CHECK_TTL:
        return None
    return remote_sha, float(checked_at)


def _write_cache(repo: Path, remote_sha: str, now: float) -> None:
    payload = json.dumps({"repo": str(repo), "remote_sha": remote_sha, "checked_at": now}) + "\n"
    try:
        write_if_changed(paths.P.update_cache, payload)
    except OSError:
        pass


def check_for_update(*, force: bool = False, repo: Path | None = None,
                     now: float | None = None) -> UpdateStatus | None:
    """Check whether origin/master has commits not yet in HEAD.
    When force=False, uses the 24h cache and returns None silently on offline/non-git setups.
    When force=True, always queries origin and raises UpdateError on failure."""
    root = (repo or paths.REPO_DIR).resolve()
    ts = time.time() if now is None else now
    if not shutil.which("git") or not (root / ".git").exists():
        if force:
            raise UpdateError("not a git checkout; update from your package manager or reinstall")
        return None
    try:
        head = _git(root, "rev-parse", "HEAD", timeout=5)
    except (OSError, subprocess.TimeoutExpired) as e:
        if force:
            raise UpdateError(f"git rev-parse failed: {e}") from e
        return None
    if head.returncode != 0 or not _is_hex_sha(head.stdout.strip()):
        if force:
            raise UpdateError(f"could not read HEAD: {_error_detail(head)}")
        return None
    local_sha = head.stdout.strip()

    try:
        br = _git(root, "symbolic-ref", "--short", "-q", "HEAD", timeout=5)
        branch = br.stdout.strip() if br.returncode == 0 else ""
    except (OSError, subprocess.TimeoutExpired):
        branch = ""

    if not force:
        cached = _read_cache(root, ts)
        if cached is not None:
            remote_sha, checked_at = cached
            available = remote_sha != local_sha and not _has_commit(root, remote_sha)
            return UpdateStatus(
                available=available,
                local_sha=local_sha,
                remote_sha=remote_sha,
                branch=branch,
                checked_at=checked_at,
                from_cache=True,
            )

    try:
        r = _git(root, "ls-remote", "--heads", UPSTREAM_REMOTE, f"refs/heads/{UPSTREAM_BRANCH}")
    except (OSError, subprocess.TimeoutExpired) as e:
        if force:
            raise UpdateError(f"could not reach {UPSTREAM_REMOTE}: {e}") from e
        return None
    if r.returncode != 0:
        if force:
            raise UpdateError(f"could not reach {UPSTREAM_REMOTE}: {_error_detail(r)}")
        return None
    parts = r.stdout.strip().split()
    remote_sha = parts[0] if parts else ""
    if not _is_hex_sha(remote_sha):
        if force:
            raise UpdateError(f"branch '{UPSTREAM_BRANCH}' not found on {UPSTREAM_REMOTE}")
        return None

    _write_cache(root, remote_sha, ts)
    available = remote_sha != local_sha and not _has_commit(root, remote_sha)
    return UpdateStatus(
        available=available,
        local_sha=local_sha,
        remote_sha=remote_sha,
        branch=branch,
        checked_at=ts,
        from_cache=False,
    )


def pull_update(repo: Path | None = None, progress: Progress = lambda _msg: None) -> PullResult:
    """Safely fast-forward master to origin/master. Refuses dirty checkouts or other branches."""
    root = (repo or paths.REPO_DIR).resolve()
    if not shutil.which("git"):
        raise UpdateError("git is not installed")
    if not (root / ".git").exists():
        raise UpdateError("not a git checkout; update from your package manager or reinstall")

    br = _git(root, "symbolic-ref", "--short", "-q", "HEAD", timeout=5)
    branch = br.stdout.strip() if br.returncode == 0 else ""
    if branch != UPSTREAM_BRANCH:
        where = f"branch '{branch}'" if branch else "detached HEAD"
        raise UpdateError(f"cannot update on {where} (switch to {UPSTREAM_BRANCH} first)")

    dirty = _git(root, "status", "--porcelain", "--untracked-files=no", timeout=5)
    if dirty.returncode != 0:
        raise UpdateError(f"git status failed: {_error_detail(dirty)}")
    if dirty.stdout.strip():
        raise UpdateError("local changes in checkout; commit or stash them before updating")

    head = _git(root, "rev-parse", "HEAD", timeout=5)
    if head.returncode != 0 or not _is_hex_sha(head.stdout.strip()):
        raise UpdateError(f"could not read HEAD: {_error_detail(head)}")
    old_sha = head.stdout.strip()

    progress(f"fetching {UPSTREAM_REMOTE}/{UPSTREAM_BRANCH}…")
    try:
        fetched = _git(root, "fetch", "--quiet", UPSTREAM_REMOTE, UPSTREAM_BRANCH, timeout=PULL_TIMEOUT)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise UpdateError(f"git fetch failed: {e}") from e
    if fetched.returncode != 0:
        raise UpdateError(f"git fetch failed: {_error_detail(fetched)}")

    fhead = _git(root, "rev-parse", "FETCH_HEAD", timeout=5)
    if fhead.returncode != 0 or not _is_hex_sha(fhead.stdout.strip()):
        raise UpdateError(f"could not read FETCH_HEAD: {_error_detail(fhead)}")
    remote_sha = fhead.stdout.strip()
    _write_cache(root, remote_sha, time.time())

    if old_sha == remote_sha or _has_commit(root, remote_sha):
        return PullResult(updated=False, old_sha=old_sha, new_sha=old_sha, commits=[])

    progress("pulling update…")
    merged = _git(root, "merge", "--ff-only", "FETCH_HEAD", timeout=PULL_TIMEOUT)
    if merged.returncode != 0:
        raise UpdateError(
            f"cannot fast-forward to {UPSTREAM_REMOTE}/{UPSTREAM_BRANCH}: {_error_detail(merged)}"
        )

    new_head = _git(root, "rev-parse", "HEAD", timeout=5)
    new_sha = new_head.stdout.strip() if new_head.returncode == 0 else remote_sha
    log = _git(root, "log", "--oneline", f"{old_sha}..{new_sha}", timeout=10)
    commits = [ln for ln in log.stdout.splitlines() if ln.strip()] if log.returncode == 0 else []
    return PullResult(updated=True, old_sha=old_sha, new_sha=new_sha, commits=commits)
