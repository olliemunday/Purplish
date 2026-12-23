// T03 stub for plat/jitmem.h. Owner: T21.
#include "plat/jitmem.h"
#include "plat/linux/stub.h"

namespace plat {
bool jit_map(size_t, const void*, JitRegion*) { PLAT_STUB_ABORT("T21"); }
void jit_unmap(JitRegion&) { PLAT_STUB_ABORT("T21"); }
bool jit_discard(const JitRegion&, size_t, size_t) { PLAT_STUB_ABORT("T21"); }
}
