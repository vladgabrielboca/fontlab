#!/bin/bash
# Remove fontlab: its fonts and configs, the shim and the command.
#   --purge   also delete downloaded font packages, presets, state and cache
#   --system  also remove the OS-wide /usr/lib/fontlab/libpango-1.0.so.0 proxy (sudo)
# /etc/environment is left as it is; set freetype_darkening=off and qt_no_synth_bold=off first to reset it.
set -euo pipefail
if [ "$(id -u)" -eq 0 ]; then
  echo "fontlab: run ./uninstall.sh as your normal user, not with sudo (use --system to remove root-owned proxy)." >&2
  exit 1
fi
cd "$(dirname "$(realpath "$0")")"
if [ -x "./blood/fontlab" ]; then
  ./blood/fontlab uninstall "$@"
else
  for arg in "$@"; do
    if [ "$arg" = "--system" ]; then
      echo "fontlab: blood/fontlab is not built; remove the OS-wide proxy manually (sudo rm -f /etc/ld.so.conf.d/00-fontlab.conf /usr/lib/fontlab/libpango-1.0.so.0 && sudo ldconfig) or rebuild first." >&2
      exit 1
    fi
  done
  ./bin/fontlab uninstall "$@"
fi
case "${XDG_DATA_HOME-}" in
  /*) DATA_HOME="$XDG_DATA_HOME" ;;
  *)  DATA_HOME="$HOME/.local/share" ;;
esac
RUNTIME="$DATA_HOME/fontlab/runtime"
case "${LD_PRELOAD-}" in
  *fontlab-text-shim.so*)
    # This login still preloads it: without the file every new program prints an ld.so error.
    echo "note: this login still preloads the shim. Log out and back in, then: rm -r $RUNTIME";;
  *) rm -rf "$RUNTIME";;
esac
[ -L "$HOME/.local/bin/fontlab" ] && rm "$HOME/.local/bin/fontlab"
echo "fontlab removed. Restart apps to see the change."
