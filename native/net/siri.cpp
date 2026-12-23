// T03 stub for net/siri.h: the service is off. Owner: T19d.
#include "net/siri.h"
#include "plat/linux/stub.h"

namespace net::siri {
bool enabled() { return false; }
bool is_host(const std::string&) { return false; }
uint16_t port() { return 0; }
}
