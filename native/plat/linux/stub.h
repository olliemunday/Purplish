// For the T03 skeleton stubs only. Each stub file is replaced whole by the task it names.
#pragma once
#include <cerrno>
#include <cstdio>
#include <cstdlib>

// Work that cannot be skipped: stop, naming the task that owns it.
#define PLAT_STUB_ABORT(task) do { fprintf(stderr, "[stub] %s: not implemented on this host yet (port task " task ")\n", __func__); abort(); } while (0)
// A missing feature the caller copes with: say so once, then fail.
#define PLAT_STUB_ONCE(task) do { static bool said_; if (!said_) { said_ = true; fprintf(stderr, "[stub] %s: not available (port task " task ")\n", __func__); } errno = ENOSYS; } while (0)
