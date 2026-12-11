#!/usr/bin/env python3
"""Real 2012 App Store charts into the Store catalog (catalog.db from prepdb.py).

usage: charts2012.py CATALOG.db [CACHE_DIR]

Source: Apple's US iPhone top charts (apple.com/itunes/charts/free-apps/ and paid-apps/) as the Wayback Machine
saved them between iOS 6's release (2012-09-19) and the end of 2012, about one snapshot a fortnight. Chart app ids
are resolved to bundle ids with Apple's lookup API, else matched by name. Downloads are cached in CACHE_DIR
(default ~/Developer/ios-appstore-build/cache/charts2012), so a rerun works offline.

Adds:
  store_charts       (snapshot 'YYYYMMDD', chart 'free'|'paid', rank, bundle = store_bundles.id, name)
  store_chart_score  one row per bundle: chart, best (rank), score (sum of 101-rank over snapshots), seen (count),
                     first / last ('YYYYMMDD'), peak ('YYYYMMDD' of the best rank)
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

CHARTS = {"free": "www.apple.com/itunes/charts/free-apps/", "paid": "www.apple.com/itunes/charts/paid-apps/"}
FROM, TO, EVERY_DAYS = "20120919", "20121231", 14
UA = {"User-Agent": "charts2012/1.0"}


def get(url, cache, name, tries=4):
    p = os.path.join(cache, name)
    if os.path.exists(p) and os.path.getsize(p) > 0:
        return open(p, "rb").read()
    for i in range(tries):
        try:
            data = urllib.request.urlopen(urllib.request.Request(url, headers=UA), timeout=90).read()
            open(p, "wb").write(data)
            return data
        except Exception as e:  # the Wayback Machine is often slow or briefly offline
            print("  retry", name, e, file=sys.stderr)
            time.sleep(5 * (i + 1))
    return b""


def snapshots(chart, cache):
    q = ("http://web.archive.org/cdx/search/cdx?url=%s&from=%s&to=%s&filter=statuscode:200&collapse=timestamp:8"
         "&fl=timestamp" % (urllib.parse.quote(CHARTS[chart]), FROM, TO))
    stamps = get(q, cache, "cdx-%s.txt" % chart).decode().split()
    picked, last = [], None
    for ts in stamps:
        day = time.mktime(time.strptime(ts[:8], "%Y%m%d"))
        if last is None or day - last >= EVERY_DAYS * 86400:
            picked.append(ts)
            last = day
    return picked


def parse(page):
    t = page.decode("utf-8", "ignore")
    rows = []
    for m in re.finditer(r'<li><strong>(\d+)\.</strong><a href="[^"]*/id(\d{6,10})[^"]*">(.*?)</li>', t, re.S):
        h3 = re.search(r"<h3>(?:<a[^>]*>)?([^<]+)", m.group(3))
        rows.append((int(m.group(1)), m.group(2), html.unescape(h3.group(1)).strip() if h3 else ""))
    return rows


def main():
    db_path = sys.argv[1]
    cache = sys.argv[2] if len(sys.argv) > 2 else os.path.expanduser("~/Developer/ios-appstore-build/cache/charts2012")
    os.makedirs(cache, exist_ok=True)
    got = []  # (snapshot, chart, rank, apple id, name)
    for chart in CHARTS:
        for ts in snapshots(chart, cache):
            page = get("http://web.archive.org/web/%sid_/http://%s" % (ts, CHARTS[chart]), cache, "%s-%s.html" % (chart, ts))
            rows = parse(page)
            print("%s %s: %d" % (chart, ts[:8], len(rows)))
            got += [(ts[:8], chart, r, i, n) for r, i, n in rows]

    # Apple ids -> bundle ids (lookup API, 150 a request; delisted apps return nothing)
    lk_path = os.path.join(cache, "lookup.json")
    lookup = json.load(open(lk_path)) if os.path.exists(lk_path) else {}
    todo = sorted({g[3] for g in got} - set(lookup))
    for k in range(0, len(todo), 150):
        part = todo[k:k + 150]
        try:
            r = json.load(urllib.request.urlopen(urllib.request.Request(
                "https://itunes.apple.com/lookup?id=" + ",".join(part), headers=UA), timeout=60))
            for x in r.get("results", []):
                lookup[str(x["trackId"])] = x.get("bundleId") or ""
        except Exception as e:
            print("lookup failed:", e, file=sys.stderr)
        for i in part:
            lookup.setdefault(i, "")
    json.dump(lookup, open(lk_path, "w"))

    db = sqlite3.connect(db_path)
    c = db.cursor()

    def bundle_row(apple_id, name):
        b = lookup.get(apple_id)
        if b:
            r = c.execute("SELECT id FROM store_bundles WHERE LOWER(bundleid) = LOWER(?)", (b,)).fetchone()
            if r:
                return r[0]
        if name:  # delisted since: by name, best-ranked bundle of that name
            r = c.execute("SELECT id FROM store_bundles WHERE LOWER(name) = LOWER(?) OR LOWER(short) = LOWER(?) "
                          "ORDER BY best_rank IS NULL, best_rank LIMIT 1", (name, name)).fetchone()
            if r:
                return r[0]
        return None

    c.execute("DROP TABLE IF EXISTS store_charts")
    c.execute("CREATE TABLE store_charts (snapshot TEXT, chart TEXT, rank INTEGER, bundle INTEGER, name TEXT)")
    rows, miss = [], set()
    for snap, chart, rank, aid, name in got:
        b = bundle_row(aid, name)
        if b is None:
            miss.add(name)
            continue
        rows.append((snap, chart, rank, b, name))
    c.executemany("INSERT INTO store_charts VALUES (?,?,?,?,?)", rows)
    c.execute("DROP TABLE IF EXISTS store_chart_score")
    c.execute("""CREATE TABLE store_chart_score AS
                 SELECT bundle, chart, MIN(rank) AS best, SUM(101 - rank) AS score, COUNT(*) AS seen,
                        MIN(snapshot) AS first, MAX(snapshot) AS last,
                        (SELECT snapshot FROM store_charts x WHERE x.bundle = s.bundle ORDER BY rank, snapshot LIMIT 1) AS peak
                 FROM store_charts s GROUP BY bundle""")
    # How it looked in 2012: the chart's name, and the icon of an iOS 5/6-era build (lowest version needing iOS 5.0-6.1),
    # else of the newest build that runs on 6.1.
    c.execute("ALTER TABLE store_chart_score ADD COLUMN name TEXT")
    c.execute("ALTER TABLE store_chart_score ADD COLUMN icon TEXT")
    for (b,) in c.execute("SELECT bundle FROM store_chart_score").fetchall():
        name = c.execute("SELECT name FROM store_charts WHERE bundle = ? GROUP BY name ORDER BY COUNT(*) DESC LIMIT 1", (b,)).fetchone()[0]
        bid = c.execute("SELECT bundleid FROM store_bundles WHERE id = ?", (b,)).fetchone()[0]
        vs = c.execute("SELECT id, version, min_key FROM apps WHERE LOWER(COALESCE(\"bundleid\",'')) = LOWER(?) AND min_key <= 60104",
                       (bid,)).fetchall()
        def vk(v):
            return [int(x) if x.isdigit() else 0 for x in re.split(r"[.]", v[1] or "0")]
        era = sorted([v for v in vs if v[2] >= 50000], key=vk)
        icon = era[0][0] if era else (sorted(vs, key=vk)[-1][0] if vs else None)
        c.execute("UPDATE store_chart_score SET name = ?, icon = ? WHERE bundle = ?", (name, icon, b))
    c.execute("CREATE INDEX idx_sc_snap ON store_charts(chart, snapshot, rank)")
    c.execute("CREATE INDEX idx_scs_score ON store_chart_score(score DESC)")
    db.commit()
    n = c.execute("SELECT COUNT(*) FROM store_chart_score").fetchone()[0]
    print("%s: %d chart rows, %d apps; %d names not in the catalog" % (db_path, len(rows), n, len(miss)))
    db.execute("VACUUM")
    db.close()


if __name__ == "__main__":
    main()
