#include "plat/android/entry.h"

#include <cstdio>
#include <cstdlib>

#include "net/net_util.h"

int ios_user_main(int argc, char** argv);   // main.cpp (built with main=ios_user_main)

extern "C" int purplish_core_main(int argc, char** argv) {
    auto set = [](const char* name) {
        const char* v = getenv(name);
        return v && *v;
    };
    // Android has no /usr/share/zoneinfo, /etc/localtime or /etc/resolv.conf.
    if (set("PURPLISH_ZONEINFO")) net::util::set_zone_source(getenv("PURPLISH_ZONEINFO"));
    else fprintf(stderr, "[android] PURPLISH_ZONEINFO not set: no time zone rules for the online stand-ins\n");
    if (!set("PURPLISH_TZ") && !set("TZ")) fprintf(stderr, "[android] PURPLISH_TZ not set: the time zone is unknown\n");
    if (!set("PURPLISH_DNS")) fprintf(stderr, "[android] PURPLISH_DNS not set: no DNS servers\n");
    return ios_user_main(argc, argv);
}
