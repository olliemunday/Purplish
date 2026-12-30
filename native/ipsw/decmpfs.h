// decmpfs (HFS+ and APFS transparent compression) -> file descriptor.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <zlib.h>

#include "hosttree.h"

namespace ipsw {

// Before the resource fork is read: may a file with this attribute have one of `size` bytes? A damaged image must not
// ask for gigabytes: no more than the file's own bytes compress to.
inline bool decmpfs_fork_ok(uint64_t size, const std::vector<uint8_t>& hdr, std::string* why) {
    if (hdr.size() < 16 || hdr[4] != 4) return true;   // decmpfs_write says what is wrong
    uint64_t usize = 0; for (int i = 7; i >= 0; --i) usize = (usize << 8) | hdr[8 + i];
    if (size > (1u << 29)) { *why = "decmpfs resource fork too large"; return false; }
    if (usize && size > usize + usize / 8 + 65536) { *why = "bad decmpfs resource fork size"; return false; }
    return true;
}

// type 3 = zlib inline, 4 = zlib in the resource fork (64 KiB blocks). `hdr` is the com.apple.decmpfs attribute,
// `rf` the whole resource fork (type 4 only). Returns false if unsupported.
inline bool decmpfs_write(const std::vector<uint8_t>& rf, const std::vector<uint8_t>& hdr, int fd, uint64_t* written, std::string* why) {
    if (hdr.size() < 16 || hdr[0] != 'f' || hdr[1] != 'p' || hdr[2] != 'm' || hdr[3] != 'c') { *why = "bad decmpfs header"; return false; }
    uint32_t type = hdr[4] | (hdr[5] << 8) | (hdr[6] << 16) | ((uint32_t)hdr[7] << 24);
    uint64_t usize = 0; for (int i = 7; i >= 0; --i) usize = (usize << 8) | hdr[8 + i];
    const uint64_t start = *written;
    auto out = [&](const uint8_t* p, size_t n) {
        if (n > usize - (*written - start)) { *why = "decmpfs data longer than the file"; return false; }
        if (const int e = write_all(fd, p, n)) { *why = std::string("write: ") + strerror(e); return false; }
        *written += n;
        return true;
    };
    auto whole = [&] { if (*written - start == usize) return true; *why = "decmpfs data shorter than the file"; return false; };
    std::vector<uint8_t> tmp;
    auto block = [&](const uint8_t* p, size_t n, size_t want) {
        if (n && p[0] == 0xFF) return out(p + 1, n - 1);
        tmp.resize(want);
        uLongf dl = (uLongf)want;
        if (uncompress(tmp.data(), &dl, p, (uLong)n) != Z_OK) { *why = "decmpfs zlib error"; return false; }
        return out(tmp.data(), dl);
    };
    if (type == 3) {
        if (usize == 0) return true;
        if (usize > (1u << 26)) { *why = "decmpfs size too large"; return false; }
        return block(hdr.data() + 16, hdr.size() - 16, (size_t)usize) && whole();
    }
    if (type == 4) {
        if (usize == 0) return true;
        if (rf.size() < 0x108) { *why = "decmpfs resource fork read"; return false; }
        auto le32 = [&](size_t o) { return (uint32_t)rf[o] | (rf[o + 1] << 8) | (rf[o + 2] << 16) | ((uint32_t)rf[o + 3] << 24); };
        uint32_t base = ((uint32_t)rf[0] << 24) | (rf[1] << 16) | (rf[2] << 8) | rf[3];   // data_offset (0x100)
        if ((uint64_t)base + 8 > rf.size()) { *why = "bad decmpfs block table"; return false; }
        uint32_t nblk = le32(base + 4);
        if (base + 8 + (uint64_t)nblk * 8 > rf.size()) { *why = "bad decmpfs block table"; return false; }
        for (uint32_t i = 0; i < nblk; ++i) {
            uint32_t off = le32(base + 8 + i * 8), len = le32(base + 12 + i * 8);
            uint64_t o = (uint64_t)base + 4 + off;
            if (o + len > rf.size()) { *why = "bad decmpfs block"; return false; }
            if (!block(&rf[o], len, (size_t)std::min<uint64_t>(65536, usize - (uint64_t)i * 65536))) return false;
        }
        return whole();
    }
    *why = "unsupported decmpfs type " + std::to_string(type);
    return false;
}

} // namespace ipsw
