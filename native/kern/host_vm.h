// Host VM helpers without <mach/...> headers in the caller (their KERN_* macros clash with
// kern::ipc names). Used for guest memory entries (mach_make_memory_entry + mach_vm_map).
#pragma once
#include <cstddef>

namespace kern {
// A second host mapping of [src, src+len) that shares the same pages (mach_vm_remap with
// copy = FALSE). src and len must be host-page aligned. Returns null on failure.
void* host_alias(void* src, size_t len);
// The same at a fixed place: replaces the mapping at dst (host_alloc memory).
bool host_alias_at(void* dst, void* src, size_t len);
void host_unalias(void* p, size_t len);
// Fresh zero-filled host memory (len host-page aligned); freed with host_unalias.
void* host_alloc(size_t len);
}
