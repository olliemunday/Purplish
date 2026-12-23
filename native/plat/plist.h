// Property lists without CoreFoundation. Implemented by T11: plat/linux/plist.cpp (libplist) and, on
// Apple, plat/darwin/plist.cpp (CoreFoundation, until outputs are proven identical).
// A Value is a plain copyable value (deep copy); not thread safe, use one per thread or lock.
// Errors: false with a message in *err; nothing throws.
#pragma once
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace plat::plist {
class Value {
public:
    enum class Type { Null, Bool, Integer, Real, Date, String, Data, Array, Dict };
    using Array = std::vector<Value>;
    using Dict = std::map<std::string, Value>;   // sorted keys, as CoreFoundation writes XML
    Type type = Type::Null;
    bool b = false;                 // Bool
    int64_t i = 0;                  // Integer
    double r = 0;                   // Real; Date as seconds since 2001-01-01 UTC (CFAbsoluteTime)
    std::string s;                  // String (UTF-8) or Data (raw bytes)
    Array a;
    Dict d;

    Value() = default;
    Value(bool v) : type(Type::Bool), b(v) {}
    Value(int v) : type(Type::Integer), i(v) {}
    Value(int64_t v) : type(Type::Integer), i(v) {}
    Value(double v) : type(Type::Real), r(v) {}
    Value(const char* v) : type(Type::String), s(v) {}
    Value(std::string v) : type(Type::String), s(std::move(v)) {}
    static Value data(const void* p, size_t n) { Value v; v.type = Type::Data; if (n) v.s.assign((const char*)p, n); return v; }
    static Value date(double since2001) { Value v; v.type = Type::Date; v.r = since2001; return v; }
    static Value array() { Value v; v.type = Type::Array; return v; }
    static Value dict() { Value v; v.type = Type::Dict; return v; }
    bool is(Type t) const { return type == t; }
    // Dict access: null / false when this is not a dict or the key is absent. set() makes a Null a dict.
    const Value* get(const std::string& k) const { auto it = d.find(k); return type == Type::Dict && it != d.end() ? &it->second : nullptr; }
    Value* get(const std::string& k) { auto it = d.find(k); return type == Type::Dict && it != d.end() ? &it->second : nullptr; }
    Value& set(const std::string& k, Value v) { if (type == Type::Null) type = Type::Dict; return d[k] = std::move(v); }
    bool erase(const std::string& k) { return type == Type::Dict && d.erase(k) > 0; }
    bool operator==(const Value& o) const { return type == o.type && b == o.b && i == o.i && r == o.r && s == o.s && a == o.a && d == o.d; }
};
enum class Format { Xml, Binary };
bool parse(const void* data, size_t n, Value* out, std::string* err = nullptr);   // XML or binary, detected
bool write(const Value& v, Format f, std::string* out, std::string* err = nullptr);   // Null cannot be written
bool read_file(const std::string& path, Value* out, std::string* err = nullptr);
bool write_file(const std::string& path, const Value& v, Format f, std::string* err = nullptr);   // atomic (rename)
}
