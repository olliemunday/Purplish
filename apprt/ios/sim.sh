#!/bin/zsh
# Builds the real iPhone app (emulator core included) for the iOS Simulator and runs it there: for seeing the UI with a
# booting guest on simulated hosts (iPhone Duo, iPads). Not for performance work. A simulator app is a macOS process,
# so JIT memory needs no debugger (native/cpu/dual_map.cpp, TARGET_OS_SIMULATOR); no built-in StikJIT helper.
#
#   apprt/ios/sim.sh [UDID|booted]      build, install and launch (default: the booted simulator)
#
# env: BUILD (default ~/Developer/ios-purplish-build-sim), BUNDLE_ID (default dev.purplish.emu.sim)
set -e
HERE=${0:A:h}
BUILD=${BUILD:-$HOME/Developer/ios-purplish-build-sim}
BUNDLE_ID=${BUNDLE_ID:-dev.purplish.emu.sim}
DEV=${1:-booted}
SDK=iphonesimulator zsh $HERE/core.sh $BUILD 17.0
echo "== build app (simulator)"
cmake -G Xcode -S $HERE -B $BUILD/app/xcode -DCMAKE_OSX_SYSROOT=iphonesimulator -DEMU_BUILD=$BUILD -DBUNDLE_ID=$BUNDLE_ID -DTROLLSTORE=ON >/dev/null
xcodebuild -project $BUILD/app/xcode/PurplishApp.xcodeproj -target Purplish -configuration Release -sdk iphonesimulator \
    ARCHS=arm64 ONLY_ACTIVE_ARCH=NO CODE_SIGNING_ALLOWED=NO build > $BUILD/app/xcodebuild.log 2>&1 \
    || { grep -E "error" $BUILD/app/xcodebuild.log | head -20; echo "xcodebuild failed: $BUILD/app/xcodebuild.log"; exit 1; }
APP=$BUILD/app/xcode/Release-iphonesimulator/Purplish.app
codesign --force --sign - $APP 2>/dev/null
echo "built $APP"
xcrun simctl install $DEV $APP
xcrun simctl launch --terminate-running-process $DEV $BUNDLE_ID
