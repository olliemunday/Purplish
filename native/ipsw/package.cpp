// Package building off Apple. The logic (firmware table, pruning, overlay, stamp) is package.mm, included here so it
// exists once; this file supplies what package.mm takes from Foundation. Apple builds compile package.mm only.
#include "ipsw.h"
#include "plat/plist.h"
#include <cstring>
#include <filesystem>
#include <functional>
#include <strings.h>
#include <vector>

namespace ipsw {
namespace {
namespace plist = plat::plist;

// GraphicsServices shm file: u32 LE length + binary plist.
bool gscap_file(const std::string& src, const std::string& ov, std::string* err) {
    plist::Value v;
    std::string bin, dir = ov + "/private/var/shm";
    if (!plist::read_file(src, &v) || !plist::write(v, plist::Format::Binary, &bin)) { *err = "cannot read GSCapabilities plist " + src; return false; }
    uint32_t n = (uint32_t)bin.size();
    std::string out = {(char)(n & 0xff), (char)((n >> 8) & 0xff), (char)((n >> 16) & 0xff), (char)(n >> 24)};
    out += bin;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    FILE* f = ec ? nullptr : fopen((dir + "/GSCapabilities").c_str(), "wb");
    bool ok = f && fwrite(out.data(), 1, out.size(), f) == out.size();
    if (f && fclose(f) != 0) ok = false;
    if (!ok) *err = "cannot write " + dir + "/GSCapabilities";
    return ok;
}
}

bool launchd_overrides(const std::string& rootfs, const std::string& ov, std::string* err) {
    plist::Value sv;
    if (!plist::read_file(rootfs + "/System/Library/CoreServices/SystemVersion.plist", &sv)) return true;
    const plist::Value* b = sv.get("ProductBuildVersion");
    if (!b || !(b->s.compare(0, 3, "11A") == 0 || b->s.compare(0, 3, "11B") == 0)) return true;
    std::string d = ov + "/private/var/db/launchd.db/com.apple.launchd", f = d + "/overrides.plist";
    plist::Value o;
    if (!plist::read_file(f, &o) || !o.is(plist::Value::Type::Dict)) o = plist::Value::dict();
    if (o.get("com.apple.wirelessproxd")) return true;
    plist::Value off = plist::Value::dict();
    off.set("Disabled", true);
    o.set("com.apple.wirelessproxd", off);
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    if (ec || !plist::write_file(f, o, plist::Format::Xml)) { if (err) *err = "cannot write " + f; return false; }
    return true;
}
} // namespace ipsw

#include "package.mm"
