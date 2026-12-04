#include <sys/stat.h>
#include "loader/macho.h"

#include <fcntl.h>
#include <unistd.h>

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

uint8_t vmprot(uint32_t p) { return (uint8_t)(p & 7); }

}  // namespace

bool load_macho(mem::GuestMem& m, const std::string& path, Image& out, std::string& err) {
    std::vector<uint8_t> f;
    if (!read_file(path, f) || f.size() < 28) { err = "cannot read " + path; return false; }
    size_t off = 0, size = f.size();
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
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t cmd = le32(lc), cmdsize = le32(lc + 4);
        if (cmd == LC_SEGMENT) {
            char name[17] = {};
            memcpy(name, lc + 8, 16);
            uint32_t vmaddr = le32(lc + 24), vmsize = le32(lc + 28);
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
            }
            if (!strcmp(name, "__DATA")) {   // section_32: sectname[16] segname[16] addr size ...
                uint32_t nsects = le32(lc + 48);
                for (uint32_t s = 0; s < nsects && 56 + (s + 1) * 68 <= cmdsize; s++) {
                    const uint8_t* sc = lc + 56 + s * 68;
                    if (!strncmp((const char*)sc, "__all_image_info", 16)) { out.all_image_info = le32(sc + 32); out.all_image_info_size = le32(sc + 36); }
                }
            }
        } else if (cmd == LC_UNIXTHREAD || cmd == LC_THREAD) {
            // flavor, count, then ARM_THREAD_STATE: r0-r12, sp, lr, pc, cpsr
            out.entry = le32(lc + 16 + 15 * 4);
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

// Executable cache mappings: GuestMem::sc_text_lo/hi (one contiguous text range on iOS 6).
static void note_sc_text(uint64_t addr, uint64_t sz, uint32_t initprot) {
    if (!(initprot & 4) || !sz || addr + sz > 0xffffffffull) return;
    uint32_t lo = mem::GuestMem::sc_text_lo.load(), hi = mem::GuestMem::sc_text_hi.load();
    if (!hi || addr < lo) mem::GuestMem::sc_text_lo = (uint32_t)addr;
    if (addr + sz > hi) mem::GuestMem::sc_text_hi = (uint32_t)(addr + sz);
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
            close(fd);
            return (uint32_t)a0;
        }
    }
    for (uint32_t i = 0; i < mc; i++) {
        const uint8_t* e = hdr + mo + 32 * i;
        uint64_t addr, sz, fo;
        memcpy(&addr, e, 8); memcpy(&sz, e + 8, 8); memcpy(&fo, e + 16, 8);
        uint32_t initprot = le32(e + 28);
        note_sc_text(addr, sz, initprot);
        if (!m.map((uint32_t)addr, (uint32_t)sz, vmprot(initprot))) { err = "map cache failed"; close(fd); return 0; }
        mem::GuestSpan buf(m, (uint32_t)addr, sz, false, true);
        ssize_t got = pread(fd, buf.data(), sz, (off_t)fo);
        buf.done(got);
        if (got != (ssize_t)sz) { err = "short cache read"; close(fd); return 0; }
        if (stats::on) stats::fd_read(fd, (int64_t)fo, (int64_t)sz);
        if (i == 0) base = (uint32_t)addr;
        if (hi && addr + sz > *hi) *hi = (uint32_t)(addr + sz);
    }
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

}  // namespace loader
