#!/bin/zsh
# Initialises the third-party trees the build uses. Four are git submodules under external-sources/:
#
#   dynarmic  github.com/olliemunday/dynarmic, branch purplish (azahar-emu/dynarmic a466015 + Purplish changes, 0BSD);
#             its externals/oaknut is github.com/olliemunday/oaknut
#   StikJIT   github.com/olliemunday/StikJIT, branch purplish (StikDebug/StikJIT a9ccad9 + a fix, MPL-2.0): the iPhone
#             app's built-in JIT helper (optional)
#   speex     github.com/xiph/speex Speex-1.2.1 (BSD): Siri stand-in's decoder (optional)
#   mbedtls   github.com/Mbed-TLS/mbedtls v3.6.8 (Apache-2.0): TLS 1.3/1.2 for iOS 4 guests (apprt/ios/guest/tls)
#
# It also gets the source archives of the Android build's libraries (bzip2, SQLite, curl, FFmpeg) into
# external-sources/archives/ when they are missing, by address and SHA-256. tools/android-deps.sh unpacks and builds
# them.
#
# Safe to re-run. external-sources/ also holds reference-only trees (xnu, libdispatch, libpthread) that no build reads.
set -e
REPO=${0:A:h:h}
git -C $REPO submodule update -q --init external-sources/dynarmic external-sources/StikJIT external-sources/speex external-sources/mbedtls
git -C $REPO/external-sources/dynarmic submodule update -q --init externals/fmt externals/mcl externals/oaknut externals/robin-map
for t in dynarmic StikJIT speex mbedtls; do echo "$t: $(git -C $REPO/external-sources/$t rev-parse --short HEAD)"; done

# address and SHA-256; tools/android-deps.sh has the same hashes
ARCHIVES=(
    https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269
    https://sqlite.org/2026/sqlite-amalgamation-3550000.zip c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782
    https://curl.se/download/curl-8.24.0.tar.xz fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
    https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz 1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433
)
mkdir -p $REPO/external-sources/archives
for url sum in $ARCHIVES; do
    file=$REPO/external-sources/archives/${url:t}
    if [[ ! -f $file ]]; then
        curl -fsSL --proto '=https' -o $file.part $url
        got=$(shasum -a 256 $file.part | awk '{print $1}')
        [[ $got = $sum ]] || { rm -f $file.part; print -u2 "${url:t}: SHA-256 is $got, expected $sum"; exit 1 }
        mv $file.part $file
    fi
    got=$(shasum -a 256 $file | awk '{print $1}')
    [[ $got = $sum ]] || { print -u2 "$file: SHA-256 is $got, expected $sum"; exit 1 }
    echo "${url:t}: ok"
done
