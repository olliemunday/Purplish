// Runs what a boot writes into the overlay before launchd starts (kern/seed.cpp, then net/prefs.cpp as
// net::reseed does), with no guest, so the trees of two builds or two hosts can be compared
// (seed_compare.py).
//   seed_test seed <profile|auto> <root> <devicetree|-> <overlay>
//   seed_test kc <keychain.db>      the sealed rows, decrypted and their tags checked, as hex
// SEED_TEST_DNS (comma separated), SEED_TEST_TZ and SEED_TEST_CC stand in for the host's answers (the last
// two off Apple only; on Apple the code asks macOS itself).
#include <sqlite3.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "kern/seed.h"
#include "net/net.h"
#include "plat/crypto.h"
#ifndef __APPLE__
#include "plat/hostinfo.h"
#endif
#include "profile/profile.h"

// The few things those files take from the rest of the core, so the test links without it.
namespace kern {
struct SyscallTable {};
#define TABLE(n) const SyscallTable& n() { static SyscallTable t; return t; }
TABLE(ios1_table) TABLE(ios2_table) TABLE(ios3_table) TABLE(ios30_table) TABLE(ios4_table) TABLE(ios43_table)
TABLE(ios5_table) TABLE(ios6_table) TABLE(ios7_table) TABLE(ios8_table) TABLE(ios9_table) TABLE(ios10_table)
#undef TABLE
unsigned long long root_disk_bytes() { return profile::current().root_disk_bytes; }
}
namespace net {
Config& config() { static Config c; return c; }
}

static std::string hex(const void* p, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) s += d[((const uint8_t*)p)[i] >> 4], s += d[((const uint8_t*)p)[i] & 15];
    return s;
}

// A row's `data`: u32 2, u32 class, u32 40, 8 bytes of wrap, the 32-byte key, AES-256-GCM ciphertext with no IV,
// 16-byte tag. GCM is a counter mode, so sealing the ciphertext gives the plaintext back; sealing that again
// must give the stored ciphertext and tag.
static int keychain(const char* path) {
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) return 1;
    int bad = 0;
    for (const char* table : {"genp", "inet", "cert", "keys"}) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(db, (std::string("SELECT rowid,data FROM ") + table + " ORDER BY rowid").c_str(), -1, &s, nullptr) != SQLITE_OK)
            continue;
        while (sqlite3_step(s) == SQLITE_ROW) {
            const uint8_t* b = (const uint8_t*)sqlite3_column_blob(s, 1);
            const size_t len = (size_t)sqlite3_column_bytes(s, 1);
            if (len < 68) continue;
            const size_t n = len - 68;
            std::vector<uint8_t> plain(n + 1), again(n + 1);
            uint8_t tag[16], tag2[16];
            const bool ok = plat::crypto::aes_gcm_encrypt(b + 20, 32, nullptr, 0, nullptr, 0, b + 52, plain.data(), n, tag) &&
                            plat::crypto::aes_gcm_encrypt(b + 20, 32, nullptr, 0, nullptr, 0, plain.data(), again.data(), n, tag2) &&
                            !memcmp(again.data(), b + 52, n) && !memcmp(tag2, b + 52 + n, 16);
            bad += !ok;
            printf("%s %d %s %s %s\n", table, sqlite3_column_int(s, 0), ok ? "tag-ok" : "TAG-BAD", hex(b, 20).c_str(),
                   hex(plain.data(), n).c_str());
        }
        sqlite3_finalize(s);
    }
    sqlite3_close(db);
    return bad ? 1 : 0;
}

// main.cpp's Wi-Fi settings per firmware, then net::setup / net::reseed.
static void seed_net(const std::string& overlay) {
    net::Config& c = net::config();
    const char v = profile::os().version[0];
    const bool dot = profile::os().version[1] == '.';
    c.known_network = profile::os().wifi_known_network;
    if (v == '1' && dot) c.sc_prefs_dir = "/private/var/root/Library/Preferences/SystemConfiguration", c.airport_join_mode = true;
    if (v == '2' && dot) c.airport_join_mode = true;
    const char* e = getenv("SEED_TEST_DNS");
    const std::string s = e ? e : "10.9.8.7,10.9.8.8";
    for (size_t p = 0; p <= s.size();) {
        size_t q = s.find(',', p);
        if (q == std::string::npos) q = s.size();
        if (q > p) c.dns.push_back(s.substr(p, q - p));
        p = q + 1;
    }
    net::seed_region(overlay);
    net::seed_preferences(overlay);
    if (c.known_network || profile::ios7plus()) net::seed_known_network(overlay);
}

int main(int argc, char** argv) {
    if (argc == 3 && !strcmp(argv[1], "kc")) return keychain(argv[2]);
    if (argc != 6 || strcmp(argv[1], "seed")) {
        fprintf(stderr, "usage: seed_test seed <profile|auto> <root> <devicetree|-> <overlay> | kc <keychain.db>\n");
        return 2;
    }
#ifndef __APPLE__
    if (const char* z = getenv("SEED_TEST_TZ")) plat::set_time_zone(z);
    if (const char* c = getenv("SEED_TEST_CC")) plat::set_country_code(c);
#endif
    const std::string spec = !strcmp(argv[2], "auto") ? "" : argv[2], root = argv[3],
                      dt = !strcmp(argv[4], "-") ? "" : argv[4], overlay = argv[5];
    if (!profile::select(spec, root, dt)) return 2;
    printf("profile %s %s %s\n", profile::os().version, profile::os().build, profile::dev().id);
    kern::seed_overlay(root, overlay);
    seed_net(overlay);
    return 0;
}
