// OpenGL ES for ios-user: the host side of qemu-ios's GL device, without QEMU.
//
// The guest runs qemu-ios's replacement OpenGLES.framework (contrib/gles-public), which turns every
// GL/EAGL call into one coprocessor trap: `mcr p15, 3, Rt, c15, c15, 0`, Rt = guest address of a
// 52-byte qemu_call_t. Host::handle_call executes it on a host CGL context (legacy GL 2.1: ES 1.1
// fixed function forwarded, ES 2.0 GLSL translated to GLSL 1.20) and writes rendered IOSurface
// pixels straight into guest memory. CoreAnimation's normal swap then presents them through gfx/.
//
// Hook-up: gles/README.md. License: GPL-2.0-or-later (vendored from qemu-ios, vendor/COPYING).
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace gles {

// The calling task's address space, for one trap. Cheap to build on the stack in the cp15 hook.
struct GuestMemory {
    void* opaque = nullptr;
    // Copy len bytes between guest VA va and buf. Return 0 on success, -1 if any byte is unmapped.
    int (*rw)(void* opaque, uint32_t va, void* buf, size_t len, bool write) = nullptr;
    // Host pointer for the guest page holding va (va is page aligned), or nullptr if unmapped.
    // The pointer must stay valid while the page stays mapped: the renderer keeps it for the
    // lifetime of an IOSurface binding (like a GPU MMU) and writes frames through it.
    void* (*translate)(void* opaque, uint32_t va, bool write) = nullptr;
    // True once the calling guest task is being killed (ends a wait while the app is not active).
    const std::atomic<bool>* killed = nullptr;
    // The memory behind this task's IOSurface mapping at [va, va + len) (id: the surface, 0 to find it by the
    // address), with a reference that keeps it until unhold, as the GPU's own mapping does whatever the app
    // releases. *host is va's byte, contiguous for len; *serial names that memory and is never used again.
    // Null: va is not in a surface mapping (the pages are then found with translate). Both set or neither.
    void* (*hold)(void* opaque, uint32_t id, uint32_t va, uint32_t len, void** host, uint64_t* serial) = nullptr;
    void (*unhold)(void* hold) = nullptr;
#define GLES_HOST_HAS_HOLD 1
};

// qemu_call_t (contrib/armv6-toolchain/qemu-call.h), frozen at 52 bytes.
constexpr uint32_t kCallSize = 52;
constexpr uint32_t kCallGles = 0x140;   // args.gles = {slot, ctx, argc, spill, args[4]}
constexpr uint32_t kCallPing = 0x141;   // retval = 0x6a17c0de
constexpr uint32_t kCallHello = 0x142;  // args.ag.offset = protocol (1), args.ag.token = name-table CRC
constexpr int64_t kPingMagic = 0x6a17c0deLL;

class Host {
public:
    struct Config {
        bool trace = false;            // the renderer's [gles-*] trace lines on stderr
        bool assume_all_dirty = true;  // see mark_written
    };
    // One per process: gles-host.c is a single global renderer. Constructing a second aborts.
    explicit Host(Config cfg);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // The coprocessor trap. Reads the 52-byte call at guest_call, runs it, writes retval (offset
    // 36) and error (offset 44) back. Returns false if the call number is not a GL one (0x140..0x142)
    // or the struct is unreadable; the caller may then treat the mcr as a no-op. Thread-safe: calls
    // from any guest thread are serialised on one lock, and each makes its own host GL context
    // current on the calling host thread.
    bool handle_call(const GuestMemory& mem, uint32_t guest_call);

    // Guest code wrote [host, host+len) (host = a GuestMemory::translate pointer). With
    // assume_all_dirty off, only pages reported here are re-read into bound IOSurface textures.
    void mark_written(const void* host, size_t len);
    void set_assume_all_dirty(bool on);

    // Lazy flush (iOS 7 profile): glFlush leaves rendered IOSurfaces dirty, and writeback() at the swap
    // writes the swapped surface into guest memory once per frame. Off (default) = flush writes back.
    void set_lazy_flush(bool on);
    // Report GL_EXT_shader_framebuffer_fetch to the guest shim (when the host renderer can do it). Every real
    // iOS GPU of the era has it; iOS 7 CoreAnimation renders no backdrop blur (Control Center, Notification
    // Center, alerts) without it. Off = the capability answer every board was qualified with (none).
    void set_framebuffer_fetch(bool on);
    // The calling task's dirty surfaces at guest address `base` into guest memory (with that context
    // current on this thread). Returns how many contexts wrote. Thread-safe like handle_call.
    int writeback(const GuestMemory& mem, uint32_t base);

    // Drop every host context (guest reboot). Handles stay monotonic.
    void reset();
    // A guest task died: `opaque` is the GuestMemory::opaque its calls carried. The native contexts and
    // sharegroups it made and never deleted are deleted at the next call (any thread; takes no GL itself).
    void drop_owner(void* opaque);
    void dump_stats();  // per-slot call counts to stderr
};

}  // namespace gles

// iOS (EAGL host) only: 0 while the app is not active (handle_call blocks, in-flight calls drain and
// glFinish), 1 when active again. Call from the app's lifecycle notifications on the main thread.
extern "C" void gles_host_set_app_active(int active);
// Wake the calls blocked by the above, after a task was marked killed (GuestMemory::killed).
extern "C" void gles_host_wake_gate();
