#!/bin/bash
# Build the driver (if needed) and the test harness, then run the harness against the
# built bundle. No root needed: the driver is loaded in-process with a fake HAL host.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
root="$(dirname "$here")"
exe="$root/out/SunshineMicrophone.driver/Contents/MacOS/SunshineMicrophone"

if [[ ! -x "$exe" || "$root/src/SunshineMicrophone.c" -nt "$exe" ]]; then
  "$root/build.sh"
fi

mkdir -p "$root/out/test"
harness="$root/out/test/harness"
xcrun clang -std=c11 -O1 -g -Wall -Wextra -Werror \
  -framework CoreAudio -framework CoreFoundation \
  -o "$harness" "$here/harness.c"

echo "== native ($(uname -m))"
"$harness" "$exe"

# Exercise the x86_64 slice too when Rosetta is available.
if [[ "$(uname -m)" == "arm64" ]] && lipo -archs "$exe" | grep -q x86_64 && arch -x86_64 /usr/bin/true 2>/dev/null; then
  xcrun clang -arch x86_64 -std=c11 -O1 -g -Wall -Wextra -Werror \
    -framework CoreAudio -framework CoreFoundation \
    -o "$harness-x86_64" "$here/harness.c"
  echo "== x86_64 (Rosetta)"
  arch -x86_64 "$harness-x86_64" "$exe"
fi
