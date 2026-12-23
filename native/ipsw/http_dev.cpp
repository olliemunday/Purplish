// T03 stub for the range-request BlockDev off Apple (Apple: http_dev.mm). Owner: T12 (over plat/http.h).
#include "ipsw.h"
#include "plat/linux/stub.h"

namespace ipsw {
DevPtr open_http(const std::string&, std::string* err) {
    if (err) *err = "HTTP not implemented (port task T12)";
    return nullptr;
}
long http_fetch(const std::string&, std::string*, const char*) { PLAT_STUB_ONCE("T12"); return 0; }
}
