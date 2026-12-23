// T03 stub for plat/plist.h. Owner: T11 (libplist).
#include "plat/plist.h"
#include "plat/linux/stub.h"

namespace plat::plist {
bool parse(const void*, size_t, Value*, std::string*) { PLAT_STUB_ABORT("T11"); }
bool write(const Value&, Format, std::string*, std::string*) { PLAT_STUB_ABORT("T11"); }
bool read_file(const std::string&, Value*, std::string*) { PLAT_STUB_ABORT("T11"); }
bool write_file(const std::string&, const Value&, Format, std::string*) { PLAT_STUB_ABORT("T11"); }
}
