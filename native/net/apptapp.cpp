// T03 stub for net/apptapp.h: the service is off. Owner: T19e.
#include "net/apptapp.h"
#include "plat/linux/stub.h"

namespace net::apptapp {
bool is_host(const std::string&) { return false; }
bool enabled() { return false; }
uint16_t port() { return 0; }
void set_dir(const std::string&) {}
}
