// T03 stub for plat/hostinfo.h: everything unknown. Owner: T05.
#include "plat/hostinfo.h"
#include "plat/linux/stub.h"

namespace plat {
std::string time_zone() { PLAT_STUB_ONCE("T05"); return {}; }
std::vector<std::string> dns_servers() { PLAT_STUB_ONCE("T05"); return {}; }
std::string country_code() { PLAT_STUB_ONCE("T05"); return {}; }
std::string executable_path() { PLAT_STUB_ONCE("T05"); return {}; }
unsigned cpu_count() { PLAT_STUB_ONCE("T05"); return 0; }
uint64_t ram_bytes() { PLAT_STUB_ONCE("T05"); return 0; }
void set_time_zone(const std::string&) { PLAT_STUB_ONCE("T05"); }
void set_dns_servers(const std::vector<std::string>&) { PLAT_STUB_ONCE("T05"); }
void set_country_code(const std::string&) { PLAT_STUB_ONCE("T05"); }
}
