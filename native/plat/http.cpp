// plat/http.h over libcurl (off Apple; Apple keeps NSURLSession). Owner: T12.
//
// Beyond the header:
//  - A sink only ever gets the body of a 2xx reply. Other bodies go to Response::body (at most
//    1 MiB when a sink is set), so an error page never lands in the caller's file.
//  - gzip and deflate are inflated here, not by libcurl, which accepts a stream that stops early.
//  - A ranged request succeeds only as a 206 whose Content-Range matches it and whose body has
//    exactly that many bytes (or a 200 when the range was "bytes=0-"). Anything else gives status 0
//    and an error starting "range: ". No compression is asked for on ranged requests.
//  - Any transport failure or a sink that stops: status 0, error set, body empty. Response headers
//    stay, so a caller that resumes can check them.
//  - https is never redirected to http.
#include "plat/http.h"

#if defined(__ANDROID__) && !__has_include(<curl/curl.h>)
// The NDK has no libcurl. The Android app has to build one (port plan L4.4); until then the core
// compiles and every request fails.
#include <cstdio>
#include <mutex>
namespace plat::http {
struct Client::Impl {};
Client::Client() = default;
Client::~Client() = default;
Response Client::fetch(const Request&, const Sink&) {
    static std::once_flag said;
    std::call_once(said, [] { fprintf(stderr, "[android] stub: built without libcurl: HTTP requests fail\n"); });
    Response r;
    r.error = "HTTP unavailable: built without libcurl";
    return r;
}
void set_ca_file(const std::string&) {}
}
#else
#include <curl/curl.h>
#include <zlib.h>
#ifdef __ANDROID__
#include <dirent.h>
#include <sys/stat.h>
#include <memory>
#endif
#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

namespace plat::http {
namespace {
using clock_type = std::chrono::steady_clock;
constexpr size_t kErrorBodyCap = 1 << 20;

std::mutex g_ca_mu;
std::string g_ca_file;   // empty: libcurl's built-in default; on Android, the folder PURPLISH_CA_PATH

#ifdef __ANDROID__
// Android has no file of root certificates, only a folder with one per file, each followed by its text form. Given the
// folder, Mbed TLS opens every file again for each new connection; instead the certificates are kept in memory (curl
// still parses them per connection) and the folder is read again only when it is another one or had files added,
// removed or replaced. nullptr: there is no usable folder.
std::shared_ptr<const std::string> folder_certs() {
    static std::mutex mu;
    static std::shared_ptr<const std::string> certs;
    static std::string seen;
    static struct stat was{};
    static bool loaded = false;
    const char* env = getenv("PURPLISH_CA_PATH");
    const std::string path = env ? env : "";
    std::lock_guard<std::mutex> g(mu);
    struct stat st{};
    if (path.empty() || stat(path.c_str(), &st) != 0) st = {};
    if (loaded && path == seen && st.st_dev == was.st_dev && st.st_ino == was.st_ino &&
        st.st_mtim.tv_sec == was.st_mtim.tv_sec && st.st_mtim.tv_nsec == was.st_mtim.tv_nsec)
        return certs;
    loaded = true;
    seen = path;
    was = st;   // taken before the files are read: a change made meanwhile is seen next time

    static const char kBegin[] = "-----BEGIN CERTIFICATE-----", kEnd[] = "-----END CERTIFICATE-----";
    std::string all, one;
    if (DIR* d = path.empty() ? nullptr : opendir(path.c_str())) {
        std::vector<char> buf(1 << 16);
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            FILE* f = fopen((path + "/" + e->d_name).c_str(), "rbe");
            if (!f) continue;
            one.clear();
            for (size_t n; one.size() < (1u << 20) && (n = fread(buf.data(), 1, buf.size(), f)) > 0;)
                one.append(buf.data(), n);
            fclose(f);
            for (size_t b = 0; (b = one.find(kBegin, b)) != std::string::npos;) {
                size_t q = one.find(kEnd, b);
                if (q == std::string::npos) break;
                q += sizeof kEnd - 1;
                all.append(one, b, q - b);
                all += '\n';
                b = q;
            }
        }
        closedir(d);
    }
    if (!all.empty()) certs = std::make_shared<const std::string>(std::move(all));
    else {
        certs.reset();
        if (path.empty()) fprintf(stderr, "[android] PURPLISH_CA_PATH not set: no root certificates, HTTPS will fail\n");
        else fprintf(stderr, "[android] PURPLISH_CA_PATH %s: no certificates there, HTTPS will fail\n", path.c_str());
    }
    return certs;
}
#endif

bool global_init() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] { ok = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK; });
    return ok;
}

std::string lower(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return s;
}
bool has_crlf(const std::string& s) { return s.find_first_of(std::string("\r\n\0", 3)) != std::string::npos; }

bool digits(const std::string& s, size_t* i, int64_t* out) {
    size_t p = *i;
    int64_t v = 0;
    for (; p < s.size() && s[p] >= '0' && s[p] <= '9'; ++p) {
        if (v > (INT64_MAX - 9) / 10) return false;
        v = v * 10 + (s[p] - '0');
    }
    if (p == *i) return false;
    *i = p;
    *out = v;
    return true;
}
// "bytes S-E/T" or "bytes S-E/*" (total -1).
bool parse_content_range(const std::string& v, int64_t* s, int64_t* e, int64_t* total) {
    if (lower(v.substr(0, 6)) != "bytes ") return false;
    size_t i = 6;
    if (!digits(v, &i, s) || i >= v.size() || v[i++] != '-' || !digits(v, &i, e) || i >= v.size() || v[i++] != '/') return false;
    if (v.compare(i, std::string::npos, "*") == 0) { *total = -1; return *e >= *s; }
    return digits(v, &i, total) && i == v.size() && *e >= *s && *e < *total;
}

struct Xfer {
    CURL* h = nullptr;
    const Request* rq = nullptr;
    const Sink* sink = nullptr;
    Response* r = nullptr;
    bool ranged = false, checked = false;
    int64_t expect = -1;          // body bytes a valid 206 must have
    uint64_t got = 0;             // body bytes of a 2xx reply
    std::string fail;             // why we stopped it ourselves
    clock_type::time_point last;  // last progress, for the idle timeout
    curl_off_t dl = 0, ul = 0;
    z_stream z = {};              // set up while `coded`
    bool coded = false, ended = false;   // a gzip or deflate body; its end marker has been seen
    std::vector<unsigned char> plain;

    ~Xfer() { reset_coding(); }
    void reset_coding() {
        if (coded) inflateEnd(&z);
        coded = ended = false;
        z = {};
    }
    // All values of a comma-separated header, lower-cased, without "identity".
    std::vector<std::string> tokens(const char* name) const {
        std::vector<std::string> out;
        for (auto& h : r->headers) {
            if (h.first != name) continue;
            std::string v = lower(h.second) + ",", t;
            for (char c : v) {
                if (c == ',') {
                    if (!t.empty() && t != "identity") out.push_back(t);
                    t.clear();
                } else if (c != ' ' && c != '\t') t += c;
            }
        }
        return out;
    }

    bool cancelled() {
        if (!rq->cancel) return false;
        bool stop = true;   // a callback that throws stops the transfer too
        try { stop = rq->cancel(); } catch (...) {}
        if (stop) fail = "cancelled";
        return stop;
    }
    long status() const {
        long c = 0;
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &c);
        return c;
    }
    // Run once the final headers are in: before the first body byte, or at the end if there is none.
    bool check() {
        checked = true;
        if (rq->method == "HEAD") return true;
        for (auto& t : tokens("transfer-encoding"))
            if (t != "chunked") { fail = "unexpected Transfer-Encoding " + t; return false; }
        return check_range() && check_coding();
    }
    bool check_coding() {
        std::vector<std::string> enc = tokens("content-encoding");
        if (enc.empty()) return true;
        if (enc.size() > 1 || (enc[0] != "gzip" && enc[0] != "x-gzip" && enc[0] != "deflate")) {
            fail = "compressed body: cannot decode " + enc[0];
            return false;
        }
        if (inflateInit2(&z, 15 + 32) != Z_OK) { fail = "out of memory"; return false; }   // gzip or zlib
        coded = true;
        plain.resize(64 << 10);
        return true;
    }
    bool check_range() {
        if (!ranged) return true;
        long c = status();
        if (c < 200 || c >= 300) return true;
        bool whole = rq->range_from == 0 && rq->range_to < 0;
        if (c == 200 && whole) return true;
        if (c != 206) { fail = "range: server ignored Range (HTTP " + std::to_string(c) + ")"; return false; }
        std::vector<std::string> enc = tokens("content-encoding");
        if (!enc.empty()) { fail = "range: compressed partial reply (" + enc[0] + ")"; return false; }
        std::string cr = r->header("content-range");
        int64_t s = 0, e = 0, total = 0;
        bool ok = parse_content_range(cr, &s, &e, &total) && s == rq->range_from;
        if (ok) {
            if (rq->range_to < 0) ok = total < 0 || e == total - 1;
            else ok = e == rq->range_to || (e < rq->range_to && total >= 0 && e == total - 1);
        }
        if (!ok) { fail = "range: bad Content-Range \"" + cr + "\""; return false; }
        expect = e - s + 1;
        return true;
    }
    // Body bytes, already decoded.
    bool deliver(const char* p, size_t len) {
        long c = status();
        if (c >= 200 && c < 300) {
            if (expect >= 0 && got + len > (uint64_t)expect) { fail = "range: body longer than Content-Range"; return false; }
            got += len;
            if (*sink) {
                if (!(*sink)(p, len)) { fail = "aborted by sink"; return false; }
            } else r->body.append(p, len);
        } else {
            size_t take = len;
            if (*sink) take = std::min(len, kErrorBodyCap - std::min(kErrorBodyCap, r->body.size()));
            r->body.append(p, take);
        }
        return true;
    }
    bool inflate_piece(char* p, size_t len) {
        z.next_in = reinterpret_cast<Bytef*>(p);
        z.avail_in = (uInt)len;
        for (;;) {
            if (ended) {
                if (!z.avail_in) return true;
                inflateReset(&z);   // gzip files may be several members end to end
                ended = false;
            }
            z.next_out = plain.data();
            z.avail_out = (uInt)plain.size();
            int rc = inflate(&z, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) { fail = "compressed body is damaged"; return false; }
            size_t n = plain.size() - z.avail_out;
            if (n && !deliver(reinterpret_cast<char*>(plain.data()), n)) return false;
            if (rc == Z_STREAM_END) ended = true;
            else if ((!z.avail_in && z.avail_out) || (rc == Z_BUF_ERROR && !n)) return true;   // needs more
        }
    }
};

size_t on_header(char* p, size_t size, size_t n, void* ud) {
    Xfer& x = *static_cast<Xfer*>(ud);
    size_t len = size * n;
    try {
        std::string line(p, len);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        x.last = clock_type::now();
        if (line.compare(0, 5, "HTTP/") == 0) {   // a new reply: 100 Continue, redirect or the final one
            x.r->headers.clear();
            x.r->body.clear();
            x.reset_coding();
            x.checked = false;
            x.expect = -1;
            x.got = 0;
            return len;
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) return len;
        size_t a = line.find_first_not_of(" \t", colon + 1), b = line.find_last_not_of(" \t");
        x.r->headers.emplace_back(lower(line.substr(0, colon)),
                                  a == std::string::npos ? std::string() : line.substr(a, b - a + 1));
    } catch (...) { x.fail = "out of memory"; return 0; }
    return len;
}

size_t on_body(char* p, size_t size, size_t n, void* ud) {
    Xfer& x = *static_cast<Xfer*>(ud);
    size_t len = size * n;
    try {
        if (!x.checked && !x.check()) return 0;
        if (!(x.coded ? x.inflate_piece(p, len) : x.deliver(p, len))) return 0;
        x.last = clock_type::now();   // time spent in the sink is not the server's
    } catch (...) { x.fail = "exception while receiving"; return 0; }
    return len;
}

// libcurl calls this at least about once a second, data or not.
int on_progress(void* ud, curl_off_t, curl_off_t dl, curl_off_t, curl_off_t ul) {
    Xfer& x = *static_cast<Xfer*>(ud);
    auto now = clock_type::now();
    if (x.cancelled()) return 1;
    if (dl != x.dl || ul != x.ul) { x.dl = dl; x.ul = ul; x.last = now; }
    else if (x.rq->timeout_s > 0 && now - x.last > std::chrono::seconds(x.rq->timeout_s)) {
        x.fail = "timed out: nothing received for " + std::to_string(x.rq->timeout_s) + " s";
        return 1;
    }
    return 0;
}
}   // namespace

struct Client::Impl {
    CURL* h = nullptr;
    ~Impl() { if (h) curl_easy_cleanup(h); }
};

Client::Client() : impl(new Impl) {}
Client::~Client() = default;

Response Client::fetch(const Request& rq, const Sink& sink) {
    Response r;
    bool bad = rq.url.empty() || has_crlf(rq.url) || rq.method.empty() || has_crlf(rq.method) ||
               rq.method.find(' ') != std::string::npos;
    for (auto& h : rq.headers)
        bad = bad || h.first.empty() || has_crlf(h.first) || has_crlf(h.second) || h.first.find(':') != std::string::npos;
    if (bad || (rq.range_from >= 0 && rq.range_to >= 0 && rq.range_to < rq.range_from)) {
        r.error = "bad request";
        return r;
    }
    if (!global_init()) { r.error = "libcurl did not start"; return r; }
    if (!impl->h) impl->h = curl_easy_init();   // reused: connections, TLS sessions, DNS and cookies
    CURL* h = impl->h;
    if (!h) { r.error = "libcurl: no handle"; return r; }

    Xfer x;
    x.h = h; x.rq = &rq; x.sink = &sink; x.r = &r;
    x.ranged = rq.range_from >= 0 && rq.method != "HEAD";
    x.last = clock_type::now();
    if (x.cancelled()) { r.error = x.fail; return r; }

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_URL, rq.url.c_str());
    bool https = lower(rq.url.substr(0, 6)) == "https:";
    curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, https ? "https" : "http,https");
    curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h, CURLOPT_MAXREDIRS, 20L);
    curl_easy_setopt(h, CURLOPT_COOKIEFILE, "");   // cookies in memory, as an ephemeral NSURLSession

    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
    std::string ca;
    { std::lock_guard<std::mutex> g(g_ca_mu); ca = g_ca_file; }
    if (!ca.empty()) {   // then this file is the only source of trust
        curl_easy_setopt(h, CURLOPT_CAINFO, ca.c_str());
        curl_easy_setopt(h, CURLOPT_CAPATH, nullptr);
        curl_easy_setopt(h, CURLOPT_PROXY_CAINFO, ca.c_str());
        curl_easy_setopt(h, CURLOPT_PROXY_CAPATH, nullptr);
    }
#ifdef __ANDROID__
    // For http: too, which may redirect to https:. Held until the handle is reset: curl gets the bytes, not a copy.
    std::shared_ptr<const std::string> certs;
    if (ca.empty() && (certs = folder_certs())) {
        curl_blob blob{const_cast<char*>(certs->c_str()), certs->size() + 1, CURL_BLOB_NOCOPY};   // with its NUL
        curl_easy_setopt(h, CURLOPT_CAINFO_BLOB, &blob);
        curl_easy_setopt(h, CURLOPT_PROXY_CAINFO_BLOB, &blob);
        curl_easy_setopt(h, CURLOPT_CAINFO, nullptr);
        curl_easy_setopt(h, CURLOPT_CAPATH, nullptr);
        curl_easy_setopt(h, CURLOPT_PROXY_CAINFO, nullptr);
        curl_easy_setopt(h, CURLOPT_PROXY_CAPATH, nullptr);
    }
#endif

    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, (long)std::max(rq.timeout_s, 0));
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, &x);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, &x);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, &x);
    curl_easy_setopt(h, CURLOPT_BUFFERSIZE, 256L << 10);
    // A plain client name; a User-Agent in Request::headers replaces it.
    std::string agent = std::string("curl/") + curl_version_info(CURLVERSION_NOW)->version;
    curl_easy_setopt(h, CURLOPT_USERAGENT, agent.c_str());

    bool body = !rq.body.empty() || rq.method == "POST";
    if (rq.method == "HEAD") curl_easy_setopt(h, CURLOPT_NOBODY, 1L);
    else if (body) {
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)rq.body.size());
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, rq.body.data());
        // Plain POST is left to libcurl so that 301/302/303 turn it into GET, as NSURLSession does.
        if (rq.method != "POST") curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, rq.method.c_str());
    } else if (rq.method != "GET") curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, rq.method.c_str());

    curl_slist* list = nullptr;
    bool listed = true;
    auto add = [&](const std::string& line) {
        curl_slist* n = curl_slist_append(list, line.c_str());
        if (n) list = n; else listed = false;
    };
    for (auto& h2 : rq.headers) add(h2.second.empty() ? h2.first + ";" : h2.first + ": " + h2.second);
    if (body) add("Expect:");
    if (rq.range_from >= 0) {
        add("Range: bytes=" + std::to_string(rq.range_from) + "-" +
            (rq.range_to >= 0 ? std::to_string(rq.range_to) : std::string()));
    }
    bool asks = rq.compressed && rq.range_from < 0;
    bool own = false;   // the caller wrote its own Accept-Encoding
    for (auto& h2 : rq.headers) own = own || lower(h2.first) == "accept-encoding";
    if (rq.range_from >= 0 || !own) add(asks ? "Accept-Encoding: gzip" : "Accept-Encoding: identity");
    curl_easy_setopt(h, CURLOPT_HTTP_CONTENT_DECODING, 0L);   // inflate_piece does it
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, list);

    CURLcode rc = listed ? curl_easy_perform(h) : CURLE_OUT_OF_MEMORY;
    long status = x.status();
    if (rc == CURLE_OK) {
        if (!x.checked) x.check();
        if (x.fail.empty() && x.expect >= 0 && x.got != (uint64_t)x.expect) x.fail = "range: body shorter than Content-Range";
        if (x.fail.empty() && x.coded && !x.ended && status != 204 && status != 304) x.fail = "compressed body cut short";
    }
    curl_easy_reset(h);   // drops every pointer to this call's locals before the handle outlives them
    curl_slist_free_all(list);

    if (rc != CURLE_OK || !x.fail.empty()) {
        r.status = 0;
        r.body.clear();
        r.error = !x.fail.empty() ? x.fail : std::string(errbuf[0] ? errbuf : curl_easy_strerror(rc));
    } else r.status = status;
    return r;
}

void set_ca_file(const std::string& pem_path) {
    std::lock_guard<std::mutex> g(g_ca_mu);
    g_ca_file = pem_path;
}
}
#endif
