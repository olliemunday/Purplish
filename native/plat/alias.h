// Host memory that can be mapped a second time. Implemented by T20 (plat/linux/alias.cpp).
// Apple keeps kern/host_vm.h (vm_remap); nothing here is defined there yet.
// Method (T02, confirmed on Linux and in an app on Android 11 and 16): MAP_SHARED|MAP_ANONYMOUS
// memory duplicated with mremap(p, 0, len, MREMAP_MAYMOVE), no fds; such an alias can be made
// executable. Fallback: ONE memfd pool addressed by offset (never one memfd per region).
// Rules callers must keep, in both:
//  - the source must be shared memory: alias_alloc, alias_map_file or a view of one (a private
//    mapping fails with EINVAL);
//  - alias ONE mapping at a time: a source range spanning two succeeds and then SIGBUSes in the second;
//  - a view inherits the source's protection (mprotect afterwards to change it);
//  - a page of the source later replaced with MAP_FIXED is not followed by existing views.
// All addresses, lengths and offsets are whole host pages (plat::page_size()). Failure: nullptr or
// false with a host errno. Thread safe; the caller owns every mapping and must not use it after unmap.
#pragma once
#include <cstddef>
#include <cstdint>

namespace plat {
void* alias_alloc(size_t len);                                // fresh zeroed RW shared memory
void* alias_view(void* src, size_t len);                      // second view of [src, src+len), anywhere
bool alias_view_at(void* dst, void* src, size_t len);         // same, replacing the mapping at dst (memory you own)
void* alias_map_file(int fd, int64_t off, size_t len, bool writable);   // MAP_SHARED file mapping, may be viewed
void alias_unmap(void* p, size_t len);                        // any of the above; partial unmap allowed
// Gives the physical pages of alias_alloc memory back (MADV_REMOVE / PUNCH_HOLE): every view reads
// zero afterwards. rw must be a WRITABLE view (Android refuses it through a read-only or execute
// one). Not for file mappings. (Private memory: use madvise(MADV_DONTNEED) directly.)
bool alias_discard(void* rw, size_t len);
const char* alias_method();                                   // "mremap" or "memfd", for the log
}
