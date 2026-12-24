// HFS+/HFSX reader: extracts a volume into a directory (files, symlinks, hard links, modes).
// Read-only; no journal replay (restore images are clean). Resource forks and decmpfs are not extracted.
#include "ipsw.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#ifndef __APPLE__
#include <cstdlib>
#include <sys/statvfs.h>

#include "kern/gattr.h"
#endif

namespace ipsw {

namespace {
uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }
void setErr(std::string* e, const std::string& m) { if (e) *e = m; }

// write() until all is out. Returns the errno of what stopped it (a full disk may first write less), or 0.
int write_all(int fd, const uint8_t* p, size_t n) {
    while (n) {
        const ssize_t done = ::write(fd, p, n);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return done < 0 ? errno : ENOSPC;
        p += done;
        n -= (size_t)done;
    }
    return 0;
}

#ifndef __APPLE__
// Rule 9 of the port plan: the owner can read and write every host file (and search every folder), and the image's
// mode goes into the guest's attribute (kern/gattr.h) where the host mode can no longer say it. attr_store writes
// nothing when the two agree, so only those entries carry one.
// widened counts them: with any, the rootfs folder is marked so that the core reads its attributes.
mode_t host_mode_keeping(const std::string& path, int fd, mode_t mode, bool dir, int* widened) {
    if (kern::attr_needed({0, 0, (uint32_t)mode}, dir)) ++*widened;
    kern::attr_store(path, fd, {0, 0, (uint32_t)mode}, dir, false);
    return kern::host_mode((uint32_t)mode, dir);
}
// Android refuses link() to apps, so a hard link becomes a copy there. Linux does the same unless
// IOSUSER_HARDLINKS=1, as the core does (kern/vfs.cpp): one tree on both.
bool use_host_links() {
    const char* e = getenv("IOSUSER_HARDLINKS");
    return e && *e && *e != '0';
}
#else
bool use_host_links() { return true; }
#endif

struct Ext { uint32_t start, count; };
struct Fork { uint64_t logical = 0; uint32_t blocks = 0; std::vector<Ext> ext; };

Fork parse_fork(const uint8_t* p) {   // 80-byte HFSPlusForkData
    Fork f;
    f.logical = be64(p);
    f.blocks = be32(p + 12);
    for (int i = 0; i < 8; ++i) {
        Ext e{be32(p + 16 + i * 8), be32(p + 20 + i * 8)};
        if (e.count) f.ext.push_back(e);
    }
    return f;
}

enum { S_FMT = 0170000, S_LNK = 0120000, S_DIR = 0040000, S_REG = 0100000 };

struct Rec {
    uint32_t parent = 0, id = 0;
    std::string name;
    bool dir = false;
    uint16_t mode = 0;
    uint32_t uid = 0, gid = 0, special = 0;
    uint8_t ownerFlags = 0;
    bool hlnk = false;
    Fork data, rsrc;
};

std::string utf8(const uint8_t* p, size_t n) {   // UTF-16BE, '/' and ':' are swapped on disk
    std::string s;
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = be16(p + 2 * i);
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
            uint32_t d = be16(p + 2 * i + 2);
            if (d >= 0xDC00 && d < 0xE000) { c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00); ++i; }
        }
        if (c == '/') c = ':'; else if (c == ':') c = '/';
        if (c == 0) c = 0xFFFD;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | (c >> 6)); s += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { s += (char)(0xE0 | (c >> 12)); s += (char)(0x80 | ((c >> 6) & 63)); s += (char)(0x80 | (c & 63)); }
        else { s += (char)(0xF0 | (c >> 18)); s += (char)(0x80 | ((c >> 12) & 63)); s += (char)(0x80 | ((c >> 6) & 63)); s += (char)(0x80 | (c & 63)); }
    }
    return s;
}

struct Vol {
    BlockDev* dev;
    uint64_t base;
    uint32_t bs = 0;
    uint64_t total_blocks = 0;

    bool read_fork(const Fork& f, uint64_t off, void* buf, size_t len) {
        uint8_t* p = (uint8_t*)buf;
        if (len > f.logical || off > f.logical - len) return false;
        uint64_t pos = 0;   // fork byte position of current extent start
        for (auto& e : f.ext) {
            uint64_t elen = (uint64_t)e.count * bs;
            if (off < pos + elen) {
                uint64_t in = off - pos;
                size_t take = (size_t)std::min<uint64_t>(len, elen - in);
                if (!dev->read(base + (uint64_t)e.start * bs + in, p, take)) return false;
                p += take; off += take; len -= take;
                if (!len) return true;
            }
            pos += elen;
        }
        return len == 0;
    }

    // Iterate leaf records of a B-tree stored in `f`.
    template <class F> bool btree_leaves(const Fork& f, F&& fn, std::string* err) {
        uint8_t h[512];
        if (!read_fork(f, 0, h, 512)) { setErr(err, "btree header read"); return false; }
        uint32_t first = be32(h + 14 + 10);
        uint32_t nsz = be16(h + 14 + 18);
        if (nsz < 512 || nsz > 65536) { setErr(err, "bad btree node size"); return false; }
        std::vector<uint8_t> node(nsz);
        uint32_t n = first;
        std::set<uint32_t> seen;
        while (n) {
            if (!seen.insert(n).second || seen.size() > (1u << 22)) { setErr(err, "btree node loop"); return false; }
            if (!read_fork(f, (uint64_t)n * nsz, node.data(), nsz)) { setErr(err, "btree node read"); return false; }
            uint16_t nrec = be16(&node[10]);
            if (2u * (nrec + 1u) > nsz - 14) { setErr(err, "bad btree record count"); return false; }
            for (uint16_t i = 0; i < nrec; ++i) {
                size_t o = be16(&node[nsz - 2 * (i + 1)]);
                size_t e = be16(&node[nsz - 2 * (i + 2)]);
                if (o + 2 > nsz || e > nsz || e < o) { setErr(err, "bad btree record"); return false; }
                fn(&node[o], e - o);
            }
            n = be32(&node[0]);
        }
        return true;
    }
};


// decmpfs: type 3 = zlib inline, 4 = zlib in resource fork (64 KiB blocks). Writes to fd. Returns false if unsupported.
bool decmpfs_write(Vol& v, Fork& rsrc, const std::vector<uint8_t>& hdr, int fd, uint64_t* written, std::string* why) {
    if (hdr.size() < 16 || hdr[0] != 'f' || hdr[1] != 'p' || hdr[2] != 'm' || hdr[3] != 'c') { *why = "bad decmpfs header"; return false; }
    uint32_t type = hdr[4] | (hdr[5] << 8) | (hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
    uint64_t usize = 0; for (int i = 7; i >= 0; --i) usize = (usize << 8) | hdr[8 + i];
    const uint64_t start = *written;
    auto out = [&](const uint8_t* p, size_t n) { if (n > usize - (*written - start)) { *why = "decmpfs data longer than the file"; return false; } if (const int e = write_all(fd, p, n)) { *why = std::string("write: ") + strerror(e); return false; } *written += n; return true; };
    auto block = [&](const uint8_t* p, size_t n, size_t want, std::vector<uint8_t>& tmp) {
        if (n && p[0] == 0xFF) return out(p + 1, n - 1);
        tmp.resize(want);
        uLongf dl = (uLongf)want;
        if (uncompress(tmp.data(), &dl, p, (uLong)n) != Z_OK) { *why = "decmpfs zlib error"; return false; }
        return out(tmp.data(), dl);
    };
    std::vector<uint8_t> tmp;
    auto whole = [&] { if (*written - start == usize) return true; *why = "decmpfs data shorter than the file"; return false; };
    if (type == 3) {
        if (usize == 0) return true;
        if (usize > (1u << 26)) { *why = "decmpfs size too large"; return false; }
        return block(hdr.data() + 16, hdr.size() - 16, (size_t)usize, tmp) && whole();
    }
    if (type == 4) {
        if (usize == 0) return true;
        if (rsrc.logical > (1u << 29)) { *why = "decmpfs resource fork too large"; return false; }
#ifndef __APPLE__   // the claimed length needs blocks behind it, and no more than usize bytes compress to
        uint64_t have = 0;
        for (auto& e : rsrc.ext) have += e.count;
        if (rsrc.logical > have * v.bs || rsrc.logical > usize + usize / 8 + 65536) { *why = "bad decmpfs resource fork size"; return false; }
#endif
        std::vector<uint8_t> rf((size_t)rsrc.logical);
        if (rf.size() < 0x108 || !v.read_fork(rsrc, 0, rf.data(), rf.size())) { *why = "decmpfs resource fork read"; return false; }
        auto le32 = [&](size_t o) { return (uint32_t)rf[o] | (rf[o + 1] << 8) | (rf[o + 2] << 16) | ((uint32_t)rf[o + 3] << 24); };
        uint32_t base = ((uint32_t)rf[0] << 24) | (rf[1] << 16) | (rf[2] << 8) | rf[3];   // data_offset (0x100)
        if ((uint64_t)base + 8 > rf.size()) { *why = "bad decmpfs block table"; return false; }
        uint32_t nblk = le32(base + 4);
        if (nblk > usize / 65536 + 1 || (uint64_t)base + 8 + (uint64_t)nblk * 8 > rf.size()) { *why = "bad decmpfs block table"; return false; }
        for (uint32_t i = 0; i < nblk; ++i) {
            uint32_t off = le32(base + 8 + i * 8), len = le32(base + 12 + i * 8);
            uint64_t o = (uint64_t)base + 4 + off;
            if (o + len > rf.size()) { *why = "bad decmpfs block"; return false; }
            size_t want = (size_t)std::min<uint64_t>(65536, usize - (uint64_t)i * 65536);
            if (!block(&rf[o], len, want, tmp)) return false;
        }
        return whole();
    }
    *why = "unsupported decmpfs type " + std::to_string(type);
    return false;
}

std::string join(const std::string& a, const std::string& b) { return a.empty() ? b : a + "/" + b; }
// One path component from the image: it must name an object inside its folder.
bool plain_name(const std::string& n) { return !n.empty() && n != "." && n != ".." && n.find('/') == std::string::npos; }
}

bool hfs_probe(BlockDev& dev, uint64_t base) {
    uint8_t h[4];
    if (!dev.read(base + 1024, h, 4)) return false;
    return (h[0] == 'H' && (h[1] == '+' || h[1] == 'X'));
}

bool hfs_extract(DevPtr dev, uint64_t base, const std::string& outdir, const std::string& manifest_path,
                 ExtractStats* st, const std::function<bool(uint64_t, uint64_t)>& cb, std::string* err) {
    ExtractStats local; if (!st) st = &local;
    uint8_t vh[512];
    if (!dev->read(base + 1024, vh, 512) || vh[0] != 'H' || (vh[1] != '+' && vh[1] != 'X')) { setErr(err, "no HFS+ volume"); return false; }
    Vol v; v.dev = dev.get(); v.base = base;
    v.bs = be32(vh + 40); v.total_blocks = be32(vh + 44);
    uint32_t used_blocks = (uint32_t)(v.total_blocks - be32(vh + 48));
    if (v.bs < 512 || (v.bs & (v.bs - 1))) { setErr(err, "bad HFS+ block size"); return false; }
    Fork ext_f = parse_fork(vh + 192), cat_f = parse_fork(vh + 272);

    // extents overflow: (fileID, forkType, startBlock) -> 8 extents
    std::map<std::tuple<uint32_t, uint8_t, uint32_t>, std::vector<Ext>> ovf;
    if (ext_f.logical) {
        bool ok = v.btree_leaves(ext_f, [&](const uint8_t* r, size_t n) {
            if (n < 2 + 10 + 64) return;
            std::vector<Ext> es;
            for (int i = 0; i < 8; ++i) { Ext e{be32(r + 12 + i * 8), be32(r + 16 + i * 8)}; if (e.count) es.push_back(e); }
            ovf[{be32(r + 4), r[2], be32(r + 8)}] = std::move(es);
        }, err);
        if (!ok) return false;
    }
    auto complete = [&](Fork& f, uint32_t id, uint8_t ftype = 0) {
        uint64_t have = 0;
        for (auto& e : f.ext) have += e.count;
        while (have < f.blocks) {
            auto it = ovf.find({id, ftype, (uint32_t)have});
            if (it == ovf.end() || it->second.empty()) return false;
            for (auto& e : it->second) { f.ext.push_back(e); have += e.count; }
        }
        return true;
    };
    if (!complete(cat_f, 4)) { setErr(err, "catalog extents missing"); return false; }

    std::map<uint32_t, Rec> folders;     // by id
    std::vector<Rec> files;
    bool ok = v.btree_leaves(cat_f, [&](const uint8_t* r, size_t n) {
        if (n < 8) return;
        uint16_t klen = be16(r);
        size_t d = 2 + klen; d = (d + 1) & ~(size_t)1;
        if (d + 2 > n) return;
        const uint8_t* k = r + 2;
        uint16_t type = be16(r + d);
        if (type != 1 && type != 2) return;
        Rec rc;
        if (klen < 6) return;
        rc.parent = be32(k);
        uint16_t nl = be16(k + 4);
        if (6u + 2u * nl > klen) return;
        rc.name = utf8(k + 6, nl);
        const uint8_t* b = r + d;
        size_t rem = n - d;
        if (type == 1) {
            if (rem < 48) return;
            rc.dir = true; rc.id = be32(b + 8);
        } else {
            if (rem < 248) return;   // both forks
            rc.id = be32(b + 8);
            rc.data = parse_fork(b + 88);
            rc.rsrc = parse_fork(b + 168);
            if (be32(b + 48) == 0x686c6e6b && be32(b + 52) == 0x6866732b) rc.hlnk = true;   // 'hlnk' 'hfs+'
        }
        rc.uid = be32(b + 32); rc.gid = be32(b + 36);
        rc.ownerFlags = b[41];
        rc.mode = be16(b + 42);
        rc.special = be32(b + 44);
        if (rc.dir) folders[rc.id] = std::move(rc); else files.push_back(std::move(rc));
    }, err);
    if (!ok) return false;


    // com.apple.decmpfs attributes (HFS+ compression) for compressed files
    std::map<uint32_t, std::vector<uint8_t>> decmp;
    {
        Fork attr_f = parse_fork(vh + 352);
        std::set<uint32_t> want;
        for (auto& f : files) if (f.ownerFlags & 0x20) want.insert(f.id);
        for (auto& f : files) if (f.hlnk) {}
        if (attr_f.logical && !want.empty()) {
            if (!complete(attr_f, 8)) { setErr(err, "attributes extents missing"); return false; }
            static const char* nm = "com.apple.decmpfs";
            ok = v.btree_leaves(attr_f, [&](const uint8_t* r, size_t n) {
                if (n < 14) return;
                uint16_t klen = be16(r);
                size_t d = (2 + klen + 1) & ~(size_t)1;
                uint32_t fid = be32(r + 4);
                uint16_t nl = be16(r + 12);
                if (nl != 17 || n < 14 + 2 * 17 || d + 16 > n || !want.count(fid)) return;
                for (int i = 0; i < 17; ++i) if (be16(r + 14 + 2 * i) != (uint16_t)nm[i]) return;
                if (be32(r + d) != 0x10) return;
                uint32_t sz = be32(r + d + 12);
                if (d + 16 + sz > n) return;
                decmp[fid].assign(r + d + 16, r + d + 16 + sz);
            }, err);
            if (!ok) return false;
        }
    }

    // path of folders
    std::map<uint32_t, std::string> paths;
    paths[2] = "";   // root
    int depth = 0;   // a damaged catalog can make a folder its own parent
    std::function<bool(uint32_t, std::string*)> pathOf = [&](uint32_t id, std::string* out) -> bool {
        auto it = paths.find(id);
        if (it != paths.end()) { *out = it->second; return true; }
        auto f = folders.find(id);
        if (f == folders.end()) return false;
        std::string pp;
        if (depth >= 256) return false;
        ++depth;
        bool up = pathOf(f->second.parent, &pp);
        --depth;
        if (!up || pp.size() > 4096) return false;
        if (!plain_name(f->second.name)) return false;
        std::string me = join(pp, f->second.name);
        paths[id] = me; *out = me;
        return true;
    };
    uint32_t privId = 0;
    if (!privId)
        for (auto& kv : folders)
            if (kv.second.parent == 2 && kv.second.name.find("HFS+ Private Data") != std::string::npos) privId = kv.first;
    std::map<uint32_t, const Rec*> inodes;   // inode number -> data record
    for (auto& f : files)
        if (privId && f.parent == privId && f.name.compare(0, 5, "iNode") == 0) inodes[(uint32_t)strtoul(f.name.c_str() + 5, nullptr, 10)] = &f;

    ::mkdir(outdir.c_str(), 0755);
#ifndef __APPLE__
    {
        uint64_t need = 64u << 20;
        need += folders.size() * 4096ull;
        for (auto& f : files) {
            if (f.hlnk) continue;
            uint64_t n = f.data.logical;
            auto di = decmp.find(f.id);
            if ((f.ownerFlags & 0x20) && di != decmp.end() && di->second.size() >= 16) {
                n = 0;
                for (int i = 7; i >= 0; --i) n = (n << 8) | di->second[8 + i];
            }
            need += n > (1ull << 50) ? (1ull << 50) : (n + 4095) & ~4095ull;
        }
        struct statvfs vfs;
        if (::statvfs(outdir.c_str(), &vfs) == 0 && need > (uint64_t)vfs.f_bavail * vfs.f_frsize) {
            setErr(err, "not enough free space in " + outdir + ": need " + std::to_string(need >> 20) + " MB, " +
                        std::to_string(((uint64_t)vfs.f_bavail * vfs.f_frsize) >> 20) + " MB free");
            return false;
        }
    }
#endif
    struct DirFix { std::string path; mode_t mode; };
    std::vector<DirFix> dirfix;
#ifndef __APPLE__
    int widened = 0;   // entries whose host mode says more than the image's
#endif
    // Lines are written sorted by path, so the manifest does not depend on the host's sort or on extraction order.
    // (The paths stay where dl and items keep them: nothing is copied.)
    std::vector<std::pair<const std::string*, const Rec*>> lines;
    auto manifest = [&](const std::string& rel, const Rec& r) { lines.push_back({&rel, &r}); };
    // Each name once per folder: a second record could be written through the first (a link).
    std::set<std::pair<uint32_t, std::string_view>> used;

    // A record whose path cannot be made (no parent, a cycle, a bad name) means a damaged image: count it, do not drop it.
    auto lost = [&](const std::string& name) { st->errors++; setErr(err, "unusable entry in the image: " + name); };
    std::set<uint32_t> made{2};   // folder ids that exist on disk: nothing is written below any other

    // dirs (parents first: sort by path length is enough since a parent path is a prefix)
    std::vector<std::pair<std::string, const Rec*>> dl;
    for (auto& kv : folders) {
        if (kv.first == 2 || kv.first == privId) continue;
        if (kv.second.parent == 2 && kv.second.name.compare(0, 4, ".HFS") == 0) continue;
        std::string p;
        if (!pathOf(kv.first, &p) || p.empty()) { lost(kv.second.name); continue; }
        dl.push_back({p, &kv.second});
    }
    std::sort(dl.begin(), dl.end(), [](auto& a, auto& b) { return a.first.size() != b.first.size() ? a.first.size() < b.first.size() : a.first < b.first; });
    for (auto& d : dl) {
        std::string full = outdir + "/" + d.first;
        struct stat have;
        if (!made.count(d.second->parent)) { lost(d.first); continue; }
        if (!used.insert({d.second->parent, d.second->name}).second) { st->errors++; setErr(err, "duplicate path " + d.first); continue; }
        if (::mkdir(full.c_str(), 0755) != 0 && (errno != EEXIST || ::lstat(full.c_str(), &have) != 0 || !S_ISDIR(have.st_mode))) {
            st->errors++; setErr(err, "cannot create folder " + full); continue;
        }
        made.insert(d.second->id);
        dirfix.push_back({full, (mode_t)(d.second->mode & 07777)});
        manifest(d.first, *d.second);
        st->dirs++;
    }

    // files in physical order: sequential reads are cheap, and mandatory when the source is remote
    struct Item { const Rec* r; std::string rel; const Rec* src; };
    std::vector<Item> items;
    uint64_t totalBytes = 0;
    std::map<uint32_t, std::string> firstPath;   // inode -> first extracted path (for hard links)
    for (auto& f : files) {
        if (f.parent == privId) continue;
        if (f.parent == 2 && (f.name.compare(0, 8, ".journal") == 0 || f.name.compare(0, 4, ".HFS") == 0)) continue;
        std::string pp;
        if (!pathOf(f.parent, &pp) || !made.count(f.parent)) { lost(f.name); continue; }
        const Rec* src = &f;
        if (f.hlnk) {
            auto it = inodes.find(f.special);
            if (it == inodes.end()) { st->errors++; continue; }
            src = it->second;
        }
        items.push_back({&f, join(pp, f.name), src});
    }
    // Stable: ties (empty and compressed files, hard links) keep catalog order on every host.
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        uint32_t x = a.src->data.ext.empty() ? 0 : a.src->data.ext[0].start, y = b.src->data.ext.empty() ? 0 : b.src->data.ext[0].start;
        return x < y;
    });
    for (auto& it : items) totalBytes += (it.src->ownerFlags & 0x20) ? (uint64_t)it.src->rsrc.logical * 2 + 4096 : it.src->data.logical;

    std::vector<uint8_t> buf(1 << 20);
    uint64_t done = 0;
    bool cancelled = false;
    for (auto& it : items) {
        const Rec& f = *it.r;
        Rec s = *it.src;   // copy: extents get completed
        std::string full = outdir + "/" + it.rel;
        uint16_t fmt = f.mode & S_FMT;
        if (!plain_name(f.name) || !used.insert({f.parent, f.name}).second) { st->errors++; setErr(err, "bad or duplicate name: " + it.rel); continue; }
        if (f.hlnk) {
            auto fp = firstPath.find(f.special);
            if (fp != firstPath.end() && use_host_links()) {
                if (::link(fp->second.c_str(), full.c_str()) == 0) { st->hardlinks++; manifest(it.rel, f); continue; }
            }
        }
        if (!complete(s.data, s.id)) { setErr(err, "extents missing for " + it.rel); st->errors++; continue; }
        if (fmt == S_LNK) {
            if (s.data.logical > 4096) { st->errors++; setErr(err, "link target too long: " + it.rel); continue; }
            std::string tgt((size_t)s.data.logical, 0);
            if (!tgt.empty() && !v.read_fork(s.data, 0, &tgt[0], tgt.size())) { st->errors++; continue; }
            ::unlink(full.c_str());
            if (::symlink(tgt.c_str(), full.c_str()) != 0) { st->errors++; setErr(err, "cannot link " + full); continue; }
            st->symlinks++; manifest(it.rel, f);
            continue;
        }
        if (fmt != S_REG && fmt != 0) continue;   // devices, fifos, sockets: not needed
        int fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
        if (fd < 0) { int e = errno; st->errors++; setErr(err, "cannot create " + full + ": " + strerror(e)); continue; }
        uint64_t off = 0;
        bool good = true;
        if (s.ownerFlags & 0x20) {   // UF_COMPRESSED: data lives in com.apple.decmpfs (+ resource fork)
            auto di = decmp.find(s.id);
            std::string why = "no decmpfs attribute";
            uint64_t w = 0;
            if (di == decmp.end() || !complete(s.rsrc, s.id, 0xFF) || !decmpfs_write(v, s.rsrc, di->second, fd, &w, &why)) {
                good = false; if (!st->errors) setErr(err, it.rel + ": " + why); st->compressed_skipped++;
            } else { done += w; st->compressed++; if (cb && !cb(std::min(done, totalBytes), totalBytes)) { cancelled = true; good = false; setErr(err, "cancelled"); } }
            s.data.logical = 0;   // skip the plain-data loop
            if (good) st->bytes += w;
        }
        while (off < s.data.logical) {
            size_t take = (size_t)std::min<uint64_t>(buf.size(), s.data.logical - off);
            if (!v.read_fork(s.data, off, buf.data(), take)) { good = false; setErr(err, "read error in " + it.rel); break; }
            if (const int e = write_all(fd, buf.data(), take)) { good = false; if (!st->errors) setErr(err, "cannot write " + it.rel + ": " + strerror(e)); break; }
            off += take; done += take;
            if (cb && !cb(std::min(done, totalBytes), totalBytes)) { cancelled = true; good = false; setErr(err, "cancelled"); break; }
        }
#ifdef __APPLE__
        ::fchmod(fd, (mode_t)(f.mode & 07777));
#else
        ::fchmod(fd, host_mode_keeping(full, fd, (mode_t)(f.mode & 07777), false, &widened));
#endif
        ::close(fd);
        if (!good) { st->errors++; if (cancelled) break; continue; }
        st->files++; if (!(s.ownerFlags & 0x20)) st->bytes += s.data.logical;
        if (f.hlnk) firstPath[f.special] = full;
        manifest(it.rel, f);
    }
    if (!manifest_path.empty()) {
        std::sort(lines.begin(), lines.end(), [](auto& a, auto& b) { return *a.first < *b.first; });
        int fd = ::open(manifest_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0666);
        FILE* man = fd < 0 ? nullptr : fdopen(fd, "w");
        bool wrote = man != nullptr;
        for (auto& l : lines)
            if (wrote) wrote = fprintf(man, "%s\t%o\t%u\t%u\n", l.first->c_str(), l.second->mode, l.second->uid, l.second->gid) > 0;
        int why = wrote ? 0 : errno;   // a full disk shows at a write or only at the close
        if (man && fclose(man) != 0 && wrote) { why = errno; wrote = false; }
        // Not over an earlier error: on a full disk the files fail first and say which one did.
        if (!wrote) { if (!st->errors) setErr(err, "cannot write " + manifest_path + ": " + strerror(why)); st->errors++; }
    }
    // Exact modes, deepest first (e.g. 0555 on /dev and the dyld cache dir, like the real volume). Owner r-x is kept so
    // the tree can still be walked and removed (package.mm remove_tree adds write back). Off Apple: rwx, above.
#ifdef __APPLE__
    for (auto it = dirfix.rbegin(); it != dirfix.rend(); ++it) ::chmod(it->path.c_str(), it->mode | 0500);
#else
    for (auto it = dirfix.rbegin(); it != dirfix.rend(); ++it)
        ::chmod(it->path.c_str(), host_mode_keeping(it->path, -1, it->mode, true, &widened));
    if (widened && plat::xattr_set({outdir.c_str()}, kern::kWidenedXattr, "1", 1) != 0) {
        st->errors++;
        setErr(err, "cannot mark " + outdir);
    }
#endif
    (void)used_blocks;
    if (cancelled) return false;
    if (st->errors) { if (err && err->empty()) *err = "some files failed"; return false; }
    return true;
}

} // namespace ipsw
