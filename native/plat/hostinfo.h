// What the host tells the guest about itself. Implemented by T05 (plat/linux/hostinfo.cpp);
// not defined on Apple yet (callers there keep today's code).
// A set_*() from the front end wins over what the platform can find out: Android has no
// /etc/resolv.conf or /etc/localtime, so the app passes them in. Call set_*() before the guest
// boots; getters are thread safe and return "" / empty / 0 when unknown (never an error).
// Not offered: vm.max_map_count, which an Android app cannot read. Code that counts mappings
// treats about 65,000 as the limit when /proc/sys/vm/max_map_count cannot be read.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace plat {
std::string time_zone();                        // IANA name, "Europe/London"
std::vector<std::string> dns_servers();         // numeric IPv4 / IPv6 addresses
std::string country_code();                     // ISO 3166 alpha-2, "GB"
std::string executable_path();                  // absolute (/proc/self/exe); not for running it
unsigned cpu_count();                           // usable cores
uint64_t ram_bytes();                           // physical memory
void set_time_zone(const std::string& iana);
void set_dns_servers(const std::vector<std::string>& numeric);
void set_country_code(const std::string& cc);
}
