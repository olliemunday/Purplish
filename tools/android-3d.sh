#!/bin/bash
# What the 3D view needs in the APK: the device models, the studio light and the shaders, put into a folder of assets;
# Filament's classes (as .jar) into a second folder; its arm64 libraries into a third. apprt/android/build.sh runs this.
#
#   tools/android-3d.sh <assets> <classes> <libraries>
#
# Env: FILAMENT (default /Volumes/Android/filament-1.82.0): Google's Filament 1.82.0 (Apache-2.0) as downloaded, with
#   filament-android-1.82.0.aar, gltfio-android-1.82.0.aar   from Maven Central
#   filament-v1.82.0-mac.tgz                                 from its GitHub release; unpacked beside them on the first use
# MODELS (default ~/Developer/ios-android-models): the models as .glb. Any that is missing is exported from the .usdz in
# the repository (tools/models/export-glb.sh, which needs Blender).
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
to=${1:?usage: tools/android-3d.sh <assets> <classes> <libraries>} classes=${2:?} libs=${3:?}
F=${FILAMENT:-/Volumes/Android/filament-1.82.0}
MODELS=${MODELS:-$HOME/Developer/ios-android-models}
if [ ! -x "$F/tools/filament/bin/matc" ]; then
    [ -f "$F/filament-v1.82.0-mac.tgz" ] || { echo "no Filament at $F (see tools/android-3d.sh)" >&2; exit 1; }
    mkdir -p "$F/tools"
    tar -xzf "$F/filament-v1.82.0-mac.tgz" -C "$F/tools" filament/bin filament/LICENSE
fi
BIN=$F/tools/filament/bin
mkdir -p "$to/models" "$classes" "$libs"
for a in filament-android gltfio-android; do
    unzip -p "$F/$a-1.82.0.aar" classes.jar >"$classes/$a.jar"
    unzip -qoj "$F/$a-1.82.0.aar" 'jni/arm64-v8a/*.so' -d "$libs"
done
for m in $(sed -n 's|^cp "\$ROOT/3d/[^"]*/\([^/"]*\)\.usdz".*|\1|p' "$ROOT/apprt/mac/build.sh"); do
    from=$(ls "$ROOT"/3d/*/"$m.usdz")
    [ "$MODELS/$m.glb" -nt "$from" ] || OUT="$MODELS" "$ROOT/tools/models/export-glb.sh" "$m" >&2
    cp "$MODELS/$m.glb" "$to/models/"
done
for m in "$ROOT"/apprt/android/src/main/3d/*.mat; do
    "$BIN/matc" -p mobile -a opengl -o "$to/$(basename "$m" .mat).filamat" "$m"
done
work=$(mktemp -d "${TMPDIR:-/tmp}/studio.XXXXXX")
trap 'rm -rf "$work"' EXIT
"$BIN/cmgen" --quiet --format=ktx --size=256 --clamp --deploy="$work/studio" "$ROOT/3d/hdri/studio.exr"
cp "$work"/studio/*_ibl.ktx "$to/studio_ibl.ktx"
cp "$work"/studio/*_skybox.ktx "$to/studio_sky.ktx"
