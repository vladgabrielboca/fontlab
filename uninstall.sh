#!/bin/bash
# Remove fontlab: its fonts and configs, the shim and the command.
#   --purge   also delete downloaded font packages, presets, state and cache
#   --system  also remove the OS-wide /usr/lib/fontlab/libpango-1.0.so.0 proxy (sudo)
# /etc/environment is left as it is; set freetype_darkening=off and qt_no_synth_bold=off first to reset it.
set -euo pipefail
cd "$(dirname "$(realpath "$0")")"
if [ -x "./blood/fontlab" ]; then
  ./blood/fontlab uninstall "$@"
else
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
