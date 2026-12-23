// T03 stub for plat/alias.h. Owner: T20.
#include "plat/alias.h"
#include "plat/linux/stub.h"

namespace plat {
void* alias_alloc(size_t) { PLAT_STUB_ABORT("T20"); }
void* alias_view(void*, size_t) { PLAT_STUB_ABORT("T20"); }
bool alias_view_at(void*, void*, size_t) { PLAT_STUB_ABORT("T20"); }
void* alias_map_file(int, int64_t, size_t, bool) { PLAT_STUB_ABORT("T20"); }
void alias_unmap(void*, size_t) { PLAT_STUB_ABORT("T20"); }
bool alias_discard(void*, size_t) { PLAT_STUB_ABORT("T20"); }
const char* alias_method() { return "none (T20)"; }
}
