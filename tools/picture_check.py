#!/usr/bin/env python3
"""Is a screen picture of a boot (640x1136, iOS 6.1.4 on the iPhone 5) the one expected? Used by both gates.

  picture_check.py home|lock PICTURE REFERENCE                 exit 0 if it is, 1 if not (also: no picture)
  picture_check.py home|lock PICTURE REFERENCE --selftest DIR  PICTURE must pass, and three spoiled copies of it
                                                               (written to DIR) must fail
  picture_check.py --reference PICTURE OUT.txt                 makes a reference file from a good picture

REFERENCE is a PNG or a reference file (tools/picture-refs): the mean R, G and B of each of 32x57 cells.
A picture passes if the mean difference over the cells is at most 3 and at most 1.2 % of them differ by more than 30
in some channel. What changes by itself is left out: on Home the status bar (clock, battery) and the date on the
Calendar icon; on the lock screen the status bar, the clock, the date and the moving shine on "slide to unlock".
"""
import os
import struct
import sys
import zlib

GW, GH = 32, 57
MAX_MEAN, MAX_CHANGED = 3.0, 1.2
# (first column, last column, first row, last row), in cells
MASKS = {"home": [(0, 31, 0, 2), (10, 13, 4, 8)], "lock": [(0, 31, 0, 12), (9, 23, 51, 52)]}


def read_png(path):
    """-> (width, height, bytes per pixel, rows); 8-bit RGB or RGBA, not interlaced."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG: " + path)
    pos, idat, head, ended = 8, [], None, False
    while pos + 8 <= len(data) and not ended:
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b"IHDR":
            head = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat.append(body)
        ended = kind == b"IEND"
        pos += 12 + n
    if not ended or not head:
        raise ValueError("truncated PNG: " + path)
    w, h, depth, colour, _, _, interlace = head
    ch = {2: 3, 6: 4}.get(colour)
    if depth != 8 or ch is None or interlace:
        raise ValueError("unsupported PNG form: " + path)
    raw = zlib.decompress(b"".join(idat))
    stride, rows = w * ch, []
    prev = bytearray(stride)
    if len(raw) != h * (stride + 1):
        raise ValueError("truncated PNG: " + path)
    for y in range(h):
        o = y * (stride + 1)
        ft, line = raw[o], bytearray(raw[o + 1:o + 1 + stride])
        if ft == 1:
            for i in range(ch, stride):
                line[i] = (line[i] + line[i - ch]) & 255
        elif ft == 2:
            line = bytearray((a + b) & 255 for a, b in zip(line, prev))
        elif ft == 3:
            for i in range(stride):
                left = line[i - ch] if i >= ch else 0
                line[i] = (line[i] + ((left + prev[i]) >> 1)) & 255
        elif ft == 4:
            for i in range(stride):
                a = line[i - ch] if i >= ch else 0
                b = prev[i]
                c = prev[i - ch] if i >= ch else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        elif ft:
            raise ValueError("unsupported PNG filter: " + path)
        rows.append(line)
        prev = line
    return w, h, ch, rows


def write_png(path, w, h, ch, rows):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    head = struct.pack(">IIBBBBB", w, h, 8, {3: 2, 4: 6}[ch], 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", head)
                + chunk(b"IDAT", zlib.compress(b"".join(b"\0" + bytes(r) for r in rows), 1)) + chunk(b"IEND", b""))


def cells(path):
    """GH rows of GW (r, g, b), each the mean of nine sample points of the cell."""
    w, h, ch, rows = read_png(path)
    if (w, h) != (640, 1136):
        raise ValueError("size %dx%d, not 640x1136: %s" % (w, h, path))
    out = []
    for gy in range(GH):
        line = []
        for gx in range(GW):
            s = [0, 0, 0]
            for dy in (0.2, 0.5, 0.8):
                row = rows[int((gy + dy) * h / GH)]
                for dx in (0.2, 0.5, 0.8):
                    i = int((gx + dx) * w / GW) * ch
                    for c in range(3):
                        s[c] += row[i + c]
            line.append(tuple((v + 4) // 9 for v in s))
        out.append(line)
    return out


def reference(path):
    if path.endswith(".png"):
        return cells(path)
    with open(path) as f:
        lines = [l.strip() for l in f if l.strip() and not l.startswith("#")]
    if len(lines) != GH or any(len(l) != 6 * GW for l in lines):
        raise ValueError("not a reference file: " + path)
    return [[tuple(int(l[6 * x + 2 * c:6 * x + 2 * c + 2], 16) for c in range(3)) for x in range(GW)] for l in lines]


def compare(screen, picture, ref):
    """-> (passed, text)"""
    try:
        a, b = cells(picture), reference(ref)
    except (OSError, ValueError, zlib.error, struct.error) as e:
        return False, "cannot compare: %s" % e
    total, changed, n = 0, 0, 0
    for y in range(GH):
        for x in range(GW):
            if any(x0 <= x <= x1 and y0 <= y <= y1 for x0, x1, y0, y1 in MASKS[screen]):
                continue
            d = [abs(p - q) for p, q in zip(a[y][x], b[y][x])]
            total += sum(d)
            changed += max(d) > 30
            n += 1
    mean, pct = total / (3.0 * n), 100.0 * changed / n
    return mean <= MAX_MEAN and pct <= MAX_CHANGED, "mean difference %.1f, %.1f%% of cells changed" % (mean, pct)


def blank(rows, ch, x0, x1, y0, y1):
    """A copy with that rectangle painted in the colour of its own lower right corner."""
    out = [bytearray(r) for r in rows]
    fill = bytes(rows[y1 - 1][(x1 - 1) * ch:x1 * ch])
    for y in range(y0, y1):
        out[y][x0 * ch:x1 * ch] = fill * (x1 - x0)
    return out


def spoiled(screen, rows, ch):
    """The three wrong pictures: what a broken renderer or a missing part of the UI looks like."""
    swapped = [bytearray(r) for r in rows]
    for r in swapped:
        r[0::ch], r[2::ch] = r[2::ch], r[0::ch]
    out = [("swapped-red-blue", swapped), ("blank-dock", blank(rows, ch, 0, 640, 955, 1136))]
    if screen == "home":   # the second row of icons; the lock screen has none
        out.append(("blank-icon-row", blank(rows, ch, 0, 640, 240, 392)))
    return out


def main(argv):
    if len(argv) == 3 and argv[0] == "--reference":
        with open(argv[2], "w") as f:
            f.write("# tools/picture_check.py: mean RRGGBB of 32x57 cells, one row of cells per line\n")
            for line in cells(argv[1]):
                f.write("".join("%02x%02x%02x" % c for c in line) + "\n")
        return 0
    if len(argv) not in (3, 5) or argv[0] not in MASKS or (len(argv) == 5 and argv[3] != "--selftest"):
        sys.stderr.write(__doc__)
        return 2
    screen, picture, ref = argv[:3]
    ok, text = compare(screen, picture, ref)
    if len(argv) == 3:
        print("%s %s: %s" % (screen, "PASS" if ok else "FAIL", text))
        return 0 if ok else 1
    print("  good picture: %s (%s)" % ("passes" if ok else "FAILS", text))
    bad = not ok
    w, h, ch, rows = read_png(picture)
    for name, r in spoiled(screen, rows, ch):
        path = os.path.join(argv[4], "%s-%s.png" % (screen, name))
        write_png(path, w, h, ch, r)
        ok, text = compare(screen, path, ref)
        print("  %s: %s (%s)" % (name, "PASSES" if ok else "fails", text))
        bad |= ok
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
