#!/bin/bash
# Remove SunshineMicrophone.driver and restart coreaudiod. Safe to re-run.
#
#   sudo ./uninstall.sh
set -euo pipefail

dest="/Library/Audio/Plug-Ins/HAL/SunshineMicrophone.driver"
device_name="Sunshine Microphone"

if [[ "$(id -u)" -ne 0 ]]; then
  echo "uninstall.sh must run as root (it removes $dest and restarts coreaudiod)." >&2
  echo "Run: sudo $0" >&2
  exit 1
fi

restart_coreaudiod() {
  if ! launchctl kickstart -k system/com.apple.audio.coreaudiod 2>/dev/null; then
    killall coreaudiod 2>/dev/null || true
  fi
}

device_present() {
  system_profiler SPAudioDataType 2>/dev/null | grep -q "^[[:space:]]*${device_name}:"
}

if [[ -e "$dest" ]]; then
  rm -rf "$dest"
  echo "Removed $dest"
else
  echo "Not installed ($dest does not exist)."
fi

if ! device_present; then
  echo "OK: '$device_name' is not present."
  exit 0
fi

echo "Restarting coreaudiod..."
restart_coreaudiod

for _ in $(seq 1 30); do
  if ! device_present; then
    echo "OK: '$device_name' removed."
    exit 0
  fi
  sleep 1
done

echo "WARNING: '$device_name' is still listed after 30 s; a reboot will finish the removal." >&2
exit 1
