// T03 stub for net/stocks.h: the service is off. Owner: T19a.
#include "net/stocks.h"
#include "plat/linux/stub.h"

namespace net::stocks {
std::string answer(const std::string&) { PLAT_STUB_ONCE("T19a"); return {}; }
Quote lookup(const std::string&) { PLAT_STUB_ONCE("T19a"); return {}; }
}
