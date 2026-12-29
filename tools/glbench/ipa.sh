#!/usr/bin/env bash
# Builds "GL Bench" (es2) or "GL1 Bench" (es1): an iOS app that draws as a game does, five loads (es2: six) of 5 s each, again
# and again. For each it logs a GLBENCH line (core.log): frames per second, ms a frame in GL calls and in the present
# (which waits for the next frame), and the longest frame. No iOS SDK needed.
#   tools/glbench/ipa.sh <es1|es2> <out.ipa>
set -e
case "${1:-}" in es1) name="GL1 Bench" ;; es2) name="GL Bench" ;; *) echo "usage: $0 <es1|es2> <out.ipa>" >&2; exit 2 ;; esac
[ $# = 2 ] || { echo "usage: $0 <es1|es2> <out.ipa>" >&2; exit 2; }
api=$1; shift
here=$(cd "$(dirname "$0")" && pwd)
guest=$(cd "$(dirname "$0")/../../apprt/ios/guest" && pwd)
command -v ldid >/dev/null || { echo "$0: ldid not found" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
app="$work/Payload/TestApp.app"
mkdir -p "$app"

cp "$here/$api.c" "$work/main.c"
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w \
    "$work/main.c" "$guest/start.s" -L"$guest" -lSystem -lobjc -Wl,-undefined,dynamic_lookup -Wl,-e,start -o "$app/TestApp"
ldid -S "$app/TestApp"

cat >"$app/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>org.purplish.glbench.$api</string>
    <key>CFBundleExecutable</key><string>TestApp</string>
    <key>CFBundleName</key><string>$name</string>
    <key>CFBundleDisplayName</key><string>$name</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
    <key>MinimumOSVersion</key><string>5.0</string>
    <key>UIDeviceFamily</key><array><integer>1</integer></array>
    <key>UIPrerenderedIcon</key><true/>
    <key>CFBundleIconFiles</key><array><string>Icon.png</string><string>Icon@2x.png</string></array>
</dict></plist>
EOF
python3 -I - "$app" <<'EOF'
import struct, sys, zlib
def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
for name, side in (("Icon.png", 57), ("Icon@2x.png", 114)):
    rows = (b"\0" + b"\xff\0\xff" * side) * side
    with open(sys.argv[1] + "/" + name, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
EOF
out=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
rm -f "$out"
(cd "$work" && zip -qr "$out" Payload)
