#!/bin/bash
# Turn the virtual display off and remove VDisplay.app and its LaunchAgent. Safe to re-run.
#
#   ./uninstall.sh
set -euo pipefail

label="dev.lizardbyte.app.Sunshine.vdisplay"
dest="$HOME/Applications/VDisplay.app"
exe="$dest/Contents/MacOS/VDisplay"

launchctl bootout "gui/$(id -u)/$label" 2>/dev/null || true
if [[ -x "$exe" ]]; then "$exe" --quit || true; fi
rm -rf "$dest" "$HOME/Library/LaunchAgents/$label.plist"
echo "Removed $dest and its LaunchAgent."
echo "Remove the vdisplay-for-client.sh prep command from Sunshine's application too."
