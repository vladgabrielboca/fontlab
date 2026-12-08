#!/bin/bash
# Install fontlab for this user. Safe to run again (it updates).
#   1. check requirements
#   2. link ~/.local/bin/fontlab to this checkout
#   3. build the Chromium text shim into ~/.local/share/fontlab/runtime
#   4. fontlab apply: adds the shim to the login session (LD_PRELOAD), so log out and back in
set -euo pipefail
cd "$(dirname "$(realpath "$0")")"
case "${XDG_DATA_HOME-}" in
  /*) DATA_HOME="$XDG_DATA_HOME" ;;
  *)  DATA_HOME="$HOME/.local/share" ;;
esac
RUNTIME="$DATA_HOME/fontlab/runtime"

python3 -c 'import sys; sys.exit(sys.version_info < (3, 11))' ||
  { echo "fontlab needs Python 3.11 or newer." >&2; exit 1; }
python3 -c 'import curses' 2>/dev/null || { echo "fontlab needs Python's curses module." >&2; exit 1; }
command -v fc-cache >/dev/null || { echo "fontlab needs fontconfig (fc-cache)." >&2; exit 1; }

mkdir -p "$HOME/.local/bin"
ln -sfn "$PWD/bin/fontlab" "$HOME/.local/bin/fontlab"
echo "command: ~/.local/bin/fontlab -> $PWD/bin/fontlab"
case ":$PATH:" in *":$HOME/.local/bin:"*) ;; *) echo "note: add ~/.local/bin to your PATH";; esac

if command -v cc >/dev/null; then
  make -s -C chromium
  mkdir -p "$RUNTIME"
  # Replace, never overwrite in place: running processes have the old file mapped.
  install -m755 chromium/fontlab-text-shim.so "$RUNTIME/.fontlab-text-shim.so.new"
  mv -f "$RUNTIME/.fontlab-text-shim.so.new" "$RUNTIME/fontlab-text-shim.so"
  echo "shim: $RUNTIME/fontlab-text-shim.so"
else
  echo "note: no C compiler (cc), skipping the Chromium shim. Install gcc and run this again."
fi

./bin/fontlab apply
echo "done. Run: fontlab"
