#pragma once
// R5b: raise-only host QoS for the guest's render-critical tasks (PERFORMANCE.md R5b).
//
// One class per guest task, never lowered: a guest task is either left at the host default or every
// one of its host threads goes to QOS_CLASS_USER_INTERACTIVE (mixed classes inside one task let a
// low-class spin-lock holder starve a high-class spinner: the T2 boot stall). A task is picked when
// one of its threads presents GL (the game, SpringBoard on iOS 4), composes the framebuffer
// (SwapEnd: backboardd on iOS 6, SpringBoard on iOS 4), or by name (backboardd, mediaserverd).
// Nothing is applied before the boot gate opens (SpringBoard exec + PURPLISH_QOS_GATE_S seconds, or
// the first GL present). A thread applies its task's class itself, at its next svc (Kernel::on_svc).
//
// Switches (Mac also IOSUSER_*): PURPLISH_QOS_RAISE 1 = on (default on iOS), 0 = old behaviour (default
// on the Mac). PURPLISH_QOS_SWITCH: swtch_pri / swtch / thread_switch go to the host Mach traps
// (depress, timed wait, hint handoff) instead of std::this_thread::yield (default = PURPLISH_QOS_RAISE).
// PURPLISH_QOS_GATE_S: seconds after SpringBoard's exec before raising (default 10).
//
// R5c, heat: once the gate is open, the threads of system daemons (executables outside /Applications and
// /var, except launchd, SpringBoard and the raised tasks) go to QOS_CLASS_UTILITY, so on the phone they run
// on the efficiency cores and leave the performance cores to the frame chain. Only once the boot work has
// settled (qos.cpp lower_watch: process CPU under 60% of a core for 5 s, or 300 s after SpringBoard). Still one class per task; a
// lowered task that gets picked later is raised (check()). PURPLISH_QOS_LOWER=0 turns it off (default =
// PURPLISH_QOS_RAISE).
#include <atomic>
#include <cstdint>

namespace kern {
class Kernel;
struct Task;
struct Thread;
}

namespace kern::qos {

bool raise_on();
bool switch_on();
bool lower_on();
extern std::atomic<uint32_t> g_epoch;   // bumped when the gate opens or a task is picked; 0 = nothing to do

void init(Kernel& k);                   // once at kernel start: GL present hook
void note_exe(Task& t);                 // exec / spawn: SpringBoard starts the gate clock
void note_swap();                       // gfx SwapEnd on the current guest thread: pick its task
void check(Thread& th);                 // on_svc slow path (th.qos_epoch != g_epoch): apply the task's class
void birth(Thread& th);                 // new host thread of a guest thread: start at the default class unless its task is raised
void host_thread_ui(const char* who);   // a host-only service thread (vsync loop) raises itself
void log_req(const char* fmt, ...) __attribute__((format(printf, 1, 2)));   // [qos-req], rate-limited

}  // namespace kern::qos
