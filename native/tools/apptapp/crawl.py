#!/usr/bin/env python3
# AppTapp (Installer 2.x/3.x, 2007-08) package catalog from the Internet Archive.
# Stage 1: every archived capture (to 2008-06) of each repo in repos.txt -> out/repos/*.plist
# Stage 2: union of packages (bundleIdentifier, version, location, size)
# Stage 3: find each zip byte for byte (per-URL lookups; slow and misses case/host variants: use resolve.py).
# Order: crawl.py <out> (stage 1 is what matters), resolve.py <out>, mkcatalog.py <out>/catalog.json <out>/zips <1.0 rootfs>
#   ../../net/apptapp_catalog.inc. Never runs anything from the zips.
import json, plistlib, re, sys, time, hashlib, os, urllib.request, urllib.parse, concurrent.futures as cf

OUT = sys.argv[1]
for d in ("zips", "repos"): os.makedirs(os.path.join(OUT, d), exist_ok=True)
UA = {"User-Agent": "purplish-catalog-crawler"}
log = open(os.path.join(OUT, "log.txt"), "a")
def L(*a):
    s = " ".join(str(x) for x in a); print(s, flush=True); log.write(s + "\n"); log.flush()

def get(url, tries=5):
    for i in range(tries):
        try:
            d = urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=90).read()
            if b"Temporarily Offline" in d[:4000] and b"Internet Archive" in d[:4000]: raise IOError("offline")
            return d
        except urllib.error.HTTPError as e:
            if e.code in (404, 403, 410, 400): return None
        except Exception:
            pass
        time.sleep(4 + 6 * i)
    return None

def cdx(url, frm="2007", to="20081231", prefix=False):
    q = "https://web.archive.org/cdx/search/cdx?url=%s&output=json&filter=statuscode:200&from=%s&to=%s&limit=500%s" % (
        urllib.parse.quote(url, safe=":/"), frm, to, "&matchType=prefix" if prefix else "")
    d = get(q)
    try: rows = json.loads(d) if d else []
    except Exception: rows = []
    return [dict(zip(rows[0], r)) for r in rows[1:]] if rows else []

# ---- stage 1 ----
REPOS = [l.strip() for l in open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "repos.txt")) if l.strip() and not l.startswith("#")]
def repo_captures(r):
    caps = {}
    for v in {r.rstrip("/"), r.rstrip("/") + "/"}:
        for c in cdx(v, "2007", "20080630"): caps[c["timestamp"]] = c
    got = []
    for ts in sorted(caps):
        fn = os.path.join(OUT, "repos", re.sub(r"[^A-Za-z0-9.]+", "_", r) + "_" + ts + ".plist")
        if os.path.exists(fn):
            got.append(fn); continue
        d = get("https://web.archive.org/web/%sid_/%s" % (ts, caps[ts]["original"]))
        if not d: continue
        try: p = plistlib.loads(d)
        except Exception: continue
        if isinstance(p, dict) and isinstance(p.get("packages"), list):
            open(fn, "wb").write(d); got.append(fn)
    L("REPO", r, "captures", len(caps), "plists", len(got))
    return r, got

with cf.ThreadPoolExecutor(4) as ex:
    repo_files = list(ex.map(repo_captures, REPOS))

# ---- stage 2 ----
pkgs = {}
for r, files in repo_files:
    for fn in files:
        ts = fn.rsplit("_", 1)[1][:-6]
        p = plistlib.load(open(fn, "rb"))
        for q in p["packages"]:
            if not isinstance(q, dict): continue
            loc, size = str(q.get("location", "")), str(q.get("size", ""))
            key = (q.get("bundleIdentifier"), str(q.get("version")), loc, size)
            if key not in pkgs or ts < pkgs[key]["seen"]:
                pkgs[key] = {"dict": q, "repo": r, "seen": ts}
L("PACKAGES", len(pkgs), "distinct (id, version, location, size)")

# ---- stage 3 ----
def gc_candidates(loc):
    m = re.match(r"https?://([a-z0-9-]+)\.googlecode\.com/files/(.+)$", loc) or \
        re.match(r"https?://code\.google\.com/p/([a-z0-9-]+)/downloads/.*name=([^&]+)", loc)
    if m:
        yield "https://storage.googleapis.com/google-code-archive-downloads/v2/code.google.com/%s/%s" % (m.group(1), m.group(2))

def resolve(item):
    q = item["dict"]; loc = str(q.get("location", "")); size = str(q.get("size", ""))
    if not loc.startswith("http") or "RANDOM_MIRROR" in loc or not size.isdigit():
        return None, "bad location/size"
    want = int(size)
    tried = []
    for u in gc_candidates(loc):
        d = get(u, 2)
        tried.append("gc")
        if d and len(d) == want and d[:2] == b"PK": return (u, d), "googlecode"
    caps = cdx(loc, "2007", "20101231")
    if not caps: return None, "no capture" + (" (+gc miss)" if tried else "")
    for c in sorted(caps, key=lambda c: abs(int(c["timestamp"][:8]) - int(item["seen"][:8])))[:4]:
        if c.get("length") and c["length"].isdigit() and int(c["length"]) < want // 4: continue
        u = "https://web.archive.org/web/%sid_/%s" % (c["timestamp"], c["original"])
        d = get(u, 3)
        if d and len(d) == want and d[:2] == b"PK": return (u, d), "wayback"
    return None, "captured but not this size"

cat = []
with cf.ThreadPoolExecutor(4) as ex:
    futs = [(k, v, ex.submit(resolve, v)) for k, v in pkgs.items()]
    for k, v, f in futs:
        res, why = f.result()
        L("PKG", "ok " if res else "-- ", v["repo"], k[0], k[1], why)
        if res:
            u, d = res
            h = hashlib.sha256(d).hexdigest()
            open(os.path.join(OUT, "zips", h + ".zip"), "wb").write(d)
            e = {kk: vv for kk, vv in v["dict"].items()}
            e.update({"source_url": u, "sha256": h, "size": str(len(d)), "repo": v["repo"], "repo_seen": v["seen"]})
            cat.append(e)
json.dump({"packages": cat}, open(os.path.join(OUT, "catalog.json"), "w"), indent=1, default=str)
L("DONE", "packages", len(cat), "of", len(pkgs))
