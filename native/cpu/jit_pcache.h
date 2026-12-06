#pragma once
// Persistent JIT block cache for 64-bit guests (cpu/jit_pcache.cpp).
#include <string>

namespace cpu {
// Loads `path` if valid for this build (blocks are then installed from it), else records into it.
void jit_pcache_init(const std::string& path);
// Ends recording (index written, file renamed into place) or prints the load/verify counts. Idempotent.
void jit_pcache_finish();
// Recording only: false = do not record the block being emitted on this thread (e.g. an app's task).
void jit_pcache_set_filter(bool (*filter)());
}  // namespace cpu
