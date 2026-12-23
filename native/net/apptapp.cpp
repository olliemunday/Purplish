// T03 stub for net/apptapp.h: the service is off. Owner: T19e.
#include "net/apptapp.h"
#include "plat/linux/stub.h"

namespace net::apptapp {
// is_host() and enabled() are in net/net.cpp; port 0 means there is no server.
uint16_t port() { return 0; }
void set_dir(const std::string&) {}
}
