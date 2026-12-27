#!/bin/bash
# Sunshine prep command: switch the VDisplay virtual display to the connecting client's
# resolution and frame rate, and wait until the change is visible before capture starts.
#
# Sunshine passes SUNSHINE_CLIENT_WIDTH, _HEIGHT and _FPS. VDisplay is started if it is not
# running. Always exits 0: on any problem the stream starts on the current mode and the
# reason is in the log.
VD="$HOME/Applications/VDisplay.app/Contents/MacOS/VDisplay"
LOG="$HOME/Library/Logs/sunshine/vdisplay-for-client.log"
TIMEOUT=5  # seconds to wait for the new mode

mkdir -p "${LOG%/*}"
log() { printf '%s %s: %s\n' "$(date '+%F %T')" "${SUNSHINE_CLIENT_NAME:-?}" "$*" >>"$LOG"; }

# Print VDisplay's current mode as WxH@HZ, or nothing if the display does not exist. Display ids
# change when it is recreated, so match the vendor, product and serial set in src/VDDisplay.m.
current_mode() {
  osascript -l JavaScript 2>/dev/null <<'JS'
ObjC.import('AppKit');
function run() {
  for (const screen of $.NSScreen.screens.js) {
    const id = screen.deviceDescription.objectForKey('NSScreenNumber').js;
    if ($.CGDisplayVendorNumber(id) !== 0xF0F0 || $.CGDisplayModelNumber(id) !== 0x0240 ||
        $.CGDisplaySerialNumber(id) !== 1) continue;
    const mode = $.CGDisplayCopyDisplayMode(id);
    const w = $.CGDisplayModeGetWidth(mode), h = $.CGDisplayModeGetHeight(mode);
    const retina = $.CGDisplayModeGetPixelWidth(mode) > w ? ' Retina' : '';
    return `${w}x${h}${retina}@${Math.round($.CGDisplayModeGetRefreshRate(mode))}`;
  }
}
JS
}

w="${SUNSHINE_CLIENT_WIDTH:-}" h="${SUNSHINE_CLIENT_HEIGHT:-}" fps="${SUNSHINE_CLIENT_FPS:-}"
if ! [[ "$w" =~ ^[0-9]+$ && "$h" =~ ^[0-9]+$ ]]; then
  log "no client size (w='$w' h='$h'), display left as is"; exit 0
fi
if (( w < 320 || h < 320 || w > 3840 || h > 2160 )); then
  log "${w}x${h} is outside VDisplay's limits, display left as is"; exit 0
fi
[[ "$fps" =~ ^[0-9]+$ ]] && (( fps >= 24 && fps <= 500 )) || fps=60

if [[ ! -x "$VD" ]]; then
  log "VDisplay is not installed ($VD), display left as is"; exit 0
fi
if [[ "$(current_mode)" == "${w}x${h}@${fps}" ]]; then
  log "already ${w}x${h}@${fps}"; exit 0
fi

# The aspect ratio only selects an entry in VDisplay's own window; pass the one within 1 %, if any.
ratio=$(awk -v w="$w" -v h="$h" 'BEGIN {
  n = split("16:9 16:10 21:9 3:2 4:3 5:4 1:1 32:27 8:9 16:27 9:16", k, " ")
  split("1.7778 1.6 2.3704 1.5 1.3333 1.25 1 1.1852 0.8889 0.5926 0.5625", v, " ")
  for (i = 1; i <= n; i++) { d = w / h / v[i] - 1; if (d < 0) d = -d; if (d < 0.01) { print k[i]; exit } } }')

args=(--set --size "${w}x${h}" --hz "$fps" --retina off)
[[ -n "$ratio" ]] && args+=(--ratio "$ratio")
# Starts VDisplay with these settings if it is not running.
if ! "$VD" "${args[@]}" >>"$LOG" 2>&1; then
  log "VDisplay ${args[*]} failed, display left as is"; exit 0
fi

# VDisplay applies the change asynchronously. Once the size is right, wait only a little longer for
# the rate. SECONDS counts clock ticks, so "> limit" means at least that many full seconds.
SECONDS=0 limit=$TIMEOUT sized=
while mode=$(current_mode); [[ "$mode" != "${w}x${h}@${fps}" ]]; do
  if [[ -z "$sized" && "${mode%@*}" == "${w}x${h}" ]]; then
    sized=1 limit=$((SECONDS + 1))
  fi
  if (( SECONDS > limit )); then
    log "asked for ${w}x${h}@${fps}, display is still ${mode:-missing} after ${SECONDS} s"; exit 0
  fi
  sleep 0.05
done
log "display set to $mode"
exit 0
