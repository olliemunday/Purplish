#!/bin/zsh
# Jailbreak build: apprt/ios/deb.sh [out.deb]
# Rootless .deb for Sileo/Zebra/apt (palera1n rootless, Dopamine; arch iphoneos-arm64): the app as
# /var/jb/Applications/Purplish.app, signed with ldid and Purplish-trollstore.entitlements, registered with
# uicache after install. The app is the TrollStore build (tipa.sh), same entitlements and self-JIT (main.mm
# try_self_jit). With no data container it keeps its files in /var/mobile/Library/Purplish (main.mm early_ctor).
#   EMU_BUILD  iOS cross-build dir configured for MIN_IOS (default ~/Developer/ios-purplish-build-ios16)
#   MIN_IOS    deployment target and the package's firmware dependency (default 16.0)
#   BUNDLE_ID  default dev.purplish.emu;  SKIP_EMU 1 = no ninja;  SKIP_APP 1 = reuse $EMU_BUILD/app-tipa/Payload
set -e
HERE=${0:A:h}
export EMU_BUILD=${EMU_BUILD:-$HOME/Developer/ios-purplish-build-ios16}
export MIN_IOS=${MIN_IOS:-16.0}
export BUNDLE_ID=${BUNDLE_ID:-dev.purplish.emu}
B=$EMU_BUILD/app-deb
[[ "$SKIP_APP" == 1 ]] || zsh $HERE/tipa.sh $EMU_BUILD/app-tipa/Purplish.tipa
SRC=$EMU_BUILD/app-tipa/Payload/Purplish.app
VER=$(plutil -extract CFBundleShortVersionString raw $SRC/Info.plist)
DEF="$B/purplish_${VER}_iphoneos-arm64.deb"
OUT=${${1:-$DEF}:A}

echo "== stage ($B)"
rm -rf $B/root; mkdir -p $B/root/var/jb/Applications $B/root/DEBIAN
cp -R $SRC $B/root/var/jb/Applications/
ldid -S$HERE/Purplish-trollstore.entitlements $B/root/var/jb/Applications/Purplish.app/Purplish
SIZE=$(du -sk $B/root/var/jb | cut -f1)
cat > $B/root/DEBIAN/control <<EOF
Package: $BUNDLE_ID
Name: Purplish
Version: $VER
Architecture: iphoneos-arm64
Section: Utilities
Depends: firmware (>= $MIN_IOS)
Installed-Size: $SIZE
Maintainer: Purplish
Author: Purplish
Homepage: https://github.com/olliemunday/Purplish
Description: Usermode iOS emulator: classic iPhone OS versions on your iPhone
 Runs old iOS (1.0 to 8.0) from Apple's restore images, with JIT. See the README on GitHub.
EOF
cat > $B/root/DEBIAN/postinst <<'EOF'
#!/var/jb/bin/sh
/var/jb/usr/bin/uicache -p /var/jb/Applications/Purplish.app || true
exit 0
EOF
cat > $B/root/DEBIAN/prerm <<'EOF'
#!/var/jb/bin/sh
[ "$1" = remove ] || [ "$1" = purge ] && /var/jb/usr/bin/uicache -u /var/jb/Applications/Purplish.app || true
exit 0
EOF
chmod 755 $B/root/DEBIAN/postinst $B/root/DEBIAN/prerm

echo "== pack"
# .deb = ar archive: debian-binary, control.tar.xz, data.tar.xz (files owned root:wheel; COPYFILE_DISABLE: no ._ files).
export COPYFILE_DISABLE=1
(cd $B/root/DEBIAN && tar --format gnutar --no-xattrs --no-mac-metadata --no-acls --uid 0 --gid 0 --uname root --gname wheel -cJf $B/control.tar.xz ./control ./postinst ./prerm)
(cd $B/root && tar --format gnutar --no-xattrs --no-mac-metadata --no-acls --uid 0 --gid 0 --uname root --gname wheel -cf - ./var | xz -6 -T0 > $B/data.tar.xz)
printf '2.0\n' > $B/debian-binary
rm -f $OUT
python3 -I - $OUT $B/debian-binary $B/control.tar.xz $B/data.tar.xz <<'EOF'
import os, sys, time
out, *files = sys.argv[1:]
with open(out, "wb") as f:
    f.write(b"!<arch>\n")
    for p in files:
        data = open(p, "rb").read()
        name = os.path.basename(p)
        f.write(f"{name:<16}{int(time.time()):<12}{0:<6}{0:<6}{'100644':<8}{len(data):<10}`\n".encode())
        f.write(data)
        if len(data) % 2: f.write(b"\n")
EOF
echo "built $OUT ($(du -h $OUT | cut -f1))"
