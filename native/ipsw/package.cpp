// T03 stub for package building off Apple (Apple: package.mm, Foundation). Owner: T18.
#include "ipsw.h"
#include "plat/linux/stub.h"

namespace ipsw {
const Firmware* known_firmware(const std::string&) { PLAT_STUB_ABORT("T18"); }
std::string package_os_tag(const Firmware*) { PLAT_STUB_ABORT("T18"); }
bool package_ready(const std::string&) { PLAT_STUB_ABORT("T18"); }
bool launchd_overrides(const std::string&, const std::string&, std::string*) { PLAT_STUB_ABORT("T18"); }
PackageResult build_package(const PackageOptions&) { PLAT_STUB_ABORT("T18"); }
}
