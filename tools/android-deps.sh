#!/bin/bash
# Builds what Linux gets from distribution packages and the NDK does not have: bzip2, SQLite, curl (with this repo's
# Mbed TLS) and FFmpeg, for Android arm64, API 30, 16 KB aligned segments.
#
#   tools/android-deps.sh [bzip2|sqlite|curl|ffmpeg]...      all four by default
#
# Result, in $PURPLISH_ANDROID_DEPS (default ~/Developer/ios-android-deps):
#   include/                     bzlib.h, sqlite3.h, curl/, libavcodec/, libavutil/
#   lib/libbz2.a                 static, hidden symbols
#   lib/libsqlite3.a             static, hidden symbols; needs libm
#   lib/libcurl.a                static, with its own Mbed TLS inside; only curl_* is global. Compile with
#                                -DCURL_STATICLIB. No certificates are built in (see CURLOPT_CAPATH)
#   lib/libavcodec.so, libavutil.so   shared, LGPL, so that a user can replace them; they go into the app with it
#   log/<library>.log            the last build of each
# Safe to re-run: a library is built again only when its archive, this script, the NDK or (curl) Mbed TLS changed.
#
# The archives are in external-sources/archives/ (tools/fetch-external-sources.sh gets them). Each is checked against
# its SHA-256 and unpacked into external-sources/<name>/, the only source a build reads. FFmpeg's configure cannot
# work with a space in the source path, and this repo's path may have one (~/Developer can also be a link into such a
# folder), so every build works on a fresh copy in a temporary folder under $TMPDIR, whose path must have no space.
# The copy is removed afterwards; it is kept when a build fails.
#
# Env: JOBS (default 4: compile jobs, shared between curl and FFmpeg, which build side by side), ANDROID_NDK_HOME
# (else /Volumes/Android/env.sh). Needs cmake and ninja.
set -eu -o pipefail

repo=$(cd "$(dirname "$0")/.." && pwd)
self="$repo/tools/$(basename "$0")"
EXT="$repo/external-sources"
OUT=${PURPLISH_ANDROID_DEPS:-$HOME/Developer/ios-android-deps}
JOBS=${JOBS:-4}
API=30
ABI=arm64-v8a

die() { echo "android-deps: $*" >&2; exit 1; }

case $OUT in /*) ;; *) die "the output folder is not absolute: $OUT" ;; esac
[ -n "${ANDROID_NDK_HOME:-}" ] || . /Volumes/Android/env.sh >/dev/null || die "no NDK: set ANDROID_NDK_HOME"
[ -d "$ANDROID_NDK_HOME" ] || die "no NDK at $ANDROID_NDK_HOME"
NDKBIN=$(echo "$ANDROID_NDK_HOME"/toolchains/llvm/prebuilt/*/bin)
CC="$NDKBIN/aarch64-linux-android$API-clang"
AR="$NDKBIN/llvm-ar"
[ -x "$CC" ] || die "no compiler at $CC"

sha256() { shasum -a 256 "$@" | awk '{print $1}'; }

# name -> archive and its SHA-256 (the same list as tools/fetch-external-sources.sh)
archive_of() {
    case $1 in
    bzip2) echo "bzip2-1.0.8.tar.gz ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269" ;;
    sqlite) echo "sqlite-amalgamation-3550000.zip c3408626159420e3096ff78825648787eb92e3e1250ecbae1ea096cfeb1fd782" ;;
    curl) echo "curl-8.24.0.tar.xz fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174" ;;
    ffmpeg) echo "ffmpeg-9.1.tar.xz 1a4d394ae63d190a526cd052eb4415c156b5c5e2df37efab41a7de0b8fde2433" ;;
    *) die "unknown library: $1" ;;
    esac
}

# Checks the archive (every run) and unpacks it into external-sources/<name>/ unless that archive is there already.
unpack() {   # unpack <name>
    local name=$1 file sum got tmp
    read -r file sum <<<"$(archive_of "$name")"
    [ -f "$EXT/archives/$file" ] || die "missing $EXT/archives/$file (run tools/fetch-external-sources.sh)"
    got=$(sha256 "$EXT/archives/$file")
    [ "$got" = "$sum" ] || die "$file: SHA-256 is $got, expected $sum"
    [ "$(cat "$EXT/$name/.purplish-sha256" 2>/dev/null || true)" = "$sum" ] && return 0
    tmp=$(mktemp -d "$EXT/.unpack-$name.XXXXXX")
    tar -xf "$EXT/archives/$file" -C "$tmp" --strip-components=1 || { rm -rf "$tmp"; die "$file does not unpack"; }
    echo "$sum" >"$tmp/.purplish-sha256"
    rm -rf "${EXT:?}/$name"
    mv "$tmp" "$EXT/$name"
}

mbedtls_hash() {
    (cd "$EXT/mbedtls" && find include library -name '*.[ch]' -type f | LC_ALL=C sort | tr '\n' '\0' |
        xargs -0 cat) | sha256
}

# What a build depends on.
key_of() {   # key_of <name>
    local file sum
    read -r file sum <<<"$(archive_of "$1")"
    {
        echo "$sum"
        cat "$self"
        grep Pkg.Revision "$ANDROID_NDK_HOME/source.properties"
        [ "$1" != curl ] || mbedtls_hash
    } | sha256
}
outputs_of() {
    case $1 in
    bzip2) echo "lib/libbz2.a include/bzlib.h" ;;
    sqlite) echo "lib/libsqlite3.a include/sqlite3.h" ;;
    curl) echo "lib/libcurl.a include/curl/curl.h" ;;
    ffmpeg) echo "lib/libavcodec.so lib/libavutil.so include/libavcodec/avcodec.h include/libavutil/avutil.h" ;;
    esac
}
up_to_date() {   # up_to_date <name> <key>
    local f
    [ "$(cat "$OUT/stamp/$1" 2>/dev/null || true)" = "$2" ] || return 1
    for f in $(outputs_of "$1"); do [ -f "$OUT/$f" ] || return 1; done
}

# Debug information must not carry this Mac's paths into the libraries.
# -g0 also overrides the -g of the NDK's CMake toolchain file.
cflags_common() { echo "-O2 -fPIC -ffunction-sections -fdata-sections -g0 -ffile-prefix-map=$WORK/="; }

# ---- the four builds: each runs in $1 (holds src/, a fresh copy) and leaves $1/stage/{include,lib}
build_bzip2() {
    cd "$1/src"
    local f objs=()
    for f in blocksort huffman crctable randtable compress decompress bzlib; do
        "$CC" $(cflags_common) -fvisibility=hidden -D_FILE_OFFSET_BITS=64 -c "$f.c" -o "$f.o"
        objs+=("$f.o")
    done
    mkdir -p ../stage/include ../stage/lib
    "$AR" rcs ../stage/lib/libbz2.a "${objs[@]}"
    cp bzlib.h ../stage/include/
}

# Used by kern/seed.cpp and the tests (plain SQL) and apprt/shared/store_server.cpp (FTS5 search). TEMP_STORE=3:
# Android has no /tmp, so temporary tables and sorts stay in memory.
build_sqlite() {
    cd "$1/src"
    "$CC" $(cflags_common) -fvisibility=hidden -c sqlite3.c -o sqlite3.o \
        -DSQLITE_THREADSAFE=1 -DSQLITE_ENABLE_FTS5 -DSQLITE_TEMP_STORE=3 -DSQLITE_DEFAULT_MEMSTATUS=0 \
        -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_OMIT_DEPRECATED -DSQLITE_OMIT_SHARED_CACHE -DHAVE_USLEEP=1
    mkdir -p ../stage/include ../stage/lib
    "$AR" rcs ../stage/lib/libsqlite3.a sqlite3.o
    cp sqlite3.h ../stage/include/
}

# curl speaks HTTP and HTTPS only.
CURL_WITHOUT="DICT FILE FTP GOPHER IMAP IPFS LDAP LDAPS MQTT POP3 RTSP SMTP TELNET TFTP WEBSOCKETS"

# curl gets a Mbed TLS of its own: built from a copy of external-sources/mbedtls with threading on (HTTP runs on
# several threads; the copy the core and the iOS guest use keeps its settings). Both copies are then linked into one
# object in which only curl_* stays global, so that the two cannot meet at the final link.
build_curl() {
    local b=$1 j=$(((JOBS + 1) / 2))
    mkdir -p "$b/mbedtls" "$b/mbedtls-cmake"
    cp -R "$EXT/mbedtls/include" "$EXT/mbedtls/library" "$b/mbedtls/"
    printf '\n#define MBEDTLS_THREADING_C\n#define MBEDTLS_THREADING_PTHREAD\n' >>"$b/mbedtls/include/mbedtls/mbedtls_config.h"
    cat >"$b/mbedtls-cmake/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(purplish-curl-mbedtls C)
file(GLOB _src "${MBED}/library/*.c")
add_library(mbedall STATIC ${_src})
target_include_directories(mbedall PRIVATE "${MBED}/include" "${MBED}/library")
target_compile_definitions(mbedall PRIVATE MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_IF_PRESENT)
EOF
    local flags
    flags="$(cflags_common) -fvisibility=hidden"
    local ndk=(-G Ninja -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake"
        -DANDROID_ABI=$ABI -DANDROID_PLATFORM=android-$API -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS="$flags")
    cmake -S "$b/mbedtls-cmake" -B "$b/mbedtls-build" "${ndk[@]}" -DMBED="$b/mbedtls"
    ninja -C "$b/mbedtls-build" -j$j
    local mbed="$b/mbedtls-build/libmbedall.a"
    cmake -S "$b/src" -B "$b/curl-build" "${ndk[@]}" \
        -DBUILD_SHARED_LIBS=OFF -DBUILD_STATIC_LIBS=ON -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF \
        -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF -DCURL_USE_PKGCONFIG=OFF \
        -DCURL_USE_CMAKECONFIG=OFF $(for p in $CURL_WITHOUT; do echo "-DCURL_DISABLE_$p=ON"; done) \
        -DCURL_ENABLE_SSL=ON -DCURL_USE_MBEDTLS=ON \
        -DMBEDTLS_INCLUDE_DIR="$b/mbedtls/include" -DMBEDTLS_LIBRARY="$mbed" -DMBEDX509_LIBRARY="$mbed" \
        -DMBEDCRYPTO_LIBRARY="$mbed" \
        -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none -DENABLE_THREADED_RESOLVER=ON -DENABLE_ARES=OFF -DENABLE_IPV6=ON \
        -DCURL_ZLIB=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DCURL_USE_LIBPSL=OFF -DUSE_LIBIDN2=OFF -DUSE_NGHTTP2=OFF \
        -DCURL_USE_LIBSSH2=OFF -DCURL_USE_LIBSSH=OFF -DCURL_USE_GSSAPI=OFF | tee "$b/curl-configure.txt"
    grep -q '^-- Protocols: http https$' "$b/curl-configure.txt" || die "curl configure: more than HTTP and HTTPS"
    ninja -C "$b/curl-build" -j$j libcurl_static
    cmake --install "$b/curl-build" --prefix "$b/curl-inst"
    mkdir -p "$b/stage/include" "$b/stage/lib"
    cp -R "$b/curl-inst/include/curl" "$b/stage/include/"
    "$NDKBIN/ld.lld" -r -o "$b/curl_all.o" --whole-archive "$b/curl-inst/lib/libcurl.a" "$mbed"
    "$NDKBIN/llvm-objcopy" --wildcard --keep-global-symbol='curl_*' "$b/curl_all.o"
    "$AR" rcs "$b/stage/lib/libcurl.a" "$b/curl_all.o"
    local leak
    leak=$("$NDKBIN/llvm-nm" -g "$b/stage/lib/libcurl.a" | grep -E ' (mbedtls|psa)_' | head -5 || true)
    [ -z "$leak" ] || die "Mbed TLS symbols are visible in libcurl.a: $leak"
}

# H.264, MPEG-4 and AAC decoding (plat/linux/{h264,aac}_ffmpeg.cpp), MJPEG and PNG decoding and MJPEG encoding
# (media/camera_host.cpp, net/maps.cpp). Nothing else: no parsers (packets go straight to the decoders), no
# libavformat, libswscale or libswresample. LGPL 2.1 or later: no --enable-gpl, --enable-nonfree or
# --enable-version3. zlib (the NDK's) is what the PNG decoder needs.
FFMPEG_DECODERS="h264 mpeg4 aac mjpeg png"
FFMPEG_ENCODERS="mjpeg"
FFMPEG_OPTIONS="--disable-everything --disable-autodetect --disable-programs --disable-doc --disable-network
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swscale --disable-swresample --disable-debug
    --enable-shared --disable-static --enable-pic --enable-pthreads --enable-zlib
    --enable-decoder=${FFMPEG_DECODERS// /,} --enable-encoder=${FFMPEG_ENCODERS// /,}"

build_ffmpeg() {
    local b=$1 j=$(((JOBS * 3 + 3) / 4)) c
    cd "$b/src"
    # FFmpeg keeps its configure line in the libraries: tool names without a folder and a made-up prefix keep this
    # Mac's paths out of them.
    PATH="$NDKBIN:$PATH" ./configure --prefix=/purplish --target-os=android --arch=aarch64 --enable-cross-compile \
        --cc="aarch64-linux-android$API-clang" --cxx="aarch64-linux-android$API-clang++" --ar=llvm-ar --nm=llvm-nm \
        --ranlib=llvm-ranlib --strip=llvm-strip --pkg-config=false \
        --extra-ldflags=-Wl,-z,max-page-size=16384 $FFMPEG_OPTIONS
    # configure drops what it cannot build without failing: check what it made.
    want() { grep -q "^#define $1 $2\$" "$3" || die "FFmpeg configure: $1 is not $2"; }
    want CONFIG_GPL 0 config.h
    want CONFIG_NONFREE 0 config.h
    want CONFIG_VERSION3 0 config.h
    want CONFIG_ZLIB 1 config.h
    want CONFIG_SHARED 1 config.h
    want HAVE_PTHREADS 1 config.h
    want HAVE_NEON 1 config.h
    for c in $FFMPEG_DECODERS; do want "CONFIG_$(echo "$c" | tr a-z A-Z)_DECODER" 1 config_components.h; done
    for c in $FFMPEG_ENCODERS; do want "CONFIG_$(echo "$c" | tr a-z A-Z)_ENCODER" 1 config_components.h; done
    PATH="$NDKBIN:$PATH" make -j$j
    PATH="$NDKBIN:$PATH" make install DESTDIR="$b/inst"
    mkdir -p "$b/stage/lib" "$b/stage/include"
    cp -R "$b/inst/purplish/include/libavcodec" "$b/inst/purplish/include/libavutil" "$b/stage/include/"
    cp "$b/inst/purplish/lib/libavcodec.so" "$b/inst/purplish/lib/libavutil.so" "$b/stage/lib/"
    local so dyn
    for so in "$b"/stage/lib/*.so; do
        dyn=$("$NDKBIN/llvm-readelf" -d "$so")
        echo "$dyn" | grep -q "soname: \[$(basename "$so")\]" || die "$(basename "$so"): wrong soname"
        ! echo "$dyn" | grep -q TEXTREL || die "$(basename "$so"): has text relocations"
        "$NDKBIN/llvm-readelf" -lW "$so" | awk '$1 == "LOAD" && $NF != "0x4000" { bad = 1 } END { exit bad }' ||
            die "$(basename "$so"): a segment is not 16 KB aligned"
    done
}

run_one() {   # run_one <name> <key>   (in a subshell, output to the log)
    local name=$1 key=$2 b="$WORK/$1" f
    mkdir -p "$b"
    cp -R "$EXT/$name" "$b/src"
    ("build_$name" "$b")
    rm -f "$OUT/stamp/$name"
    for f in $(outputs_of "$name"); do rm -f "${OUT:?}/$f"; done
    case $name in
    curl) rm -rf "${OUT:?}/include/curl" ;;
    ffmpeg) rm -rf "${OUT:?}/include/libavcodec" "${OUT:?}/include/libavutil" ;;
    esac
    cp -R "$b/stage/include/." "$OUT/include/"
    cp -R "$b/stage/lib/." "$OUT/lib/"
    echo "$key" >"$OUT/stamp/$name"
    rm -rf "${b:?}"
}

libs=("$@")
[ ${#libs[@]} -gt 0 ] || libs=(bzip2 sqlite curl ffmpeg)
mkdir -p "$OUT/include" "$OUT/lib" "$OUT/log" "$OUT/stamp"
# One run at a time on an output folder.
if ! mkdir "$OUT/lock" 2>/dev/null; then
    owner=$(cat "$OUT/lock/pid" 2>/dev/null || true)
    if [ -n "$owner" ] && kill -0 "$owner" 2>/dev/null; then die "another run (pid $owner) is building into $OUT"; fi
    rm -rf "${OUT:?}/lock"
    mkdir "$OUT/lock"
fi
echo $$ >"$OUT/lock/pid"
tmproot=${TMPDIR:-/tmp}
WORK=$(mktemp -d "${tmproot%/}/purplish-deps.XXXXXX")
WORK=$(cd "$WORK" && pwd -P)   # debug paths and -ffile-prefix-map see the real path
failed=0
trap 'rm -rf "${OUT:?}/lock"; [ $failed != 0 ] || rm -rf "${WORK:?}"' EXIT
case $WORK in *[[:space:]]*) die "TMPDIR has a space in its path: $WORK" ;; esac

pids=() names=()
for name in "${libs[@]}"; do
    archive_of "$name" >/dev/null
    unpack "$name"
    [ "$name" != curl ] || [ -f "$EXT/mbedtls/library/ssl_tls.c" ] ||
        die "external-sources/mbedtls is empty (run tools/fetch-external-sources.sh)"
    key=$(key_of "$name")
    if up_to_date "$name" "$key"; then echo "$name: up to date"; continue; fi
    echo "$name: building, log in $OUT/log/$name.log"
    run_one "$name" "$key" >"$OUT/log/$name.log" 2>&1 &
    pids+=($!)
    names+=("$name")
done
i=0
while [ $i -lt ${#pids[@]} ]; do
    if wait "${pids[$i]}"; then
        echo "${names[$i]}: built"
    else
        failed=1
        echo "${names[$i]}: FAILED" >&2
        tail -n 15 "$OUT/log/${names[$i]}.log" >&2
    fi
    i=$((i + 1))
done
[ $failed = 0 ] || echo "android-deps: the build folder is kept: $WORK" >&2
exit $failed
