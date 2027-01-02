"""Repair a prebuilt OpenGLES.guest (v0.8.2 and before) in place, where it cannot be rebuilt (no Mac).

Its arm64 half was built with a 32-bit NSUInteger, so -[EAGLContext texImageIOSurface:...plane:invert:] reads the
plane from the upper half of the argument before it: always 0. Both planes of a video frame then came from the luma
plane (a green and magenta picture). opengles.c is fixed; this changes the one instruction in an already built file,
from `ldp w26, w23, [x29, #0x10]` to `ldp x26, x23, [x29, #0x10]`. Only the low halves are used after it.

usage: fix-guest-gl-plane.py FILE...
"""
import struct
import sys

CPU_ARM64 = 0x0100000C
# mov x20, x5; mov x22, x3; mov x21, x2; mov x25, x0; then the load
BEFORE = struct.pack("<4I", 0xAA0503F4, 0xAA0303F6, 0xAA0203F5, 0xAA0003F9)
OLD = struct.pack("<I", 0x29425FBA)
NEW = struct.pack("<I", 0xA9415FBA)


def fix(path):
    with open(path, "rb") as f:
        data = bytearray(f.read())
    magic, count = struct.unpack_from(">II", data)
    if magic != 0xCAFEBABE:
        return "not a universal Mach-O file"
    for i in range(count):
        cpu, _, start, size, _ = struct.unpack_from(">5I", data, 8 + 20 * i)
        if cpu != CPU_ARM64:
            continue
        part = bytes(data[start:start + size])
        if part.count(BEFORE + NEW) == 1:
            return "already fixed"
        if part.count(BEFORE + OLD) != 1:
            return "the expected code is not there"
        at = start + part.index(BEFORE + OLD) + len(BEFORE)
        data[at:at + 4] = NEW
        with open(path, "wb") as f:
            f.write(data)
        return "fixed"
    return "no arm64 part"


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    results = [(p, fix(p)) for p in sys.argv[1:]]
    for p, r in results:
        print(f"{p}: {r}")
    sys.exit(any(r not in ("fixed", "already fixed") for _, r in results))