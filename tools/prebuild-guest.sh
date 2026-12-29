#!/bin/bash
# prebuild-guest.sh <out dir>: builds, on a Mac, every iOS Mach-O that the core or the apps put into a guest, so a
# host without Xcode (Linux, Android) can use them as files. Needs Xcode's iphoneos clang, ldid, python3 and the
# external-sources/mbedtls submodule (tools/fetch-external-sources.sh). Sources come from this repository only.
#
# Output (rebuilt from scratch every run; nothing is published unless every file passes its check):
#   <out>/guest/*.guest   raw Mach-O files (no "PURPLISH-GUEST1" wrapper), named as apprt/ios/main.mm and
#                         apprt/mac/host.mm look them up. OpenGLES.guest is the --gles / gles_override input of
#                         native/ipsw.
#   <out>/inc/*.inc       purplishvd.inc and purplishcam.inc, for native/kern/seed.cpp (-DIOS_USER_GUEST_VD=1).
#   <out>/MANIFEST.tsv    file, sha256, architectures, source script, git commit
#   <out>/VERSION         commit and tool versions
# Not wrapped on purpose: guest/wrap.sh only protects iOS app bundles from sideload re-signers.
#
# Host-side resources the core and apps also need at run time, which do NOT need a Mac (not copied here):
#   truststore.inc            native/tools/truststore/make_truststore.py + roots.pem (python3; native/CMakeLists.txt
#                             builds it when IOS_USER_ROOTCA=ON)
#   GSCapabilities*.plist     native/tools/ios6/ (7 files: one default, the rest per board); tracked
#   catalog.db                data/store/catalog.db, the App Store's catalog; tracked (remade by tools/store/*.py)
#   *.inc in the source tree  native/kern/{activation_identity,ios4_names,mig_names}.inc,
#                             native/net/apptapp_catalog.inc; tracked
#   OS + device profiles      native/profile/; tracked
#   jailbreak packages        downloaded at run time by native/ipsw/jailbreak.cpp
#   iOS firmware              the user's own IPSW / rootfs (native/ipsw builds the package)
set -euo pipefail

die() { echo "prebuild-guest.sh: $*" >&2; exit 1; }

[ $# -eq 1 ] && [ -n "$1" ] || die "usage: prebuild-guest.sh <out dir>"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# Nothing from the caller's environment may point the build at other sources or tools.
unset MBEDTLS_SRC LDID

# Preflight: the build scripts only warn (or silently skip signing) when some of these are missing.
[ "$(uname -s)" = Darwin ] || die "runs on a Mac only (needs Xcode's iphoneos clang)"
for t in xcrun ldid python3 git shasum; do command -v $t >/dev/null || die "$t not found"; done
xcrun --sdk iphoneos --show-sdk-path >/dev/null || die "no iphoneos SDK (Xcode)"
xcrun -sdk iphoneos -f clang >/dev/null || die "no iphoneos clang"
xcrun -f lipo >/dev/null || die "no lipo"
[ -f "$ROOT/external-sources/mbedtls/library/ssl_tls.c" ] ||
  die "external-sources/mbedtls is missing (tools/fetch-external-sources.sh): tlsshim cannot be built"
git -C "$ROOT" rev-parse HEAD >/dev/null || die "$ROOT is not a git checkout"

mkdir -p "$1"
OUT="$(cd "$1" && pwd)"
if [ -n "$(ls -A "$OUT")" ] && ! { [ -f "$OUT/MANIFEST.tsv" ] && [ -f "$OUT/VERSION" ]; }; then
  die "$OUT is not empty and was not made by this script"
fi

# Always a fresh staging dir: the build scripts skip work by file time, which must not leak between runs.
TMP="$(mktemp -d "${TMPDIR:-/tmp}/purplish-guest.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
NEW="$TMP/new" APPS="$TMP/apps"
mkdir -p "$NEW/guest" "$NEW/inc" "$APPS"

echo "== guest helpers (apprt/ios/guest/build.sh)"
"$ROOT/apprt/ios/guest/build.sh" "$APPS"
echo "== guest OpenGLES (native/gles/guest/make-guest-gles.sh)"
"$ROOT/native/gles/guest/make-guest-gles.sh" "$TMP/gles/OpenGLES" >/dev/null
echo "== video decoder plugin (native/media/guest/build.sh)"
sh "$ROOT/native/media/guest/build.sh" "$NEW/inc/purplishvd.inc"
echo "== camera plugin (native/media/guest/build-cam.sh)"
sh "$ROOT/native/media/guest/build-cam.sh" "$NEW/inc/purplishcam.inc"

COMMIT="$(git -C "$ROOT" rev-parse HEAD)"
# "-dirty": the inputs differ from the commit.
if [ -n "$(git -C "$ROOT" status --porcelain -- tools/prebuild-guest.sh apprt/ios/guest native/gles native/media/guest \
      native/tools/truststore external-sources/mbedtls)" ]; then
  COMMIT="$COMMIT-dirty"
fi

sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
archs_of() { xcrun lipo -archs "$1" | tr ' ' '\n' | sort | paste -sd, -; }
printf 'file\tsha256\tarchs\tsource\tcommit\n' > "$NEW/MANIFEST.tsv"
record() {   # record FILE ARCHS SOURCE
  printf '%s\t%s\t%s\t%s\t%s\n' "$1" "$(sha "$NEW/$1")" "$2" "$3" "$COMMIT" >> "$NEW/MANIFEST.tsv"
}

# name in the apps | file built above | expected architectures (sorted) | source script
H=apprt/ios/guest/build.sh
while read -r name built want src; do
  case $built in
    /*) die "bad table" ;;
    gles/*) from="$TMP/$built" ;;
    *) from="$APPS/$built" ;;
  esac
  [ -s "$from" ] || die "missing: $built (from $src)"
  cp "$from" "$NEW/guest/$name.guest"
  have="$(archs_of "$NEW/guest/$name.guest")" || die "$name: not a Mach-O"
  [ "$have" = "$want" ] || die "$name: architectures $have, expected $want"
  record "guest/$name.guest" "$have" "$src"
done <<EOF
OpenGLES             gles/OpenGLES          arm64,armv6,armv7 native/gles/guest/make-guest-gles.sh
appcompat            appcompat.dylib        armv7             $H
appinstalld          appinstalld            armv7             $H
appinstalld-armv6    appinstalld.armv6      armv6             $H
cydiaui              cydiaui.dylib          armv6,armv7       $H
fullscreen           fullscreen.dylib       armv7             $H
jbme                 jbme.dylib             armv7             $H
jbme-armv6           jbme.armv6.dylib       armv6             $H
misshim              misshim.dylib          arm64,armv7       $H
storeshim            storeshim.dylib        arm64,armv7       $H
syslogd-wrap         syslogd-wrap           armv7             $H
syslogd-wrap-armv6   syslogd-wrap.armv6     armv6             $H
tlsshim              tlsshim.dylib          armv7             $H
tlsshim-armv6        tlsshim.armv6.dylib    armv6             $H
tlsshim-ios7         tlsshim.ios7.dylib     arm64,armv7       $H
uicache              uicache                armv7             $H
EOF

# A new output of build.sh must be added to the table above, not dropped silently.
for f in "$APPS"/*; do
  [ -f "$f" ] || continue
  found=
  for g in "$NEW"/guest/*.guest; do cmp -s "$f" "$g" && { found=1; break; }; done
  [ -n "$found" ] || die "apprt/ios/guest/build.sh made $(basename "$f"), which is not in this script's table"
done

# Entitlements the hosts rely on (ldid).
for n in appinstalld appinstalld-armv6 uicache; do
  ldid -e "$NEW/guest/$n.guest" | grep -q '<key>' || die "$n: no entitlements"
done

# The .inc files: each array must decode to a Mach-O of the expected architecture.
# inc file | array name | architecture | source script
while read -r inc array want src; do
  [ -s "$NEW/inc/$inc" ] || die "missing: $inc"
  python3 -I - "$NEW/inc/$inc" "$array" "$TMP/$array" <<'PY' || die "$inc: array $array does not decode"
import re, sys
text, name = open(sys.argv[1]).read(), sys.argv[2]
body = re.search(r'static const unsigned char %s\[\] = \{(.*?)\};' % name, text, re.S)
size = re.search(r'static const unsigned %sSize = (\d+);' % name, text)
data = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-f]{2})', body.group(1)))
assert len(data) == int(size.group(1)) and len(data) > 0
open(sys.argv[3], 'wb').write(data)
PY
  have="$(archs_of "$TMP/$array")" || die "$inc: $array is not a Mach-O"
  [ "$have" = "$want" ] || die "$inc: $array is $have, expected $want"
done <<EOF
purplishvd.inc   kPurplishVd    armv6 native/media/guest/build.sh
purplishcam.inc  kPurplishCam   armv7 native/media/guest/build-cam.sh
purplishcam.inc  kPurplishCam9  arm64 native/media/guest/build-cam.sh
EOF
record inc/purplishvd.inc armv6 native/media/guest/build.sh
record inc/purplishcam.inc arm64,armv7 native/media/guest/build-cam.sh

{
  echo "commit $COMMIT"
  echo "mbedtls $(git -C "$ROOT/external-sources/mbedtls" rev-parse HEAD)"
  xcodebuild -version | paste -sd' ' -
  echo "iphoneos SDK $(xcrun --sdk iphoneos --show-sdk-version)"
} > "$NEW/VERSION"

rm -rf "$OUT/guest" "$OUT/inc" "$OUT/MANIFEST.tsv" "$OUT/VERSION"
mv "$NEW/guest" "$NEW/inc" "$NEW/MANIFEST.tsv" "$NEW/VERSION" "$OUT/"
echo "prebuild-guest.sh: $(($(wc -l < "$OUT/MANIFEST.tsv") - 1)) files in $OUT"
