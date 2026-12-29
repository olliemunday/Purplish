// iOS 8+ IPA installs: installd gets misshim.dylib (apprt/ios/guest/misshim.c) through IOSUSER_EXEC_ENV. Its
// __RESTRICT section makes dyld drop DYLD_INSERT_LIBRARIES, so the overlay gets a copy with that renamed.
#pragma once
#include <sys/stat.h>
#include <unistd.h>
#include <cstdio>
#include <string>
#include <vector>

static const char* const kMisShimRule = "/usr/libexec/installd:DYLD_INSERT_LIBRARIES=/usr/lib/purplish/misshim.dylib";

// Renames the segment and section in the load commands of every slice. False: already renamed, or none.
static inline bool mis_shim_rename(std::string& s) {
    bool changed = false;
    for (const char* name : {"__RESTRICT", "__restrict"}) {
        const std::string n = name;
        for (size_t at = s.find(n); at != std::string::npos; at = s.find(n, at + 1)) {
            if (at + n.size() < s.size() && s[at + n.size()] != 0) continue;
            s[at + n.size() - 1] = name[2] == 'R' ? 'X' : 'x';
            changed = true;
        }
    }
    return changed;
}

// Writes <ov>/usr/libexec/installd from the overlay's own copy, else the rootfs one. False: no installd or no room.
static inline bool mis_shim_unrestrict_installd(const std::string& rootfs, const std::string& ov) {
    const std::string rel = "/usr/libexec/installd", dst = ov + rel, src = rootfs + rel;
    std::string b;
    for (const std::string& p : {dst, src}) {
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) continue;
        char buf[65536];
        for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) b.append(buf, n);
        fclose(f);
        break;
    }
    if (b.empty()) return false;
    if (!mis_shim_rename(b)) return true;   // already renamed (an earlier boot's copy), or none
    for (size_t p = ov.size() + 1; (p = dst.find('/', p)) != std::string::npos; p++) mkdir(dst.substr(0, p).c_str(), 0755);
    const std::string tmp = dst + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(b.data(), 1, b.size(), f) == b.size();
    ok = fclose(f) == 0 && ok && chmod(tmp.c_str(), 0755) == 0 && rename(tmp.c_str(), dst.c_str()) == 0;
    return ok;
}
