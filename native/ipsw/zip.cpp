// File BlockDev + minimal zip reader (stored/deflate, zip64).
#include "ipsw.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

namespace ipsw {

namespace {
struct FileDev : BlockDev {
    int fd = -1;
    uint64_t sz = 0;
    ~FileDev() override { if (fd >= 0) ::close(fd); }
    uint64_t size() const override { return sz; }
    bool read(uint64_t off, void* buf, size_t len) override {
        uint8_t* p = (uint8_t*)buf;
        while (len) {
            ssize_t n = ::pread(fd, p, len, (off_t)off);
            if (n <= 0) return false;
            p += n; off += n; len -= (size_t)n;
        }
        return true;
    }
};
uint16_t u16(const uint8_t* p) { return p[0] | (p[1] << 8); }
uint32_t u32(const uint8_t* p) { return u16(p) | ((uint32_t)u16(p + 2) << 16); }
uint64_t u64(const uint8_t* p) { return u32(p) | ((uint64_t)u32(p + 4) << 32); }
void setErr(std::string* e, const std::string& m) { if (e) *e = m; }
}

DevPtr open_file(const std::string& path, std::string* err) {
    auto d = std::make_shared<FileDev>();
    // fd://N is not reopened by name: a document provider's descriptor has none this process may open.
    d->fd = path.compare(0, 5, "fd://") == 0 ? ::fcntl(atoi(path.c_str() + 5), F_DUPFD_CLOEXEC, 3)
                                             : ::open(path.c_str(), O_RDONLY);
    if (d->fd < 0) { setErr(err, "cannot open " + path); return nullptr; }
    off_t e = ::lseek(d->fd, 0, SEEK_END);
    d->sz = e < 0 ? 0 : (uint64_t)e;
    return d;
}

bool Zip::open(const std::string& path, std::string* err) {
    path_ = path;
    DevPtr d = open_file(path, err);
    return d && open(d, err);
}

bool Zip::open(DevPtr dev, std::string* err) {
    dev_ = dev;
    uint64_t sz = dev_->size();
    if (sz < 22) { setErr(err, "not a zip"); return false; }
    size_t tail = (size_t)std::min<uint64_t>(sz, 70000);
    std::vector<uint8_t> t(tail);
    if (!dev_->read(sz - tail, t.data(), tail)) { setErr(err, "read error"); return false; }
    int64_t eocd = -1;
    for (int64_t i = (int64_t)tail - 22; i >= 0; --i)
        if (u32(&t[i]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) { setErr(err, "no zip end record"); return false; }
    uint64_t count = u16(&t[eocd + 10]), cdsize = u32(&t[eocd + 12]), cdoff = u32(&t[eocd + 16]);
    if (count == 0xFFFF || cdsize == 0xFFFFFFFF || cdoff == 0xFFFFFFFF) {
        if (eocd >= 20 && u32(&t[eocd - 20]) == 0x07064b50) {
            uint64_t o64 = u64(&t[eocd - 20 + 8]);
            uint8_t z[56];
            if (!dev_->read(o64, z, 56) || u32(z) != 0x06064b50) { setErr(err, "bad zip64 record"); return false; }
            count = u64(z + 32); cdsize = u64(z + 40); cdoff = u64(z + 48);
        }
    }
    if (cdsize > sz || cdsize > (64u << 20)) { setErr(err, "bad zip end record"); return false; }   // an IPSW's: some KB
    std::vector<uint8_t> cd(cdsize);
    if (!dev_->read(cdoff, cd.data(), cdsize)) { setErr(err, "cannot read central directory"); return false; }
    size_t p = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (p + 46 > cd.size() || u32(&cd[p]) != 0x02014b50) { setErr(err, "bad central directory"); return false; }
        ZipEntry e;
        e.method = u16(&cd[p + 10]);
        e.crc = u32(&cd[p + 16]);
        e.csize = u32(&cd[p + 20]); e.usize = u32(&cd[p + 24]);
        size_t nl = u16(&cd[p + 28]), xl = u16(&cd[p + 30]), cl = u16(&cd[p + 32]);
        e.local_off = u32(&cd[p + 42]);
        if (p + 46 + nl + xl + cl > cd.size()) { setErr(err, "bad central directory"); return false; }
        e.name.assign((const char*)&cd[p + 46], nl);
        const uint8_t* x = &cd[p + 46 + nl];
        for (size_t q = 0; q + 4 <= xl;) {
            uint16_t id = u16(x + q), l = u16(x + q + 2);
            if (q + 4 + l > xl) break;
            if (id == 1) {
                size_t r = q + 4;
                if (e.usize == 0xFFFFFFFF && r + 8 <= q + 4 + l) { e.usize = u64(x + r); r += 8; }
                if (e.csize == 0xFFFFFFFF && r + 8 <= q + 4 + l) { e.csize = u64(x + r); r += 8; }
                if (e.local_off == 0xFFFFFFFF && r + 8 <= q + 4 + l) { e.local_off = u64(x + r); r += 8; }
            }
            q += 4 + l;
        }
        ents_.push_back(std::move(e));
        p += 46 + nl + xl + cl;
    }
    return true;
}

const ZipEntry* Zip::find(const std::string& name) const {
    for (auto& e : ents_) if (e.name == name) return &e;
    return nullptr;
}

bool Zip::data_off(const ZipEntry& e, uint64_t* off, std::string* err) {
    uint8_t h[30];
    if (!dev_->read(e.local_off, h, 30) || u32(h) != 0x04034b50) { setErr(err, "bad local header: " + e.name); return false; }
    *off = e.local_off + 30 + u16(h + 26) + u16(h + 28);
    return true;
}

bool Zip::extract(const ZipEntry& e, const std::string& dest, const std::function<bool(uint64_t, uint64_t)>& cb, std::string* err) {
    uint64_t off;
    if (!data_off(e, &off, err)) return false;
    if (e.method != 0 && e.method != 8) { setErr(err, "unsupported zip method"); return false; }
    FILE* f = fopen(dest.c_str(), "wb");
    if (!f) { setErr(err, "cannot create " + dest); return false; }
    const size_t CH = 1 << 20;
    std::vector<uint8_t> in(CH), out(CH);
    z_stream zs; memset(&zs, 0, sizeof zs);
    if (e.method == 8) inflateInit2(&zs, -15);
    uint64_t rd = 0, wr = 0;
    bool ok = true;
#ifndef __APPLE__   // a damaged IPSW is refused here rather than built into an iOS that fails later
    uLong crc = crc32(0, nullptr, 0);
#endif
    int zr = Z_OK;
    while (rd < e.csize && ok) {
        size_t n = (size_t)std::min<uint64_t>(CH, e.csize - rd);
        if (!dev_->read(off + rd, in.data(), n)) { setErr(err, "read error in " + e.name); ok = false; break; }
        rd += n;
        if (e.method == 0) {
            if (fwrite(in.data(), 1, n, f) != n) { setErr(err, "write error (disk full?)"); ok = false; }
            wr += n;
#ifndef __APPLE__
            crc = crc32(crc, in.data(), (uInt)n);
#endif
        } else {
            zs.next_in = in.data(); zs.avail_in = (uInt)n;
            do {
                zs.next_out = out.data(); zs.avail_out = (uInt)CH;
                zr = inflate(&zs, Z_NO_FLUSH);
                if (zr != Z_OK && zr != Z_STREAM_END) { setErr(err, "inflate failed"); ok = false; break; }
                size_t have = CH - zs.avail_out;
                if (have && fwrite(out.data(), 1, have, f) != have) { setErr(err, "write error (disk full?)"); ok = false; break; }
                wr += have;
#ifndef __APPLE__
                crc = crc32(crc, out.data(), (uInt)have);
#endif
            } while (zs.avail_in && zr != Z_STREAM_END);
        }
        if (ok && wr > e.usize) { setErr(err, "size mismatch extracting " + e.name); ok = false; }   // never fill the disk
        if (ok && cb && !cb(wr, e.usize)) { setErr(err, "cancelled"); ok = false; }
    }
    if (e.method == 8) inflateEnd(&zs);
    if (fclose(f) != 0 && ok) { setErr(err, "write error (disk full?)"); ok = false; }
    if (ok && wr != e.usize) { setErr(err, "size mismatch extracting " + e.name); ok = false; }
#ifndef __APPLE__
    if (ok && (uint32_t)crc != e.crc) { setErr(err, "checksum mismatch extracting " + e.name); ok = false; }
#endif
    if (!ok) ::unlink(dest.c_str());
    return ok;
}

bool Zip::read_all(const ZipEntry& e, std::vector<uint8_t>* out, std::string* err) {
    uint64_t off;
    if (!data_off(e, &off, err)) return false;
    if (e.csize > dev_->size() || e.usize > (1u << 28)) { setErr(err, "bad size: " + e.name); return false; }   // whole entries in memory: small ones only
#ifndef __APPLE__   // deflate expands about 1032 times at most: a larger claim has no data behind it
    if (e.usize / 1100 > e.csize + 1) { setErr(err, "bad size: " + e.name); return false; }
#endif
    std::vector<uint8_t> in(e.csize);
    if (!dev_->read(off, in.data(), in.size())) { setErr(err, "read error"); return false; }
    auto whole = [&] {
#ifndef __APPLE__
        if ((uint32_t)crc32(crc32(0, nullptr, 0), out->data(), (uInt)out->size()) != e.crc) {
            setErr(err, "checksum mismatch: " + e.name);
            return false;
        }
#endif
        return true;
    };
    if (e.method == 0) { *out = std::move(in); return whole(); }
    if (e.method != 8) { setErr(err, "unsupported zip method"); return false; }
    out->assign(e.usize, 0);
    z_stream zs; memset(&zs, 0, sizeof zs);
    inflateInit2(&zs, -15);
    zs.next_in = in.data(); zs.avail_in = (uInt)in.size();
    zs.next_out = out->data(); zs.avail_out = (uInt)out->size();
    int r = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    if (r != Z_STREAM_END) { setErr(err, "inflate failed"); return false; }
    return whole();
}

} // namespace ipsw
