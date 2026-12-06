#pragma once
// Persistent JIT block cache for 64-bit guests (cpu/jit_pcache.cpp).
#include <string>

namespace cpu {
// Loads `path` if valid for this build (blocks are then installed from it), else records into it.
void jit_pcache_init(const std::string& path);
// Ends recording (index written, file renamed into place) or prints the load/verify counts. Idempotent.
void jit_pcache_finish();
// App going to the background: finish recording only if it has run at least min_secs (else it goes on if the app
// comes back; a recording cut short by the app being killed is redone on the next boot).
void jit_pcache_checkpoint(double min_secs);
// Recording only: false = do not record the block being emitted on this thread (e.g. an app's task).
void jit_pcache_set_filter(bool (*filter)());
}  // namespace cpu
