// T03 stub for net/maps.h: the service is off. Owner: T19b.
#include "net/maps.h"
#include "plat/linux/stub.h"

namespace net::maps {
Reply answer(const std::string&, const std::string&) { PLAT_STUB_ONCE("T19b"); return {}; }
}
