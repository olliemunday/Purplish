#!/bin/sh
# Rebuild and (re)start the store dev server (see store-dev/main.cpp). The Mac app uses it when purplish.env has
#   PURPLISH_STORE_DEV=127.0.0.1:8095
# After a change: run this, then quit and reopen App Store in iOS. No app restart.
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${PURPLISH_MAC_OUT:-$HOME/Developer/ios-mac-app-build}"
APPSUP="$HOME/Library/Application Support/Purplish"
PORT="${PORT:-8095}"
[ -f "$OUT/ipsw/libpurplish_ipsw.a" ] || { echo "build the Mac app first (apprt/mac/build.sh)"; exit 1; }
xcrun clang++ -std=c++20 -O2 -mmacosx-version-min=14.0 -I"$ROOT/native/ipsw" -I"$ROOT/apprt/shared" \
  "$ROOT/apprt/mac/store-dev/main.cpp" "$ROOT/apprt/shared/ipa_server.cpp" "$ROOT/apprt/shared/store_server.cpp" \
  "$OUT/ipsw/libpurplish_ipsw.a" -framework CoreFoundation -framework CoreGraphics -framework CoreText \
  -framework ImageIO -framework Foundation -lz -lbz2 -lsqlite3 -o "$OUT/store-dev"
PROFILE="$(sed -n 's/^PURPLISH_PROFILE=//p' "$APPSUP/purplish.env" 2>/dev/null)"
pkill -f "$OUT/store-dev " 2>/dev/null || true
sleep 0.3
PURPLISH_IPA_PORT=$PORT nohup "$OUT/store-dev" "$APPSUP/Store" "${PROFILE:-ios6.1.3}" > "$APPSUP/store-dev.log" 2>&1 &
sleep 0.5
tail -1 "$APPSUP/store-dev.log"
