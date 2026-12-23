// Puts guest owners and modes back on an overlay copied from a Mac. The Mac keeps them in the xattr
// com.purplish.attr, which a copy to Linux drops; T01 dumped them as "<path in the overlay> TAB <24 hex
// digits: uid, gid, mode, little-endian>" (inputs/overlay-attrs.tsv).
//   ninja overlay_import && ./overlay_import OVERLAY overlay-attrs.tsv
// Run it on the copy while no emulator uses it. Running it again does no harm. Symlink and FIFO
// records go to <OVERLAY>/.ios-user-xattr, so the overlay can be moved afterwards.
#include <sys/stat.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "kern/gattr.h"
#ifndef __APPLE__
#include <filesystem>

#include "kern/vfs_nfd.h"
#include "plat/xattr.h"

// A Mac finds a name in either Unicode form and keeps the one the guest typed. Linux compares bytes and the
// emulator asks for HFS+'s decomposed form, so the copy's names are changed to that, the deepest first.
static void decompose_names(const std::filesystem::path& dir, int& renamed, int& bad) {
    std::error_code ec;
    std::vector<std::filesystem::path> entries;
    for (auto& e : std::filesystem::directory_iterator(dir, ec)) entries.push_back(e.path());
    for (auto& p : entries) {
        if (std::filesystem::is_directory(std::filesystem::symlink_status(p, ec))) decompose_names(p, renamed, bad);
        const std::string name = p.filename().string(), want = kern::hfs_name(name);
        if (want == name) continue;
        const auto to = p.parent_path() / want;
        if (std::filesystem::exists(std::filesystem::symlink_status(to, ec))) { fprintf(stderr, "%s: both forms exist\n", p.c_str()); bad++; continue; }
        std::filesystem::rename(p, to, ec);
        if (ec) { fprintf(stderr, "%s: %s\n", p.c_str(), ec.message().c_str()); bad++; } else renamed++;
    }
}
#endif

int main(int argc, char** argv) {
    if (argc != 3) { puts("usage: overlay_import OVERLAY overlay-attrs.tsv"); return 2; }
    const std::string overlay = argv[1];
    std::ifstream tsv(argv[2]);
    if (!tsv) { fprintf(stderr, "cannot read %s\n", argv[2]); return 2; }
#ifndef __APPLE__
    plat::xattr_sidecar_open((overlay + "/.ios-user-xattr").c_str());
#endif
    int done = 0, missing = 0, bad = 0, line_no = 0;
#ifndef __APPLE__
    int renamed = 0;
    decompose_names(overlay, renamed, bad);
    if (renamed) printf("%d names decomposed\n", renamed);
#endif
    std::string line;
    while (std::getline(tsv, line)) {
        line_no++;
        const size_t tab = line.find('\t');
        const std::string rel = line.substr(0, tab), hex = tab == std::string::npos ? "" : line.substr(tab + 1);
        // a path below the overlay, and three 32-bit values
        if (rel.empty() || rel[0] == '/' || ("/" + rel + "/").find("/../") != std::string::npos || hex.size() != 24 ||
            hex.find_first_not_of("0123456789abcdef") != std::string::npos) {
            fprintf(stderr, "line %d: not understood\n", line_no);
            bad++;
            continue;
        }
        uint32_t v[3] = {0, 0, 0};
        for (int i = 0; i < 12; i++) v[i / 4] |= (uint32_t)std::stoul(hex.substr(2 * i, 2), nullptr, 16) << (8 * (i % 4));
        const kern::GAttr a{v[0], v[1], v[2]};
#ifdef __APPLE__
        const std::string path = overlay + "/" + rel;
#else
        const std::string path = overlay + "/" + kern::hfs_name(rel);
#endif
        struct stat st;
        if (lstat(path.c_str(), &st) != 0) { missing++; continue; }
        const bool dir = S_ISDIR(st.st_mode);
        // The host file stays readable and writable by its owner; the guest's mode is in the record.
        if (!S_ISLNK(st.st_mode) && chmod(path.c_str(), kern::host_mode(a.mode, dir)) != 0) {
            fprintf(stderr, "%s: %s\n", rel.c_str(), strerror(errno));
            bad++;
            continue;
        }
        kern::attr_store(path, -1, a, dir, true);
        kern::GAttr back;
        if (kern::attr_needed(a, dir) && !(kern::attr_read(path, -1, back) && back.uid == a.uid && back.gid == a.gid && back.mode == a.mode)) {
            fprintf(stderr, "%s: not stored\n", rel.c_str());
            bad++;
            continue;
        }
        done++;
    }
    printf("%d restored, %d not in the overlay, %d failed\n", done, missing, bad);
    return bad ? 1 : 0;
}
