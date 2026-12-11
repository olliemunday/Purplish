// HTTP range-request BlockDev (macOS + iOS, NSURLSession, blocking).
#include "ipsw.h"
#import <Foundation/Foundation.h>
#include <cstring>
#include <mutex>

namespace ipsw {

namespace {
struct HttpDev : BlockDev {
    NSURLSession* session = nil;
    NSURL* url = nil;
    uint64_t sz = 0;
    // read-ahead window
    uint64_t win_off = 0;
    std::vector<uint8_t> win;
    static constexpr size_t WIN = 1 << 20;
    std::mutex mu;

    uint64_t size() const override { return sz; }

    bool fetch(uint64_t off, size_t len, std::vector<uint8_t>* out) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            @autoreleasepool {
                NSMutableURLRequest* rq = [NSMutableURLRequest requestWithURL:url];
                [rq setValue:[NSString stringWithFormat:@"bytes=%llu-%llu", off, off + len - 1] forHTTPHeaderField:@"Range"];
                rq.timeoutInterval = 60;
                dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                __block NSData* got = nil;
                __block NSInteger code = 0;
                [[session dataTaskWithRequest:rq completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
                    if (!e) { got = d; code = [(NSHTTPURLResponse*)r statusCode]; }
                    dispatch_semaphore_signal(sem);
                }] resume];
                dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
                if (got && code == 206 && got.length == len) {
                    out->assign((const uint8_t*)got.bytes, (const uint8_t*)got.bytes + got.length);
                    return true;
                }
                if (got && code == 200) return false;   // server ignores Range
            }
            [NSThread sleepForTimeInterval:0.5 * (attempt + 1)];
        }
        return false;
    }

    bool read(uint64_t off, void* buf, size_t len) override {
        if (off + len > sz) return false;
        std::lock_guard<std::mutex> g(mu);
        uint8_t* p = (uint8_t*)buf;
        while (len) {
            if (off < win_off || off >= win_off + win.size()) {
                size_t want = (size_t)std::min<uint64_t>(std::max<size_t>(WIN, len > WIN ? len : 0), sz - off);
                if (!fetch(off, want, &win)) return false;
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

long http_fetch(const std::string& urlstr, std::string* body, const char* user_agent) {
    @autoreleasepool {
        NSURL* url = [NSURL URLWithString:[NSString stringWithUTF8String:urlstr.c_str()]];
        if (!url) return 0;
        static NSURLSession* session = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
        NSMutableURLRequest* rq = [NSMutableURLRequest requestWithURL:url];
        rq.timeoutInterval = 30;
        if (user_agent) [rq setValue:[NSString stringWithUTF8String:user_agent] forHTTPHeaderField:@"User-Agent"];
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block long code = 0;
        __block NSData* got = nil;
        [[session dataTaskWithRequest:rq completionHandler:^(NSData* d, NSURLResponse* r, NSError* e) {
            if (!e && r) { code = (long)[(NSHTTPURLResponse*)r statusCode]; got = d; }
            dispatch_semaphore_signal(sem);
        }] resume];
        dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        if (body) body->assign(got ? (const char*)got.bytes : "", got ? got.length : 0);
        return code;
    }
}

DevPtr open_http(const std::string& urlstr, std::string* err) {
    @autoreleasepool {
        auto d = std::make_shared<HttpDev>();
        d->url = [NSURL URLWithString:[NSString stringWithUTF8String:urlstr.c_str()]];
        if (!d->url) { if (err) *err = "bad url"; return nullptr; }
        NSURLSessionConfiguration* cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.HTTPMaximumConnectionsPerHost = 1;
        d->session = [NSURLSession sessionWithConfiguration:cfg];
        // total size via a 1-byte range probe (Content-Range: bytes 0-0/TOTAL)
        NSMutableURLRequest* rq = [NSMutableURLRequest requestWithURL:d->url];
        [rq setValue:@"bytes=0-0" forHTTPHeaderField:@"Range"];
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block NSInteger code = 0; __block NSString* cr = nil;
        [[d->session dataTaskWithRequest:rq completionHandler:^(NSData*, NSURLResponse* r, NSError*) {
            if (r) { code = [(NSHTTPURLResponse*)r statusCode]; cr = [(NSHTTPURLResponse*)r valueForHTTPHeaderField:@"Content-Range"]; }
            dispatch_semaphore_signal(sem);
        }] resume];
        dispatch_semaphore_wait(sem, DISPATCH_TIME_FOREVER);
        if (code != 206 || !cr) { if (err) *err = "server does not support range requests (HTTP " + std::to_string((long)code) + ")"; return nullptr; }
        NSRange slash = [cr rangeOfString:@"/" options:NSBackwardsSearch];
        if (slash.location == NSNotFound) { if (err) *err = "no total size in Content-Range"; return nullptr; }
        d->sz = strtoull([[cr substringFromIndex:slash.location + 1] UTF8String], nullptr, 10);
        if (!d->sz) { if (err) *err = "unknown remote size"; return nullptr; }
        return d;
    }
}

} // namespace ipsw
