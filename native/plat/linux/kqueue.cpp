// T03 stub for compat <sys/event.h>: no kqueue yet. Owner: T13.
#include <sys/event.h>
#include "plat/linux/stub.h"

extern "C" int kqueue(void) { PLAT_STUB_ONCE("T13"); return -1; }
extern "C" int kevent(int, const struct kevent*, int, struct kevent*, int, const struct timespec*) { PLAT_STUB_ONCE("T13"); return -1; }
extern "C" void plat_kqueue_fd_closed(int) {}   // every hostio::close comes here: must stay cheap
