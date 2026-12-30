// plat/hostinfo.h for Linux and Android. Each value comes from, in this order: set_*() (the app), a
// PURPLISH_* environment variable, then what the system can tell. Android has none of the system files,
// so the app must call the setters.
#include "plat/hostinfo.h"

#include <sched.h>
#include <unistd.h>

#include <climits>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace plat {
namespace {
std::mutex g_mu;
std::string g_tz, g_country;
std::vector<std::string> g_dns;

std::string env(const char* name) {
    const char* e = getenv(name);
    return e ? e : "";
}

// First line of a small text file, without the newline; "" when unreadable.
std::string first_line(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) return {};
    char b[256];
    std::string s = fgets(b, sizeof b, f) ? b : "";
    fclose(f);
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    return s;
}

// $TZ holds an IANA name, ":name", a zoneinfo path or a POSIX rule ("EST5EDT"): keep names only.
std::string iana_from(std::string t) {
    if (!t.empty() && t[0] == ':') t.erase(0, 1);
    const size_t z = t.find("zoneinfo/");
    if (z != std::string::npos) return t.substr(z + 9);
    if (t.empty() || t[0] == '/' || t.find(',') != std::string::npos) return {};
    return t.find('/') != std::string::npos || t == "UTC" ? t : std::string();
}
}

std::string time_zone() {
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_tz.empty()) return g_tz;
    }
    for (const char* v : {"PURPLISH_TZ", "TZ"}) {
        const std::string t = iana_from(env(v));
        if (!t.empty()) return t;
    }
    char b[PATH_MAX];
    const ssize_t n = readlink("/etc/localtime", b, sizeof b - 1);
    if (n > 0) {
        const std::string t = iana_from(std::string(b, (size_t)n));
        if (!t.empty()) return t;
    }
    return iana_from(first_line("/etc/timezone"));
}

std::vector<std::string> dns_servers() {
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_dns.empty()) return g_dns;
    }
    std::vector<std::string> v;
    const std::string e = env("PURPLISH_DNS");   // comma or space separated
    for (size_t a = 0; a < e.size();) {
        size_t b = e.find_first_of(", ", a);
        if (b == std::string::npos) b = e.size();
        if (b > a) v.push_back(e.substr(a, b - a));
        a = b + 1;
    }
    if (!v.empty()) return v;
    if (FILE* f = fopen("/etc/resolv.conf", "r")) {
        char line[512], ns[256];
        while (fgets(line, sizeof line, f))
            if (sscanf(line, " nameserver %255s", ns) == 1) v.push_back(ns);
        fclose(f);
    }
    return v;
}

std::string country_code() {
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_country.empty()) return g_country;
    }
    const std::string r = env("PURPLISH_REGION");
    if (!r.empty()) return r;
    for (const char* v : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const std::string l = env(v);   // "en_GB.UTF-8"
        if (l.empty()) continue;
        const size_t u = l.find('_');
        if (u == std::string::npos || u + 3 > l.size()) return {};   // "C", "POSIX": no country
        const std::string cc = l.substr(u + 1, 2);
        return isupper((unsigned char)cc[0]) && isupper((unsigned char)cc[1]) ? cc : std::string();
    }
    return {};
}

std::string executable_path() {
    char b[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", b, sizeof b);
    return n > 0 && (size_t)n < sizeof b ? std::string(b, (size_t)n) : std::string();
}

unsigned cpu_count() {
    cpu_set_t set;
    if (sched_getaffinity(0, sizeof set, &set) == 0) {
        const int n = CPU_COUNT(&set);
        if (n > 0) return (unsigned)n;
    }
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (unsigned)n : 0;
}

uint64_t ram_bytes() {
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    return pages > 0 && size > 0 ? (uint64_t)pages * (uint64_t)size : 0;
}

void set_time_zone(const std::string& iana) {
    std::lock_guard<std::mutex> g(g_mu);
    g_tz = iana;
}
void set_dns_servers(const std::vector<std::string>& numeric) {
    std::lock_guard<std::mutex> g(g_mu);
    g_dns = numeric;
}
void set_country_code(const std::string& cc) {
    std::lock_guard<std::mutex> g(g_mu);
    g_country = cc;
}
}
