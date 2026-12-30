#!/bin/sh
# Builds the IPA tools/android-app-test.sh installs: "Test App", a magenta icon that opens a green screen, colours a
# script can find. armv7, no iOS SDK (the stub libraries of apprt/ios/guest, UIKit looked up when it runs).
#   tools/android-app-test-ipa.sh <out.ipa>
set -e
[ $# = 1 ] || { echo "usage: $0 <out.ipa>" >&2; exit 2; }
guest=$(cd "$(dirname "$0")/../apprt/ios/guest" && pwd)
command -v ldid >/dev/null || { echo "$0: ldid not found" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
app="$work/Payload/TestApp.app"
mkdir -p "$app"

cat >"$work/main.c" <<'EOF'
typedef struct objc_object *id;
typedef struct objc_class *Class;
typedef struct objc_selector *SEL;
typedef struct { float x, y, w, h; } CGRect;
Class objc_getClass(const char *);
SEL sel_registerName(const char *);
id objc_msgSend(id, SEL, ...);
void objc_msgSend_stret(void *, id, SEL, ...);
void *objc_autoreleasePoolPush(void);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);

#define S(name) sel_registerName(name)
#define CLS(name) ((id)objc_getClass(name))
typedef id (*Get)(id, SEL);

static id get(id object, const char *name) { return ((Get)objc_msgSend)(object, S(name)); }

static int launched(id self, SEL cmd, id application, id options) {
    CGRect bounds;
    ((void (*)(CGRect *, id, SEL))objc_msgSend_stret)(&bounds, get(CLS("UIScreen"), "mainScreen"), S("bounds"));
    id window = ((id (*)(id, SEL, CGRect))objc_msgSend)(get(CLS("UIWindow"), "alloc"), S("initWithFrame:"), bounds);
    id green = ((id (*)(id, SEL, float, float, float, float))objc_msgSend)(CLS("UIColor"),
                                                        S("colorWithRed:green:blue:alpha:"), 0, 1, 0, 1);
    ((void (*)(id, SEL, id))objc_msgSend)(window, S("setBackgroundColor:"), green);
    get(window, "makeKeyAndVisible");
    return 1;
}

int main(int argc, char **argv) {
    objc_autoreleasePoolPush();
    void *uikit = dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", 2);
    void *runtime = dlopen("/usr/lib/libobjc.A.dylib", 2);
    Class (*pair)(Class, const char *, unsigned) = dlsym(runtime, "objc_allocateClassPair");
    int (*add)(Class, SEL, void *, const char *) = dlsym(runtime, "class_addMethod");
    void (*reg)(Class) = dlsym(runtime, "objc_registerClassPair");
    int (*run)(int, char **, id, id) = dlsym(uikit, "UIApplicationMain");
    Class delegate = pair((Class)CLS("NSObject"), "TestDelegate", 0);
    add(delegate, S("application:didFinishLaunchingWithOptions:"), (void *)launched, "c@:@@");
    reg(delegate);
    id name = ((id (*)(id, SEL, const char *))objc_msgSend)(CLS("NSString"), S("stringWithUTF8String:"),
                                                            "TestDelegate");
    return run(argc, argv, 0, name);
}
EOF
xcrun -sdk iphoneos clang -target armv7-apple-ios5.0 -isysroot /dev/null -nostdlib -mno-thumb -O1 -w \
    "$work/main.c" "$guest/start.s" -L"$guest" -lSystem -lobjc -Wl,-e,start -o "$app/TestApp"
ldid -S "$app/TestApp"

cat >"$app/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>org.purplish.testapp</string>
    <key>CFBundleExecutable</key><string>TestApp</string>
    <key>CFBundleName</key><string>Test App</string>
    <key>CFBundleDisplayName</key><string>Test App</string>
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
