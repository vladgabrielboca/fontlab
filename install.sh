#!/bin/bash
# Install fontlab for this user. Safe to run again (it updates).
#   1. check requirements
#   2. build the native Blood binary (if needed) and link ~/.local/bin/fontlab
#   3. build the Chromium text shim into ~/.local/share/fontlab/runtime
#   4. fontlab apply: adds the shim to the login session (LD_PRELOAD), so log out and back in
set -euo pipefail
cd "$(dirname "$(realpath "$0")")"
case "${XDG_DATA_HOME-}" in
  /*) DATA_HOME="$XDG_DATA_HOME" ;;
  *)  DATA_HOME="$HOME/.local/share" ;;
esac
RUNTIME="$DATA_HOME/fontlab/runtime"

command -v fc-cache >/dev/null || { echo "fontlab needs fontconfig (fc-cache)." >&2; exit 1; }

BLOOD_BIN="$(command -v blood 2>/dev/null || true)"
if [ -z "$BLOOD_BIN" ] && [ -x "$HOME/.blood/bin/blood" ]; then
  BLOOD_BIN="$HOME/.blood/bin/blood"
fi

if [ -n "$BLOOD_BIN" ]; then
  make -s -C blood BLOOD="$BLOOD_BIN"
elif [ ! -x "$PWD/blood/fontlab" ]; then
  echo "fontlab needs the Blood compiler (blood) to build blood/fontlab." >&2
  exit 1
fi

mkdir -p "$HOME/.local/bin"
ln -sfn "$PWD/blood/fontlab" "$HOME/.local/bin/fontlab"
echo "command: ~/.local/bin/fontlab -> $PWD/blood/fontlab"
case ":$PATH:" in *":$HOME/.local/bin:"*) ;; *) echo "note: add ~/.local/bin to your PATH";; esac

if command -v cc >/dev/null; then
  # Replace by rename, never overwrite in place: running processes have the old file mapped.
  make -B -s -C chromium
  mkdir -p "$RUNTIME"
  tmp="$RUNTIME/.fontlab-text-shim.so.$$"
  cp "$PWD/chromium/fontlab-text-shim.so" "$tmp"
  chmod 755 "$tmp"
  mv -f "$tmp" "$RUNTIME/fontlab-text-shim.so"
  rm -f "$RUNTIME/.shim-source.sha256"
  echo "shim: $RUNTIME/fontlab-text-shim.so"
else
  echo "note: no C compiler (cc), skipping the Chromium shim. Install gcc and run this again."
fi

./blood/fontlab apply
echo "done. Run: fontlab"
