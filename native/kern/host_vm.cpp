#include "kern/host_vm.h"

#ifdef __APPLE__
#include <mach/mach.h>
#else
#include "plat/alias.h"
#include <cerrno>
#include <cstring>
#endif
#include <cstdio>

// vm_* (not mach_vm_*): the iOS SDK has no mach_vm.h. vm_address_t is 64-bit on arm64.
namespace kern {

#ifdef __APPLE__
void* host_alias(void* src, size_t len) {
    vm_address_t d = 0;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &d, (vm_size_t)len, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                                (vm_address_t)src, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[mem] host_alias(%p, 0x%zx) failed: %d\n", src, len, kr);
        return nullptr;
    }
    return (void*)d;
}

bool host_alias_at(void* dst, void* src, size_t len) {
    vm_address_t d = (vm_address_t)dst;
    vm_prot_t cur, max;
    kern_return_t kr = vm_remap(mach_task_self(), &d, (vm_size_t)len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                (vm_address_t)src, FALSE, &cur, &max, VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) fprintf(stderr, "[mem] host_alias_at(%p, %p, 0x%zx) failed: %d\n", dst, src, len, kr);
    return kr == KERN_SUCCESS;
}

void* host_alloc(size_t len) {
    vm_address_t d = 0;
    return vm_allocate(mach_task_self(), &d, (vm_size_t)len, VM_FLAGS_ANYWHERE) == KERN_SUCCESS ? (void*)d : nullptr;
}

void host_unalias(void* p, size_t len) {
    if (p) vm_deallocate(mach_task_self(), (vm_address_t)p, (vm_size_t)len);
}
#else   // Linux, Android: plat/alias.h. Sources must be shared memory (host_alloc, alias_alloc, alias_map_file or a view).
void* host_alias(void* src, size_t len) {
    void* d = plat::alias_view(src, len);
    if (!d) fprintf(stderr, "[mem] host_alias(%p, 0x%zx) failed: %s\n", src, len, strerror(errno));
    return d;
}

bool host_alias_at(void* dst, void* src, size_t len) {
    const bool ok = plat::alias_view_at(dst, src, len);
    if (!ok) fprintf(stderr, "[mem] host_alias_at(%p, %p, 0x%zx) failed: %s\n", dst, src, len, strerror(errno));
    return ok;
}

void* host_alloc(size_t len) { return plat::alias_alloc(len); }

void host_unalias(void* p, size_t len) { plat::alias_unmap(p, len); }
#endif

}  // namespace kern
