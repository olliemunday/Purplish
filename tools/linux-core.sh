#!/bin/bash
# Build and check the Linux core from the Mac (or run it inside Linux).
#   tools/linux-core.sh [-n NAME] [-D...] [TARGET...]  configure + build in the VM, ~/build/NAME (default: core)
#   tools/linux-core.sh --headers                      every plat header compiles alone: Mac, Linux, NDK
#   tools/linux-core.sh --ndk                          Android NDK compile check: plat headers and the port's files
#   tools/linux-core.sh --ndk --core                   also try every core file and list what fails (not required yet)
# Env: PURPLISH_LINUX_VM (purplish-linux), JOBS (6), NINJA_ARGS (e.g. "-k 0"),
#      PURPLISH_GUEST_PREBUILT (~/Developer/ios-linux-guest-prebuilt, used when it exists),
#      ANDROID_NDK_HOME (from /Volumes/Android/env.sh when unset), ANDROID_API (30).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
N=$ROOT/native
VM=${PURPLISH_LINUX_VM:-purplish-linux}
JOBS=${JOBS:-6}
PREBUILT=${PURPLISH_GUEST_PREBUILT:-$HOME/Developer/ios-linux-guest-prebuilt}
HEADERS="plat/platform.h plat/alias.h plat/jitmem.h plat/clock.h plat/thread.h plat/hostinfo.h plat/errno_map.h
plat/meminfo.h plat/xattr.h plat/sock_abi.h plat/crypto.h plat/plist.h plat/http.h media/h264_host.h gles/src/egl_ctx.h"
C_HEADERS="gles/src/egl_ctx.h"

in_linux() {   # in_linux <command string>
    if [ "$(uname)" = Linux ]; then bash -c "$1"; else orb -m "$VM" bash -c "$1"; fi
}

# check_headers LABEL "C++ command" "C command". Runs in native/ with relative -I: the path may hold spaces.
check_headers() {
    local label=$1 cxx=$2 cc=$3 h bad=0
    cd "$N"
    for h in $HEADERS; do
        echo "#include \"$h\"" | $cxx -std=c++20 -Wall -Werror -fsyntax-only -I. -x c++ - || { echo "  $label: $h fails (C++)"; bad=1; }
    done
    for h in $C_HEADERS; do
        echo "#include \"$h\"" | $cc -std=c11 -Wall -Werror -fsyntax-only -I. -x c - || { echo "  $label: $h fails (C)"; bad=1; }
    done
    [ $bad = 0 ] && echo "$label: $(echo $HEADERS | wc -w | tr -d ' ') headers compile alone"
    return $bad
}

ndk_tools() {
    if [ -z "${ANDROID_NDK_HOME:-}" ] && [ -f /Volumes/Android/env.sh ]; then
        set +u; . /Volumes/Android/env.sh >/dev/null; set -u
    fi
    [ -d "${ANDROID_NDK_HOME:-/nonexistent}" ] || { echo "no Android NDK (ANDROID_NDK_HOME)" >&2; return 1; }
    local bin
    bin=$(echo "$ANDROID_NDK_HOME"/toolchains/llvm/prebuilt/*/bin)
    NDK_CXX="$bin/aarch64-linux-android${ANDROID_API:-30}-clang++"
    NDK_CC="$bin/aarch64-linux-android${ANDROID_API:-30}-clang"
}

# The port's own non-Apple files: everything cmake/sources-linux.cmake names, plus the other stubs.
port_files() {
    grep -v '^ *#' "$N/cmake/sources-linux.cmake" | sed 's/#.*//' | grep -oE '[A-Za-z0-9_/]+\.cpp' | grep -v '\[' | sort -u
    printf '%s\n' gles/src/egl_ctx.cpp ipsw/http_dev.cpp ipsw/package.cpp \
        kern/seed.cpp net/prefs.cpp ../apprt/shared/ipa_server.cpp ../apprt/shared/store_server.cpp
    # needs SDL's headers: git submodule update --init --checkout external-sources/SDL
    if [ -d "$N/../external-sources/SDL/include" ]; then echo host/display_sdl.cpp; fi
}

ndk_check() {   # compile only: no link, no packages (Android has none of the distribution libraries)
    ndk_tools
    local compat="-Iplat/linux/compat" f bad=0 n=0 json
    # Headers the Android build will bring along (nlohmann/json, SQLite, bzip2): these alone, not all of Homebrew's
    # or the Mac SDK's include folder.
    json=$(mktemp -d)
    ln -s "$(brew --prefix)/include/nlohmann" "$json/nlohmann"
    cp "$(xcrun --show-sdk-path)"/usr/include/{sqlite3,bzlib}.h "$json/"
    [ -f "$json/nlohmann/json.hpp" ] || echo "NDK: brew's nlohmann-json is missing: net/ files will fail"
    cd "$N"
    check_headers NDK "$NDK_CXX $compat" "$NDK_CC $compat" || bad=1
    for f in $(port_files); do
        [ -f "$N/$f" ] || continue
        n=$((n + 1))
        "$NDK_CXX" -std=c++20 -fsigned-char -Wall -Wno-unused-parameter -fsyntax-only $compat -I"$N" -I"$N/ipsw" \
            -I"$N/../external-sources/mbedtls/include" -I"$N/../external-sources/SDL/include" -I"$json" \
            "$N/$f" || { echo "  NDK: $f fails"; bad=1; }
    done
    echo "NDK: $n port files checked, $([ $bad = 0 ] && echo all pass || echo FAILURES)"
    if [ "${1:-}" = --core ]; then
        local boost ok=0 ko=0 out
        boost=${BOOST_INCLUDE_DIR:-$(brew --prefix boost)/include}
        out=$(mktemp -d)
        # The core's sources as CMakeLists.txt names them (minus the platform variables).
        for f in $( { sed -n '/^ios_user_target(ios-user/,/^)/p' "$N/CMakeLists.txt" | sed 's/#.*//' |
                        grep -oE '(^|[ :>])[A-Za-z0-9_/]+\.cpp' | tr -d ' :>'; ls ipsw/*.cpp ../apprt/shared/*.cpp; } | sort -u); do
            case $f in mem/guest_mem.cpp) continue ;; esac   # SOFTMEM=ON uses guest_mem_soft.cpp
            if "$NDK_CXX" -std=c++20 -fsigned-char -fsyntax-only -ferror-limit=0 -w -DIOSUSER_SOFTMEM=1 -DOAKNUT_DUAL_MAP \
                -DPURPLISH_APT7_INC='"/dev/null"' $compat -I. -Iipsw -I../apprt/shared \
                -I../external-sources/mbedtls/include -I"$json" \
                -I../external-sources/dynarmic/src -I../external-sources/dynarmic/externals/oaknut/include \
                -isystem "$boost" "$f" 2>"$out/err"; then ok=$((ok + 1)); else
                ko=$((ko + 1)); echo "  core $f: $(grep -m1 -E 'error:' "$out/err" | sed 's/.*error: //')"; fi
        done
        rm -rf "$out"
        echo "NDK core: $ok files pass, $ko fail (first error shown)"
    fi
    return $bad
}

case "${1:-}" in
--headers)
    rc=0
    if [ "$(uname)" = Darwin ]; then
        check_headers Mac "xcrun clang++" "xcrun clang" || rc=1
        ndk_tools && check_headers NDK "$NDK_CXX -Iplat/linux/compat" "$NDK_CC -Iplat/linux/compat" || rc=1
    fi
    in_linux "set -eu; N='$N'; HEADERS='$(echo $HEADERS)'; C_HEADERS='$C_HEADERS'; $(declare -f check_headers)
check_headers Linux 'clang++ -Iplat/linux/compat' 'clang -Iplat/linux/compat'" || rc=1
    exit $rc
    ;;
--ndk)
    shift
    ndk_check "${1:-}"
    exit
    ;;
esac

NAME=core
ARGS=""
TARGETS=""
while [ $# -gt 0 ]; do
    case $1 in
    -n) NAME=$2; shift ;;
    -D*) ARGS="$ARGS '$1'" ;;
    *) TARGETS="$TARGETS '$1'" ;;
    esac
    shift
done
[ -f "$PREBUILT/inc/purplishvd.inc" ] && ARGS="-DIOS_USER_GUEST_PREBUILT='$PREBUILT' $ARGS"
B="\$HOME/build/$NAME"   # on the Linux disk, not the shared Mac folder
in_linux "set -e
cmake -S '$N' -B \"$B\" -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DIOS_USER_SOFTMEM=ON -DIOS_USER_DUAL_MAP=ON $ARGS
ninja -C \"$B\" -j$JOBS ${NINJA_ARGS:-} $TARGETS"

# NDK compile check of the port's files after every successful Linux build (run from the Mac).
if [ "$(uname)" = Darwin ]; then
    if ndk_tools 2>/dev/null; then ndk_check; else echo "NDK check skipped: no Android NDK"; fi
fi
