#include "host_devices.h"

#include <cstdlib>

#include "ipsw.h"

namespace purplish {
namespace {

Device from_row(const ipsw::Firmware& f) {
    Device d;
    d.os = f.profile;
    d.board = f.board;
    d.id = d.os + ":" + d.board;
    d.product = f.device;
    d.version = f.version;
    d.build = f.build;
    d.url = f.url;
    d.filename = f.filename;
    d.ipsw_size = f.size;
    // The OS's first row keeps the plain name; other boards add theirs (apprt/ios/main.mm pkg_dir_for).
    d.package = "ios" + ipsw::package_os_tag(&f) + "-ipsw";
    if (&f != ipsw::known_firmware(f.profile)) d.package += "-" + d.board;
    return d;
}

}  // namespace

std::vector<Device> devices() {
    size_t n = 0;
    const ipsw::Firmware* rows = ipsw::firmware_rows(&n);
    std::vector<Device> out;
    for (size_t i = 0; i < n; i++) out.push_back(from_row(rows[i]));
    return out;
}

bool find_device(const std::string& profile, Device* out) {
    const ipsw::Firmware* f = ipsw::known_firmware(profile);
    if (!f) return false;
    if (out) *out = from_row(*f);
    return true;
}

bool find_device_by_ipsw(const std::string& path, Device* out) {
    const std::string name = path.substr(path.find_last_of('/') + 1);
    for (const Device& d : devices())
        if (d.filename == name) {
            if (out) *out = d;
            return true;
        }
    return false;
}

int version_major(const Device& d) { return atoi(d.version.c_str()); }

}  // namespace purplish
