#pragma once
// Persistent JIT block cache for 64-bit guests (cpu/jit_pcache.cpp).
#include <string>

namespace cpu {
// Loads `path` if valid for this build (blocks are then installed from it), else records into it. Called at each
// boot; "" = off for this boot. A later boot in the same process keeps a cache that is in use and still on disk,
// else starts over (e.g. after a reset).
void jit_pcache_init(const std::string& path);
// True while recording.
bool jit_pcache_recording();
// Reset while iOS runs: stops a recording without writing it (the .tmp file is deleted). A loaded cache stays mapped
// until the next boot (the caller may delete the file: the mapping stays valid).
void jit_pcache_discard();
// Ends recording (index written, file renamed into place) or prints the load/verify counts. Idempotent.
void jit_pcache_finish();
// App going to the background: finish recording only if it has run at least min_secs (else it goes on if the app
// comes back; a recording cut short by the app being killed is redone on the next boot).
void jit_pcache_checkpoint(double min_secs);
// Recording only: false = do not record the block being emitted on this thread (e.g. an app's task).
void jit_pcache_set_filter(bool (*filter)());
}  // namespace cpu
