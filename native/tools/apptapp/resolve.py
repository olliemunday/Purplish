#!/usr/bin/env python3
# Stage 3 on its own: repo plists in <out>/repos -> package zips from the Wayback Machine, matched by URL through one
# CDX listing per host (case-insensitive path, www. ignored). Exact size match first; else ("loose") a capture of the
# same URL whose zip holds every path the package's scripts copy or move, served with its own size.
import json, plistlib, re, sys, time, hashlib, os, glob, io, zipfile, urllib.request, urllib.parse, concurrent.futures as cf

OUT = sys.argv[1]
os.makedirs(os.path.join(OUT, "zips"), exist_ok=True)
UA = {"User-Agent": "purplish-catalog-crawler"}
log = open(os.path.join(OUT, "resolve.txt"), "w")
def L(*a):
    s = " ".join(str(x) for x in a); print(s, flush=True); log.write(s + "\n"); log.flush()

def get(url, tries=5):
    for i in range(tries):
        try:
            d = urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=120).read()
            if b"Temporarily Offline" in d[:4000] and b"Internet Archive" in d[:4000]: raise IOError("offline")
            return d
        except urllib.error.HTTPError as e:
            if e.code in (404, 403, 410, 400): return None
        except Exception:
            pass
        time.sleep(4 + 6 * i)
    return None

def key(u):
    m = re.match(r"https?://([^/:]+)(?::\d+)?(/.*)?$", u.strip())
    if not m: return None
    h = m.group(1).lower()
    if h.startswith("www."): h = h[4:]
    h = h.replace(".nyud.net", "")
    return h + urllib.parse.unquote(m.group(2) or "/").lower()

pkgs = {}
for fn in sorted(glob.glob(os.path.join(OUT, "repos", "*.plist"))):
    ts = fn.rsplit("_", 1)[1][:-6]
    repo = os.path.basename(fn).rsplit("_", 1)[0]
    for q in plistlib.load(open(fn, "rb"))["packages"]:
        if not isinstance(q, dict): continue
        loc, size = str(q.get("location", "")), str(q.get("size", ""))
        k = (q.get("bundleIdentifier"), str(q.get("version")), loc, size)
        if k not in pkgs or ts < pkgs[k]["seen"]:
            pkgs[k] = {"dict": q, "repo": repo, "seen": ts}
L("PACKAGES", len(pkgs))

hosts = sorted({key(k[2]).split("/")[0] for k in pkgs if key(k[2])})
caps = {}
def listing(h):
    rows = []
    for variant in (h, "www." + h):
        d = get("https://web.archive.org/cdx/search/cdx?url=%s/&matchType=prefix&output=json&filter=statuscode:200&limit=20000&fl=timestamp,original,mimetype" % variant)
        try: rows += json.loads(d)[1:] if d else []
        except Exception: pass
    return h, rows
with cf.ThreadPoolExecutor(3) as ex:
    for h, rows in ex.map(listing, hosts):
        n = 0
        for ts, orig, mt in rows:
            if "html" in mt: continue
            caps.setdefault(key(orig), []).append((ts, orig)); n += 1
        L("HOST", h, "captures", n)

def copies(q):
    out, acc = [], []
    def walk(s):
        if isinstance(s, list):
            if s and isinstance(s[0], str) and s[0] in ("CopyPath", "MovePath") and len(s) > 1: out.append(s[1])
            for x in s: walk(x)
        elif isinstance(s, dict):
            for v in s.values(): walk(v)
    walk(q.get("scripts", {}))
    return out

def resolve(item):
    q = item["dict"]; loc = str(q.get("location", "")); size = str(q.get("size", ""))
    k = key(loc)
    if not k or k not in caps: return None, "no capture"
    want = int(size) if size.isdigit() else -1
    cs = sorted(set(caps[k]), key=lambda c: abs(int(c[0][:8]) - int(item["seen"][:8])))
    loose = None
    for ts, orig in cs[:5]:
        u = "https://web.archive.org/web/%sid_/%s" % (ts, orig)
        d = get(u, 3)
        if not d or d[:2] != b"PK": continue
        if len(d) == want: return (u, d, "exact"), "exact"
        if loose is None:
            try:
                names = zipfile.ZipFile(io.BytesIO(d)).namelist()
                need = copies(q)
                if need and all(any(n == p or n.startswith(p.rstrip("/") + "/") for n in names) for p in need):
                    loose = (u, d, "loose")
            except Exception:
                pass
    return (loose, "loose") if loose else (None, "captured, no match")

cat = []
with cf.ThreadPoolExecutor(4) as ex:
    futs = [(k, v, ex.submit(resolve, v)) for k, v in pkgs.items() if key(k[2]) in caps]
    L("CANDIDATES", len(futs))
    for k, v, f in futs:
        res, why = f.result()
        L("PKG", "ok " if res else "-- ", v["repo"], k[0], k[1], why)
        if res:
            u, d, how = res
            h = hashlib.sha256(d).hexdigest()
            open(os.path.join(OUT, "zips", h + ".zip"), "wb").write(d)
            e = dict(v["dict"])
            e.update({"source_url": u, "sha256": h, "size": str(len(d)), "repo": v["repo"], "repo_seen": v["seen"], "match": how})
            cat.append(e)
json.dump({"packages": cat}, open(os.path.join(OUT, "catalog.json"), "w"), indent=1, default=str)
L("DONE", "packages", len(cat), "of", len(pkgs))
