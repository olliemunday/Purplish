// Stand-in for ipsw/http_dev.cpp in the tests: the NDK has no libcurl, so this build reads local files only.
#include "ipsw.h"

namespace ipsw {
long http_fetch(const std::string&, std::string*, const char*) { return 0; }
DevPtr open_http(const std::string&, std::string* err) {
    if (err) *err = "no HTTP in this build (the NDK has no libcurl)";
    return nullptr;
}
}
