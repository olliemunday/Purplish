#include <sys/stat.h>
#include "loader/macho.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "mem/guest_mem.h"
#include "kern/stats.h"
#ifdef IOS_USER_VFS_EXTERN
#include <cerrno>
#include "kern/hostio.h"
#include "kern/vfsops.h"
#endif
#include "profile/profile.h"

namespace loader {
namespace {

constexpr uint32_t MH_MAGIC = 0xfeedface;
constexpr uint32_t FAT_MAGIC_BE = 0xcafebabe;
constexpr uint32_t CPU_TYPE_ARM = 12;
constexpr uint32_t CPU_SUBTYPE_ARM_V7 = 9;
constexpr uint32_t LC_SEGMENT = 0x1;
constexpr uint32_t LC_THREAD = 0x4;       // iPhone OS 1.x dyld (xnu load_threadstate takes both)
constexpr uint32_t LC_UNIXTHREAD = 0x5;
constexpr uint32_t LC_LOAD_DYLINKER = 0xe;
constexpr uint32_t LC_MAIN = 0x80000028;
constexpr uint32_t MH_MAGIC_64 = 0xfeedfacf;
constexpr uint32_t CPU_TYPE_ARM64 = 0x0100000c;
constexpr uint32_t LC_SEGMENT_64 = 0x19;
constexpr uint32_t MH_PIE = 0x200000;
constexpr uint64_t kWin = 1ull << 32;   // 64-bit task window (kern/abi64.h)
constexpr uint64_t kDyldBase64 = 0x20000000;
uint64_t le64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

uint32_t be32(const uint8_t* p) { return (p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
uint32_t le32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

#ifdef IOS_USER_VFS_EXTERN
// Web: `path` is a guest path (kern::Vfs::resolve); files open through the vfs, handles go
// through hostio. These shadow the host calls below for the loader only.
int open(const char* p, int) {
    int h = kern::vfsops::open(p, "/", 0, 0, 0, nullptr);
    if (h < 0) { errno = -h; return -1; }
    return h;
}
using kern::hostio::close;
using kern::hostio::lseek;
using kern::hostio::pread;
#endif

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    off_t n = lseek(fd, 0, SEEK_END);
    out.resize((size_t)n);
    bool ok = pread(fd, out.data(), (size_t)n, 0) == n;
    if (stats::on && ok) stats::fd_read(fd, 0, n);
    close(fd);
    return ok;
}

// The Mach-O at `off` still has its FairPlay protection (LC_ENCRYPTION_INFO(_64) with a cryptid).
bool encrypted(const std::string& path, uint64_t off) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    uint8_t h[32] = {};
    std::vector<uint8_t> lc;
    bool ok = pread(fd, h, sizeof h, (off_t)off) == (ssize_t)sizeof h && (le32(h) == MH_MAGIC || le32(h) == MH_MAGIC_64);
    if (ok) {
        lc.resize(std::min<uint32_t>(le32(h + 20), 1u << 20));
        ok = pread(fd, lc.data(), lc.size(), (off_t)off + (le32(h) == MH_MAGIC_64 ? 32 : 28)) == (ssize_t)lc.size();
    }
    close(fd);
    for (size_t p = 0; ok && p + 8 <= lc.size();) {
        const uint32_t cmd = le32(&lc[p]), len = le32(&lc[p + 4]);
        if (len < 8 || len > lc.size() - p) break;
        if ((cmd == 0x21 || cmd == 0x2c) && len >= 20) return le32(&lc[p + 16]) != 0;
        p += len;
    }
    return false;
}

uint8_t vmprot(uint32_t p) { return (uint8_t)(p & 7); }

}  // namespace

static bool load_macho64(mem::GuestMem& m, const uint8_t* h, size_t size, Image& out, std::string& err, uint32_t slide);

bool has_arm64_slice(const std::string& path, bool* has_arm32) {
    if (has_arm32) *has_arm32 = false;
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    uint8_t hdr[8 + 20 * 16] = {};
    ssize_t n = pread(fd, hdr, sizeof hdr, 0);
    close(fd);
    if (n < 8) return false;
    if (be32(hdr) == FAT_MAGIC_BE) {
        bool a64 = false, a32 = false, a64_locked = false;
        uint32_t cnt = std::min<uint32_t>(be32(hdr + 4), 16);
        for (uint32_t i = 0; i < cnt && 8 + (i + 1) * 20 <= (uint32_t)n; i++) {
            uint32_t ct = be32(hdr + 8 + i * 20);
            const bool locked = encrypted(path, be32(hdr + 8 + i * 20 + 8));
            if (ct == CPU_TYPE_ARM64) a64 = true, a64_locked = locked;
            if (ct == CPU_TYPE_ARM && has_arm32) *has_arm32 = true;
            if (ct == CPU_TYPE_ARM && !locked) a32 = true;
        }
        // Some decrypted IPAs were decrypted on a 32-bit device, which leaves the arm64 slice as it was.
        return a64 && !(a64_locked && a32);
    }
    if (le32(hdr) == MH_MAGIC && le32(hdr + 4) == CPU_TYPE_ARM && has_arm32) *has_arm32 = true;
    return le32(hdr) == MH_MAGIC_64 && le32(hdr + 4) == CPU_TYPE_ARM64;
}

bool load_macho(mem::GuestMem& m, const std::string& path, Image& out, std::string& err, bool want64, uint32_t slide64, uint32_t slide32) {
    std::vector<uint8_t> f;
    if (!read_file(path, f) || f.size() < 28) { err = "cannot read " + path; return false; }
    size_t off = 0, size = f.size();
    if (want64 && be32(f.data()) == FAT_MAGIC_BE) {
        uint32_t n = be32(&f[4]);
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* a = &f[8 + i * 20];
            if (be32(a) == CPU_TYPE_ARM64) {
                off = be32(a + 8); size = be32(a + 12);
                if (off + size > f.size()) { err = "fat slice past EOF"; return false; }
                return load_macho64(m, &f[off], size, out, err, slide64);
            }
        }
        // no arm64 slice: fall through to the 32-bit one
    }
    if (want64 && le32(f.data()) == MH_MAGIC_64) return load_macho64(m, f.data(), f.size(), out, err, slide64);
    if (be32(f.data()) == FAT_MAGIC_BE) {
        uint32_t n = be32(&f[4]);
        // Slice: the device's subtype (armv7 / armv7s), else armv7, else the first ARM one.
        const uint32_t want = profile::dev().cpu_subtype;
        auto rank = [want](uint32_t sub) { return sub == want ? 2 : sub == CPU_SUBTYPE_ARM_V7 ? 1 : 0; };
        bool found = false;
        int best = 0;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* a = &f[8 + i * 20];
            int r = rank(be32(a + 4));
            if (be32(a) == CPU_TYPE_ARM && (!found || (r > 0 && r >= best))) {
                off = be32(a + 8); size = be32(a + 12); found = true; best = r;
            }
        }
        if (!found) { err = "no ARM slice in fat file"; return false; }
    }
    const uint8_t* h = &f[off];
    if (le32(h) != MH_MAGIC || le32(h + 4) != CPU_TYPE_ARM) { err = "not a 32-bit ARM Mach-O"; return false; }
    uint32_t ncmds = le32(h + 16);
    const uint8_t* lc = h + 28;
    uint32_t slide = 0;
    if (slide32 && le32(h + 12) == 7 /* MH_DYLINKER */) {
        const uint8_t* l2 = h + 28;
        for (uint32_t i = 0; i < ncmds; i++) {
            if (le32(l2) == LC_SEGMENT && !strncmp((const char*)l2 + 8, "__TEXT", 16)) { if (le32(l2 + 24) == 0) slide = slide32; break; }
            l2 += le32(l2 + 4);
        }
    }
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd = le32(lc), cmdsize = le32(lc + 4);
        if (cmd == LC_SEGMENT) {
            char name[17] = {};
            memcpy(name, lc + 8, 16);
            uint32_t vmaddr = le32(lc + 24) + slide, vmsize = le32(lc + 28);
            uint32_t fileoff = le32(lc + 32), filesize = le32(lc + 36);
            uint32_t initprot = le32(lc + 44);
            if (vmsize && initprot) {  // __PAGEZERO has prot 0: leave unmapped
                if (!m.map(vmaddr, vmsize, vmprot(initprot))) { err = "map failed"; return false; }
                if (filesize) {
                    if (fileoff + filesize > size) { err = "segment past EOF"; return false; }
                    m.write(vmaddr, h + fileoff, filesize);
                }
                if (fileoff == 0 && filesize) out.mach_header = vmaddr;
                out.end = std::max(out.end, vmaddr + vmsize);
                if ((initprot & 4) && !out.text_hi) { out.text_lo = vmaddr; out.text_hi = vmaddr + vmsize; }
            }
            if (!strcmp(name, "__DATA")) {   // section_32: sectname[16] segname[16] addr size ...
                uint32_t nsects = le32(lc + 48);
                for (uint32_t s = 0; s < nsects && 56 + (s + 1) * 68 <= cmdsize; s++) {
                    const uint8_t* sc = lc + 56 + s * 68;
                    if (!strncmp((const char*)sc, "__all_image_info", 16)) { out.all_image_info = le32(sc + 32) + slide; out.all_image_info_size = le32(sc + 36); }
                }
            }
        } else if (cmd == LC_UNIXTHREAD || cmd == LC_THREAD) {
            // flavor, count, then ARM_THREAD_STATE: r0-r12, sp, lr, pc, cpsr
            out.entry = le32(lc + 16 + 15 * 4) + slide;
        } else if (cmd == LC_MAIN) {
            uint64_t entryoff;
            memcpy(&entryoff, lc + 8, 8);
            out.entry = (uint32_t)entryoff;  // fixed up below with mach_header
            out.has_main = true;
        } else if (cmd == LC_LOAD_DYLINKER) {
            out.dylinker = (const char*)(lc + le32(lc + 8));
        }
        lc += cmdsize;
    }
    if (out.has_main) out.entry += out.mach_header;
    return true;
}

// arm64 Mach-O at window offsets (vmaddr - 4 GB + slide). LC_SEGMENT_64, LC_UNIXTHREAD (ARM_THREAD_STATE64), LC_MAIN.
static bool load_macho64(mem::GuestMem& m, const uint8_t* h, size_t size, Image& out, std::string& err, uint32_t slide32) {
    if (size < 32 || le32(h) != MH_MAGIC_64 || le32(h + 4) != CPU_TYPE_ARM64) { err = "not an arm64 Mach-O"; return false; }
    uint64_t slide = (le32(h + 24) & MH_PIE) ? slide32 : 0;
    // iOS 10 arm64 dyld links at 0 and the kernel places it; iOS 7-9 dyld links at 0x120000000, so it goes there.
    if (le32(h + 12) == 7 /* MH_DYLINKER */) {
        const uint8_t* c = h + 32;
        for (uint32_t i = 0; i < le32(h + 16) && c + 72 <= h + size && le32(c + 4); c += le32(c + 4), i++)
            if (le32(c) == LC_SEGMENT_64 && !strncmp((const char*)c + 8, "__TEXT", 16)) {
                if (le64(c + 24) == 0) slide = kWin + kDyldBase64;
                break;
            }
    }
    out.is64 = true;
    uint32_t ncmds = le32(h + 16);
    const uint8_t* lc = h + 32;
    uint64_t entry = 0;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (lc + 8 > h + size) { err = "load commands past EOF"; return false; }
        uint32_t cmd = le32(lc), cmdsize = le32(lc + 4);
        if (cmd == LC_SEGMENT_64) {
            char name[17] = {};
            memcpy(name, lc + 8, 16);
            uint64_t vmaddr = le64(lc + 24), vmsize = le64(lc + 32), fileoff = le64(lc + 40), filesize = le64(lc + 48);
            uint32_t initprot = le32(lc + 60);
            if (vmsize && initprot) {   // __PAGEZERO (prot 0, the whole low 4 GB): left unmapped
                uint64_t va = vmaddr + slide;
                if (va < kWin || va + vmsize > 2 * kWin) { err = "arm64 segment outside the 4-8 GB window"; return false; }
                uint32_t o = (uint32_t)(va - kWin);
                if (!m.map(o, (uint32_t)vmsize, vmprot(initprot))) { err = "map failed"; return false; }
                if (filesize) {
                    if (fileoff + filesize > size) { err = "segment past EOF"; return false; }
                    m.write(o, h + fileoff, (size_t)filesize);
                }
                if (fileoff == 0 && filesize) out.mach_header = o;
                out.end = std::max<uint32_t>(out.end, (uint32_t)(o + vmsize));
                if ((initprot & 4) && !out.text_hi) { out.text_lo = o; out.text_hi = (uint32_t)(o + vmsize); }
            }
            if (!strcmp(name, "__DATA")) {   // section_64: sectname[16] segname[16] addr(8) size(8) ...
                uint32_t nsects = le32(lc + 64);
                for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80 <= cmdsize; s++) {
                    const uint8_t* sc = lc + 72 + s * 80;
                    if (!strncmp((const char*)sc, "__all_image_info", 16)) {
                        out.all_image_info = (uint32_t)(le64(sc + 32) + slide - kWin);
                        out.all_image_info_size = (uint32_t)le64(sc + 40);
                    }
                }
            }
        } else if (cmd == LC_UNIXTHREAD || cmd == LC_THREAD) {
            // flavor (ARM_THREAD_STATE64 = 6), count, then x0-x28, fp, lr, sp, pc, cpsr
            entry = le64(lc + 16 + 32 * 8) + slide;
        } else if (cmd == LC_MAIN) {
            entry = le64(lc + 8);   // offset from the mach header, fixed up below
            out.has_main = true;
        } else if (cmd == LC_LOAD_DYLINKER) {
            out.dylinker = (const char*)(lc + le32(lc + 8));
        }
        lc += cmdsize;
    }
    out.entry = out.has_main ? (uint32_t)(out.mach_header + entry) : (uint32_t)(entry - kWin);
    return true;
}

// Executable cache mappings: GuestMem::sc_text_lo/hi (one contiguous text range on iOS 6).
static void note_sc_text(uint64_t addr, uint64_t sz, uint32_t initprot) {
    if (!(initprot & 4) || !sz) return;
    if (addr >= 0x100000000ull && addr + sz <= 0x200000000ull) {   // arm64 cache: window offsets (addr - 4 GB)
        uint32_t lo = mem::GuestMem::sc64_text_lo.load(), hi = mem::GuestMem::sc64_text_hi.load();
        const uint32_t a = (uint32_t)addr, e = (uint32_t)(addr + sz);
        if (!hi || a < lo) mem::GuestMem::sc64_text_lo = a;
        if (e > hi) mem::GuestMem::sc64_text_hi = e;
        return;
    }
    if (addr + sz > 0xffffffffull) return;
    uint32_t lo = mem::GuestMem::sc_text_lo.load(), hi = mem::GuestMem::sc_text_hi.load();
    if (!hi || addr < lo) mem::GuestMem::sc_text_lo = (uint32_t)addr;
    if (addr + sz > hi) mem::GuestMem::sc_text_hi = (uint32_t)(addr + sz);
}

// iOS 10 armv7 and arm64 caches carry dyld_cache_slide_info2: the DATA mapping's pointers are stored encoded (a chain delta in the
// high bits). The kernel's shared_region_map_and_slide_np decodes them (and adds the slide, 0 here); decode in place.
static void apply_slide_v2(mem::GuestMem& m, int fd, const uint8_t* hdr, bool ptr64) {
    uint32_t mo = le32(hdr + 16), mc = le32(hdr + 20);
    uint64_t so = le64(hdr + 0x38), ssz = le64(hdr + 0x40);
    if (mc < 2 || le32(hdr + 0x14) == 0 || mo > 0x1d0 || (so == 0 || ssz < 40) || ssz > (64u << 20)) return;
    // The header grew over the years: only caches whose header reaches the slide fields (offset >= 0x48) have them.
    if (mo < 0x48) return;
    std::vector<uint8_t> si(ssz);
    if (pread(fd, si.data(), ssz, (off_t)so) != (ssize_t)ssz || le32(si.data()) != 2) return;
    const uint32_t page_size = le32(&si[4]), ps_off = le32(&si[8]), ps_cnt = le32(&si[12]), ex_off = le32(&si[16]), ex_cnt = le32(&si[20]);
    const uint64_t delta_mask = le64(&si[24]), value_add = le64(&si[32]);
    if (!delta_mask || ps_off + 2ull * ps_cnt > ssz || ex_off + 2ull * ex_cnt > ssz) return;
    // The mapping the slide info covers: the writable one holding ps_cnt pages.
    uint32_t base = 0;
    for (uint32_t i = 0; i < mc; i++) {
        const uint8_t* e = hdr + mo + 32 * i;
        if (le64(e + 8) == (uint64_t)ps_cnt * page_size && (le32(e + 28) & 2)) { base = (uint32_t)le64(e); break; }
    }
    if (!base) return;
    const unsigned shift = __builtin_ctzll(delta_mask) - 2;
    const uint64_t vmask = ~delta_mask;
    auto h16 = [&](uint32_t off) { return (uint32_t)(si[off] | si[off + 1] << 8); };
    const bool was = m.host_loading;
    m.host_loading = true;
    auto chain = [&](uint32_t page, uint32_t first) {
        uint32_t loc = base + page * page_size + first;
        for (;;) {
            uint64_t raw = 0;
            if (ptr64) m.read(loc, &raw, 8);
            else raw = m.r32(loc);
            uint32_t delta = (uint32_t)((raw & delta_mask) >> shift);
            uint64_t v = raw & vmask;
            if (v) v += value_add;
            if (ptr64) m.write(loc, &v, 8);
            else m.w32(loc, (uint32_t)v);
            if (!delta) break;
            loc += delta;
        }
    };
    for (uint32_t p = 0; p < ps_cnt; p++) {
        uint32_t ent = h16(ps_off + 2 * p);
        if (ent == 0x4000) continue;   // DYLD_CACHE_SLIDE_PAGE_ATTR_NO_REBASE
        if (ent & 0x8000) {             // ATTR_EXTRA: a list of chain starts, last one flagged 0x8000
            for (uint32_t x = ent & 0x3fff; x < ex_cnt; x++) {
                uint32_t xe = h16(ex_off + 2 * x);
                chain(p, (xe & 0x3fff) * 4);
                if (xe & 0x8000) break;
            }
        } else {
            chain(p, ent * 4);
        }
    }
    m.host_loading = was;
}

uint32_t map_shared_cache(mem::GuestMem& m, const std::string& path, std::string& err, uint32_t* hi) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) { err = "cannot open " + path; return 0; }
    uint8_t hdr[0x200];
    if (pread(fd, hdr, sizeof hdr, 0) != (ssize_t)sizeof hdr || memcmp(hdr, "dyld_v1", 7) != 0) {
        err = "bad shared cache header"; close(fd); return 0;
    }
    uint32_t mo = le32(hdr + 16), mc = le32(hdr + 20);
    uint32_t base = 0;
    if (!strncmp((const char*)hdr, "dyld_v1   arm64", 15)) {
        // arm64 cache: one contiguous range above 4 GB. Map the file privately at window offsets, then protect.
        uint64_t lo = ~0ull, hi64 = 0;
        for (uint32_t i = 0; i < mc; i++) {
            const uint8_t* e = hdr + mo + 32 * i;
            uint64_t addr = le64(e), sz = le64(e + 8);
            lo = std::min(lo, addr); hi64 = std::max(hi64, addr + sz);
        }
        if (!mc || lo < kWin || hi64 > 2 * kWin) { err = "arm64 cache outside the window"; close(fd); return 0; }
        for (uint32_t i = 0; i < mc; i++) {
            const uint8_t* e = hdr + mo + 32 * i;
            uint64_t addr = le64(e), sz = le64(e + 8), fo = le64(e + 16);
            uint32_t o = (uint32_t)(addr - kWin);
            if (!m.map_private_file(o, (uint32_t)sz, mem::R | mem::W, fd, (int64_t)fo)) {
                if (!m.map(o, (uint32_t)sz, mem::R | mem::W)) { err = "map cache failed"; close(fd); return 0; }
                mem::GuestSpan buf(m, o, sz, false, true);
                ssize_t got = pread(fd, buf.data(), sz, (off_t)fo);
                buf.done(got);
                if (got != (ssize_t)sz) { err = "short cache read"; close(fd); return 0; }
            }
            m.protect(o, (uint32_t)sz, vmprot(le32(e + 28)));
            note_sc_text(addr, sz, le32(e + 28));
        }
        apply_slide_v2(m, fd, hdr, true);
        if (hi && (uint32_t)(hi64 - kWin) > *hi) *hi = (uint32_t)(hi64 - kWin);
        close(fd);
        return (uint32_t)(lo - kWin);
    }
    // Preferred: map the whole cache file MAP_PRIVATE (clean pages file-backed, only patched or
    // written pages dirty). Needs one constant addr - file offset delta, 16K-congruent, no gaps.
    // IOSUSER_CACHE_ANON=1 forces the old pread into anonymous memory.
    if (mc > 0 && !getenv("IOSUSER_CACHE_ANON")) {
        uint64_t a0, s0, f0;
        memcpy(&a0, hdr + mo, 8); memcpy(&s0, hdr + mo + 8, 8); memcpy(&f0, hdr + mo + 16, 8);
        bool ok = f0 == 0 && (a0 & 0x3fff) == 0;
        uint64_t next_addr = a0, next_fo = 0;
        for (uint32_t i = 0; ok && i < mc; i++) {
            const uint8_t* e = hdr + mo + 32 * i;
            uint64_t addr, sz, fo;
            memcpy(&addr, e, 8); memcpy(&sz, e + 8, 8); memcpy(&fo, e + 16, 8);
            ok = addr == next_addr && fo == next_fo;
            next_addr = addr + sz; next_fo = fo + sz;
        }
        struct stat st;
        if (ok && fstat(fd, &st) == 0 && (uint64_t)st.st_size >= next_fo && next_addr <= 0xffffffffull &&
            m.map_private_file((uint32_t)a0, (uint32_t)(next_addr - a0), mem::R | mem::W, fd, 0)) {
            uint32_t top = (uint32_t)a0;
            for (uint32_t i = 0; i < mc; i++) {
                const uint8_t* e = hdr + mo + 32 * i;
                uint64_t addr, sz;
                memcpy(&addr, e, 8); memcpy(&sz, e + 8, 8);
                m.protect((uint32_t)addr, (uint32_t)sz, vmprot(le32(e + 28)));
                note_sc_text(addr, sz, le32(e + 28));
                if (addr + sz > top) top = (uint32_t)(addr + sz);
            }
            if (hi && top > *hi) *hi = top;
            apply_slide_v2(m, fd, hdr, false);
            close(fd);
            return (uint32_t)a0;
        }
    }
    // A cache whose mappings are not one straight run (iOS 3 to 5, armv7 iOS 7): each mapping from the file by itself, where
    // the page table allows it (softmem). Reading it in cost iOS 7.1.2 on the iPhone 4 and 5 258 MB for the whole run.
    struct stat cst{};
#ifdef IOSUSER_SOFTMEM
    const bool from_file = !getenv("IOSUSER_CACHE_ANON") && fstat(fd, &cst) == 0;
#else
    const bool from_file = false;
#endif
    for (uint32_t i = 0; i < mc; i++) {
        const uint8_t* e = hdr + mo + 32 * i;
        uint64_t addr, sz, fo;
        memcpy(&addr, e, 8); memcpy(&sz, e + 8, 8); memcpy(&fo, e + 16, 8);
        uint32_t initprot = le32(e + 28);
        note_sc_text(addr, sz, initprot);
        if (from_file && sz && addr + sz <= 0xffffffffull && fo + sz <= (uint64_t)cst.st_size &&
            m.map_private_file((uint32_t)addr, (uint32_t)sz, mem::R | mem::W, fd, (int64_t)fo)) {
            m.protect((uint32_t)addr, (uint32_t)sz, vmprot(initprot));
            if (i == 0) base = (uint32_t)addr;
            if (hi && addr + sz > *hi) *hi = (uint32_t)(addr + sz);
            continue;
        }
        if (!m.map((uint32_t)addr, (uint32_t)sz, vmprot(initprot))) { err = "map cache failed"; close(fd); return 0; }
        mem::GuestSpan buf(m, (uint32_t)addr, sz, false, true);
        ssize_t got = pread(fd, buf.data(), sz, (off_t)fo);
        buf.done(got);
        if (got != (ssize_t)sz) { err = "short cache read"; close(fd); return 0; }
        if (stats::on) stats::fd_read(fd, (int64_t)fo, (int64_t)sz);
        if (i == 0) base = (uint32_t)addr;
        if (hi && addr + sz > *hi) *hi = (uint32_t)(addr + sz);
    }
    apply_slide_v2(m, fd, hdr, false);
    close(fd);
    return base;
}

uint32_t build_stack(mem::GuestMem& m, uint32_t top, uint32_t size, uint32_t mh,
                     const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                     const std::vector<std::string>& apple) {
    m.map(top - size, size, mem::R | mem::W);
    // Strings at the top.
    uint32_t p = top - 16;
    auto put = [&](const std::string& s) {
        p -= (uint32_t)s.size() + 1;
        m.write(p, s.c_str(), s.size() + 1);
        return p;
    };
    std::vector<uint32_t> a, e, ap;
    put(argv.empty() ? std::string() : argv[0]);  // exec path copy, like XNU
    for (auto& s : argv) a.push_back(put(s));
    for (auto& s : envp) e.push_back(put(s));
    for (auto& s : apple) ap.push_back(put(s));
    p &= ~15u;
    std::vector<uint32_t> words;
    words.push_back(mh);
    words.push_back((uint32_t)argv.size());
    for (auto v : a) words.push_back(v);
    words.push_back(0);
    for (auto v : e) words.push_back(v);
    words.push_back(0);
    for (auto v : ap) words.push_back(v);
    words.push_back(0);
    uint32_t sp = (p - (uint32_t)words.size() * 4) & ~15u;
    m.write(sp, words.data(), words.size() * 4);
    return sp;
}

uint32_t build_stack64(mem::GuestMem& m, uint32_t top, uint32_t size, uint32_t mh,
                       const std::vector<std::string>& argv, const std::vector<std::string>& envp,
                       const std::vector<std::string>& apple) {
    m.map(top - size, size, mem::R | mem::W);
    uint32_t p = top - 16;
    auto put = [&](const std::string& s) {
        p -= (uint32_t)s.size() + 1;
        m.write(p, s.c_str(), s.size() + 1);
        return p;
    };
    auto va = [](uint32_t o) { return kWin + o; };
    std::vector<uint64_t> a, e, ap;
    put(argv.empty() ? std::string() : argv[0]);
    for (auto& s : argv) a.push_back(va(put(s)));
    for (auto& s : envp) e.push_back(va(put(s)));
    for (auto& s : apple) ap.push_back(va(put(s)));
    p &= ~15u;
    std::vector<uint64_t> words;
    words.push_back(va(mh));
    words.push_back(argv.size());
    for (auto v : a) words.push_back(v);
    words.push_back(0);
    for (auto v : e) words.push_back(v);
    words.push_back(0);
    for (auto v : ap) words.push_back(v);
    words.push_back(0);
    uint32_t sp = (p - (uint32_t)words.size() * 8) & ~15u;
    m.write(sp, words.data(), words.size() * 8);
    return sp;
}

}  // namespace loader
