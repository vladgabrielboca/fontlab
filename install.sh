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

usage() {
  cat <<'EOF'
usage: ./install.sh [--system] [--from-source] [--no-apply] [-h|--help]

options:
  --system       install/update the OS-wide zero-LD_PRELOAD proxy and /etc/environment (sudo)
  --from-source  force rebuilding blood/fontlab with the Blood compiler
  --no-apply     install binaries and shim without running fontlab apply
  -h, --help     show this help message and exit
EOF
}

FROM_SOURCE=0
NO_APPLY=0
SYSTEM_FLAG=0
APPLY_ARGS=()
for arg in "$@"; do
  case "$arg" in
    -h|--help) usage; exit 0 ;;
    --from-source) FROM_SOURCE=1 ;;
    --no-apply) NO_APPLY=1 ;;
    --system) SYSTEM_FLAG=1; APPLY_ARGS+=("--system") ;;
    *)
      echo "fontlab: unrecognized option: $arg" >&2
      usage >&2
      exit 2
      ;;
  esac
done

case "${XDG_DATA_HOME-}" in
  /*) DATA_HOME="$XDG_DATA_HOME" ;;
  *)  DATA_HOME="$HOME/.local/share" ;;
esac
RUNTIME="$DATA_HOME/fontlab/runtime"
REPO_SLUG="${FONTLAB_REPO:-vladgabrielboca/fontlab}"
TMP_PATHS=()
cleanup() {
  local p
  for p in "${TMP_PATHS[@]}"; do
    [ -n "$p" ] && rm -rf "$p"
  done
}
trap cleanup EXIT

command -v fc-cache >/dev/null || { echo "fontlab needs fontconfig (fc-cache)." >&2; exit 1; }

BLOOD_BIN="$(command -v blood 2>/dev/null || true)"
if [ -z "$BLOOD_BIN" ] && [ -x "$HOME/.blood/bin/blood" ]; then
  BLOOD_BIN="$HOME/.blood/bin/blood"
fi

WANT_VER=""
if [ -f "$PWD/blood/src/version.blood" ]; then
  WANT_VER="$(sed -n 's/^pub const VERSION: str = "\([^"]*\)"/\1/p' "$PWD/blood/src/version.blood" | head -n 1)"
fi

need_prebuilt() {
  if [ ! -f "$PWD/blood/fontlab" ] || [ ! -x "$PWD/blood/fontlab" ]; then
    return 0
  fi
  local got=""
  got="$("$PWD/blood/fontlab" --version 2>/dev/null || true)"
  if [ -z "$got" ]; then
    return 0
  fi
  if [ -n "$WANT_VER" ] && [ "$got" != "fontlab ${WANT_VER}" ]; then
    return 0
  fi
  return 1
}

download_prebuilt() {
  if [ "$(uname -s)" != "Linux" ] || [ "$(uname -m)" != "x86_64" ]; then
    echo "fontlab: prebuilt binaries are only published for Linux x86_64; install Blood to build from source." >&2
    return 1
  fi
  command -v curl >/dev/null || { echo "fontlab: curl is required to download a prebuilt binary." >&2; return 1; }
  command -v tar >/dev/null || { echo "fontlab: tar is required to extract a prebuilt binary." >&2; return 1; }
  command -v sha256sum >/dev/null || { echo "fontlab: sha256sum is required to verify a prebuilt binary." >&2; return 1; }

  if [ -z "$WANT_VER" ]; then
    echo "fontlab: could not determine version from blood/src/version.blood." >&2
    return 1
  fi

  local tag="v${WANT_VER}"
  local tarball="fontlab-${tag}-linux-x86_64.tar.gz"
  local base_url="${FONTLAB_RELEASE_URL:-https://github.com/${REPO_SLUG}/releases/download/${tag}}"
  local dl_dir
  dl_dir="$(mktemp -d "${TMPDIR:-/tmp}/fontlab-dl.XXXXXX")"
  TMP_PATHS+=("$dl_dir")

  local curl_opts=(-fsSL --connect-timeout 15 --retry 3 --retry-delay 2)
  case "$base_url" in
    https://*) curl_opts+=(--proto '=https' --tlsv1.2) ;;
  esac

  echo "downloading prebuilt fontlab ${tag} (blood compiler not installed)..."
  if ! curl "${curl_opts[@]}" "${base_url}/${tarball}" -o "${dl_dir}/${tarball}" \
     || ! curl "${curl_opts[@]}" "${base_url}/SHA256SUMS" -o "${dl_dir}/SHA256SUMS"; then
    echo "fontlab: could not download ${tarball} from ${base_url}." >&2
    echo "  Install the Blood compiler (curl -fsSL https://blood-lang.org/install.sh | sh)" >&2
    echo "  or download a release archive from https://github.com/${REPO_SLUG}/releases" >&2
    return 1
  fi

  (cd "$dl_dir" && awk -v f="${tarball}" '$2 == f { print; ok=1 } END { exit !ok }' SHA256SUMS | sha256sum -c - >/dev/null) || {
    echo "fontlab: checksum verification failed for ${tarball}." >&2
    return 1
  }

  mkdir -p "$dl_dir/extract" "$PWD/blood"
  tar -xzf "${dl_dir}/${tarball}" -C "$dl_dir/extract"
  local extracted
  extracted="$(find "$dl_dir/extract" -maxdepth 3 -path '*/blood/fontlab' -type f | head -n 1)"
  if [ -z "$extracted" ]; then
    echo "fontlab: release archive did not contain blood/fontlab." >&2
    return 1
  fi
  local btmp="$PWD/blood/.fontlab.dl.$$"
  TMP_PATHS+=("$btmp")
  cp "$extracted" "$btmp"
  chmod 755 "$btmp"
  mv -f "$btmp" "$PWD/blood/fontlab"
}

if [ "$FROM_SOURCE" -eq 1 ]; then
  if [ -z "$BLOOD_BIN" ]; then
    echo "fontlab: --from-source requested, but the Blood compiler (blood) was not found." >&2
    exit 1
  fi
  command -v make >/dev/null || { echo "fontlab needs make to build from source." >&2; exit 1; }
  make -B -s -C blood BLOOD="$BLOOD_BIN"
elif [ -n "$BLOOD_BIN" ] && [ -f "$PWD/blood/package.blood" ]; then
  command -v make >/dev/null || { echo "fontlab needs make to build from source." >&2; exit 1; }
  make -s -C blood BLOOD="$BLOOD_BIN"
elif need_prebuilt; then
  download_prebuilt
fi

mkdir -p "$HOME/.local/bin"
if [ -e "$PWD/.git" ]; then
  ln -sfn "$PWD/blood/fontlab" "$HOME/.local/bin/fontlab"
  echo "command: ~/.local/bin/fontlab -> $PWD/blood/fontlab"
else
  # Standalone release tarball: copy atomically so deleting the extracted folder won't break fontlab.
  btmp="$HOME/.local/bin/.fontlab.$$"
  TMP_PATHS+=("$btmp")
  cp "$PWD/blood/fontlab" "$btmp"
  chmod 755 "$btmp"
  mv -f "$btmp" "$HOME/.local/bin/fontlab"
  echo "command: ~/.local/bin/fontlab"
  if [ -f "$PWD/chromium/text-shim.c" ] && [ -f "$PWD/chromium/Makefile" ]; then
    src_dst="$DATA_HOME/fontlab/src/chromium"
    mkdir -p "$src_dst"
    for sf in text-shim.c Makefile; do
      stmp="$src_dst/.${sf}.$$"
      TMP_PATHS+=("$stmp")
      cp "$PWD/chromium/$sf" "$stmp"
      mv -f "$stmp" "$src_dst/$sf"
    done
  fi
fi
case ":${PATH-}:" in *":$HOME/.local/bin:"*) ;; *) echo "note: add ~/.local/bin to your PATH";; esac

if command -v cc >/dev/null && command -v make >/dev/null; then
  # Replace by rename, never overwrite in place: running processes have the old file mapped.
  make -B -s -C chromium
  mkdir -p "$RUNTIME"
  tmp="$RUNTIME/.fontlab-text-shim.so.$$"
  TMP_PATHS+=("$tmp")
  cp "$PWD/chromium/fontlab-text-shim.so" "$tmp"
  chmod 755 "$tmp"
  mv -f "$tmp" "$RUNTIME/fontlab-text-shim.so"
  if [ -f "$PWD/chromium/libpango-1.0.so.0" ]; then
    ptmp="$RUNTIME/.libpango-1.0.so.0.$$"
    TMP_PATHS+=("$ptmp")
    cp "$PWD/chromium/libpango-1.0.so.0" "$ptmp"
    chmod 755 "$ptmp"
    mv -f "$ptmp" "$RUNTIME/libpango-1.0.so.0"
  else
    rm -f "$RUNTIME/libpango-1.0.so.0"
  fi
  rm -f "$RUNTIME/.shim-source.sha256"
  echo "shim: $RUNTIME/fontlab-text-shim.so"
else
  echo "note: C compiler (cc) or make missing, skipping the Chromium shim. Install gcc and make, then run this again."
fi

if [ "$NO_APPLY" -eq 0 ]; then
  "$HOME/.local/bin/fontlab" apply "${APPLY_ARGS[@]}"
  if [ "$SYSTEM_FLAG" -eq 0 ] && [ ! -f /usr/lib/fontlab/libpango-1.0.so.0 ] && [ -f "$RUNTIME/libpango-1.0.so.0" ]; then
    echo "tip: run 'fontlab apply --system' for zero-LD_PRELOAD OS-wide mode (0 ms CLI overhead, no logout needed)."
  fi
fi
echo "done. Run: fontlab"
