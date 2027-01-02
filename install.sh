#!/bin/bash
# Install fontlab for this user. Safe to run again (it updates).
#   1. check requirements
#   2. build blood/fontlab (if blood is installed), use a bundled release binary, or download one
#   3. install ~/.local/bin/fontlab
#   4. build the Chromium FreeType shim/proxy into ~/.local/share/fontlab/runtime
#   5. run fontlab apply (pass --system for the OS-wide zero-LD_PRELOAD proxy)
set -euo pipefail
if [ "$(id -u)" -eq 0 ]; then
  echo "fontlab: run ./install.sh as your normal user, not with sudo (use --system for root-owned files)." >&2
  exit 1
fi
cd "$(dirname "$(realpath "$0")")"

FROM_SOURCE=0
NO_APPLY=0
APPLY_ARGS=()
for arg in "$@"; do
  case "$arg" in
    --from-source) FROM_SOURCE=1 ;;
    --no-apply) NO_APPLY=1 ;;
    *) APPLY_ARGS+=("$arg") ;;
  esac
done

case "${XDG_DATA_HOME-}" in
  /*) DATA_HOME="$XDG_DATA_HOME" ;;
  *)  DATA_HOME="$HOME/.local/share" ;;
esac
RUNTIME="$DATA_HOME/fontlab/runtime"
REPO_SLUG="${FONTLAB_REPO:-vladgabrielboca/fontlab}"
DL_DIR=""
cleanup() {
  if [ -n "$DL_DIR" ]; then
    rm -rf "$DL_DIR"
  fi
}
trap cleanup EXIT

command -v fc-cache >/dev/null || { echo "fontlab needs fontconfig (fc-cache)." >&2; exit 1; }
command -v make >/dev/null || { echo "fontlab needs make to build." >&2; exit 1; }

BLOOD_BIN="$(command -v blood 2>/dev/null || true)"
if [ -z "$BLOOD_BIN" ] && [ -x "$HOME/.blood/bin/blood" ]; then
  BLOOD_BIN="$HOME/.blood/bin/blood"
fi

download_prebuilt() {
  if [ "$(uname -s)" != "Linux" ] || [ "$(uname -m)" != "x86_64" ]; then
    echo "fontlab: prebuilt binaries are only published for Linux x86_64; install Blood to build from source." >&2
    return 1
  fi
  command -v curl >/dev/null || { echo "fontlab: curl is required to download a prebuilt binary." >&2; return 1; }
  command -v tar >/dev/null || { echo "fontlab: tar is required to extract a prebuilt binary." >&2; return 1; }
  command -v sha256sum >/dev/null || { echo "fontlab: sha256sum is required to verify a prebuilt binary." >&2; return 1; }

  local ver=""
  if [ -f "$PWD/blood/src/version.blood" ]; then
    ver="$(sed -n 's/^pub const VERSION: str = "\([^"]*\)"/\1/p' "$PWD/blood/src/version.blood" | head -n 1)"
  fi
  if [ -z "$ver" ]; then
    echo "fontlab: could not determine version from blood/src/version.blood." >&2
    return 1
  fi

  local tag="v${ver}"
  local tarball="fontlab-${tag}-linux-x86_64.tar.gz"
  local base_url="${FONTLAB_RELEASE_URL:-https://github.com/${REPO_SLUG}/releases/download/${tag}}"
  DL_DIR="$(mktemp -d "${TMPDIR:-/tmp}/fontlab-dl.XXXXXX")"

  echo "downloading prebuilt fontlab ${tag} (blood compiler not installed)..."
  if ! curl -fsSL "${base_url}/${tarball}" -o "${DL_DIR}/${tarball}" \
     || ! curl -fsSL "${base_url}/SHA256SUMS" -o "${DL_DIR}/SHA256SUMS"; then
    echo "fontlab: could not download ${tarball} from ${base_url}." >&2
    echo "  Install the Blood compiler (curl -fsSL https://blood-lang.org/install.sh | sh)" >&2
    echo "  or download a release archive from https://github.com/${REPO_SLUG}/releases" >&2
    return 1
  fi

  (cd "$DL_DIR" && grep -F "  ${tarball}" SHA256SUMS | sha256sum -c - >/dev/null) || {
    echo "fontlab: checksum verification failed for ${tarball}." >&2
    return 1
  }

  mkdir -p "$DL_DIR/extract" "$PWD/blood"
  tar -xzf "${DL_DIR}/${tarball}" -C "$DL_DIR/extract"
  local extracted
  extracted="$(find "$DL_DIR/extract" -maxdepth 3 -path '*/blood/fontlab' -type f | head -n 1)"
  if [ -z "$extracted" ]; then
    echo "fontlab: release archive did not contain blood/fontlab." >&2
    return 1
  fi
  local btmp="$PWD/blood/.fontlab.dl.$$"
  cp "$extracted" "$btmp"
  chmod 755 "$btmp"
  mv -f "$btmp" "$PWD/blood/fontlab"
}

if [ "$FROM_SOURCE" -eq 1 ]; then
  if [ -z "$BLOOD_BIN" ]; then
    echo "fontlab: --from-source requested, but the Blood compiler (blood) was not found." >&2
    exit 1
  fi
  make -s -C blood BLOOD="$BLOOD_BIN"
elif [ -n "$BLOOD_BIN" ] && [ -f "$PWD/blood/package.blood" ]; then
  make -s -C blood BLOOD="$BLOOD_BIN"
elif [ ! -x "$PWD/blood/fontlab" ]; then
  download_prebuilt
fi

mkdir -p "$HOME/.local/bin"
if [ -d "$PWD/.git" ]; then
  ln -sfn "$PWD/blood/fontlab" "$HOME/.local/bin/fontlab"
  echo "command: ~/.local/bin/fontlab -> $PWD/blood/fontlab"
else
  # Standalone release tarball: copy atomically so deleting the extracted folder won't break fontlab.
  btmp="$HOME/.local/bin/.fontlab.$$"
  cp "$PWD/blood/fontlab" "$btmp"
  chmod 755 "$btmp"
  mv -f "$btmp" "$HOME/.local/bin/fontlab"
  echo "command: ~/.local/bin/fontlab"
  if [ -f "$PWD/chromium/text-shim.c" ] && [ -f "$PWD/chromium/Makefile" ]; then
    mkdir -p "$DATA_HOME/fontlab/src/chromium"
    cp "$PWD/chromium/text-shim.c" "$PWD/chromium/Makefile" "$DATA_HOME/fontlab/src/chromium/"
  fi
fi
case ":$PATH:" in *":$HOME/.local/bin:"*) ;; *) echo "note: add ~/.local/bin to your PATH";; esac

if command -v cc >/dev/null; then
  # Replace by rename, never overwrite in place: running processes have the old file mapped.
  make -B -s -C chromium
  mkdir -p "$RUNTIME"
  tmp="$RUNTIME/.fontlab-text-shim.so.$$"
  cp "$PWD/chromium/fontlab-text-shim.so" "$tmp"
  chmod 755 "$tmp"
  mv -f "$tmp" "$RUNTIME/fontlab-text-shim.so"
  if [ -f "$PWD/chromium/libpango-1.0.so.0" ]; then
    ptmp="$RUNTIME/.libpango-1.0.so.0.$$"
    cp "$PWD/chromium/libpango-1.0.so.0" "$ptmp"
    chmod 755 "$ptmp"
    mv -f "$ptmp" "$RUNTIME/libpango-1.0.so.0"
  fi
  rm -f "$RUNTIME/.shim-source.sha256"
  echo "shim: $RUNTIME/fontlab-text-shim.so"
else
  echo "note: no C compiler (cc), skipping the Chromium shim. Install gcc and run this again."
fi

if [ "$NO_APPLY" -eq 0 ]; then
  "$HOME/.local/bin/fontlab" apply "${APPLY_ARGS[@]}"
  if [ ! -f /usr/lib/fontlab/libpango-1.0.so.0 ] && [ -f "$RUNTIME/libpango-1.0.so.0" ]; then
    echo "tip: run 'fontlab apply --system' for zero-LD_PRELOAD OS-wide mode (0 ms CLI overhead, no logout needed)."
  fi
fi
echo "done. Run: fontlab"
