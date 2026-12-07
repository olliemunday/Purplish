// Mach semaphores (traps -33..-39, semaphore_create), __semwait_signal, and mk_timer ports
// that deliver real expiry messages from a host timer thread.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "kern/ipc/ipc.h"

namespace kern {

class Kernel;
struct Task;
struct Thread;

std::shared_ptr<ipc::KObject> make_host_kobject(Kernel& k, bool priv);
std::shared_ptr<ipc::KObject> make_task_kobject(Kernel& k, Task* t);
std::shared_ptr<ipc::KObject> make_thread_kobject(Kernel& k, Thread* t);

struct Semaphore : ipc::KObject {
    int64_t count = 0;
    int waiters = 0;
    bool terminated = false;   // semaphore_destroy: waiters wake with KERN_TERMINATED, later calls fail
    const char* kind() const override { return "semaphore"; }
    void handle(Kernel& k, Task& sender, std::unique_ptr<ipc::Message> msg) override;
};
ipc::PortRef new_semaphore(Kernel& k, int value);
// iOS 8 Mach voucher (xnu-2782 ipc_voucher): a kernel object with no attributes. host_create_mach_voucher hands one
// out; mach_voucher_* (5400-5404) report empty contents. Messages carrying vouchers have them dropped (kern/ipc).
struct Voucher : ipc::KObject {
    const char* kind() const override { return "voucher"; }
    void handle(Kernel& k, Task& sender, std::unique_ptr<ipc::Message> msg) override;
};
ipc::PortRef new_voucher(Kernel& k);

// All of these expect Ipc::mu held through `lk`.
int32_t sem_trap(Kernel& k, int num, std::unique_lock<std::mutex>& lk);
int semwait_signal(Kernel& k, uint32_t cond, uint32_t mutex, bool timeout, bool relative, int64_t sec, int32_t nsec);

class TimerService {
public:
    explicit TimerService(Kernel& k);
    ~TimerService();
    // Traps (Ipc::mu held).
    uint32_t create(Task& t);
    int32_t arm(Task& t, uint32_t name, uint64_t deadline);
    int32_t cancel(Task& t, uint32_t name, uint32_t result_addr);
    // Debug (dump_threads, Ipc::mu held): " armed +Nms" / " idle" for an mk_timer port, "" otherwise.
    std::string describe(const ipc::Port* p) const;

private:
    struct Timer { ipc::Port* port; std::weak_ptr<ipc::Port> ref; uint64_t deadline = 0; bool armed = false; };
    void loop();
    bool deliver_due(uint64_t now, uint64_t& next);   // Ipc::mu held; true if any fired
    Kernel& k_;
    std::map<ipc::Port*, Timer> timers_;
    std::condition_variable cv_;
    bool quit_ = false;
    std::thread th_;
};

}  // namespace kern
