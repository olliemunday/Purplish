// The JIT code pool: one memory mapped twice, RW and RX. Implemented by T21 (plat/linux/jitmem.cpp),
// used by cpu/. Apple keeps cpu/dual_map.cpp; only jit_flush is defined there. T02 confirmed memfd
// with an RW and an RX view in an app on Android; memory is given back through the RW view.
// Failure: false with a host errno. jit_map / jit_unmap / jit_discard are not reentrant for one
// region (the caller holds its pool lock); jit_flush is thread safe.
#pragma once
#include <cstddef>

namespace plat {
struct JitRegion {
    void* rx = nullptr;   // execute view
    void* rw = nullptr;   // write view; rw - rx is constant over the region
    size_t size = 0;
};
// near_hint: place rx within branch range (+-128 MB preferred) of this code address; nullptr = anywhere.
// A hint only: success does not promise proximity.
bool jit_map(size_t size, const void* near_hint, JitRegion* out);
void jit_unmap(JitRegion& r);                                  // both views; r is zeroed
bool jit_discard(const JitRegion& r, size_t off, size_t len);  // give pages back (through rw); reads zero
// Make code written through rw visible to execution at rx (all cores' instruction caches).
inline void jit_flush(const void* rx, size_t len) {
    __builtin___clear_cache((char*)rx, (char*)rx + len);
}
}
