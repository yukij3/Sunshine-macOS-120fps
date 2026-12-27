#!/bin/bash
# Build VDisplay.app (universal arm64 + x86_64) into ./out and code-sign it.
#
#   SIGN_IDENTITY  codesign identity (name or SHA-1). Default: "-" (ad hoc).
#   ARCHS          architectures to build. Default: "arm64 x86_64".
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
bundle="$here/out/VDisplay.app"
identity="${SIGN_IDENTITY:--}"
archs="${ARCHS:-arm64 x86_64}"

arch_flags=()
for a in $archs; do arch_flags+=(-arch "$a"); done

rm -rf "$bundle"
mkdir -p "$bundle/Contents/MacOS" "$bundle/Contents/Resources"

plutil -lint "$here/src/Info.plist" >/dev/null
cp "$here/src/Info.plist" "$bundle/Contents/Info.plist"
install -m 755 "$here/vdisplay-for-client.sh" "$bundle/Contents/Resources/"
sips -s format icns -z 512 512 "$here/src/AppIcon.svg" \
  --out "$bundle/Contents/Resources/AppIcon.icns" >/dev/null ||
  echo "WARNING: could not convert the icon; the app gets the generic one" >&2

xcrun clang "${arch_flags[@]}" \
  -fobjc-arc -O2 -Wall -Wextra -Wno-unused-parameter -Werror \
  -mmacosx-version-min=14.0 \
  -framework AppKit \
  -o "$bundle/Contents/MacOS/VDisplay" \
  "$here"/src/*.m

# Always pass the identity explicitly; never let codesign pick one.
codesign --force --sign "$identity" --timestamp=none \
  --identifier "dev.lizardbyte.app.Sunshine.vdisplay" \
  "$bundle"

codesign --verify --strict --verbose=1 "$bundle"
echo "built: $bundle"
echo "archs: $(lipo -archs "$bundle/Contents/MacOS/VDisplay")"
echo "signed with: $identity"
