// T03 stub for plat/http.h. Owner: T12 (libcurl).
#include "plat/http.h"
#include "plat/linux/stub.h"

namespace plat::http {
struct Client::Impl {};
Client::Client() = default;
Client::~Client() = default;
Response Client::fetch(const Request&, const Sink&) {
    PLAT_STUB_ONCE("T12");
    Response r;
    r.error = "HTTP not implemented (port task T12)";
    return r;
}
void set_ca_file(const std::string&) { PLAT_STUB_ONCE("T12"); }
}
