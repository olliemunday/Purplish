/*
 * gl_hold.h: a guest thread keeps its host GL context current after a GL call, on a host where a context is current
 * on one thread at a time (EGL: not Apple). These are the two things the core and the GL host tell each other; the
 * rule, and why it cannot deadlock, is in gles/src/egl_ctx.cpp.
 */
#pragma once

#ifndef __APPLE__
namespace glhold {
// Set while this thread keeps a context: lets it go. Called by this thread only.
inline thread_local void (*release)() = nullptr;
// How another thread makes this one come out of guest code (cpu::Cpu::poke). Set for the time of a guest GL call
// (main.cpp gles_service); a thread with none keeps nothing.
struct Poke {
    void (*fn)(void*) = nullptr;
    void* arg = nullptr;
};
inline thread_local Poke poke;
// This thread is out of guest code, or about to wait for something: it keeps no context. One test when it has none.
inline void drop() {
    if (__builtin_expect(release != nullptr, 0)) release();
}
}  // namespace glhold
#else
namespace glhold {
inline void drop() {}
}  // namespace glhold
#endif
