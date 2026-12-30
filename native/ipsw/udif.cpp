// UDIF (.dmg) reader: koly trailer + blkx/mish chunk tables, random access with a small chunk cache.
#include "ipsw.h"
#include <algorithm>
#include <bzlib.h>
#include <cstring>
#include <list>
#include <zlib.h>

namespace ipsw {

namespace {
uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }
void setErr(std::string* e, const std::string& m) { if (e) *e = m; }

bool b64(const std::string& s, std::vector<uint8_t>* out) {
    int v[256]; for (int i = 0; i < 256; ++i) v[i] = -1;
    const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 64; ++i) v[(uint8_t)a[i]] = i;
    uint32_t acc = 0; int bits = 0;
    for (unsigned char c : s) {
        if (c == '=') break;
        if (v[c] < 0) continue;   // whitespace
        acc = (acc << 6) | v[c]; bits += 6;
        if (bits >= 8) { bits -= 8; out->push_back((uint8_t)(acc >> bits)); }
    }
    return true;
}

struct Chunk { uint64_t out, len; uint32_t type; uint64_t coff, clen; };

struct UdifDev : BlockDev {
    DevPtr src;
    std::vector<Chunk> chunks;     // sorted by out
    uint64_t total = 0;
    struct Cached { size_t idx; std::vector<uint8_t> data; };
    std::list<Cached> cache;
    std::string lasterr;

    uint64_t size() const override { return total; }

    const std::vector<uint8_t>* load(size_t idx) {
        for (auto it = cache.begin(); it != cache.end(); ++it)
            if (it->idx == idx) { cache.splice(cache.begin(), cache, it); return &cache.front().data; }
        const Chunk& c = chunks[idx];   // zlib or bzip2; hdiutil writes these in MiB pieces
        if (c.len > (64u << 20) || c.clen > (64u << 20)) { lasterr = "dmg chunk too large"; return nullptr; }
        std::vector<uint8_t> d((size_t)c.len, 0);
        if (c.type == 0x80000005 || c.type == 0x80000006) {
            std::vector<uint8_t> in((size_t)c.clen);
            if (!src->read(c.coff, in.data(), in.size())) { lasterr = "dmg chunk read"; return nullptr; }
            if (c.type == 0x80000005) {
                uLongf n = (uLongf)d.size();
                if (uncompress(d.data(), &n, in.data(), (uLong)in.size()) != Z_OK || n != d.size()) { lasterr = "dmg zlib chunk"; return nullptr; }
            } else {
                unsigned n = (unsigned)d.size();
                if (BZ2_bzBuffToBuffDecompress((char*)d.data(), &n, (char*)in.data(), (unsigned)in.size(), 0, 0) != BZ_OK || n != d.size()) { lasterr = "dmg bzip2 chunk"; return nullptr; }
            }
        } else {
            lasterr = "unsupported dmg chunk type"; return nullptr;
        }
        cache.push_front({idx, std::move(d)});
        if (cache.size() > 16) cache.pop_back();
        return &cache.front().data;
    }

    bool read(uint64_t off, void* buf, size_t len) override {
        if (len > total || off > total - len) return false;
        uint8_t* p = (uint8_t*)buf;
        while (len) {
            size_t lo = 0, hi = chunks.size();
            while (lo + 1 < hi) { size_t m = (lo + hi) / 2; if (chunks[m].out <= off) lo = m; else hi = m; }
            const Chunk& c = chunks[lo];
            if (off < c.out || off >= c.out + c.len) return false;   // hole
            size_t in = (size_t)(off - c.out), take = (size_t)std::min<uint64_t>(len, c.len - in);
            if (c.type == 0 || c.type == 2) memset(p, 0, take);   // zero fill / ignore: free space, can be very large
            else if (c.type == 1) { if (!src->read(c.coff + in, p, take)) { lasterr = "dmg raw read"; return false; } }
            else {
                auto* d = load(lo);
                if (!d) return false;
                memcpy(p, d->data() + in, take);
            }
            p += take; off += take; len -= take;
        }
        return true;
    }
};
}

DevPtr open_udif(DevPtr src, std::vector<DmgPart>* parts, std::string* err) {
    uint64_t sz = src->size();
    uint8_t k[512];
    if (sz < 512 || !src->read(sz - 512, k, 512) || memcmp(k, "koly", 4) != 0) { setErr(err, "not a UDIF dmg (no koly)"); return nullptr; }
    uint64_t dataFork = be64(k + 24), xmlOff = be64(k + 216), xmlLen = be64(k + 224);
    if (xmlLen == 0 || xmlLen > (64u << 20) || xmlLen > sz || xmlOff > sz - xmlLen) { setErr(err, "dmg has no plist"); return nullptr; }
    std::string xml(xmlLen, 0);
    if (!src->read(xmlOff, &xml[0], xmlLen)) { setErr(err, "dmg plist read"); return nullptr; }
    size_t b = xml.find("<key>blkx</key>");
    size_t e = b == std::string::npos ? b : xml.find("</array>", b);
    if (b == std::string::npos || e == std::string::npos) { setErr(err, "dmg plist has no blkx"); return nullptr; }
    auto d = std::make_shared<UdifDev>();
    d->src = src;
    size_t p = b;
    while (true) {
        size_t ds = xml.find("<dict>", p);
        if (ds == std::string::npos || ds > e) break;
        size_t de = xml.find("</dict>", ds);
        if (de == std::string::npos) break;
        std::string blk = xml.substr(ds, de - ds);
        p = de + 7;
        size_t dk = blk.find("<key>Data</key>");
        if (dk == std::string::npos) continue;
        size_t a = blk.find("<data>", dk), z = blk.find("</data>", dk);
        if (a == std::string::npos || z == std::string::npos) continue;
        std::vector<uint8_t> mish;
        b64(blk.substr(a + 6, z - a - 6), &mish);
        if (mish.size() < 204 || memcmp(mish.data(), "mish", 4) != 0) continue;
        uint64_t first = be64(&mish[8]) * 512, cnt = be64(&mish[16]) * 512, dataOff = be64(&mish[24]);
        uint32_t n = be32(&mish[200]);
        if (mish.size() < 204 + (size_t)n * 40) { setErr(err, "truncated mish"); return nullptr; }
        DmgPart part; part.first_byte = first; part.bytes = cnt;
        size_t nk = blk.find("<key>Name</key>");
        if (nk != std::string::npos) {
            size_t s1 = blk.find("<string>", nk), s2 = blk.find("</string>", nk);
            if (s1 != std::string::npos && s2 != std::string::npos) part.name = blk.substr(s1 + 8, s2 - s1 - 8);
        }
        if (parts) parts->push_back(part);
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t* c = &mish[204 + (size_t)i * 40];
            uint32_t type = be32(c);
            if (type == 0xffffffff || type == 0x7ffffffe) continue;
            Chunk ch;
            ch.type = type;
            ch.out = first + be64(c + 8) * 512;
            ch.len = be64(c + 16) * 512;
            ch.coff = dataFork + dataOff + be64(c + 24);
            ch.clen = be64(c + 32);
            if (ch.len == 0) continue;
            d->chunks.push_back(ch);
            d->total = std::max(d->total, ch.out + ch.len);
        }
    }
    if (d->chunks.empty()) { setErr(err, "dmg has no chunks"); return nullptr; }
    std::sort(d->chunks.begin(), d->chunks.end(), [](const Chunk& a, const Chunk& b) { return a.out < b.out; });
    return d;
}

} // namespace ipsw
