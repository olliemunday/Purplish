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
cp "$HERE"/../{THIRD_PARTY_NOTICES.md,LICENSE,native/gles/vendor/COPYING,art/icon-512.png} "$HERE"/../legal/*.txt "$APP/"   # Settings > About
cp "$HERE/../3d/iphone4_black/iphone4_black.usdz" "$APP/iphone4_black.usdz"   # 3D phones
cp "$HERE/../3d/iphone4_white/iphone4_white.usdz" "$APP/iphone4_white.usdz"
cp "$HERE/../3d/iphone4s_black/iphone4s_black.usdz" "$APP/iphone4s_black.usdz"
cp "$HERE/../3d/iphone4s_white/iphone4s_white.usdz" "$APP/iphone4s_white.usdz"
cp "$HERE/../3d/iphone5_slate/iphone5_slate.usdz" "$APP/iphone5_slate.usdz"
cp "$HERE/../3d/iphone5_white/iphone5_white.usdz" "$APP/iphone5_white.usdz"
cp "$HERE/../3d/iphone5s_spacegray/iphone5s_spacegray.usdz" "$APP/iphone5s_spacegray.usdz"
cp "$HERE/../3d/iphone5s_silver/iphone5s_silver.usdz" "$APP/iphone5s_silver.usdz"
cp "$HERE/../3d/iphone5s_gold/iphone5s_gold.usdz" "$APP/iphone5s_gold.usdz"
cp "$HERE/../3d/iphone3gs/iphone3gs.usdz" "$APP/iphone3gs.usdz"
cp "$HERE/../3d/iphone3g/iphone3g.usdz" "$APP/iphone3g.usdz"
cp "$HERE/../3d/iphone2g/iphone2g.usdz" "$APP/iphone2g.usdz"
cp "$HERE/../3d/ipodtouch2g/ipodtouch2g.usdz" "$APP/ipodtouch2g.usdz"
cp "$HERE/../3d/ipodtouch1g/ipodtouch1g.usdz" "$APP/ipodtouch1g.usdz"
cp "$HERE/../3d/hdri/studio.exr" "$APP/studio.exr"
cp "$HERE/../3d/ipadmini1_slate/ipadmini1_slate.usdz" "$APP/ipadmini1_slate.usdz"
cp "$HERE/../3d/ipadmini1_white/ipadmini1_white.usdz" "$APP/ipadmini1_white.usdz"
cp "$HERE/../3d/ipad1/ipad1.usdz" "$APP/ipad1.usdz"
cp "$HERE/../3d/ipodtouch4g_black/ipodtouch4g_black.usdz" "$APP/ipodtouch4g_black.usdz"
cp "$HERE/../3d/ipodtouch4g_white/ipodtouch4g_white.usdz" "$APP/ipodtouch4g_white.usdz"
cp "$HERE/../3d/ipodtouch5g_slate/ipodtouch5g_slate.usdz" "$APP/ipodtouch5g_slate.usdz"
cp "$HERE/../3d/ipodtouch5g_silver/ipodtouch5g_silver.usdz" "$APP/ipodtouch5g_silver.usdz"
cp "$HERE/../3d/ipodtouch5g_pink/ipodtouch5g_pink.usdz" "$APP/ipodtouch5g_pink.usdz"
cp "$HERE/../3d/ipodtouch5g_yellow/ipodtouch5g_yellow.usdz" "$APP/ipodtouch5g_yellow.usdz"
cp "$HERE/../3d/ipodtouch5g_blue/ipodtouch5g_blue.usdz" "$APP/ipodtouch5g_blue.usdz"
cp "$HERE/../3d/ipodtouch5g_red/ipodtouch5g_red.usdz" "$APP/ipodtouch5g_red.usdz"
cp "$HERE/../3d/iphone6_spacegray/iphone6_spacegray.usdz" "$APP/iphone6_spacegray.usdz"
cp "$HERE/../3d/iphone6_silver/iphone6_silver.usdz" "$APP/iphone6_silver.usdz"
cp "$HERE/../3d/iphone6_gold/iphone6_gold.usdz" "$APP/iphone6_gold.usdz"
cp "$HERE/../3d/iphone6s_spacegray/iphone6s_spacegray.usdz" "$APP/iphone6s_spacegray.usdz"
cp "$HERE/../3d/iphone6s_silver/iphone6s_silver.usdz" "$APP/iphone6s_silver.usdz"
cp "$HERE/../3d/iphone6s_gold/iphone6s_gold.usdz" "$APP/iphone6s_gold.usdz"
cp "$HERE/../3d/iphone6s_rosegold/iphone6s_rosegold.usdz" "$APP/iphone6s_rosegold.usdz"
codesign --force --sign - "$APP"
echo "built $APP"
if [ "${1:-}" = run ]; then
  xcrun simctl install booted "$APP"
  xcrun simctl terminate booted com.olliemunday.purplish.ui 2>/dev/null || true
  xcrun simctl launch booted com.olliemunday.purplish.ui
fi
