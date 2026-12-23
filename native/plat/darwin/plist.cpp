// plat/plist.h over CoreFoundation. Owner: T11. The reference for plat/linux/plist.cpp.
// Very deeply nested input can overflow the stack inside CoreFoundation itself.
#include "plat/plist.h"

#include <CoreFoundation/CoreFoundation.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// Keyed-archive references: exported by CoreFoundation, not in the public headers.
extern "C" {
typedef const struct __CFKeyedArchiverUID* CFKeyedArchiverUIDRef;
CFTypeID _CFKeyedArchiverUIDGetTypeID(void);
uint32_t _CFKeyedArchiverUIDGetValue(CFKeyedArchiverUIDRef uid);
CFKeyedArchiverUIDRef _CFKeyedArchiverUIDCreate(CFAllocatorRef allocator, uint32_t value);
}

namespace plat::plist {
namespace {

constexpr int kMaxDepth = 512;
constexpr size_t kMaxNodes = 2'000'000, kMaxBytes = 256u << 20, kMaxFile = 256u << 20;

bool fail(std::string* err, const char* what) {
    if (err) *err = what;
    return false;
}

struct From {   // CF -> Value
    size_t nodes = 0, bytes = 0;
    const char* why = nullptr;
    bool bad(const char* w) { if (!why) why = w; return false; }

    bool string(CFStringRef s, std::string& out) {
        const CFRange all = CFRangeMake(0, CFStringGetLength(s));
        CFIndex n = 0;
        CFStringGetBytes(s, all, kCFStringEncodingUTF8, '?', false, nullptr, 0, &n);
        if ((bytes += n) > kMaxBytes) return bad("too much data");
        out.resize(n);
        if (n) CFStringGetBytes(s, all, kCFStringEncodingUTF8, '?', false, (UInt8*)out.data(), n, &n);
        return true;
    }
    bool value(CFTypeRef p, Value& v, int depth) {
        if (++nodes > kMaxNodes) return bad("too many objects");
        const CFTypeID t = CFGetTypeID(p);
        if (t == CFNullGetTypeID()) v = Value();
        else if (t == CFBooleanGetTypeID()) v = Value((bool)CFBooleanGetValue((CFBooleanRef)p));
        else if (t == CFNumberGetTypeID()) {
            const CFNumberRef n = (CFNumberRef)p;
            if (CFNumberIsFloatType(n)) {
                double r = 0;
                CFNumberGetValue(n, kCFNumberDoubleType, &r);
                v = Value(r);
            } else {
                int64_t i = 0;
                CFNumberGetValue(n, kCFNumberSInt64Type, &i);
                v = Value(i);
            }
        } else if (t == CFDateGetTypeID()) v = Value::date(CFDateGetAbsoluteTime((CFDateRef)p));
        else if (t == CFStringGetTypeID()) {
            v = Value("");
            return string((CFStringRef)p, v.s);
        } else if (t == CFDataGetTypeID()) {
            const size_t n = CFDataGetLength((CFDataRef)p);
            if ((bytes += n) > kMaxBytes) return bad("too much data");
            v = Value::data(CFDataGetBytePtr((CFDataRef)p), n);
        } else if (t == _CFKeyedArchiverUIDGetTypeID()) v = Value::uid(_CFKeyedArchiverUIDGetValue((CFKeyedArchiverUIDRef)p));
        else if (t == CFArrayGetTypeID()) {
            if (depth >= kMaxDepth) return bad("nested too deeply");
            v = Value::array();
            const CFIndex n = CFArrayGetCount((CFArrayRef)p);
            for (CFIndex k = 0; k < n; k++) {
                Value item;
                if (!value(CFArrayGetValueAtIndex((CFArrayRef)p, k), item, depth + 1)) return false;
                v.a.push_back(std::move(item));
            }
        } else if (t == CFDictionaryGetTypeID()) {
            if (depth >= kMaxDepth) return bad("nested too deeply");
            v = Value::dict();
            const CFIndex n = CFDictionaryGetCount((CFDictionaryRef)p);
            std::vector<const void*> keys(n), vals(n);
            CFDictionaryGetKeysAndValues((CFDictionaryRef)p, keys.data(), vals.data());
            for (CFIndex k = 0; k < n; k++) {
                if (CFGetTypeID(keys[k]) != CFStringGetTypeID()) return bad("dict key is not a string");
                std::string key;
                Value item;
                if (!string((CFStringRef)keys[k], key) || !value(vals[k], item, depth + 1)) return false;
                v.d[std::move(key)] = std::move(item);
            }
        } else return bad("unsupported object");
        return true;
    }
};

CFStringRef make_string(const std::string& s) {
    return CFStringCreateWithBytes(nullptr, (const UInt8*)s.data(), s.size(), kCFStringEncodingUTF8, false);
}

// Value -> CF, +1. Null on failure with *why set.
CFTypeRef to_cf(const Value& v, int depth, const char** why) {
    CFTypeRef r = nullptr;
    switch (v.type) {
    case Value::Type::Null: *why = "a null value cannot be written"; return nullptr;
    case Value::Type::Bool: r = CFRetain(v.b ? kCFBooleanTrue : kCFBooleanFalse); break;
    case Value::Type::Integer: r = CFNumberCreate(nullptr, kCFNumberSInt64Type, &v.i); break;
    case Value::Type::Real: r = CFNumberCreate(nullptr, kCFNumberDoubleType, &v.r); break;
    case Value::Type::Date: r = CFDateCreate(nullptr, v.r); break;
    case Value::Type::String: r = make_string(v.s); if (!r) *why = "string is not valid UTF-8"; return r;
    case Value::Type::Data: r = CFDataCreate(nullptr, (const UInt8*)v.s.data(), v.s.size()); break;
    case Value::Type::Uid:
        if (v.i < 0 || v.i > (int64_t)UINT32_MAX) { *why = "UID out of range"; return nullptr; }
        r = _CFKeyedArchiverUIDCreate(nullptr, (uint32_t)v.i);
        break;
    case Value::Type::Array: {
        if (depth >= kMaxDepth) { *why = "nested too deeply"; return nullptr; }
        CFMutableArrayRef a = CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
        for (const Value& c : v.a) {
            CFTypeRef item = to_cf(c, depth + 1, why);
            if (!item) { CFRelease(a); return nullptr; }
            CFArrayAppendValue(a, item);
            CFRelease(item);
        }
        return a;
    }
    case Value::Type::Dict: {
        if (depth >= kMaxDepth) { *why = "nested too deeply"; return nullptr; }
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        for (const auto& [k, c] : v.d) {
            CFStringRef key = make_string(k);
            CFTypeRef item = key ? to_cf(c, depth + 1, why) : nullptr;
            if (item) CFDictionarySetValue(d, key, item);
            else if (!key) *why = "string is not valid UTF-8";
            if (key) CFRelease(key);
            if (!item) { CFRelease(d); return nullptr; }
            CFRelease(item);
        }
        return d;
    }
    }
    if (!r) *why = "CoreFoundation could not create the value";
    return r;
}

} // namespace

bool parse(const void* data, size_t n, Value* out, std::string* err) {
    if (!data || !n) return fail(err, "empty input");
    if (n > kMaxFile) return fail(err, "plist too large");
    CFDataRef d = CFDataCreateWithBytesNoCopy(nullptr, (const UInt8*)data, n, kCFAllocatorNull);
    CFPropertyListFormat format = (CFPropertyListFormat)0;
    CFPropertyListRef p = CFPropertyListCreateWithData(nullptr, d, kCFPropertyListImmutable, &format, nullptr);
    CFRelease(d);
    if (!p) return fail(err, "not a property list");
    bool ok = false;
    From from;
    Value v;
    if (format != kCFPropertyListXMLFormat_v1_0 && format != kCFPropertyListBinaryFormat_v1_0) from.why = "not an XML or binary property list";
    else ok = from.value(p, v, 0);
    CFRelease(p);
    if (!ok) return fail(err, from.why);
    *out = std::move(v);
    return true;
}

bool write(const Value& v, Format f, std::string* out, std::string* err) {
    const char* why = nullptr;
    CFTypeRef p = to_cf(v, 0, &why);
    if (!p) return fail(err, why);
    CFDataRef d = CFPropertyListCreateData(nullptr, p, f == Format::Xml ? kCFPropertyListXMLFormat_v1_0 : kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    CFRelease(p);
    if (!d) return fail(err, "CoreFoundation could not write the property list");
    out->assign((const char*)CFDataGetBytePtr(d), CFDataGetLength(d));
    CFRelease(d);
    return true;
}

bool read_file(const std::string& path, Value* out, std::string* err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return fail(err, strerror(errno));
    std::string buf;
    char chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, f)) > 0 && buf.size() <= kMaxFile) buf.append(chunk, n);
    const bool ok = !ferror(f);
    fclose(f);
    if (!ok) return fail(err, "read failed");
    return parse(buf.data(), buf.size(), out, err);
}

bool write_file(const std::string& path, const Value& v, Format f, std::string* err) {
    std::string bytes;
    if (!write(v, f, &bytes, err)) return false;
    static std::atomic<unsigned> serial;
    const std::string tmp = path + ".tmp" + std::to_string(getpid()) + "." + std::to_string(serial++);
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) return fail(err, strerror(errno));
    struct stat st;
    if (!stat(path.c_str(), &st)) fchmod(fd, st.st_mode & 07777);   // a replaced file keeps its mode
    bool ok = true;
    for (size_t at = 0; ok && at < bytes.size();) {
        const ssize_t w = ::write(fd, bytes.data() + at, bytes.size() - at);
        if (w > 0) at += (size_t)w;
        else ok = w < 0 && errno == EINTR;
    }
    ok = !close(fd) && ok;
    if (ok && !rename(tmp.c_str(), path.c_str())) return true;
    const int e = errno;
    unlink(tmp.c_str());
    return fail(err, strerror(e));
}

} // namespace plat::plist
