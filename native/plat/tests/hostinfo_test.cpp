// plat/hostinfo.h on Linux and Android: the order of sources (setter, environment, system).
// The functions are not defined on Apple, where callers keep their own code.
#include <cstdio>
#ifdef __APPLE__
int main() { puts("hostinfo: not on Apple (skipped)"); return 0; }
#else
#include <cstdlib>

#include "plat/hostinfo.h"

static int g_fail;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); g_fail++; } } while (0)

int main() {
    setenv("PURPLISH_TZ", ":Europe/Paris", 1);
    setenv("PURPLISH_DNS", "9.9.9.9, ::1", 1);
    unsetenv("PURPLISH_REGION");
    unsetenv("LC_ALL");
    unsetenv("LC_MESSAGES");
#ifndef _WIN32   // the region of the Windows user
    setenv("LANG", "en_GB.UTF-8", 1);
    CHECK(plat::time_zone() == "Europe/Paris");
    CHECK(plat::dns_servers().size() == 2 && plat::dns_servers()[0] == "9.9.9.9");
    CHECK(plat::country_code() == "GB");
    setenv("LANG", "C.UTF-8", 1);
    CHECK(plat::country_code().empty());
#endif
    unsetenv("PURPLISH_TZ");
    setenv("TZ", "EST5EDT,M3.2.0/2,M11.1.0", 1);   // a POSIX rule, not a zone name
    CHECK(plat::time_zone() != getenv("TZ"));
    plat::set_time_zone("Asia/Tokyo");
    plat::set_dns_servers({"1.2.3.4"});
    plat::set_country_code("JP");
    CHECK(plat::time_zone() == "Asia/Tokyo");
    CHECK(plat::dns_servers().size() == 1 && plat::dns_servers()[0] == "1.2.3.4");
    CHECK(plat::country_code() == "JP");
    CHECK(!plat::executable_path().empty() && plat::executable_path()[0] == '/');
    CHECK(plat::cpu_count() > 0);
    CHECK(plat::ram_bytes() > (64ull << 20));
    printf("hostinfo: cpu %u, ram %llu MB, %s\n", plat::cpu_count(), (unsigned long long)(plat::ram_bytes() >> 20),
           g_fail ? "FAIL" : "PASS");
    return g_fail != 0;
}
#endif
