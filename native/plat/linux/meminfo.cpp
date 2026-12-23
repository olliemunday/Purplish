// T03 stub for plat/meminfo.h. Owner: T21.
#include "plat/meminfo.h"
#include "plat/linux/stub.h"

namespace plat {
bool mem_info(MemInfo*) { PLAT_STUB_ONCE("T21"); return false; }
void set_ram_limit(uint64_t) { PLAT_STUB_ONCE("T21"); }
}
