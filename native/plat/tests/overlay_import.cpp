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

#include "kern/gattr.h"
#ifndef __APPLE__
#include "plat/xattr.h"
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
        const std::string path = overlay + "/" + rel;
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
