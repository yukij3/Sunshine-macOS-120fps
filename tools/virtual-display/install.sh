#!/bin/bash
# Install VDisplay.app into ~/Applications and start it now and at every login through a
# LaunchAgent. Safe to re-run. Replaces a running VDisplay, so its display goes away and
# comes back: do not run it over a stream of that display.
#
#   ./install.sh [path/to/VDisplay.app]
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
src="${1:-$here/out/VDisplay.app}"
label="dev.lizardbyte.app.Sunshine.vdisplay"
dest="$HOME/Applications/VDisplay.app"
exe="$dest/Contents/MacOS/VDisplay"
plist="$HOME/Library/LaunchAgents/$label.plist"
log="$HOME/Library/Logs/vdisplay.log"
domain="gui/$(id -u)"

if [[ "$(id -u)" -eq 0 ]]; then
  echo "Run install.sh as the user who streams, not as root." >&2
  exit 1
fi

if [[ ! -x "$src/Contents/MacOS/VDisplay" ]]; then
  echo "App not found at: $src" >&2
  echo "Build it first: $here/build.sh" >&2
  exit 1
fi
if [[ "$src" -ef "$dest" ]]; then
  echo "$src is the installed app itself; pass the built one." >&2
  exit 1
fi
codesign --verify --strict "$src"

launchctl bootout "$domain/$label" 2>/dev/null || true
if [[ -x "$exe" ]]; then "$exe" --quit || true; fi

mkdir -p "$HOME/Applications" "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"
rm -rf "$dest"
ditto "$src" "$dest"
sed -e "s|@LABEL@|$label|g" -e "s|@EXE@|$exe|g" -e "s|@LOG@|$log|g" \
  "$here/src/launchd.plist.in" >"$plist"
plutil -lint "$plist" >/dev/null
echo "Installed $dest"

launchctl bootstrap "$domain" "$plist"

for _ in $(seq 1 15); do
  if system_profiler SPDisplaysDataType 2>/dev/null | grep -q "^[[:space:]]*VDisplay:"; then
    echo "OK: the virtual display is on."
    echo "Prep command for Sunshine: $dest/Contents/Resources/vdisplay-for-client.sh"
    exit 0
  fi
  sleep 1
done

echo "WARNING: the virtual display did not appear within 15 s. Check $log" >&2
exit 1
