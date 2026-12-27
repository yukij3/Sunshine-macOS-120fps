#!/bin/bash
# Test vdisplay-for-client.sh with a stub VDisplay, a stub osascript and a temporary HOME.
# Touches no display. The stub VDisplay records its arguments and publishes the requested mode
# after three more reads, as the real app does asynchronously.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
script="$(dirname "$here")/vdisplay-for-client.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
export HOME="$tmp/home" STUB="$tmp/state"
vd="$HOME/Applications/VDisplay.app/Contents/MacOS/VDisplay"
log="$HOME/Library/Logs/sunshine/vdisplay-for-client.log"
mkdir -p "$tmp/bin" "$STUB" "${vd%/*}"
export PATH="$tmp/bin:$PATH"

cat >"$tmp/bin/osascript" <<'STUB'
#!/bin/bash
cat >/dev/null
if [[ -f "$STUB/slow" && -f "$STUB/next" ]]; then  # the size after 2 s, the right rate a few reads later
  sleep 2; echo "1280x720@60" >"$STUB/mode"; rm "$STUB/slow"
elif [[ -f "$STUB/next" ]]; then
  n=$(($(cat "$STUB/reads" 2>/dev/null || echo 0) + 1)); echo "$n" >"$STUB/reads"
  ((n < 4)) || mv "$STUB/next" "$STUB/mode"
fi
cat "$STUB/mode" 2>/dev/null
STUB
cat >"$vd" <<'STUB'
#!/bin/bash
echo "$*" >"$STUB/args"
[[ -f "$STUB/fail" ]] && exit 1
[[ -f "$STUB/stuck" ]] || echo "$3@$(cat "$STUB/rate" 2>/dev/null || echo "$5")" >"$STUB/next"
STUB
chmod +x "$tmp/bin/osascript" "$vd"

# check <name> <mode before> <WIDTHxHEIGHT@FPS> <expected VDisplay arguments> <expected log text>
check() {
  local name="$1" size="${3%@*}" args=""
  rm -f "$STUB"/{args,reads,next,mode} "$log"
  [[ -z "$2" ]] || echo "$2" >"$STUB/mode"
  SUNSHINE_CLIENT_NAME=test SUNSHINE_CLIENT_WIDTH="${size%x*}" SUNSHINE_CLIENT_HEIGHT="${size#*x}" \
    SUNSHINE_CLIENT_FPS="${3#*@}" "$script"
  [[ -f "$STUB/args" ]] && args="$(cat "$STUB/args")"
  if [[ "$args" != "$4" ]] || ! grep -qF -- "$5" "$log"; then
    echo "FAIL: $name: args '$args', log: $(cat "$log")" >&2
    exit 1
  fi
  echo "ok: $name"
}

check "changes the mode" "1920x1080@60" "2560x1440@120" \
  "--set --size 2560x1440 --hz 120 --retina off --ratio 16:9" "display set to 2560x1440@120"
check "size without a known ratio" "1920x1080@60" "1920x1010@60" \
  "--set --size 1920x1010 --hz 60 --retina off" "display set to 1920x1010@60"
check "display does not exist yet" "" "1920x1080@60" \
  "--set --size 1920x1080 --hz 60 --retina off --ratio 16:9" "display set to 1920x1080@60"
check "mode already right" "1920x1080@60" "1920x1080@60" "" "already 1920x1080@60"
check "Retina is not the same mode" "1920x1080 Retina@60" "1920x1080@60" \
  "--set --size 1920x1080 --hz 60 --retina off --ratio 16:9" "display set to 1920x1080@60"
check "only the rate changes" "1920x1080@60" "1920x1080@120" \
  "--set --size 1920x1080 --hz 120 --retina off --ratio 16:9" "display set to 1920x1080@120"
check "too large" "1920x1080@60" "5120x2880@60" "" "outside VDisplay's limits"
check "no client size" "1920x1080@60" "x@60" "" "no client size"
touch "$STUB/fail"
check "VDisplay fails" "1920x1080@60" "1280x720@60" \
  "--set --size 1280x720 --hz 60 --retina off --ratio 16:9" "failed, display left as is"
rm "$STUB/fail"
touch "$STUB/slow"
check "rate arrives after a late size" "1920x1080@60" "1280x720@120" \
  "--set --size 1280x720 --hz 120 --retina off --ratio 16:9" "display set to 1280x720@120"
echo 60 >"$STUB/rate"
check "rate not offered" "1920x1080@60" "1920x1080@90" \
  "--set --size 1920x1080 --hz 90 --retina off --ratio 16:9" "display is still 1920x1080@60"
rm "$STUB/rate"
touch "$STUB/stuck"
check "bounded wait" "1920x1080@60" "1280x720@60" \
  "--set --size 1280x720 --hz 60 --retina off --ratio 16:9" "display is still 1920x1080@60"
rm "$vd"
check "VDisplay not installed" "1920x1080@60" "1280x720@60" "" "VDisplay is not installed"
