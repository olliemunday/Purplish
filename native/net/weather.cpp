// T03 stub for net/weather.h: the service is off. Owner: T19a.
#include "net/weather.h"
#include "plat/linux/stub.h"

namespace net::weather {
bool is_host(const std::string&) { return false; }
bool enabled() { return false; }
uint16_t port() { return 0; }
Report report(const std::string&, double, double) { PLAT_STUB_ONCE("T19a"); return {}; }
}
