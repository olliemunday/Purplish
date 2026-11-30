// Cooperative (ios-web) build only: what the core calls on the one-worker scheduler. Defined by
// the web glue (web/glue/), never by the native build.
#pragma once
#ifdef IOS_USER_COOPERATIVE
#include <cstdint>
#include <memory>

namespace sched { class Scheduler; }
namespace kern { struct Thread; }

namespace kern::coop {
sched::Scheduler& scheduler();
uint64_t now_ns();                                    // scheduler clock (steady ns)
void park(const void* key, uint64_t deadline_ns, uint8_t wait_point);   // current thread
void drop_hold(Thread* th);                          // thread gone: release what it held while parked
void hold_park(std::shared_ptr<void> hold);           // keep a hostio description alive while parked
void notify_key(const void* key);
void notify_all();
int darwin_errno(int host_errno);                     // host (musl) errno -> guest (Darwin)
int host_errno(int darwin_errno);                     // guest (Darwin) errno -> host (vfs results)
}  // namespace kern::coop
#endif
