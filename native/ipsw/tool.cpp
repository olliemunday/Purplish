// ipsw2root: build a rootfs directory + DeviceTree.bin from an IPSW (local file or URL).
#include "ipsw.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>

int main(int argc, char** argv) {
    // ipsw2root --jailbreak <rootfs> <overlay> [bootstrap.tar.gz|url]: the app's Jailbreak option, on the Mac.
    if (argc >= 4 && !strcmp(argv[1], "--jailbreak")) {
        const auto& b = ipsw::cydia_bootstrap_ios6();
        std::string dest = std::string(argv[3]) + "/../cydia-bootstrap.tar.gz", err;
        if (!ipsw::fetch_bootstrap(b, argc > 4 ? argv[4] : "", dest, nullptr, &err)) { fprintf(stderr, "FAILED: %s\n", err.c_str()); return 1; }
        ipsw::JailbreakOptions jo;
        jo.tarball = dest; jo.rootfs = argv[2]; jo.overlay = argv[3];
        auto r = ipsw::install_bootstrap(jo);
        printf("%s: files %llu dirs %llu symlinks %llu skipped %llu errors %llu%s%s\n", r.ok ? "ok" : "FAILED",
               (unsigned long long)r.files, (unsigned long long)r.dirs, (unsigned long long)r.symlinks, (unsigned long long)r.skipped,
               (unsigned long long)r.errors, r.error.empty() ? "" : ": ", r.error.c_str());
        return r.ok ? 0 : 1;
    }
    ipsw::BuildOptions o;
    bool list = false;
    std::string pkg, gles, gscap, profile = "ios6.1.3";
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        std::vector<uint8_t> h;
        if (a == "--rootfs-key") { if (!ipsw::parse_hex(next(), &o.keys.rootfs) || o.keys.rootfs.size() != 36) { fprintf(stderr, "rootfs key: 72 hex chars\n"); return 2; } }
        else if (a == "--dt-key") { if (!ipsw::parse_hex(next(), &o.keys.dt_key)) return 2; }
        else if (a == "--dt-iv") { if (!ipsw::parse_hex(next(), &o.keys.dt_iv)) return 2; }
        else if (a == "--board") o.board = next();
        else if (a == "--tmp") o.tmpdir = next();
        else if (a == "--keep-dmg") o.keep_dmg = true;
        else if (a == "--list") list = true;
        else if (a == "--package") pkg = next();
        else if (a == "--gles") gles = next();
        else if (a == "--gscap") gscap = next();
        else if (a == "--profile") profile = next();
        else if (o.ipsw.empty()) o.ipsw = a;
        else if (o.outdir.empty()) o.outdir = a;
    }
    if (!pkg.empty()) {   // app package: rootfs + overlay-base + DeviceTree.bin (what the Purplish app builds)
        const ipsw::Firmware* fw = ipsw::known_firmware(profile);
        if (o.ipsw.empty() || o.ipsw == "default") { if (!fw) { fprintf(stderr, "no known IPSW for %s\n", profile.c_str()); return 2; } o.ipsw = fw->url; }
        if (fw && o.keys.rootfs.empty()) ipsw::parse_hex(fw->rootfs_key, &o.keys.rootfs);
        if (fw && o.keys.dt_key.empty()) { ipsw::parse_hex(fw->dt_key, &o.keys.dt_key); ipsw::parse_hex(fw->dt_iv, &o.keys.dt_iv); }
        if (fw && o.board.empty()) o.board = fw->board;
        ipsw::PackageOptions po;
        po.ipsw = o.ipsw; po.pkgdir = pkg; po.board = o.board; po.keys = o.keys; po.gles_override = gles; po.gscap_plist = gscap;
        std::string last;
        uint64_t lastp = ~0ull;
        po.progress = [&](const char* st, uint64_t d, uint64_t t) {
            uint64_t pct = t ? d * 100 / t : 100;
            if (pct != lastp || last != st) { lastp = pct; last = st; fprintf(stderr, "\r%-16s %3llu%%", st, (unsigned long long)pct); if (pct == 100) fprintf(stderr, "\n"); }
            return true;
        };
        auto r = ipsw::build_package(po);
        if (!r.ok) { fprintf(stderr, "\nFAILED: %s\n", r.error.c_str()); return 1; }
        printf("ok: %s (files %llu dirs %llu symlinks %llu hardlinks %llu bytes %llu)\n", pkg.c_str(), (unsigned long long)r.stats.files,
               (unsigned long long)r.stats.dirs, (unsigned long long)r.stats.symlinks, (unsigned long long)r.stats.hardlinks, (unsigned long long)r.stats.bytes);
        return 0;
    }
    if (o.ipsw.empty() || (o.outdir.empty() && !list)) {
        fprintf(stderr, "usage: ipsw2root <ipsw|url> <outdir> [--rootfs-key HEX72] [--dt-key HEX --dt-iv HEX] [--board n90ap] [--tmp dir] [--keep-dmg]\n"
                        "       ipsw2root <ipsw|url> --list\n"
                        "       ipsw2root <ipsw|url|default> --package <dir> [--profile ios6.1.3] [--gles OpenGLES] [--gscap GSCapabilities.plist]\n");
        return 2;
    }
    if (list) {
        std::string err;
        bool http = o.ipsw.compare(0, 4, "http") == 0;
        ipsw::DevPtr d = http ? ipsw::open_http(o.ipsw, &err) : ipsw::open_file(o.ipsw, &err);
        ipsw::Zip z;
        if (!d || !z.open(d, &err)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
        for (auto& e : z.entries()) printf("%12llu %12llu m%u %s\n", (unsigned long long)e.usize, (unsigned long long)e.csize, e.method, e.name.c_str());
        return 0;
    }
    uint64_t lastp = ~0ull;
    o.progress = [&](const char* st, uint64_t d, uint64_t t) {
        uint64_t pct = t ? d * 100 / t : 100;
        if (pct != lastp) { lastp = pct; fprintf(stderr, "\r%-16s %3llu%%", st, (unsigned long long)pct); if (pct == 100) fprintf(stderr, "\n"); }
        return true;
    };
    if (o.ipsw.size() > 4 && o.ipsw.compare(o.ipsw.size() - 4, 4, ".dmg") == 0) {   // dmg only (testing / already-downloaded)
        ipsw::ExtractStats st; std::string err;
        bool ok = ipsw::extract_dmg(o.ipsw, o.keys, o.outdir, &st, o.progress, &err);
        if (!ok) { fprintf(stderr, "\nFAILED: %s\n", err.c_str()); return 1; }
        printf("ok: files %llu dirs %llu symlinks %llu hardlinks %llu bytes %llu decmpfs-skipped %llu\n", (unsigned long long)st.files,
               (unsigned long long)st.dirs, (unsigned long long)st.symlinks, (unsigned long long)st.hardlinks, (unsigned long long)st.bytes, (unsigned long long)st.compressed_skipped);
        return 0;
    }
    auto r = ipsw::build_root(o);
    if (!r.ok) { fprintf(stderr, "\nFAILED: %s\n", r.error.c_str()); return 1; }
    printf("ok: %s + %s\nfiles %llu dirs %llu symlinks %llu hardlinks %llu bytes %llu decmpfs-skipped %llu\n",
           r.os_dmg.c_str(), r.devicetree.c_str(), (unsigned long long)r.stats.files, (unsigned long long)r.stats.dirs,
           (unsigned long long)r.stats.symlinks, (unsigned long long)r.stats.hardlinks, (unsigned long long)r.stats.bytes,
           (unsigned long long)r.stats.compressed_skipped);
    return 0;
}
