#!/bin/bash
# Build Purplish UI (SwiftUI, iOS Simulator) without an xcodeproj.
# Usage: ui/build.sh [run]   Output: ~/Developer/ios-ui-build/PurplishUI.app
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${PURPLISH_UI_OUT:-$HOME/Developer/ios-ui-build}"
APP="$OUT/PurplishUI.app"
SDK="$(xcrun --sdk iphonesimulator --show-sdk-path)"
ARCH="$(uname -m)"; [ "$ARCH" = x86_64 ] || ARCH=arm64
rm -rf "$APP"; mkdir -p "$APP"
xcrun swiftc -swift-version 5 -O -parse-as-library \
  -target "$ARCH-apple-ios17.0-simulator" -sdk "$SDK" \
  "$HERE"/Sources/*.swift "$HERE"/Sim/*.swift -o "$APP/PurplishUI"
cp "$HERE/Info.plist" "$APP/Info.plist"
cp "$HERE/boot.jpeg" "$APP/boot.jpeg"
cp "$HERE/boot7.png" "$APP/boot7.png"
cp "$HERE/../3d/iphone4/iphone4.usdz" "$APP/iphone4.usdz"   # 3D phones
cp "$HERE/../3d/iphone5/iphone5.usdz" "$APP/iphone5.usdz"
cp "$HERE/../3d/iphone3gs/iphone3gs.usdz" "$APP/iphone3gs.usdz"
cp "$HERE/../3d/iphone3g/iphone3g.usdz" "$APP/iphone3g.usdz"
cp "$HERE/../3d/iphone2g/iphone2g.usdz" "$APP/iphone2g.usdz"
codesign --force --sign - "$APP"
echo "built $APP"
if [ "${1:-}" = run ]; then
  xcrun simctl install booted "$APP"
  xcrun simctl terminate booted com.olliemunday.purplish.ui 2>/dev/null || true
  xcrun simctl launch booted com.olliemunday.purplish.ui
fi
