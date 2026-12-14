#!/bin/bash
# Install SunshineMicrophone.driver into the system HAL plug-in folder and restart
# coreaudiod so the "Sunshine Microphone" input device appears. Safe to re-run.
#
#   sudo ./install.sh [path/to/SunshineMicrophone.driver]
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
src="${1:-$here/out/SunshineMicrophone.driver}"
hal_dir="/Library/Audio/Plug-Ins/HAL"
dest="$hal_dir/SunshineMicrophone.driver"
device_name="Sunshine Microphone"

if [[ "$(id -u)" -ne 0 ]]; then
  echo "install.sh must run as root (it writes to $hal_dir and restarts coreaudiod)." >&2
  echo "Run: sudo $0 $*" >&2
  exit 1
fi

if [[ ! -f "$src/Contents/MacOS/SunshineMicrophone" || ! -f "$src/Contents/Info.plist" ]]; then
  echo "Driver bundle not found at: $src" >&2
  echo "Build it first: $here/build.sh" >&2
  exit 1
fi
codesign --verify --strict "$src"

restart_coreaudiod() {
  if ! launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null; then
    killall coreaudiod 2>/dev/null || true
  fi
}

device_present() {
  system_profiler SPAudioDataType 2>/dev/null | grep -q "^[[:space:]]*${device_name}:"
}

mkdir -p "$hal_dir"
rm -rf "$dest"
ditto "$src" "$dest"
chown -R root:wheel "$dest"
chmod -R u+rwX,go+rX,go-w "$dest"
echo "Installed $dest"

echo "Restarting coreaudiod..."
restart_coreaudiod

for _ in $(seq 1 30); do
  if device_present; then
    echo "OK: '$device_name' is available as an input device."
    exit 0
  fi
  sleep 1
done

echo "WARNING: '$device_name' did not appear within 30 s." >&2
echo "Check: log show --last 2m --predicate 'process == \"coreaudiod\" OR process CONTAINS \"Core-Audio-Driver\"' | grep -i sunshine" >&2
exit 1
