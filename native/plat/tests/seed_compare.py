#!/usr/bin/env python3
"""Compare two overlays written by seed_test: files, types, modes, guest attributes, plists by value, type and
format, SQLite databases by schema and rows, everything else by bytes. Python only, so that the code under test
does not judge itself.

  seed_compare.py dump <overlay> <seed_test> > tree.json     (run where the overlay was written)
  seed_compare.py cmp <a.json> <b.json>

Masked, because they are the clock or the random key of that run: the three dates in the fake HFS headers, the
keychain rows' cdat / mdat, the Wi-Fi network's lastJoined and Setup's guessed-country date."""
import datetime, hashlib, json, os, plistlib, sqlite3, stat, struct, subprocess, sys

NOW = datetime.datetime.now(datetime.timezone.utc).replace(tzinfo=None)


def canon(v):
    if isinstance(v, bool):
        return ["bool", v]
    if isinstance(v, int):
        return ["int", v]
    if isinstance(v, float):
        return ["real", repr(v)]
    if isinstance(v, str):
        return ["str", v]
    if isinstance(v, (bytes, bytearray)):
        return ["data", bytes(v).hex()]
    if isinstance(v, datetime.datetime):
        return ["date", "now" if abs((NOW - v).total_seconds()) < 86400 else v.isoformat()]
    if isinstance(v, plistlib.UID):
        return ["uid", v.data]
    if isinstance(v, list):
        return ["array", [canon(x) for x in v]]
    if isinstance(v, dict):
        return ["dict", {k: canon(x) for k, x in sorted(v.items())}]
    raise TypeError(type(v))


def real_widths(b):
    """The distinct reals of a bplist00 as they are stored, 4 or 8 bytes (plistlib reads both as float). Distinct,
    because writers differ in which equal objects they share."""
    osize, _, count, _, table = struct.unpack(">6xBBQQQ", b[-32:])
    out = set()
    for i in range(count):
        at = int.from_bytes(b[table + i * osize: table + (i + 1) * osize], "big")
        if b[at] >> 4 == 2:
            out.add(b[at + 1:at + 1 + (1 << (b[at] & 15))].hex())
    return sorted(out)


def plist(b):
    if b[:6] == b"bplist":
        return ["bplist", canon(plistlib.loads(b)), "reals", real_widths(b)]
    if b.lstrip()[:5] in (b"<?xml", b"<plis", b"<!DOC"):
        return ["xml", canon(plistlib.loads(b))]
    return None


def database(path, tool):
    db = sqlite3.connect("file:" + path.replace("?", "%3f") + "?mode=ro", uri=True)
    out = {p: db.execute("pragma " + p).fetchone()[0] for p in ("page_size", "auto_vacuum", "journal_mode", "encoding",
                                                             "user_version")}
    out["schema"] = sorted([list(r) for r in db.execute("select type,name,tbl_name,sql from sqlite_master")],
                           key=repr)
    rows = {}
    keychain = os.path.basename(path).startswith("keychain")
    for t, in db.execute("select name from sqlite_master where type='table' order by name"):
        cur = db.execute('select * from "%s" order by rowid' % t)
        names = [d[0] for d in cur.description]
        rows[t] = []
        for r in cur:
            row = {}
            for k, v in zip(names, r):
                if keychain and k == "data" and v is not None and len(v) >= 68:
                    v = "(sealed, below)"
                elif keychain and k in ("cdat", "mdat") and isinstance(v, float):
                    v = "now" if abs(v - (NOW - datetime.datetime(2001, 1, 1)).total_seconds()) < 86400 else v
                row[k] = v.hex() if isinstance(v, bytes) else v
                if isinstance(v, bytes):
                    row[k] = "x:" + row[k]
                elif isinstance(v, float):
                    row[k] = "r:" + repr(v)
            rows[t].append(row)
    out["rows"] = rows
    if keychain:
        r = subprocess.run([tool, "kc", path], capture_output=True, text=True)
        out["kc_exit"] = r.returncode
        sealed = []
        for line in r.stdout.splitlines():
            table, rowid, tag, head, plain = line.split(" ")
            b = bytes.fromhex(plain)
            sealed.append([table, rowid, tag, head, plist(b) or plain])
        out["sealed"] = sealed
    db.close()
    return out


def attrs(path):
    if hasattr(os, "listxattr"):
        return {n: os.getxattr(path, n, follow_symlinks=False).hex()
                for n in os.listxattr(path, follow_symlinks=False) if "purplish" in n}
    r = subprocess.run(["xattr", "-s", path], capture_output=True, text=True)
    return {n: subprocess.run(["xattr", "-s", "-px", n, path], capture_output=True, text=True).stdout.split()
            for n in r.stdout.split() if "purplish" in n}


def entry(path, rel, tool):
    st = os.lstat(path)
    e = {"mode": oct(stat.S_IMODE(st.st_mode)), "attrs": attrs(path)}
    if stat.S_ISDIR(st.st_mode):
        e["type"] = "dir"
    elif stat.S_ISLNK(st.st_mode):
        e.update(type="link", target=os.readlink(path), mode="-")
    else:
        e["type"] = "file"
        with open(path, "rb") as f:
            b = f.read()
        e["sha"] = hashlib.sha256(b).hexdigest()
        if "disk0s" in rel and len(b) == 8192:
            m = bytearray(b)
            for at in (16, 20, 28):
                m[1024 + at:1024 + at + 4] = b"TIME"
            e["content"] = ["disk", hashlib.sha256(m).hexdigest()]
            del e["sha"]
        elif b[:15] == b"SQLite format 3":
            e["content"] = ["sqlite", database(path, tool)]
        else:
            try:
                if len(b) > 4 and b[4:10] == b"bplist" and struct.unpack("<I", b[:4])[0] == len(b) - 4:
                    e["content"] = ["shm", plist(b[4:])]
                else:
                    p = plist(b)
                    if p:
                        e["content"] = p
            except Exception as x:   # damaged on purpose: bytes only
                e["content"] = ["unparsed", type(x).__name__]
    return e


def dump(root, tool):
    out = {}
    for d, dirs, files in os.walk(root):
        for n in dirs + files:
            p = os.path.join(d, n)
            rel = os.path.relpath(p, root)
            out[rel] = entry(p, rel, tool)
    return out


def diff(a, b, where, out):
    if a == b:
        return
    if isinstance(a, dict) and isinstance(b, dict):
        for k in sorted(set(a) | set(b)):
            diff(a.get(k, "(absent)"), b.get(k, "(absent)"), where + "/" + str(k), out)
    elif isinstance(a, list) and isinstance(b, list) and len(a) == len(b):
        for i, (x, y) in enumerate(zip(a, b)):
            diff(x, y, "%s[%d]" % (where, i), out)
    else:
        out.append("%s: %s | %s" % (where, str(a)[:120], str(b)[:120]))


def compare(a, b):
    """Returns (entries, differences, plists and databases whose bytes differ though their content is equal)."""
    out, reordered = [], []
    for rel in sorted(set(a) | set(b)):
        x, y = dict(a.get(rel, {})), dict(b.get(rel, {}))
        sx, sy = x.pop("sha", None), y.pop("sha", None)
        if x != y or ("content" not in x and sx != sy):
            diff(x or "(absent)", y or "(absent)", rel, out)
        elif sx != sy:
            reordered.append(rel)
    return len(set(a) | set(b)), out, reordered


if __name__ == "__main__":
    if sys.argv[1] == "dump":
        json.dump(dump(sys.argv[2], sys.argv[3]), sys.stdout, indent=0)
    else:
        n, out, reordered = compare(*(json.load(open(f)) for f in sys.argv[2:4]))
        print("\n".join(out))
        for r in reordered:
            print("same content, other bytes:", r)
        print("%d entries, %d differences" % (n, len(out)))
        sys.exit(1 if out else 0)
