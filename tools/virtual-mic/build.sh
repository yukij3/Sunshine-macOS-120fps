#!/bin/bash
# Build SunshineMicrophone.driver (universal arm64 + x86_64) into ./out and code-sign it.
#
#   SIGN_IDENTITY  codesign identity (name or SHA-1). Default: "-" (ad hoc).
#   ARCHS          architectures to build. Default: "arm64 x86_64".
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
out="$here/out"
bundle="$out/SunshineMicrophone.driver"
identity="${SIGN_IDENTITY:--}"
archs="${ARCHS:-arm64 x86_64}"

if [[ -z "$identity" ]]; then
  echo "SIGN_IDENTITY is empty; use '-' for ad hoc signing" >&2
  exit 1
fi

arch_flags=()
for a in $archs; do arch_flags+=(-arch "$a"); done

rm -rf "$bundle"
mkdir -p "$bundle/Contents/MacOS" "$bundle/Contents/Resources"

plutil -lint "$here/src/Info.plist" >/dev/null
cp "$here/src/Info.plist" "$bundle/Contents/Info.plist"

xcrun clang "${arch_flags[@]}" \
  -std=c11 -O2 -Wall -Wextra -Werror \
  -fvisibility=hidden \
  -mmacosx-version-min=11.0 \
  -bundle \
  -framework CoreAudio -framework CoreFoundation \
  -o "$bundle/Contents/MacOS/SunshineMicrophone" \
  "$here/src/SunshineMicrophone.c"

# Always pass the identity explicitly; never let codesign pick one.
codesign --force --sign "$identity" --timestamp=none \
  --identifier "dev.lizardbyte.app.Sunshine.microphone" \
  "$bundle"

codesign --verify --strict --verbose=1 "$bundle"
plutil -lint "$bundle/Contents/Info.plist" >/dev/null
echo "built: $bundle"
echo "archs: $(lipo -archs "$bundle/Contents/MacOS/SunshineMicrophone")"
echo "signed with: $identity"
