#!/bin/zsh
# TrollStore build: apprt/ios/tipa.sh [out.tipa]
# Builds libios-user.a + the app unsigned (CMake TROLLSTORE=ON), signs the binary with ldid and
# Purplish-trollstore.entitlements, zips Payload/ into a .tipa. Install it with TrollStore (iOS 14.0-16.6.1, 17.0).
# JIT: the app gets it itself (main.mm try_self_jit). If that fails, use TrollStore's "Open with JIT".
#   EMU_BUILD  iOS cross-build dir (default ~/Developer/ios-purplish-build-iphone)
#   BUNDLE_ID  default dev.purplish.emu;  SKIP_EMU 1 = no ninja
#   MIN_IOS    app deployment target (default 17.0). iOS 16: MIN_IOS=16.0 with an EMU_BUILD configured
#              -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 (e.g. ~/Developer/ios-purplish-build-ios16)
set -e
HERE=${0:A:h}
EMU_BUILD=${EMU_BUILD:-$HOME/Developer/ios-purplish-build-iphone}
BUNDLE_ID=${BUNDLE_ID:-dev.purplish.emu}
MIN_IOS=${MIN_IOS:-17.0}
B=$EMU_BUILD/app-tipa
OUT=${${1:-$B/Purplish.tipa}:A}
command -v ldid >/dev/null || { echo "ldid not found (brew install ldid)"; exit 1; }
[[ "$SKIP_EMU" == 1 ]] || { echo "== build emulator ($EMU_BUILD)"; ninja -C $EMU_BUILD ios-user | tail -1; }
echo "== build app (unsigned)"
cmake -G Xcode -S $HERE -B $B/xcode -DEMU_BUILD=$EMU_BUILD -DBUNDLE_ID=$BUNDLE_ID -DTROLLSTORE=ON -DAPP_MIN_IOS=$MIN_IOS >/dev/null
xcodebuild -project $B/xcode/PurplishApp.xcodeproj -target Purplish -configuration Release -sdk iphoneos \
    CODE_SIGNING_ALLOWED=NO build > $B/xcodebuild.log 2>&1 \
    || { grep -E "error" $B/xcodebuild.log | head -20; echo "xcodebuild failed: $B/xcodebuild.log"; exit 1; }
APP=$B/xcode/Release-iphoneos/Purplish.app
echo "== sign ($APP)"
rm -rf $B/Payload; mkdir -p $B/Payload
cp -R $APP $B/Payload/
rm -rf $B/Payload/Purplish.app/_CodeSignature $B/Payload/Purplish.app/embedded.mobileprovision
ldid -S$HERE/Purplish-trollstore.entitlements $B/Payload/Purplish.app/Purplish
ldid -e $B/Payload/Purplish.app/Purplish | plutil -p - | sed 's/^/  ent /'
rm -f $OUT
(cd $B && zip -qry $OUT Payload)
echo "built $OUT ($(du -h $OUT | cut -f1))"
