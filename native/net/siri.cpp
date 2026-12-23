// T03 stub for net/siri.h: the service is off. Owner: T19d.
#include "net/siri.h"
#include "plat/linux/stub.h"

namespace net::siri {
// is_host() and enabled() are in net/net.cpp; port 0 means there is no server.
uint16_t port() { return 0; }
}
