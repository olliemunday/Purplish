#!/usr/bin/env python3
# catalog.json (crawl.py) + an iPhone OS 1.0 rootfs -> native/net/apptapp_catalog.inc for Installer 2.63.
# Keeps a package only if Installer 2.63 can run its scripts (known commands) and what it needs is there:
# Exec targets and the Mach-O libraries (otool -L, read from the zip; nothing is run) exist in the rootfs or come
# with a catalog package. One version per bundleIdentifier: the newest one first seen before 2007-11 (the 1.0.x
# era), else the oldest.
# manual.json (next to this script): hand-written packages; their zips are downloaded here and pinned.
#   mkcatalog.py <catalog.json> <zips dir> <1.0 rootfs> <out.inc> [report.txt]
import json, plistlib, sys, os, io, zipfile, subprocess, tempfile, re, hashlib, time, urllib.request

cat_path, zips, rootfs, out_inc = sys.argv[1:5]
report = open(sys.argv[5], "w") if len(sys.argv) > 5 else sys.stdout
# Links the 1.x jailbreak puts in the overlay (ipsw/jailbreak.cpp install_installer): the 2007 toolchain's libgcc paths.
PROVIDED = {"/usr/local/arm-apple-darwin/lib/libgcc_s.1.dylib", "/usr/local/arm-apple-darwin/lib/libz.1.dylib",
            "/usr/local/arm-apple-darwin/arm-apple-darwin/lib/libgcc_s.1.dylib"}
CMDS = {"SetStatus", "Notice", "AbortOperation", "ExistsPath", "InstalledPackage", "CopyPath", "MovePath", "RemovePath",
        "Exec", "If", "IfNot", "AddSource", "RemoveSource"}
DROP_KEYS = {"location", "size", "hash", "sha256", "source_url", "repo", "repo_seen", "date"}

pk = json.load(open(cat_path))["packages"]
manual = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "manual.json")))["packages"]
for m in manual:
    cache = os.path.join(zips, "manual-" + hashlib.sha1(m["source_url"].encode()).hexdigest() + ".zip")
    d = open(cache, "rb").read() if os.path.exists(cache) else None
    for i in range(6):
        if d: break
        try:
            d = urllib.request.urlopen(urllib.request.Request(m["source_url"], headers={"User-Agent": "purplish-catalog"}), timeout=120).read()
            if d[:2] != b"PK": d = None   # the Wayback Machine's "Temporarily Offline" page
        except Exception:
            d = None
        if not d: time.sleep(10 * (i + 1))
    open(cache, "wb").write(d)
    assert d[:2] == b"PK", m["source_url"]
    h = hashlib.sha256(d).hexdigest()
    open(os.path.join(zips, h + ".zip"), "wb").write(d)
    e = dict(m["dict"]); e.update({"source_url": m["source_url"], "sha256": h, "size": str(len(d)), "repo": "manual", "repo_seen": "20071018"})
    pk = [p for p in pk if p.get("bundleIdentifier") != e["bundleIdentifier"]] + [e]

def zipnames(p):
    try: return zipfile.ZipFile(os.path.join(zips, p["sha256"] + ".zip")).namelist()
    except Exception: return []

def script_cmds(s, acc):
    if isinstance(s, list):
        if s and isinstance(s[0], str): acc.append(s)
        for x in s:
            if isinstance(x, list): script_cmds(x, acc)
    elif isinstance(s, dict):
        for v in s.values(): script_cmds(v, acc)

# what each package installs: CopyPath / MovePath destinations
def provides(p):
    acc, out = [], set()
    script_cmds(p.get("scripts", {}), acc)
    for c in acc:
        if c[0] in ("CopyPath", "MovePath") and len(c) >= 3 and isinstance(c[2], str): out.add(c[2].rstrip("/"))
    return out

def exists_rootfs(path):
    return os.path.lexists(rootfs + path) or os.path.lexists(rootfs + "/private" + path)

def macho_deps(p):
    deps = set()
    z = zipfile.ZipFile(os.path.join(zips, p["sha256"] + ".zip"))
    with tempfile.TemporaryDirectory() as td:
        for n in z.namelist():
            if n.endswith("/"): continue
            b = z.read(n)
            if b[:4] not in (b"\xce\xfa\xed\xfe", b"\xfe\xed\xfa\xce", b"\xca\xfe\xba\xbe"): continue
            f = os.path.join(td, "m"); open(f, "wb").write(b)
            ids = subprocess.run(["otool", "-D", f], capture_output=True, text=True).stdout.splitlines()[1:]
            o = subprocess.run(["otool", "-L", f], capture_output=True, text=True).stdout.splitlines()[1:]
            for l in o:
                d = l.strip().split(" (")[0]
                if d and d not in [i.strip() for i in ids]: deps.add(d)
    return deps

# group by bundleIdentifier, pick the version
by = {}
for p in pk:
    by.setdefault(p.get("bundleIdentifier") or p.get("name"), []).append(p)
chosen = []
for bid, vs in by.items():
    early = [v for v in vs if v["repo_seen"] < "20071101"]
    chosen.append(max(early, key=lambda v: v["repo_seen"]) if early else min(vs, key=lambda v: v["repo_seen"]))

all_provided = set()
for p in chosen: all_provided |= provides(p)
def have(path):
    path = re.sub("/+", "/", path).rstrip("/")
    return path in PROVIDED or exists_rootfs(path) or any(path == q or path.startswith(q + "/") for q in all_provided)

keep = []
for p in sorted(chosen, key=lambda p: str(p.get("name")).lower()):
    why = []
    acc = []
    script_cmds(p.get("scripts", {}), acc)
    if not isinstance(p.get("scripts"), dict) or "install" not in p["scripts"]: why.append("no install script")
    bad = sorted({c[0] for c in acc if c[0] not in CMDS and c[0][:1].isupper()})
    if bad: why.append("unknown commands " + ",".join(bad))
    for c in acc:   # files put inside an app that neither the rootfs nor a kept package has (iZoo themes without iZoo)
        if c[0] in ("CopyPath", "MovePath") and len(c) >= 3 and isinstance(c[2], str):
            if re.search(r"/Library/SummerBoard(/|$)", c[2]) and not have("/Library/Frameworks/SummerBoard.framework"):
                why.append("needs SummerBoard (none runs on 1.0)")
            if re.search(r"/Library/Customize(/|$)", c[2]) and not have("/Applications/Customize.app"):
                why.append("needs Customize.app")
            m = re.match(r"(/Applications/[^/]+\.app)/.", c[2])
            if m and not have(m.group(1)): why.append("needs " + m.group(1))
    for c in acc:
        if c[0] == "Exec" and len(c) > 1 and isinstance(c[1], str):
            tgt = c[1].split()[0]
            if tgt.startswith("/") and not have(tgt): why.append("Exec needs " + tgt)
    try:
        for d in sorted(macho_deps(p)):
            if d.startswith("@") or ("/" in d and have(d)): continue
            why.append("needs " + d)
    except Exception as e:
        why.append("zip unreadable: %s" % e)
    report.write("%s %s %s (%s)%s\n" % ("KEEP" if not why else "DROP", p.get("name"), p.get("version"), p["repo"],
                                         "" if not why else ": " + "; ".join(sorted(set(why)))))
    if not why: keep.append(p)

def cstr(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\r", "").replace("\t", "\\t") + '"'

with open(out_inc, "w") as f:
    f.write("// Generated by native/tools/apptapp/mkcatalog.py from a crawl of the Internet Archive (crawl.py). Do not edit.\n")
    f.write("// %d packages from 2007-08 AppTapp repositories whose zips the archive holds byte for byte, filtered for\n" % len(keep))
    f.write("// Installer 2.63 on iPhone OS 1.0 (script commands, Exec targets, libraries).\n")
    f.write("static const char kCatalogInfo[] = \"2007 AppTapp packages, from the Internet Archive.\";\n")
    f.write("static const std::vector<CatPkg> kCatalog = {\n")
    for p in keep:
        d = {k: v for k, v in p.items() if k not in DROP_KEYS}
        # Installer 2.63 does not expand ~ (3.x did; most of these scripts are from then): it runs as root.
        def home(x):
            if isinstance(x, str): return "/var/root/" + x[2:] if x.startswith("~/") else x
            if isinstance(x, list): return [home(y) for y in x]
            if isinstance(x, dict): return {k: home(v) for k, v in x.items()}
            return x
        if "scripts" in d: d["scripts"] = home(d["scripts"])
        if "maintainer" not in d: d["maintainer"] = p["repo"]
        x = plistlib.dumps(d, fmt=plistlib.FMT_XML).decode()
        x = x[x.index("<dict>") + 6: x.rindex("</dict>")]
        x = re.sub(r">\s+<", "><", x).strip()
        f.write("    {%s, %s, %s,\n     %s},\n" % (cstr(p["sha256"]), p["size"], cstr(p["source_url"]), cstr(x)))
    f.write("};\n")
report.write("kept %d of %d\n" % (len(keep), len(chosen)))
