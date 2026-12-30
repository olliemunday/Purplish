#include "plat/android/entry.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "host/perf.h"
#include "net/net.h"
#include "net/net_util.h"
#include "plat/hostinfo.h"
#include "plat/meminfo.h"
#include "plat/android/screen.h"

int ios_user_main(int argc, char** argv);   // main.cpp (built with main=ios_user_main)

extern "C" int purplish_core_main(int argc, char** argv) {
    auto set = [](const char* name) {
        const char* v = getenv(name);
        return v && *v;
    };
    purplish_app::core_starting();
    perf::init();   // the library was loaded, and its static initializers run, before the app set the environment
    // Android has no /usr/share/zoneinfo, /etc/localtime or /etc/resolv.conf.
    if (set("PURPLISH_ZONEINFO")) net::util::set_zone_source(getenv("PURPLISH_ZONEINFO"));
    else fprintf(stderr, "[android] PURPLISH_ZONEINFO not set: no time zone rules for the online stand-ins\n");
    if (!set("PURPLISH_TZ") && !set("TZ")) fprintf(stderr, "[android] PURPLISH_TZ not set: the time zone is unknown\n");
    if (!set("PURPLISH_DNS")) fprintf(stderr, "[android] PURPLISH_DNS not set: no DNS servers\n");
    if (set("PURPLISH_RAM_LIMIT_MB")) {
        char* end = nullptr;
        const unsigned long long mb = strtoull(getenv("PURPLISH_RAM_LIMIT_MB"), &end, 10);
        if (mb && !*end) {
            plat::set_ram_limit((uint64_t)mb << 20);
            fprintf(stderr, "[android] host memory limit %llu MB\n", mb);
        } else {
            fprintf(stderr, "[android] PURPLISH_RAM_LIMIT_MB is not a number of megabytes\n");
        }
    }
    const int status = ios_user_main(argc, argv);
    purplish_app::core_ended(status);
    return status;
}

extern "C" void purplish_core_network_changed(const char* dns) {
    std::vector<std::string> servers;
    for (const char* p = dns ? dns : ""; *p;) {
        const char* q = p;
        while (*q && *q != ',' && *q != ' ') q++;
        if (q > p) servers.emplace_back(p, q);
        p = *q ? q + 1 : q;
    }
    if (!servers.empty()) plat::set_dns_servers(servers);
    net::network_changed();
}
