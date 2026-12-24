"""Tiny PNG reader (8-bit RGB/RGBA/grey, not interlaced), standard library only, for Mac and Linux."""
import struct
import zlib


def read(path):
    """-> (width, height, channels, rows)"""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG: " + path)
    pos, idat, head = 8, [], None
    while pos + 8 <= len(data):
        n, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        if kind == b"IHDR":
            head = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat.append(body)
        elif kind == b"IEND":
            break
        pos += 12 + n
    else:
        raise ValueError("truncated PNG: " + path)
    w, h, depth, colour, _, _, interlace = head
    ch = {0: 1, 2: 3, 4: 2, 6: 4}.get(colour)
    if depth != 8 or ch is None or interlace:
        raise ValueError("unsupported PNG form: " + path)
    raw = zlib.decompress(b"".join(idat))
    stride, prev, rows = w * ch, bytearray(w * ch), []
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
        rows.append(line)
        prev = line
    return w, h, ch, rows


GW, GH = 32, 57   # thumbnail grid


def thumb(path):
    """Grey-ish thumbnail: GH x GW cells, each the mean of R, G, B at a few sample points."""
    w, h, ch, rows = read(path)
    out = []
    for gy in range(GH):
        for gx in range(GW):
            s = n = 0
            for dy in (0.2, 0.5, 0.8):
                row = rows[int((gy + dy) * h / GH)]
                for dx in (0.2, 0.5, 0.8):
                    i = int((gx + dx) * w / GW) * ch
                    s += row[i] + row[i + min(1, ch - 1)] + row[i + min(2, ch - 1)]
                    n += 3
            out.append(s // n)
    return out


def lit(t):
    """Fraction of cells that are not (nearly) black."""
    return sum(1 for v in t if v > 12) / len(t)


def diff(a, b, rows=None):
    """Mean absolute cell difference, optionally over a (first, last) row range."""
    r0, r1 = rows or (0, GH)
    cells = range(r0 * GW, r1 * GW)
    return sum(abs(a[i] - b[i]) for i in cells) / len(cells)
