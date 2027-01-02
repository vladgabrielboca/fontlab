#!/bin/bash
# Remove fontlab: its fonts and configs, the shim and the command.
#   --purge   also delete downloaded font packages, presets, state and cache
#   --system  also remove the OS-wide /usr/lib/fontlab/libpango-1.0.so.0 proxy (sudo)
# /etc/environment is left as it is; run `fontlab set --system freetype_darkening=off qt_no_synth_bold=off` first to reset it.
set -euo pipefail
if [ "$(id -u)" -eq 0 ]; then
  echo "fontlab: run ./uninstall.sh as your normal user, not with sudo (use --system to remove root-owned proxy)." >&2
  exit 1
fi
cd "$(dirname "$(realpath "$0")")"

usage() {
  cat <<'EOF'
usage: ./uninstall.sh [--purge] [--system] [-h|--help]

options:
  --purge     also delete downloaded font packages, presets, state, and cache
  --system    also remove the OS-wide /usr/lib/fontlab/libpango-1.0.so.0 proxy (sudo)
  -h, --help  show this help message and exit
EOF
}

SYSTEM_FLAG=0
UNINSTALL_ARGS=()
for arg in "$@"; do
  case "$arg" in
    -h|--help) usage; exit 0 ;;
    --purge) UNINSTALL_ARGS+=("--purge") ;;
    --system) SYSTEM_FLAG=1; UNINSTALL_ARGS+=("--system") ;;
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

FONTLAB_BIN=""
if [ -x "./blood/fontlab" ]; then
  FONTLAB_BIN="./blood/fontlab"
elif [ -x "$HOME/.local/bin/fontlab" ]; then
  FONTLAB_BIN="$HOME/.local/bin/fontlab"
fi

if [ -n "$FONTLAB_BIN" ]; then
  "$FONTLAB_BIN" uninstall "${UNINSTALL_ARGS[@]}"
else
  echo "fontlab: binary not found (expected ./blood/fontlab or ~/.local/bin/fontlab); cleaning runtime files only." >&2
  echo "  If fontconfig/GTK/chromium configs remain, remove ~/.config/fontlab, ~/.config/fontconfig/conf.d/7[01]-fontlab-*.conf, and ~/.local/share/fonts/fontlab manually." >&2
fi

if [ "$SYSTEM_FLAG" -eq 0 ] && { [ -e /usr/lib/fontlab/libpango-1.0.so.0 ] || [ -e /etc/ld.so.conf.d/00-fontlab.conf ]; }; then
  echo "note: OS-wide Chromium proxy is still installed; keeping ~/.local/bin/fontlab so you can run: ./uninstall.sh --system" >&2
  exit 0
fi

case "${LD_PRELOAD-}" in
  *fontlab-text-shim.so*)
    # This login still preloads it: without the file every new program prints an ld.so error.
    echo "note: this login still preloads the shim. Log out and back in, then: rm -r \"$RUNTIME\"";;
  *) rm -rf "$RUNTIME";;
esac
rm -rf "$DATA_HOME/fontlab/src"
if [ -L "$HOME/.local/bin/fontlab" ] || [ -f "$HOME/.local/bin/fontlab" ]; then
  rm -f "$HOME/.local/bin/fontlab"
fi
echo "fontlab removed. Restart apps to see the change."
