// T03 stub for net/knowledge.h: the service is off. Owner: T19c.
#include "net/knowledge.h"
#include "plat/linux/stub.h"

namespace net::knowledge {
Answer lookup(const std::string&) { PLAT_STUB_ONCE("T19c"); return {}; }
Answer convert(const std::string&) { PLAT_STUB_ONCE("T19c"); return {}; }
Answer quick(const std::string&, double, double, bool) { PLAT_STUB_ONCE("T19c"); return {}; }
std::string text_image(const std::string&, bool) { return {}; }
bool image(const std::string&, std::string&, std::string&) { return false; }
}
