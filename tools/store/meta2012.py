#!/usr/bin/env python3
"""Period App Store descriptions and screenshots into the Store catalog (catalog.db from prepdb.py).

usage: meta2012.py CATALOG.db [--top N] [--os KEY] [CACHE_DIR]

Source: Apple's own App Store web pages (itunes.apple.com/us/app/<name>/id<N>) as the Wayback Machine saved them,
the Internet Archive's record of the store at the time. For each app the page picked is the newest capture whose listed
version is no newer than the version the store offers on that iOS (default 6.1.4 = 60104); failing that, the oldest
capture. Screenshots are the page's own image links, fetched later through the Wayback Machine.

Which apps: every 2012 chart app (charts2012.py tables, if present) plus the N best-ranked catalog apps for that iOS
(default 1500). App Store ids come from the 2012 chart pages, Apple's lookup API (bundleId -> trackId and the
page URL), and for apps Apple no longer lists, the Wayback Machine's saved page addresses under the app name's slug
(used only when it names exactly one id).

Everything fetched is cached in CACHE_DIR (default ~/Developer/ios-appstore-build/cache/meta2012), so a rerun is
quick and resumes where an interrupted run stopped. About one request a second to the Wayback Machine.

Adds:
  store_meta   (bundle = store_bundles.id, store_id, captured 'YYYYMMDDhhmmss', version, page, description,
                rating (0-5, current version), ratings (count), updated, size, seller, copyright, rated (age),
                requirements)
  store_reviews (bundle, pos, title, stars, author, body)   the reviews shown on that page
  store_shots  (bundle, pos, url)   url = web.archive.org/web/<ts>id_/<Apple image URL>
"""
import html
import json
import os
import re
import sqlite3
import sys
import time
import urllib.parse
import urllib.request

UA = {"User-Agent": "meta2012/1.0 (personal App Store archive; cached)"}
WB = "http://web.archive.org"
_last = [0.0]
INFO = ["rating", "ratings", "updated", "size", "seller", "copyright", "rated", "requirements"]


def fetch(url, tries=4, polite=True):
    for i in range(tries):
        if polite:
            wait = 1.0 - (time.time() - _last[0])
            if wait > 0:
                time.sleep(wait)
            _last[0] = time.time()
        try:
            return urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=90).read()
        except urllib.error.HTTPError as e:
            if e.code in (403, 404, 410):
                return b""
            print("  retry", url[:100], e, file=sys.stderr)
        except Exception as e:  # the Wayback Machine is often slow or briefly offline
            print("  retry", url[:100], e, file=sys.stderr)
        time.sleep(5 * (i + 1))
    return None


def cached(cache, name, url, polite=True):
    p = os.path.join(cache, name)
    if os.path.exists(p):
        return open(p, "rb").read()
    data = fetch(url, polite=polite)
    if data is None:
        return None  # network trouble: not cached, tried again next run
    open(p, "wb").write(data)
    return data


def vkey(v):
    return [int(x) if x.isdigit() else 0 for x in re.split(r"[.\-]", v or "0")[:4]]


def store_ids(db, cache, bundles):
    """bundle row id -> (store_id, page URL or None)."""
    ids = {}
    ch = os.path.expanduser("~/Developer/ios-appstore-build/cache/charts2012")
    by_bundle = {b.lower(): rid for rid, b in bundles.items()}
    if os.path.isdir(ch):  # 2012 chart pages: id and the 2012 page URL
        look = {}
        lp = os.path.join(ch, "lookup.json")
        if os.path.exists(lp):
            look = json.load(open(lp))
        for f in os.listdir(ch):
            if not f.endswith(".html"):
                continue
            t = open(os.path.join(ch, f), encoding="utf-8", errors="ignore").read()
            for url, sid in re.findall(r'href="(https?://itunes\.apple\.com/us/app/[^"?]+/id(\d+))', t):
                b = look.get(sid)
                rid = by_bundle.get((b or "").lower())
                if rid and rid not in ids:
                    ids[rid] = (sid, url)
    todo = [b for rid, b in bundles.items() if rid not in ids]
    for i in range(0, len(todo), 100):  # Apple's lookup API: still-listed apps
        part = todo[i:i + 100]
        name = "lookup-%s.json" % abs(hash(",".join(part)) % 10**12)
        data = cached(cache, name, "https://itunes.apple.com/lookup?country=us&entity=software&bundleId=" +
                      urllib.parse.quote(",".join(part)), polite=False)
        try:
            res = json.loads(data or b"{}").get("results", [])
        except ValueError:
            res = []
        for r in res:
            rid = by_bundle.get((r.get("bundleId") or "").lower())
            if rid and r.get("trackId"):
                ids.setdefault(rid, (str(r["trackId"]), (r.get("trackViewUrl") or "").split("?")[0] or None))
    # Delisted apps: Apple's page address was /us/app/<name as a slug>/id<N>. Ask the Wayback Machine which ids
    # were saved under the slug of the app's name; take it only when exactly one id shows up.
    names = {}
    for rid, nm in db.execute("SELECT id, name FROM store_bundles"):
        if rid in bundles and rid not in ids:
            names[rid] = nm
    for rid, nm in names.items():
        slug = re.sub(r"[^a-z0-9]+", "-", (nm or "").lower().replace("'", "").replace("&", "")).strip("-")
        if len(slug) < 3:
            continue
        q = ("%s/cdx/search/cdx?url=itunes.apple.com/us/app/%s/id&matchType=prefix&filter=statuscode:200"
             "&fl=original&collapse=urlkey&limit=200" % (WB, urllib.parse.quote(slug)))
        data = cached(cache, "slug-%s.txt" % slug[:120], q)
        if not data:
            continue
        found = set(re.findall(r"/app/" + re.escape(slug) + r"/id(\d+)", data.decode("utf-8", "ignore")))
        if len(found) == 1:
            sid = found.pop()
            ids[rid] = (sid, "itunes.apple.com/us/app/%s/id%s" % (slug, sid))
    return ids


def captures(cache, sid, url):
    """[(timestamp, original)] of 200 captures, one a month, 2009-2014."""
    out = {}
    tries = []
    if url:
        tries.append(re.sub(r"^https?://", "", url))
    tries.append("itunes.apple.com/app/id" + sid)
    tries.append("itunes.apple.com/us/app/id" + sid)
    for n, u in enumerate(tries):
        q = ("%s/cdx/search/cdx?url=%s&matchType=prefix&from=2009&to=2014&filter=statuscode:200&filter=mimetype:text/html"
             "&collapse=timestamp:6&fl=timestamp,original" % (WB, urllib.parse.quote(u)))
        data = cached(cache, "cdx-%s-%d.txt" % (sid, n), q)
        if data is None:
            return None
        for line in data.decode("utf-8", "ignore").splitlines():
            p = line.split(" ", 1)
            if len(p) == 2 and ("id" + sid) in p[1]:
                out.setdefault(p[0][:6], (p[0], p[1]))
        if out:
            break
    return sorted(out.values())


def parse_page(t):
    t = t.decode("utf-8", "ignore")
    m = re.search(r'class="product-review">\s*<h4>\s*Description\s*</h4>(.*?)</div>', t, re.S)
    if not m:
        return None
    d = m.group(1)
    d = re.sub(r"<br\s*/?>", "\n", d)
    d = re.sub(r"</p>\s*<p[^>]*>", "\n\n", d)
    d = html.unescape(re.sub(r"<[^>]+>", "", d)).strip()
    v = re.search(r'<span class="label">Version:\s*</span>\s*([^<\s]+)', t)
    shots = []
    m = re.search(r'class="content iphone-screen-shots[^"]*"(.*?)(?:</div>\s*){3}', t, re.S)
    if m:
        shots = re.findall(r'<img[^>]+src="(https?://[^"]+)"', m.group(1))
    info = {}
    words = {"no": 0, "1": 1, "2": 2, "3": 3, "4": 4, "5": 5}
    def stars(lbl):
        m = re.match(r"\s*(\w+) (?:and a half )?stars?", lbl)
        n = words.get(m.group(1), 0) if m else 0
        return n + (0.5 if "half" in lbl else 0)
    for lbl in re.findall(r"aria-label='([^']*Ratings?)'", t):   # current version first, then all versions
        c = re.search(r"([\d,]+) Ratings?", lbl)
        info.setdefault("rating", stars(lbl))
        info.setdefault("ratings", int(c.group(1).replace(",", "")) if c else 0)
    for key, label in (("updated", "Updated"), ("released", "Released"), ("size", "Size"), ("seller", "Seller"),
                       ("language", "Languages?")):
        m = re.search(r'<span class="label">' + label + r':\s*</span>\s*([^<]+)', t)
        if m:
            info[key] = html.unescape(m.group(1)).strip()
    m = re.search(r'<li class="copyright">([^<]+)', t)
    if m:
        info["copyright"] = html.unescape(m.group(1)).strip()
    m = re.search(r'class="app-rating">\s*<a[^>]*>([^<]+)', t)
    if m:
        info["rated"] = m.group(1).replace("Rated", "").strip()
    m = re.search(r'class="app-requirements">[^<]*</span>([^<]+)', t)
    if m:
        info["requirements"] = html.unescape(m.group(1)).strip()
    reviews = []
    for r in re.findall(r'<div more-text="More" class="customer-review">(.*?)</p>', t, re.S):
        ti = re.search(r'customerReviewTitle">([^<]*)', r)
        st = re.search(r"aria-label='([^']*)'", r)
        by = re.search(r'class="user-info">\s*by\s*([^<]*)', r)
        tx = re.search(r'<p class="content"[^>]*>(.*)', r, re.S)
        reviews.append({"title": html.unescape(ti.group(1)).strip() if ti else "", "stars": stars(st.group(1)) if st else 0,
                        "by": html.unescape(by.group(1)).strip() if by else "",
                        "text": html.unescape(re.sub(r"<[^>]+>", "", tx.group(1))).strip() if tx else ""})
    info["reviews"] = reviews
    return {"desc": d, "version": v.group(1) if v else "", "shots": shots[:5], "info": info}


def main():
    args = sys.argv[1:]
    top, os_key = 1500, 60104
    if "--top" in args:
        i = args.index("--top"); top = int(args[i + 1]); del args[i:i + 2]
    if "--os" in args:
        i = args.index("--os"); os_key = int(args[i + 1]); del args[i:i + 2]
    if not args:
        sys.exit(__doc__)
    dbp = args[0]
    cache = args[1] if len(args) > 1 else os.path.expanduser("~/Developer/ios-appstore-build/cache/meta2012")
    os.makedirs(cache, exist_ok=True)
    db = sqlite3.connect(dbp)
    has_charts = db.execute("SELECT 1 FROM sqlite_master WHERE name='store_chart_score'").fetchone()
    rows = db.execute("SELECT id, bundleid FROM store_bundles WHERE min_key <= ? AND (dev & 1) != 0 AND best_rank IS NOT NULL "
                      "ORDER BY best_rank LIMIT ?", (os_key, top)).fetchall()
    if has_charts:
        rows += db.execute("SELECT b.id, b.bundleid FROM store_bundles b JOIN store_chart_score s ON s.bundle = b.id "
                           "WHERE b.min_key <= ?", (os_key,)).fetchall()
    bundles = dict(rows)
    print("apps:", len(bundles))
    ids = store_ids(db, cache, bundles)
    print("with App Store ids:", len(ids))
    db.execute("CREATE TABLE IF NOT EXISTS store_meta (bundle INTEGER PRIMARY KEY, store_id TEXT, captured TEXT, "
               "version TEXT, page TEXT, description TEXT)")
    have = [r[1] for r in db.execute("PRAGMA table_info(store_meta)")]
    for c in INFO:
        if c not in have:
            db.execute("ALTER TABLE store_meta ADD COLUMN %s %s" % (c, "REAL" if c == "rating" else "TEXT"))
    db.execute("CREATE TABLE IF NOT EXISTS store_reviews (bundle INTEGER, pos INTEGER, title TEXT, stars REAL, author TEXT, "
               "body TEXT, PRIMARY KEY (bundle, pos))")
    db.execute("CREATE TABLE IF NOT EXISTS store_shots (bundle INTEGER, pos INTEGER, url TEXT, PRIMARY KEY (bundle, pos))")
    done = 0
    for n, (rid, (sid, url)) in enumerate(sorted(ids.items())):
        # the version the store offers on this iOS: the newest with min_key <= os_key
        vs = [r[0] for r in db.execute("SELECT version FROM apps WHERE LOWER(bundleid) = LOWER(?) AND min_key <= ?",
                                        (bundles[rid], os_key))]
        offered = max(vs, key=vkey) if vs else ""
        caps = captures(cache, sid, url)
        if not caps:
            continue
        best = None
        for ts, orig in reversed(caps[-36:]):  # newest first; stop at the first one for an older/equal version
            page = cached(cache, "page-%s-%s.html" % (sid, ts), "%s/web/%sid_/%s" % (WB, ts, orig))
            info = parse_page(page) if page else None
            if not info:
                continue
            info["ts"], info["orig"] = ts, orig
            fits = not offered or not info["version"] or vkey(info["version"]) <= vkey(offered)
            if best is None or (fits and (info["shots"] or not best["shots"])):
                best = info
            if fits and info["shots"]:
                break
        if not best:
            continue
        inf = best["info"]
        db.execute("INSERT OR REPLACE INTO store_meta (bundle, store_id, captured, version, page, description, %s) "
                   "VALUES (?,?,?,?,?,?,%s)" % (", ".join(INFO), ",".join("?" * len(INFO))),
                   (rid, sid, best["ts"], best["version"], best["orig"], best["desc"]) + tuple(inf.get(c) for c in INFO))
        db.execute("DELETE FROM store_reviews WHERE bundle = ?", (rid,))
        for i, r in enumerate(inf.get("reviews", [])):
            db.execute("INSERT INTO store_reviews VALUES (?,?,?,?,?,?)", (rid, i, r["title"], r["stars"], r["by"], r["text"]))
        db.execute("DELETE FROM store_shots WHERE bundle = ?", (rid,))
        for i, s in enumerate(best["shots"]):
            db.execute("INSERT INTO store_shots VALUES (?,?,?)", (rid, i, "%s/web/%sid_/%s" % (WB, best["ts"], s)))
        done += 1
        if done % 25 == 0:
            db.commit()
            print("  %d/%d  %s %s (%s)" % (n + 1, len(ids), bundles[rid], best["version"], best["ts"][:8]), flush=True)
    db.commit()
    print("store_meta:", db.execute("SELECT COUNT(*) FROM store_meta").fetchone()[0],
          "store_shots:", db.execute("SELECT COUNT(*) FROM store_shots").fetchone()[0])


if __name__ == "__main__":
    main()
