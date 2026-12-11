#!/bin/zsh
# Release builds: apprt/ios/release.sh [out-dir]   (default ~/Developer/purplish-release-<version>)
#   Purplish-<v>.ipa                    sideloading, iOS 17.0+, built-in JIT helper (core: IPHONE_BUILD)
#   Purplish-<v>.tipa                   TrollStore, iOS 16.0+, self-JIT (core: IOS16_BUILD, tipa.sh)
#   purplish_<v>_iphoneos-arm64.deb     rootless jailbreak (Sileo/Zebra), iOS 16.0+, self-JIT (deb.sh)
#   IPHONE_BUILD  core cross-build, deployment 17.0 (default ~/Developer/ios-purplish-build-iphone)
#   IOS16_BUILD   core cross-build, deployment 16.0 (default ~/Developer/ios-purplish-build-ios16)
set -e
HERE=${0:A:h}
IPHONE_BUILD=${IPHONE_BUILD:-$HOME/Developer/ios-purplish-build-iphone}
IOS16_BUILD=${IOS16_BUILD:-$HOME/Developer/ios-purplish-build-ios16}
V=$(plutil -extract CFBundleShortVersionString raw $HERE/Info.plist)
DEF="$HOME/Developer/purplish-release-$V"
R=${${1:-$DEF}:A}
mkdir -p $R
command -v ldid >/dev/null || { echo "ldid not found (brew install ldid)"; exit 1; }

echo "== cores"
ninja -C $IPHONE_BUILD ios-user | tail -1
ninja -C $IOS16_BUILD ios-user | tail -1

echo "== ipa (iOS 17.0+)"
B=$IPHONE_BUILD/app-ipa
rm -rf $B/xcode/Release-iphoneos   # no stale extension from an older configuration
cmake -G Xcode -S $HERE -B $B/xcode -DEMU_BUILD=$IPHONE_BUILD -DBUNDLE_ID=dev.purplish.emu -DTROLLSTORE=OFF -DAPP_MIN_IOS=17.0 >/dev/null
xcodebuild -project $B/xcode/PurplishApp.xcodeproj -target Purplish -configuration Release -sdk iphoneos \
    CODE_SIGNING_ALLOWED=NO build > $B/xcodebuild.log 2>&1 \
    || { grep error $B/xcodebuild.log | head; echo "xcodebuild failed: $B/xcodebuild.log"; exit 1; }
rm -rf $B/Payload; mkdir -p $B/Payload
cp -R $B/xcode/Release-iphoneos/Purplish.app $B/Payload/
rm -rf $B/Payload/Purplish.app/_CodeSignature $B/Payload/Purplish.app/embedded.mobileprovision
[[ -f $B/Payload/Purplish.app/PlugIns/PurplishJIT.appex/PurplishJIT ]] \
    || { echo "no PurplishJIT.appex (external-sources/StikJIT missing?)"; exit 1; }
ldid -S$HERE/Purplish.entitlements $B/Payload/Purplish.app/PlugIns/PurplishJIT.appex/PurplishJIT
ldid -S$HERE/Purplish.entitlements $B/Payload/Purplish.app/Purplish
rm -f $R/Purplish-$V.ipa; (cd $B && zip -qry $R/Purplish-$V.ipa Payload)

echo "== tipa + deb (iOS 16.0+)"
EMU_BUILD=$IOS16_BUILD SKIP_EMU=1 MIN_IOS=16.0 BUNDLE_ID=dev.purplish.emu zsh $HERE/tipa.sh $R/Purplish-$V.tipa | grep -v "ent "
EMU_BUILD=$IOS16_BUILD SKIP_EMU=1 SKIP_APP=1 MIN_IOS=16.0 BUNDLE_ID=dev.purplish.emu zsh $HERE/deb.sh $R/purplish_${V}_iphoneos-arm64.deb | tail -1

echo "== $R"
for f in $R/Purplish-$V.ipa $R/Purplish-$V.tipa; do
    I=$(mktemp); unzip -p $f Payload/Purplish.app/Info.plist > $I
    echo "  ${f:t}: $(plutil -extract CFBundleShortVersionString raw $I) min iOS $(plutil -extract MinimumOSVersion raw $I) ($(du -h $f | cut -f1))"
    rm -f $I
done
echo "  purplish_${V}_iphoneos-arm64.deb ($(du -h $R/purplish_${V}_iphoneos-arm64.deb | cut -f1))"
