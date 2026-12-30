// HTTP range-request BlockDev off Apple (Apple: http_dev.mm), over plat/http.h (libcurl).
#include "ipsw.h"
#include "plat/http.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

namespace ipsw {

namespace {
constexpr size_t WIN = 1 << 20;     // read-ahead window
constexpr int ATTEMPTS = 4;         // in a row without real progress
constexpr size_t PROGRESS = 64 << 10;

// The total in "bytes a-b/TOTAL"; 0 when there is none.
uint64_t total_of(const std::string& content_range) {
    size_t slash = content_range.rfind('/');
    return slash == std::string::npos ? 0 : strtoull(content_range.c_str() + slash + 1, nullptr, 10);
}

struct HttpDev : BlockDev {
    plat::http::Client client;      // one connection, reused; used under mu
    std::string url;
    std::string etag, modified;     // of the file as first seen
    uint64_t sz = 0;
    uint64_t win_off = 0;
    std::vector<uint8_t> win;
    std::mutex mu;

    uint64_t size() const override { return sz; }

    bool same_file(const plat::http::Response& r) const {
        return total_of(r.header("content-range")) == sz && r.header("etag") == etag &&
               r.header("last-modified") == modified;
    }

    // Exactly len bytes at off. After a dropped connection it carries on where it stopped.
    bool fetch(uint64_t off, size_t len, uint8_t* out) {
        size_t have = 0;
        bool changed = false;
        for (int attempt = 0; attempt < ATTEMPTS;) {
            plat::http::Request rq;
            rq.url = url;
            rq.range_from = (int64_t)(off + have);
            rq.range_to = (int64_t)(off + len - 1);
            rq.timeout_s = 60;
            size_t got = 0;
            plat::http::Response r = client.fetch(rq, [&](const void* d, size_t n) {
                if (n > len - have - got) return false;
                memcpy(out + have + got, d, n);
                got += n;
                return true;
            });
            if (r.error.rfind("range: server ignored", 0) == 0) return false;
            // Bytes are kept from a good 206, or from one cut off by the connection. A reply that
            // failed the range checks is thrown away.
            bool cut = r.status == 0 && got && r.error.rfind("range:", 0) != 0;
            size_t kept = 0;
            if (r.status == 206 || cut) {
                if (same_file(r)) kept = got;
                else changed = true;   // another mirror may still have our file, so try again
            }
            have += kept;
            if (have == len) return true;
            if (kept >= PROGRESS) { attempt = 0; continue; }
            if (++attempt < ATTEMPTS) std::this_thread::sleep_for(std::chrono::milliseconds(500 * attempt));
        }
        if (changed) fprintf(stderr, "ipsw: the file on the server changed during the download\n");
        return false;
    }

    bool read(uint64_t off, void* buf, size_t len) override {
        if (len > sz || off > sz - len) return false;
        std::lock_guard<std::mutex> g(mu);
        uint8_t* p = (uint8_t*)buf;
        while (len) {
            if (off < win_off || off >= win_off + win.size()) {
                if (len >= WIN) return fetch(off, len, p);   // straight into the caller's buffer
                std::vector<uint8_t> next((size_t)std::min<uint64_t>(WIN, sz - off));
                if (!fetch(off, next.size(), next.data())) return false;
                win.swap(next);
                win_off = off;
            }
            size_t in = (size_t)(off - win_off), take = std::min(len, win.size() - in);
            memcpy(p, win.data() + in, take);
            p += take; off += take; len -= take;
        }
        return true;
    }
};
}

long http_fetch(const std::string& url, std::string* body, const char* user_agent) {
    static thread_local plat::http::Client client;   // connections are reused
    plat::http::Request rq;
    rq.url = url;
    if (user_agent) rq.headers.emplace_back("User-Agent", user_agent);
    plat::http::Response r = client.fetch(rq);
    long status = r.status;
    if (body) *body = std::move(r.body);
    return status;
}

DevPtr open_http(const std::string& url, std::string* err) {
    auto d = std::make_shared<HttpDev>();
    d->url = url;
    if (url.empty()) { if (err) *err = "bad url"; return nullptr; }
    // total size via a 1-byte range probe (Content-Range: bytes 0-0/TOTAL)
    plat::http::Request rq;
    rq.url = url;
    rq.range_from = rq.range_to = 0;
    rq.timeout_s = 60;
    plat::http::Response r = d->client.fetch(rq, [](const void*, size_t) { return true; });
    std::string cr = r.header("content-range");
    if (r.status != 206 || cr.empty()) {
        if (err) {
            long code = r.error.rfind("range: server ignored", 0) == 0 ? 200 : r.status;
            *err = "server does not support range requests (HTTP " + std::to_string(code) + ")";
            if (!code) *err += ": " + r.error;
        }
        return nullptr;
    }
    if (cr.rfind('/') == std::string::npos) { if (err) *err = "no total size in Content-Range"; return nullptr; }
    d->sz = total_of(cr);
    if (!d->sz) { if (err) *err = "unknown remote size"; return nullptr; }
    d->etag = r.header("etag");
    d->modified = r.header("last-modified");
    return d;
}

} // namespace ipsw
