#!/bin/sh
# wrap.sh <in> <out>: a guest binary behind the 16-byte "PURPLISH-GUEST1\n" header, so it is not a Mach-O file in
# the bundle (sideload re-signers fail on 32-bit ARM Mach-Os). main.mm guest_resource() strips it.
set -e
printf 'PURPLISH-GUEST1\n' > "$2.tmp"
cat "$1" >> "$2.tmp"
mv "$2.tmp" "$2"
