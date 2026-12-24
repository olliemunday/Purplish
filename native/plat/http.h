// Blocking HTTP(S) with ranges. Implemented by T12 (plat/http.cpp, libcurl); Apple keeps
// NSURLSession (ipsw/http_dev.mm, net/*.mm). Used by ipsw/ (T12, T18) and the services (T19).
// Each call blocks its thread. A Client belongs to one thread at a time and reuses connections;
// fetch() is thread safe. Transport failure: status 0 and `error`; HTTP errors are just a status.
// Redirects are followed, certificates checked.
// A sink gets 2xx bodies only; other bodies go to `body` (1 MiB cap with a sink). A bad range reply
// gives status 0 and an error starting `range: `. Headers are kept on failure. https never redirects
// to http. No compression is asked for unless Request::compressed; a gzip or deflate body is always
// decoded, and one that does not reach its end marker gives status 0 and an error.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace plat::http {
using Headers = std::vector<std::pair<std::string, std::string>>;
struct Request {
    std::string url, method = "GET", body;
    Headers headers;
    int64_t range_from = -1, range_to = -1;   // inclusive bytes; range_to -1 = to the end
    int timeout_s = 30;                       // without progress, not for the whole transfer
    bool compressed = false;                  // ask for gzip (ignored with a range)
    // Polled during the transfer, at least about once a second, also while the server is silent.
    // True stops it: status 0, error "cancelled". Runs on the fetching thread.
    std::function<bool()> cancel = {};
};
struct Response {
    long status = 0;
    std::string body, error;
    Headers headers;                          // names lower-cased
    std::string header(const std::string& lower_name) const {
        for (auto& h : headers) if (h.first == lower_name) return h.second;
        return {};
    }
};
// sink: receives the body instead of Response::body; return false to abort.
using Sink = std::function<bool(const void* data, size_t n)>;
class Client {
public:
    Client();
    ~Client();
    Response fetch(const Request& r, const Sink& sink = {});
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
inline Response fetch(const Request& r, const Sink& sink = {}) { Client c; return c.fetch(r, sink); }
// A CA bundle file to trust instead of the default. Set before the first request. Without it, Android uses the
// folder of certificates named by PURPLISH_CA_PATH.
void set_ca_file(const std::string& pem_path);
}
