#!/usr/bin/env python3
"""Make the Store's catalog from AppArchive's apps.db (the one source of truth).

usage: prepdb.py SRC_apps.db OUT_apps.db

Adds, on a copy:
  apps.min_key       minimumversion as an int (3.1.3 -> 30103) for SQL compares
  store_bundles      one row per bundle id, id == search_bundle_map.id == search_fts rowid:
                     bundleid, name, short, publisher, genreid (70xx -> 6014 Games),
                     dev (1 iPhone, 2 iPad), best_rank, min_key (lowest of its versions),
                     max_key (highest), icon_id (apps.id of the newest version)
  store_featured     featured_<os>.txt lists (from the source db's folder) as bundle rows
  indexes for every query the Store runs (see src/Catalog.m), then ANALYZE + VACUUM.
"""
import shutil
import sqlite3
import sys


def vkey(s):
    parts = []
    for p in (s or "").strip().split(".")[:3]:
        d = ""
        for ch in p.strip():
            if not ch.isdigit():
                break
            d += ch
        parts.append(int(d) if d else 0)
    while len(parts) < 3:
        parts.append(0)
    return parts[0] * 10000 + parts[1] * 100 + parts[2]


def main(src, out):
    shutil.copyfile(src, out)
    db = sqlite3.connect(out)
    db.row_factory = sqlite3.Row
    c = db.cursor()
    c.execute("PRAGMA journal_mode=DELETE")
    if not any(r["name"] == "search_bundle_map" for r in c.execute("SELECT name FROM sqlite_master")):
        raise SystemExit("run AppArchive scripts/build_search_index.py on the source first")
    cols = {r["name"] for r in c.execute("PRAGMA table_info(apps)")}
    if "min_key" not in cols:
        c.execute("ALTER TABLE apps ADD COLUMN min_key INTEGER")
    db.create_function("vkey", 1, vkey)
    c.execute("UPDATE apps SET min_key = vkey(minimumversion)")

    bmap = {r["bundleid"].lower(): r for r in c.execute("SELECT id, bundleid, best_rank FROM search_bundle_map")}
    groups = {}
    for r in c.execute('SELECT id, bundleid, fullname, displayname, publisher, genreid, devices, version, min_key FROM apps'):
        k = (r["bundleid"] or "").strip().lower()
        if k in bmap:
            groups.setdefault(k, []).append(r)

    c.execute("DROP TABLE IF EXISTS store_bundles")
    c.execute("""CREATE TABLE store_bundles (id INTEGER PRIMARY KEY, bundleid TEXT NOT NULL, name TEXT NOT NULL,
        short TEXT, publisher TEXT, genreid INTEGER, dev INTEGER, best_rank INTEGER,
        min_key INTEGER, max_key INTEGER, icon_id TEXT)""")
    rows = []
    for k, vs in groups.items():
        newest = max(vs, key=lambda r: (vkey(r["version"]), r["min_key"]))
        dev = 0
        for r in vs:
            d = (r["devices"] or "").lower()
            dev |= (1 if "iphone" in d else 0) | (2 if "ipad" in d else 0)
        g = int(newest["genreid"] or 0) if str(newest["genreid"] or "0").isdigit() else 0
        if 7000 <= g < 8000:
            g = 6014
        b = bmap[k]
        rows.append((b["id"], newest["bundleid"], (newest["fullname"] or "").strip() or newest["bundleid"],
                     (newest["displayname"] or "").strip(), (newest["publisher"] or "").strip(), g, dev or 1,
                     b["best_rank"], min(r["min_key"] for r in vs), max(r["min_key"] for r in vs), newest["id"]))
    c.executemany("INSERT INTO store_bundles VALUES (?,?,?,?,?,?,?,?,?,?,?)", rows)
    # Featured lists (AppArchive Resources/featured_<os>.txt next to the source db): store_featured(os_key, pos, bundle row)
    import glob, os
    c.execute("DROP TABLE IF EXISTS store_featured")
    c.execute("CREATE TABLE store_featured (os_key INTEGER, pos INTEGER, bundle INTEGER)")
    for f in glob.glob(os.path.join(os.path.dirname(os.path.abspath(src)), "featured_*.txt")):
        osk = vkey(os.path.basename(f)[9:-4])
        pos = 0
        for line in open(f):
            aid = line.strip()
            if not aid or aid.startswith("#"):
                continue
            r = c.execute("SELECT b.id FROM apps a JOIN store_bundles b ON LOWER(b.bundleid) = LOWER(a.bundleid) WHERE a.id = ?", (aid,)).fetchone()
            if r:
                c.execute("INSERT INTO store_featured VALUES (?,?,?)", (osk, pos, r[0]))
                pos += 1
    c.execute("CREATE INDEX idx_sb_rank ON store_bundles(best_rank)")
    c.execute("CREATE INDEX idx_sb_genre_rank ON store_bundles(genreid, best_rank)")
    c.execute("CREATE INDEX idx_sb_bundle_lc ON store_bundles(LOWER(bundleid))")
    c.execute("""CREATE INDEX IF NOT EXISTS idx_apps_bundle_lc ON apps(LOWER(COALESCE("bundleid",'')))""")
    # store_popularity: versions the archive holds per bundle (popularity proxy; best_rank is buckets of 100)
    c.execute("DROP TABLE IF EXISTS store_popularity")
    c.execute("CREATE TABLE store_popularity(bundle INTEGER PRIMARY KEY, versions INT)")
    c.execute("""INSERT INTO store_popularity SELECT b.id, (SELECT COUNT(*) FROM apps a
                 WHERE LOWER(COALESCE(a.bundleid,'')) = LOWER(b.bundleid)) FROM store_bundles b""")
    c.execute("ANALYZE")
    db.commit()
    db.execute("VACUUM")
    db.close()
    print(f"{out}: {len(rows)} bundles")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    main(sys.argv[1], sys.argv[2])
