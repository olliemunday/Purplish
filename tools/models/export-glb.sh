#!/bin/sh
# Exports the .usdz device models the Mac and iPhone apps ship to .glb files for the Android 3D view, then
# checks every one against its usdz (check-glb.py). Unit, axes and what is baked in: see export_glb.py.
#
#   tools/models/export-glb.sh [model ...]        default: every model apprt/mac/build.sh ships
#
# Output: $OUT (default ~/Developer/ios-android-models), one <model>.glb each; logs in $OUT/logs.
# Needs Blender ($BLENDER) and usdcat (part of macOS). One Blender runs at a time.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${OUT:-$HOME/Developer/ios-android-models}
BLENDER=${BLENDER:-/Applications/Blender.app/Contents/MacOS/Blender}
[ -x "$BLENDER" ] || { echo "no Blender at $BLENDER (set BLENDER=)" >&2; exit 1; }

# The list of shipped models is the Mac app's build script.
all=$(sed -n 's|^cp "\$ROOT/\(3d/[^"]*\.usdz\)".*|\1|p' "$ROOT/apprt/mac/build.sh")
[ -n "$all" ] || { echo "no usdz files listed in apprt/mac/build.sh" >&2; exit 1; }
if [ $# -gt 0 ]; then
    list=
    for m in "$@"; do
        f=$(printf '%s\n' "$all" | grep "/$m\.usdz\$") || { echo "not a shipped model: $m" >&2; exit 1; }
        list="$list $f"
    done
else
    list=$all
fi

mkdir -p "$OUT/logs"
names=
for f in $list; do
    m=$(basename "$f" .usdz)
    names="$names $m"
    rm -f "$OUT/$m.glb"
    log="$OUT/logs/$m.log"
    if ! nice "$BLENDER" --background --factory-startup --python-exit-code 1 \
            --python "$ROOT/tools/models/export_glb.py" -- "$ROOT/$f" "$OUT/$m.glb" "$ROOT" >"$log" 2>&1 \
            || [ ! -f "$OUT/$m.glb" ]; then
        echo "$m: export failed, see $log" >&2
        grep -E 'EXPORT FAILED|Error|Traceback' "$log" | head -5 >&2
        exit 1
    fi
    grep '^EXPORTED' "$log"
done

exec python3 "$ROOT/tools/models/check-glb.py" "$OUT" $names
