#!/usr/bin/env python3
# armv6fix.py obj|bin <file>...: makes the guest helpers loadable on iPhone OS 1/2 (armv6, dyld before LC_DYLD_INFO).
# ld no longer links armv6, so build.sh compiles armv6 objects, marks them armv7 (`obj`), links them as armv7, then
# fixes the binary (`bin`): cpusubtype armv6; LC_DYLD_INFO_ONLY loses its must-understand bit (old dyld skips it and
# binds from the classic symbol tables ld64 still writes); lazy pointers become non-lazy, so old dyld binds them all
# at load (the stub helper's dyld_stub_binder is never reached).
import struct, sys

mode, paths = sys.argv[1], sys.argv[2:]
for p in paths:
    b = bytearray(open(p, 'rb').read())
    assert struct.unpack_from('<I', b, 0)[0] == 0xfeedface, p
    if mode == 'obj':
        struct.pack_into('<I', b, 8, 9)          # CPU_SUBTYPE_ARM_V7
    else:
        struct.pack_into('<I', b, 8, 6)          # CPU_SUBTYPE_ARM_V6
        o = 28
        for _ in range(struct.unpack_from('<I', b, 16)[0]):
            cmd, sz = struct.unpack_from('<II', b, o)
            if cmd == 0x80000022:                # LC_DYLD_INFO_ONLY -> LC_DYLD_INFO (optional)
                struct.pack_into('<I', b, o, 0x22)
            elif cmd == 1:                       # LC_SEGMENT: section type 7 (lazy pointers) -> 6 (non-lazy)
                for k in range(struct.unpack_from('<I', b, o + 48)[0]):
                    so = o + 56 + 68 * k + 56
                    fl = struct.unpack_from('<I', b, so)[0]
                    if fl & 0xff == 7:
                        struct.pack_into('<I', b, so, (fl & ~0xff) | 6)
            o += sz
    open(p, 'wb').write(b)
