// APFS reader (iOS 10.3+ OS images): extracts the first volume of a container, like hfsplus.cpp does for HFS+.
// Read-only, unencrypted volumes, no snapshots. Both B-trees (object map, filesystem) are walked whole, once.
#include "ipsw.h"
#include "decmpfs.h"
#include "hosttree.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <set>
#include <sys/stat.h>

namespace ipsw {
namespace {

uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t* p) { return (uint32_t)le16(p) | ((uint32_t)le16(p + 2) << 16); }
uint64_t le64(const uint8_t* p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }

struct Extent { uint64_t logical, len, block; };
struct Inode { uint64_t private_id = 0, size = 0; uint32_t bsd_flags = 0, uid = 0, gid = 0; uint16_t mode = 0; };
struct Xattr { uint16_t flags = 0; std::vector<uint8_t> data; };
struct Child { std::string name; uint64_t id; };

struct Apfs {
    BlockDev* dev;
    uint64_t base = 0;
    uint32_t bs = 0;
    std::string err;

    bool block(uint64_t n, std::vector<uint8_t>& out) {
        out.resize(bs);
        if (dev->read(base + n * bs, out.data(), bs)) return true;
        err = "APFS block read";
        return false;
    }

    // Calls rec(key, klen, val, vlen) for every leaf record under the node at physical block `n`. Child pointers are
    // physical blocks, or (omap != null) virtual object ids looked up in it.
    template <class F>
    bool walk(uint64_t n, const std::map<uint64_t, std::pair<uint64_t, uint64_t>>* omap, F&& rec, int depth = 0) {
        std::vector<uint8_t> b;
        if (depth > 16) { err = "APFS tree too deep"; return false; }
        if (!block(n, b)) return false;
        const uint16_t flags = le16(&b[32]);
        const uint32_t nkeys = le32(&b[36]);
        const size_t toc = 56 + le16(&b[40]), keys = toc + le16(&b[42]), vend = bs - ((flags & 1) ? 40 : 0);
        const bool fixed = flags & 4, leaf = flags & 2;
        const size_t esz = fixed ? 4 : 8;
        if (toc + (uint64_t)nkeys * esz > bs) { err = "bad APFS node"; return false; }
        for (uint32_t i = 0; i < nkeys; ++i) {
            const uint8_t* e = &b[toc + i * esz];
            size_t ko = keys + le16(e), kl, vo, vl;
            if (fixed) { kl = 16; vo = le16(e + 2); vl = leaf ? 16 : 8; }   // only the object map has fixed records
            else { kl = le16(e + 2); vo = le16(e + 4); vl = le16(e + 6); }
            if (ko + kl > bs || vo > vend || vend - vo + vl > vend) { err = "bad APFS record"; return false; }
            const uint8_t* v = &b[vend - vo];
            if (leaf) { rec(&b[ko], kl, v, vl); continue; }
            uint64_t child = le64(v);
            if (omap) {
                auto it = omap->find(child);
                if (it == omap->end()) { err = "APFS object missing from the map"; return false; }
                child = it->second.second;
            }
            if (!walk(child, omap, rec, depth + 1)) return false;
        }
        return true;
    }

    // Object map at physical block `n`: oid -> (xid, block), newest version not after `xid`.
    bool load_omap(uint64_t n, uint64_t xid, std::map<uint64_t, std::pair<uint64_t, uint64_t>>& out) {
        std::vector<uint8_t> b;
        if (!block(n, b)) return false;
        return walk(le64(&b[48]), nullptr, [&](const uint8_t* k, size_t, const uint8_t* v, size_t) {
            const uint64_t oid = le64(k), x = le64(k + 8);
            if (x > xid || (le32(v) & 1)) return;   // newer, or deleted
            auto& e = out[oid];
            if (x >= e.first) e = {x, le64(v + 8)};
        });
    }
};

bool read_stream(Apfs& a, const std::vector<Extent>& ext, uint64_t off, uint8_t* out, size_t len) {
    std::memset(out, 0, len);   // holes
    for (auto& e : ext) {
        const uint64_t from = std::max(off, e.logical), to = std::min(off + len, e.logical + e.len);
        if (from >= to || !e.block) continue;
        if (!a.dev->read(a.base + e.block * a.bs + (from - e.logical), out + (from - off), (size_t)(to - from))) return false;
    }
    return true;
}

} // namespace

bool apfs_probe(BlockDev& dev, uint64_t base) {
    uint8_t h[4];
    return dev.read(base + 32, h, 4) && std::memcmp(h, "NXSB", 4) == 0;
}

bool apfs_extract(DevPtr dev, uint64_t base, const std::string& outdir, const std::string& manifest_path,
                  ExtractStats* st, const std::function<bool(uint64_t, uint64_t)>& cb, std::string* perr) {
    Apfs a;
    a.dev = dev.get();
    a.base = base;
    auto fail = [&](const std::string& m) { if (perr) *perr = m; return false; };

    // Container superblock: block 0 gives the checkpoint area; the newest copy there is the current one.
    uint8_t first[4096];
    if (!dev->read(base, first, sizeof first) || std::memcmp(first + 32, "NXSB", 4)) return fail("no APFS container");
    a.bs = le32(first + 36);
    if (a.bs < 4096 || a.bs > 65536 || (a.bs & (a.bs - 1))) return fail("bad APFS block size");
    std::vector<uint8_t> nx, b;
    if (!a.block(0, nx)) return fail(a.err);
    const uint32_t ndesc = le32(&nx[104]) & 0x7fffffff;
    const uint64_t desc = le64(&nx[112]);
    for (uint32_t i = 0; i < ndesc; ++i) {
        if (!a.block(desc + i, b)) return fail(a.err);
        if (!std::memcmp(&b[32], "NXSB", 4) && le64(&b[16]) > le64(&nx[16])) nx = b;
    }
    const uint64_t xid = le64(&nx[16]);

    std::map<uint64_t, std::pair<uint64_t, uint64_t>> comap, vomap;
    if (!a.load_omap(le64(&nx[160]), xid, comap)) return fail(a.err);
    auto vol = comap.find(le64(&nx[184]));
    if (vol == comap.end()) return fail("no APFS volume");
    std::vector<uint8_t> sb;
    if (!a.block(vol->second.second, sb) || std::memcmp(&sb[32], "APSB", 4)) return fail("bad APFS volume superblock");
    if (!(le64(&sb[264]) & 1)) return fail("the APFS volume is encrypted");
    const bool hashed = le64(&sb[56]) & (1 | 8);   // case or normalization insensitive: hashed directory keys
    if (!a.load_omap(le64(&sb[128]), xid, vomap)) return fail(a.err);
    auto root = vomap.find(le64(&sb[136]));
    if (root == vomap.end()) return fail("no APFS filesystem tree");

    std::map<uint64_t, Inode> inodes;
    std::map<uint64_t, std::vector<Child>> children;
    std::map<uint64_t, std::vector<Extent>> extents;
    std::map<uint64_t, std::map<std::string, Xattr>> xattrs;
    const bool walked = a.walk(root->second.second, &vomap, [&](const uint8_t* k, size_t kl, const uint8_t* v, size_t vl) {
        const uint64_t hdr = le64(k), id = hdr & 0x0fffffffffffffffull;
        switch (hdr >> 60) {
            case 3: {   // inode
                if (vl < 92) return;
                Inode& n = inodes[id];
                n.private_id = le64(v + 8);
                n.bsd_flags = le32(v + 68);
                n.uid = le32(v + 72);
                n.gid = le32(v + 76);
                n.mode = le16(v + 80);
                if (vl >= 96) {   // extended fields: descriptors, then each value padded to 8
                    const uint16_t num = le16(v + 92);
                    size_t data = 96 + num * 4u;
                    for (uint16_t i = 0; i < num && 96 + i * 4u + 4 <= vl; ++i) {
                        const uint8_t type = v[96 + i * 4];
                        const uint16_t size = le16(v + 98 + i * 4);
                        if (type == 8 && data + 8 <= vl) n.size = le64(v + data);   // dstream
                        data += (size + 7u) & ~7u;
                    }
                }
                break;
            }
            case 4: {   // extended attribute
                const uint16_t nl = le16(k + 8);
                if (10u + nl > kl || vl < 4 || !nl) return;
                Xattr& x = xattrs[id][std::string((const char*)k + 10, strnlen((const char*)k + 10, nl))];
                x.flags = le16(v);
                x.data.assign(v + 4, v + 4 + std::min<size_t>(le16(v + 2), vl - 4));
                break;
            }
            case 8:   // file extent
                if (kl >= 16 && vl >= 16)
                    extents[id].push_back({le64(k + 8), le64(v) & 0x00ffffffffffffffull, le64(v + 8)});
                break;
            case 9: {   // directory entry
                const size_t at = hashed ? 12 : 10;
                const size_t nl = hashed ? (le32(k + 8) & 0x3ff) : le16(k + 8);
                if (at + nl > kl || vl < 8) return;
                children[id].push_back({std::string((const char*)k + at, strnlen((const char*)k + at, nl)), le64(v)});
                break;
            }
        }
    });
    if (!walked) return fail(a.err);

    ::mkdir(outdir.c_str(), 0755);
    FILE* man = manifest_path.empty() ? nullptr : fopen(manifest_path.c_str(), "w");
    auto manifest = [&](const std::string& rel, const Inode& n) {
        if (man) fprintf(man, "%s\t%o\t%u\t%u\n", rel.c_str(), n.mode, n.uid, n.gid);
    };

    // Directories first (parents before children), then files in physical order.
    struct Item { std::string rel; uint64_t id; uint64_t at; };
    std::vector<Item> items;
    std::vector<std::pair<std::string, mode_t>> dirfix;
#ifndef __APPLE__
    int widened = 0;   // entries whose guest mode is in an attribute (hosttree.h)
#endif
    std::vector<std::pair<std::string, uint64_t>> todo{{"", 2}};
    std::set<uint64_t> seen;
    uint64_t total = 0;
    while (!todo.empty()) {
        const auto [rel, dir] = todo.back();
        todo.pop_back();
        for (const Child& c : children[dir]) {
            if (c.name.empty() || c.name == "." || c.name == ".." || c.name.find('/') != std::string::npos) { st->errors++; continue; }
            if (rel.empty() && (c.name == ".fseventsd" || c.name == ".Trashes" || c.name == ".file" || c.name == ".mb")) continue;
            const std::string path = rel.empty() ? c.name : rel + "/" + c.name;
            auto it = inodes.find(c.id);
            if (it == inodes.end()) { st->errors++; continue; }
            const Inode& n = it->second;
            if ((n.mode & S_IFMT) == S_IFDIR) {
                if (!seen.insert(c.id).second) continue;
                const std::string full = outdir + "/" + path;
                if (::mkdir(full.c_str(), 0755) != 0 && errno != EEXIST) { st->errors++; continue; }
                dirfix.push_back({full, (mode_t)(n.mode & 07777)});
                manifest(path, n);
                st->dirs++;
                todo.push_back({path, c.id});
                continue;
            }
            auto ex = extents.find(n.private_id);
            items.push_back({path, c.id, ex == extents.end() || ex->second.empty() ? 0 : ex->second[0].block});
            total += n.size;
        }
    }
    std::sort(items.begin(), items.end(), [](const Item& x, const Item& y) { return x.at != y.at ? x.at < y.at : x.rel < y.rel; });

    std::vector<uint8_t> buf(1 << 20);
    std::map<uint64_t, std::string> linked;   // inode -> first extracted path (hard links)
    uint64_t done = 0;
    bool cancelled = false;
    for (const Item& it : items) {
        const Inode& n = inodes[it.id];
        const std::string full = outdir + "/" + it.rel;
        auto bad = [&](const std::string& m) { st->errors++; if (perr && perr->empty()) *perr = it.rel + ": " + m; };
        auto attr = [&](const char* name, std::vector<uint8_t>* out) {   // embedded, or a stream of its own
            auto f = xattrs.find(it.id);
            if (f == xattrs.end()) return false;
            auto x = f->second.find(name);
            if (x == f->second.end()) return false;
            if (!(x->second.flags & 1)) { *out = x->second.data; return true; }
            if (x->second.data.size() < 16) return false;
            const uint64_t obj = le64(x->second.data.data()), size = le64(x->second.data.data() + 8);
            if (size > (1ull << 31)) return false;
            out->resize((size_t)size);
            return read_stream(a, extents[obj], 0, out->data(), out->size());
        };
        if ((n.mode & S_IFMT) == S_IFLNK) {
            std::vector<uint8_t> t;
            if (!attr("com.apple.fs.symlink", &t)) { bad("no symlink target"); continue; }
            const std::string target((const char*)t.data(), strnlen((const char*)t.data(), t.size()));
            ::unlink(full.c_str());
            if (::symlink(target.c_str(), full.c_str()) != 0) { bad("symlink"); continue; }
            st->symlinks++;
            manifest(it.rel, n);
            continue;
        }
        if ((n.mode & S_IFMT) != S_IFREG) continue;   // devices, fifos, sockets: not needed
        auto first_path = linked.find(it.id);
        if (first_path != linked.end() && use_host_links() && ::link(first_path->second.c_str(), full.c_str()) == 0) {
            st->hardlinks++;
            manifest(it.rel, n);
            continue;
        }
        const int fd = ::open(full.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) { bad("cannot create"); continue; }
        bool good = true;
        uint64_t wrote = 0;
        if (n.bsd_flags & 0x20) {   // UF_COMPRESSED
            std::vector<uint8_t> hdr, rsrc;
            std::string why = "no decmpfs attribute";
            const bool have = attr("com.apple.decmpfs", &hdr);
            attr("com.apple.ResourceFork", &rsrc);
            if (!have || !decmpfs_write(rsrc, hdr, fd, &wrote, &why)) { good = false; st->compressed_skipped++; bad(why); }
            else st->compressed++;
        } else {
            const std::vector<Extent>& ext = extents[n.private_id];
            while (good && wrote < n.size) {
                const size_t take = (size_t)std::min<uint64_t>(buf.size(), n.size - wrote);
                if (!read_stream(a, ext, wrote, buf.data(), take)) { good = false; bad("read error"); }
                else if (const int e = write_all(fd, buf.data(), take)) { good = false; bad(std::string("write: ") + strerror(e)); }
                else {
                    wrote += take;
                    if (cb && !cb(std::min(done + wrote, total), total)) { cancelled = true; good = false; }
                }
            }
        }
        done += wrote;
#ifdef __APPLE__
        ::fchmod(fd, (mode_t)((n.mode & 07777) | 0400));   // root-only files must stay readable to us
#else
        ::fchmod(fd, host_mode_keeping(full, fd, (mode_t)(n.mode & 07777), false, &widened));
#endif
        ::close(fd);
        if (cancelled || (cb && !cb(std::min(done, total), total))) { cancelled = true; break; }
        if (!good) continue;
        st->files++;
        st->bytes += wrote;
        linked[it.id] = full;
        manifest(it.rel, n);
    }
    if (man) fclose(man);
#ifdef __APPLE__
    for (auto it = dirfix.rbegin(); it != dirfix.rend(); ++it) ::chmod(it->first.c_str(), it->second | 0500);
#else   // as hfsplus.cpp
    for (auto it = dirfix.rbegin(); it != dirfix.rend(); ++it)
        ::chmod(it->first.c_str(), host_mode_keeping(it->first, -1, it->second, true, &widened));
    if (widened && plat::xattr_set({outdir.c_str()}, kern::kWidenedXattr, "1", 1) != 0) { st->errors++; if (perr && perr->empty()) *perr = "cannot mark " + outdir; }
#endif
    if (cancelled) return fail("cancelled");
    if (st->errors) { if (perr && perr->empty()) *perr = "some files failed"; return false; }
    return true;
}

} // namespace ipsw
