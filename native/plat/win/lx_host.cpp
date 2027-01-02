// Windows: plat/hostinfo.h and plat/meminfo.h, and how main() gets its arguments. Each host value comes from, in this
// order: set_*(), a PURPLISH_* environment variable, then the system.
#include "plat/win/lx_int.h"

#include <iphlpapi.h>
#include <psapi.h>
#include <shellapi.h>

#include <atomic>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "plat/hostinfo.h"
#include "plat/meminfo.h"

namespace plat {
namespace {
std::mutex g_mu;
std::string g_tz, g_country;
std::vector<std::string> g_dns;
std::atomic<uint64_t> g_limit{0};

std::string env(const char* name) {
    const char* e = getenv(name);
    return e ? e : "";
}

// As in plat/linux/hostinfo.cpp: IANA names only, not POSIX rules.
std::string iana_from(std::string t) {
    if (!t.empty() && t[0] == ':') t.erase(0, 1);
    const size_t z = t.find("zoneinfo/");
    if (z != std::string::npos) return t.substr(z + 9);
    if (t.empty() || t[0] == '/' || t.find(',') != std::string::npos) return {};
    return t.find('/') != std::string::npos || t == "UTC" ? t : std::string();
}

// "GMT Standard Time" -> "Europe/London", by the ICU that is part of Windows since 1903.
std::string system_zone() {
    DYNAMIC_TIME_ZONE_INFORMATION z;
    if (GetDynamicTimeZoneInformation(&z) == TIME_ZONE_ID_INVALID || !z.TimeZoneKeyName[0]) return {};
    const HMODULE icu = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!icu) return {};
    using Fn = int32_t (*)(const wchar_t*, int32_t, const char*, wchar_t*, int32_t, int*);
    const Fn fn = (Fn)(void*)GetProcAddress(icu, "ucal_getTimeZoneIDForWindowsID");
    if (!fn) return {};
    wchar_t out[128];
    int status = 0;
    const std::string cc = country_code();
    const int32_t n = fn(z.TimeZoneKeyName, -1, cc.empty() ? nullptr : cc.c_str(), out, 128, &status);
    return status <= 0 && n > 0 && n < 128 ? lx::utf8(out, (size_t)n) : std::string();
}
}   // namespace

std::string time_zone() {
    {
        std::lock_guard<std::mutex> g(g_mu);
        if (!g_tz.empty()) return g_tz;
    }
    for (const char* v : {"PURPLISH_TZ", "TZ"}) {
        const std::string t = iana_from(env(v));
        if (!t.empty()) return t;
    }
    return system_zone();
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
    const ULONG flags = GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_FRIENDLY_NAME
                        | GAA_FLAG_INCLUDE_GATEWAYS;
    std::vector<char> buf(32 << 10);
    ULONG n = (ULONG)buf.size(), r;
    while ((r = GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, (IP_ADAPTER_ADDRESSES*)buf.data(), &n)) == ERROR_BUFFER_OVERFLOW)
        buf.resize(n);
    if (r != ERROR_SUCCESS) return v;
    for (auto* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next) {
        // Adapters without a gateway (virtual switches) have servers that answer nobody.
        if (a->OperStatus != IfOperStatusUp || !a->FirstGatewayAddress) continue;
        for (auto* d = a->FirstDnsServerAddress; d; d = d->Next) {
            char s[64] = "";
            const SOCKADDR* sa = d->Address.lpSockaddr;
            if (sa->sa_family == AF_INET) inet_ntop(AF_INET, (void*)&((const SOCKADDR_IN*)sa)->sin_addr, s, sizeof s);
            else if (sa->sa_family == AF_INET6) inet_ntop(AF_INET6, (void*)&((const SOCKADDR_IN6*)sa)->sin6_addr, s, sizeof s);
            if (s[0]) v.push_back(s);
        }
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
    wchar_t w[16];
    return GetUserDefaultGeoName(w, 16) == 3 ? lx::utf8(w, 2) : std::string();   // a region like "001" has no country
}

std::string executable_path() {
    std::wstring w(32768, 0);
    w.resize(GetModuleFileNameW(nullptr, w.data(), (DWORD)w.size()));
    return lx::posix_path(w);
}

unsigned cpu_count() { return GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); }

uint64_t ram_bytes() {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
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

// The footprint is the commit charge: shared sections count once, which is what Pss does for aliased pages.
bool mem_info(MemInfo* out) {
    *out = {};
    PROCESS_MEMORY_COUNTERS_EX p{};
    p.cb = sizeof p;
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&p, sizeof p) || !GlobalMemoryStatusEx(&m)) {
        errno = lx::win_errno(GetLastError());
        return false;
    }
    out->footprint = p.PrivateUsage;
    out->virtual_size = m.ullTotalVirtual - m.ullAvailVirtual;
    out->va_free = (int64_t)m.ullAvailVirtual;
    out->ram_available = (int64_t)(m.ullAvailPhys < m.ullAvailPageFile ? m.ullAvailPhys : m.ullAvailPageFile);
    if (const uint64_t l = g_limit.load()) {
        const int64_t left = (int64_t)l - (int64_t)out->footprint;
        if (left < out->ram_available) out->ram_available = left < 0 ? 0 : left;
    }
    return true;
}
void set_ram_limit(uint64_t bytes) { g_limit = bytes; }
}   // namespace plat

// The linker sends the C runtime's call of main() here (--wrap=main): arguments in UTF-8, and Windows paths in the
// layer's form, which std::filesystem in POSIX mode takes for absolute.
extern "C" int __real_main(int, char**);

static std::string argument(const std::wstring& w) {
    auto drive = [&](size_t i) {
        return w.size() > i + 2 && iswalpha(w[i]) && w[i + 1] == L':' && (w[i + 2] == L'\\' || w[i + 2] == L'/');
    };
    size_t at = 0;
    if (!drive(0)) {
        const size_t eq = w.find(L'=');
        if (w.size() > 2 && w[0] == L'-' && eq != std::wstring::npos && drive(eq + 1)) at = eq + 1;
        else if (w.find(L'\\') == std::wstring::npos || GetFileAttributesW(w.c_str()) == INVALID_FILE_ATTRIBUTES)
            return lx::utf8(w.data(), w.size());
        else {
            std::wstring s = w;
            for (wchar_t& c : s)
                if (c == L'\\') c = L'/';
            return lx::utf8(s.data(), s.size());
        }
    }
    return lx::utf8(w.data(), at) + lx::posix_path(w.substr(at));
}

// stderr is unbuffered in the UCRT: a write to the file for every piece of every line, and the kernel logs while it
// holds its big lock. Buffer it and write it out ten times a second, and before the process ends in any way.
static void buffer_log() {
    setvbuf(stderr, nullptr, _IOFBF, 1 << 18);
    signal(SIGABRT, [](int) { fflush(stderr); });
    std::thread([] { for (;;) { Sleep(100); fflush(stderr); } }).detach();
}
extern "C" void __real__exit(int);
extern "C" void __wrap__exit(int code) { fflush(stderr); __real__exit(code); }

extern "C" int __wrap_main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    buffer_log();
    int n = 0;
    if (wchar_t** w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        static std::vector<std::string> text;
        static std::vector<char*> ptr;
        for (int i = 0; i < n; i++) text.push_back(argument(w[i]));
        for (auto& s : text) ptr.push_back(s.data());
        ptr.push_back(nullptr);
        LocalFree(w);
        argc = n;
        argv = ptr.data();
    }
    return __real_main(argc, argv);
}
