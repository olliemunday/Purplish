// pcprof: where the guest threads' host CPU time goes. A sampling profiler for the host app, off until asked.
//
// Touch <DIR>/pcprof (its contents: seconds to sample, default 10) and a thread samples, about once a millisecond,
// every guest thread (host threads named "<pid>.<exe>.<tid>") and writes <DIR>/pcprof.txt. DIR is $IOSUSER_PCPROF_DIR,
// else <HOME>/Documents. The trigger file is removed when sampling starts. Off (no trigger): one stat a second.
//
// Each running sample of a guest thread falls in one bucket (blocked samples are counted apart and left out of %):
//   a  guest block code: JIT code of a translated block (inline page-table walk and inline lookups included)
//   b  memory slow path: dynarmic memory trampolines (read/write/exclusive_memory_*, page_table_slow_path), plus host
//      code under the MemoryRead*/Write* / Exclusive* callbacks (and the faults they take)
//   c  dispatcher / lookup: run_code, return_to_dispatcher(+set_pc), fast_dispatch_fill, ticks helpers, plus host
//      code called from them that is not translation (block lookup)
//   d  translation: any host stack frame in the frontend (A32/A64 Translate, IR emitters), IR passes, backend emit /
//      regalloc / oaknut, block install / link / relink / invalidate, sys_icache_invalidate
//   e  host outside the JIT: host code under CallSVC / ExceptionRaised / ... (syscalls, Mach, IOKit, GL),
//      host calls made straight from block code, and host code with no JIT frame on the stack
// Host samples are told apart by a frame-pointer walk of the sampled thread (the JIT keeps X29), taken while the
// thread is suspended: the first frame inside the JIT pool says who called into the host, and the host function it
// entered (callback trampolines tail-branch, so a callback returns straight to its block) says what kind of callback
// it is. Blocked samples: every 16th tick also walks their stacks. Per thread then: the guest
// blocks with the most samples (entry PC, shared-cache space or the task's own, A32 / A64), the host leaf symbols per
// bucket, blocked stacks, dispatcher targets. A "raw" section lists every sampled block for tools/pcprof_sym.py,
// which names guest functions from the rootfs dyld shared cache. Other host threads: running samples by name.
// thread_suspend / thread_get_state stop each sampled thread for a moment: the app runs a little slower while on.
#ifndef __APPLE__
// Not ported: the sampler stops and reads other threads with Mach calls. Off Apple use `perf`.
void pcprof_start() {}
#else
#include "plat/thread.h"
#include <cctype>
#include <cxxabi.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <array>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

extern "C" void dynarmic_jit_resolve_pcs(const uintptr_t* pcs, size_t n, unsigned long long* desc_out, unsigned* off_out,
                                         unsigned char* shared_out);   // flags: bit 0 shared-cache space, bit 1 A64
extern "C" bool purplish_jit_pool_range(uintptr_t* rx, size_t* size);   // dual_map.cpp
extern "C" void dynarmic_a32_state_peek(const void* state, unsigned* pc, unsigned* lr, unsigned* upper);
extern "C" void dynarmic_a64_state_peek(const void* state, unsigned long long* pc, unsigned long long* lr);
extern "C" unsigned long long dynarmic_jit_far_links();
extern "C" bool ios_user_guest_image(int pid, uint32_t pc, char* name, size_t n, uint32_t* base);   // main.cpp

namespace {

struct ThreadInfo { thread_act_t port; std::string name; };
struct Peek { uintptr_t host; unsigned gpc, lr, upper; unsigned long long pc64, lr64; };

enum Bucket { kA, kBTramp, kBHost, kCJit, kCHost, kD, kESvc, kEBlock, kEHost, kJitUnknown, kNB };
const char* const kBucketName[kNB] = {
    "a  guest block code",
    "b  memory trampolines (JIT)",
    "b  memory callbacks (host, under a trampoline)",
    "c  dispatcher (JIT)",
    "c  lookup (host, under the dispatcher / Run entry)",
    "d  translation (frontend, IR opt, emit, link, icache)",
    "e  host under SVC / exception / CP15 guest-service callbacks (syscalls, Mach, IOKit, GL)",
    "e  host called straight from block code, other",
    "e  host, no JIT frame on the stack",
    "?  JIT code not resolved to a block / helper",
};

const char* const kHelper[] = {"run_code", "step_code", "return_to_dispatcher", "return_from_run_code",
    "read_memory_8", "read_memory_16", "read_memory_32", "read_memory_64", "read_memory_128",
    "wrapped_read_memory_8", "wrapped_read_memory_16", "wrapped_read_memory_32", "wrapped_read_memory_64", "wrapped_read_memory_128",
    "exclusive_read_memory_8", "exclusive_read_memory_16", "exclusive_read_memory_32", "exclusive_read_memory_64", "exclusive_read_memory_128",
    "write_memory_8", "write_memory_16", "write_memory_32", "write_memory_64", "write_memory_128",
    "wrapped_write_memory_8", "wrapped_write_memory_16", "wrapped_write_memory_32", "wrapped_write_memory_64", "wrapped_write_memory_128",
    "exclusive_write_memory_8", "exclusive_write_memory_16", "exclusive_write_memory_32", "exclusive_write_memory_64", "exclusive_write_memory_128",
    "call_svc", "exception_raised", "dc_raised", "ic_raised", "isb_raised", "get_cntpct", "add_ticks", "get_ticks_remaining", "page_table_slow_path", "return_to_dispatcher_set_pc", "fast_dispatch_fill", "exclusive_slow_path"};
constexpr unsigned kNHelper = sizeof kHelper / sizeof *kHelper;

// PreludeInfo index (dynarmic address_space.h) -> 0 memory, 1 dispatcher, 2 SVC / exception / counter
int helper_class(unsigned i) {
    if ((i >= 4 && i <= 33) || i == 42 || i == 45) return 0;
    if (i <= 3 || i == 40 || i == 41 || i == 43 || i == 44) return 1;
    return 2;
}

// Resolved JIT address -> bucket for a sample there (leaf) or for host code it called (caller)
Bucket jit_bucket(unsigned long long d, bool leaf) {
    if (!d) return leaf ? kJitUnknown : kEHost;
    if (!(d >> 63)) return leaf ? kA : kEBlock;
    const unsigned i = (unsigned)(d & 0xffff);
    const int c = i < kNHelper ? helper_class(i) : 2;
    if (c == 0) return leaf ? kBTramp : kBHost;
    if (c == 1) return leaf ? kCJit : kCHost;
    return kESvc;
}

// Host symbols (demangled) of translation work. A frame matching any of these puts the sample in d.
bool is_translation(const std::string& s) {
    static const char* const kPat[] = {"Dynarmic::A32::Translate", "Dynarmic::A64::Translate", "Dynarmic::A32::TranslatorVisitor",
        "Dynarmic::A64::TranslatorVisitor", "Dynarmic::A32::IREmitter", "Dynarmic::A64::IREmitter", "Dynarmic::IR::IREmitter",
        "Dynarmic::IR::Block::", "Dynarmic::IR::Inst::", "Dynarmic::Optimization::", "Dynarmic::Backend::Arm64::EmitIR<",
        "Dynarmic::Backend::Arm64::EmitArm64", "Dynarmic::Backend::Arm64::RegAlloc", "Dynarmic::Backend::Arm64::Argument",
        "Dynarmic::Backend::Arm64::FpsrManager", "oaknut::", "AddressSpace::Emit(", "AddressSpace::ParTranslate",
        "AddressSpace::ParInstall", "AddressSpace::ParBlock", "AddressSpace::FinishBlock", "AddressSpace::Link",
        "AddressSpace::RelinkForDescriptor", "AddressSpace::InvalidateBasicBlocks", "AddressSpace::ClearCache",
        "AddressSpace::InstallCached", "AddressSpace::MakeCodeGeneratorAt", "AddressSpace::AddChunk",
        "AddressSpace::RegisterNewBasicBlock", "AddressSpace::GenerateIR", "AddressSpace::InvalidateCacheRanges",
        "AddressSpace::GuestHash", "AddressSpace::RegisterCachedBlock", "sys_icache_invalidate", "sys_dcache_flush"};
    for (const char* p : kPat) if (s.find(p) != std::string::npos) return true;
    return false;
}
// Host function entered from JIT code (the frame nearest the JIT frame). Callback trampolines tail-branch to the
// host function (EmitCallTrampoline: LDR, BR), so its return address is the calling block, not the trampoline:
// the callee's name tells the kind. 3 memory callback, 4 SVC / exception, 5 ticks, 0 other.
int entry_class(const std::string& s) {
    static const char* const kMem[] = {"::MemoryRead", "::MemoryWrite", "::ExclusiveRead", "::ExclusiveWrite", "::ExclusiveClear",
        "::IsReadOnlyMemory"};
    static const char* const kSvc[] = {"::CallSVC", "::ExceptionRaised", "::InterpreterFallback", "::DataCacheOperationRaised",
        "::InstructionCacheOperationRaised", "::InstructionSynchronizationBarrierRaised", "::GetCNTPCT", "::GetTPIDR",
        "::guest_service", "Coprocessor", "Cp15::"};
    for (const char* p : kMem) if (s.find(p) != std::string::npos) return 3;
    for (const char* p : kSvc) if (s.find(p) != std::string::npos) return 4;
    if (s.find("::AddTicks") != std::string::npos || s.find("::GetTicksRemaining") != std::string::npos) return 5;
    return 0;
}
// Leaf symbols of blocking kernel traps
bool is_wait_trap(const std::string& s) {
    if (s.rfind("libsystem_kernel.dylib ", 0) != 0) return false;
    static const char* const kPat[] = {" __psynch_cvwait", " __psynch_mutexwait", " __psynch_rw_", " mach_msg_trap", " mach_msg2_trap",
        " mach_msg_overwrite_trap", " __semwait_signal", " semaphore_wait_trap", " semaphore_timedwait_trap", " kevent", " __select",
        " poll", " __workq_kernreturn", " __ulock_wait", " __wait4", " __sigsuspend", " __pthread_kill", " swtch_pri", " thread_switch",
        " __disable_threadsignal", " __recvfrom", " __read_nocancel", " read", " __accept"};
    for (const char* p : kPat) {
        const size_t n = strlen(p);
        if (s.compare(22, n, p) == 0 && (s.size() == 22 + n || (!isalnum((unsigned char)s[22 + n]) && s[22 + n] != '_'))) return true;
    }
    return false;
}
// Host lookup work outside the dispatcher (Run entry): c
bool is_lookup(const std::string& s) {
    static const char* const kPat[] = {"AddressSpace::Get(", "AddressSpace::GetOrEmit", "AddressSpace::FindChunk",
        "AddressSpace::FillDispatchSite", "AddressSpace::Resolve(", "LookupCache", "AddressSpace::BlockSlot", "AddressSpace::DescriptorHash"};
    for (const char* p : kPat) if (s.find(p) != std::string::npos) return true;
    return false;
}

void list_threads(std::vector<ThreadInfo>& guest, std::vector<ThreadInfo>& host) {
    guest.clear();
    host.clear();
    thread_act_array_t th = nullptr;
    mach_msg_type_number_t n = 0;
    if (task_threads(mach_task_self(), &th, &n) != KERN_SUCCESS) return;
    const thread_act_t self = mach_thread_self();
    for (mach_msg_type_number_t i = 0; i < n; i++) {
        char nm[64] = {};
        if (pthread_t p = pthread_from_mach_thread_np(th[i])) pthread_getname_np(p, nm, sizeof nm);
        if (th[i] == self) { mach_port_deallocate(mach_task_self(), th[i]); continue; }
        // Guest threads: "<pid>.<exe>.<tid>" (cpu/ thread naming)
        if (nm[0] >= '0' && nm[0] <= '9' && strchr(nm, '.')) guest.push_back({th[i], nm});
        else host.push_back({th[i], nm[0] ? nm : "(unnamed)"});
    }
    mach_port_deallocate(mach_task_self(), self);
    vm_deallocate(mach_task_self(), (vm_address_t)th, n * sizeof(thread_act_t));
}

void drop_threads(std::vector<ThreadInfo>& v) {
    for (auto& t : v) mach_port_deallocate(mach_task_self(), t.port);
    v.clear();
}

// Stack of a thread: [0] PC, [1] LR, then return addresses up the frame-pointer chain. Done with the thread suspended
// and with Mach calls only (no malloc, no dyld lock: the stopped thread may hold either). Returns the frame count.
constexpr int kMaxFrames = 28;
constexpr uintptr_t kAddrMask = 0x00007fffffffffffull;   // 47-bit user VA: strips PAC bits (the JIT pool may sit above 64 GB)
int grab_stack(thread_act_t t, uintptr_t* st, uintptr_t* x28) {
#if defined(__arm64__) || defined(__aarch64__)
    if (thread_suspend(t) != KERN_SUCCESS) return 0;
    int n = 0;
    arm_thread_state64_t s;
    mach_msg_type_number_t c = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&s, &c) == KERN_SUCCESS) {
        *x28 = (uintptr_t)s.__x[28];
        st[n++] = (uintptr_t)arm_thread_state64_get_pc(s) & kAddrMask;
        st[n++] = (uintptr_t)arm_thread_state64_get_lr(s) & kAddrMask;
        uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(s);
        while (n < kMaxFrames && fp && !(fp & 7)) {
            uintptr_t fr[2] = {};
            vm_size_t got = 0;
            if (vm_read_overwrite(mach_task_self(), (vm_address_t)fp, sizeof fr, (vm_address_t)fr, &got) != KERN_SUCCESS) break;
            if (!fr[1]) break;
            st[n++] = fr[1] & kAddrMask;
            if (fr[0] <= fp) break;
            fp = fr[0];
        }
    }
    thread_resume(t);
    return n;
#else
    (void)t; (void)st; (void)x28;
    return 0;
#endif
}

std::string image_of(uintptr_t pc) {
    Dl_info d{};
    if (pc && dladdr((void*)pc, &d) && d.dli_fname) {
        const char* b = strrchr(d.dli_fname, '/');
        std::string r = b ? b + 1 : d.dli_fname;
        if (d.dli_sname) {
            int st = 0;
            char* dm = abi::__cxa_demangle(d.dli_sname, nullptr, nullptr, &st);
            r += " ";
            r += dm && !st ? dm : d.dli_sname;
            free(dm);
        }
        return r;
    }
    return "?";
}

std::string wait_stack(thread_act_t t, std::unordered_map<uintptr_t, std::string>& cache) {
    uintptr_t st[kMaxFrames], x28 = 0;
    const int nf = grab_stack(t, st, &x28);
    if (!nf) return "?";
    std::string out;
    int n = 0;
    for (int i = 0; i < nf; i++) {
        auto it = cache.find(st[i]);
        if (it == cache.end()) it = cache.emplace(st[i], image_of(st[i])).first;
        std::string nm = it->second;
        // System frames after the first: skip (the wait primitive is enough), keep our own frames
        if (n > 0 && (nm.rfind("libsystem_", 0) == 0 || nm.rfind("libc++", 0) == 0 || nm.rfind("libdispatch", 0) == 0)) continue;
        if (nm.size() > 90) nm.resize(90);
        if (!out.empty()) out += " < ";
        out += nm;
        if (++n >= 8) break;
    }
    return out;
}

// Host sample, classified once the JIT addresses are resolved: first JIT return address (0: none) + what the host
// frames inside it showed (1 translation, 2 lookup, 0 neither) + entry_class of the host function entered from JIT
// + leaf symbol.
using HostKey = std::tuple<uintptr_t, int, int, std::string, uintptr_t>;   // ..., host function entered from JIT (pc)

std::string gpc_str(unsigned long long d, bool a64) {
    char b[40];
    if (a64) snprintf(b, sizeof b, "%010llx ", d & ((1ull << 56) - 1));
    else snprintf(b, sizeof b, "%08x%s", (unsigned)(d & 0xffffffffull), (d >> 32) & 1 ? "T" : " ");
    return b;
}

void run(const std::string& out_path, int secs) {
    uintptr_t rx = 0;
    size_t size = 0;
    purplish_jit_pool_range(&rx, &size);
    const auto in_jit = [&](uintptr_t pc) { return pc >= rx && pc < rx + size; };
    std::unordered_map<std::string, std::unordered_map<uintptr_t, unsigned>> jit;   // thread -> host pc -> samples
    std::unordered_map<std::string, std::map<HostKey, unsigned>> hostk;            // thread -> host sample key -> samples
    std::unordered_map<std::string, unsigned> total, hostthr, blocked;
    std::unordered_map<std::string, std::vector<Peek>> peeks;
    std::unordered_map<std::string, std::unordered_map<std::string, unsigned>> waits;   // thread -> stack -> samples
    std::unordered_map<uintptr_t, std::string> img_cache;
    std::unordered_map<uintptr_t, int> cls_cache;   // host pc -> 1 translation, 2 lookup, 0
    std::unordered_map<uintptr_t, int> ent_cache;   // host pc -> entry_class
    std::unordered_map<uintptr_t, bool> trap_cache;   // host pc -> is_wait_trap
    unsigned at_trap = 0;
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(secs);
    auto refresh = std::chrono::steady_clock::now();
    std::vector<ThreadInfo> ths, others;
    list_threads(ths, others);
    unsigned ticks = 0;
    const auto sym = [&](uintptr_t pc) -> const std::string& {
        auto it = img_cache.find(pc);
        if (it == img_cache.end()) it = img_cache.emplace(pc, image_of(pc)).first;
        return it->second;
    };
    while (std::chrono::steady_clock::now() < end) {
        if (std::chrono::steady_clock::now() > refresh + std::chrono::milliseconds(500)) {
            drop_threads(ths);
            drop_threads(others);
            list_threads(ths, others);
            refresh = std::chrono::steady_clock::now();
        }
        for (auto& t : others) {   // other host threads: running or not (no stop)
            thread_basic_info_data_t bi;
            mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
            if (thread_info(t.port, THREAD_BASIC_INFO, (thread_info_t)&bi, &c) == KERN_SUCCESS && bi.run_state == TH_STATE_RUNNING)
                hostthr[t.name]++;
        }
        for (auto& t : ths) {
            // Only threads that are running now (a blocked thread's PC is its syscall: not CPU time).
            thread_basic_info_data_t bi;
            mach_msg_type_number_t c = THREAD_BASIC_INFO_COUNT;
            if (thread_info(t.port, THREAD_BASIC_INFO, (thread_info_t)&bi, &c) != KERN_SUCCESS) continue;
            if (bi.run_state != TH_STATE_RUNNING) {
                // Blocked (f): where (host stack, frame-pointer walk). Grouped by the first frames inside Purplish.
                // Only every 16th tick walks the stack (hundreds of blocked threads would slow the sampler down).
                blocked[t.name]++;
                if (!(ticks & 15)) waits[t.name][wait_stack(t.port, img_cache)]++;
                continue;
            }
            uintptr_t st[kMaxFrames], x28 = 0;
            const int nf = grab_stack(t.port, st, &x28);
            if (!nf || !st[0]) continue;
            if (!in_jit(st[0])) {
                // Runnable but its PC is at a blocking trap (just woken, or about to sleep): not CPU time, count as f
                auto w = trap_cache.find(st[0]);
                if (w == trap_cache.end()) w = trap_cache.emplace(st[0], is_wait_trap(sym(st[0]))).first;
                if (w->second) { blocked[t.name]++; at_trap++; continue; }
            }
            total[t.name]++;
            if (in_jit(st[0])) {
                jit[t.name][st[0]]++;
                // Guest state (X28 in JIT code): where a dispatcher sample is headed and LR; read both layouts, the
                // thread's arch is known only after the blocks are resolved
                if (x28 > 0x100000000ull && !(x28 & 7)) {
                    Peek p{st[0], 0, 0, 0, 0, 0};
                    dynarmic_a32_state_peek((const void*)x28, &p.gpc, &p.lr, &p.upper);
                    dynarmic_a64_state_peek((const void*)x28, &p.pc64, &p.lr64);
                    peeks[t.name].push_back(p);
                }
                continue;
            }
            uintptr_t jr = 0, ent_pc = 0;
            int cls = 0, ent = 0;
            for (int i = 0; i < nf; i++) {
                if (in_jit(st[i])) {
                    jr = st[i];
                    if (i > 0) {
                        ent_pc = st[i - 1];
                        auto e = ent_cache.find(st[i - 1]);
                        if (e == ent_cache.end()) e = ent_cache.emplace(st[i - 1], entry_class(sym(st[i - 1]))).first;
                        ent = e->second;
                    }
                    break;
                }
                auto it = cls_cache.find(st[i]);
                if (it == cls_cache.end()) {
                    const std::string& s = sym(st[i]);
                    it = cls_cache.emplace(st[i], is_translation(s) ? 1 : is_lookup(s) ? 2 : 0).first;
                }
                if (it->second == 1) cls = 1;
                else if (it->second == 2 && !cls) cls = 2;
            }
            hostk[t.name][HostKey{jr, cls, ent, sym(st[0]), ent_pc}]++;
        }
        ticks++;
        std::this_thread::sleep_for(std::chrono::microseconds(1000));
    }
    drop_threads(ths);
    drop_threads(others);

    // Resolve every JIT address seen (leaf PCs, return addresses, dispatcher peeks) in one go
    std::vector<uintptr_t> all;
    for (auto& [n, m] : jit) for (auto& [pc, k] : m) all.push_back(pc);
    for (auto& [n, m] : hostk) for (auto& [key, k] : m) if (std::get<0>(key)) all.push_back(std::get<0>(key));
    for (auto& [n, v] : peeks) for (auto& p : v) all.push_back(p.host);
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    struct R { unsigned long long desc; unsigned off; unsigned char fl; };
    std::unordered_map<uintptr_t, R> res;
    {
        std::vector<unsigned long long> d(all.size());
        std::vector<unsigned> o(all.size());
        std::vector<unsigned char> s(all.size());
        if (!all.empty()) dynarmic_jit_resolve_pcs(all.data(), all.size(), d.data(), o.data(), s.data());
        for (size_t i = 0; i < all.size(); i++) res[all[i]] = {d[i], o[i], s[i]};
    }

    // Buckets per thread
    std::unordered_map<std::string, std::array<unsigned, kNB>> bk;
    std::unordered_map<std::string, bool> is64;
    std::array<std::map<std::string, unsigned>, kNB> leafs;   // bucket -> host leaf symbol -> samples (all threads)
    std::array<std::map<std::string, unsigned>, kNB> entries;   // bucket -> host function entered from JIT -> samples
    for (auto& [name, m] : jit) {
        auto& b = bk[name];
        unsigned n64 = 0, n32 = 0;
        for (auto& [pc, k] : m) {
            const R& r = res[pc];
            b[jit_bucket(r.desc, true)] += k;
            if (r.desc) ((r.fl & 2) ? n64 : n32) += k;
            if (r.desc >> 63) leafs[jit_bucket(r.desc, true)][std::string("JIT ") + kHelper[std::min<unsigned>(r.desc & 0xffff, kNHelper - 1)]] += k;
        }
        is64[name] = n64 > n32;
    }
    for (auto& [name, m] : hostk) {
        auto& b = bk[name];
        for (auto& [key, k] : m) {
            const auto& [jr, cls, ent, leaf, ent_pc] = key;
            Bucket x = cls == 1 ? kD : jr ? jit_bucket(res[jr].desc, false) : cls == 2 ? kCHost : kEHost;
            if (x == kEBlock || (jr && !res[jr].desc)) x = ent == 3 ? kBHost : ent == 4 ? kESvc : ent == 5 ? kCHost : kEBlock;
            b[x] += k;
            leafs[x][leaf] += k;
            if (ent_pc) entries[x][sym(ent_pc)] += k;
        }
    }

    FILE* f = fopen(out_path.c_str(), "w");
    if (!f) return;
    fprintf(f, "pcprof: %d s, %u ticks, JIT pool %#lx +%#zx, far links so far %llu\n", secs, ticks, (unsigned long)rx, size,
            dynarmic_jit_far_links());
    std::vector<std::pair<unsigned, std::string>> byth;
    for (auto& [n, c] : total) byth.push_back({c, n});
    std::sort(byth.rbegin(), byth.rend());

    // Summary: all guest threads, then per thread (running samples; blocked = f, not in %)
    {
        std::array<unsigned, kNB> sum{};
        unsigned run_all = 0, blk_all = 0;
        for (auto& [c, name] : byth) { run_all += c; for (int i = 0; i < kNB; i++) sum[i] += bk[name][i]; }
        for (auto& [n, k] : blocked) blk_all += k;
        fprintf(f, "\n== buckets, all guest threads: %u running samples (= %.2f CPUs), f blocked/idle %u samples (not in %%; %u of "
                   "them runnable at a blocking trap)\n", run_all, ticks ? (double)run_all / ticks : 0.0, blk_all, at_trap);
        const auto pct = [&](unsigned v) { return run_all ? 100.0 * v / run_all : 0.0; };
        fprintf(f, "   A %5.1f%%   B %5.1f%%   C %5.1f%%   D %5.1f%%   E %5.1f%%   ? %5.1f%%\n", pct(sum[kA]),
                pct(sum[kBTramp] + sum[kBHost]), pct(sum[kCJit] + sum[kCHost]), pct(sum[kD]),
                pct(sum[kESvc] + sum[kEBlock] + sum[kEHost]), pct(sum[kJitUnknown]));
        for (int i = 0; i < kNB; i++) fprintf(f, "   %6u %5.1f%%  %s\n", sum[i], pct(sum[i]), kBucketName[i]);
        fprintf(f, "   per thread: running  A B C D E ?  (%%)\n");
        for (auto& [c, name] : byth) {
            auto& b = bk[name];
            const auto p = [&](unsigned v) { return c ? 100.0 * v / c : 0.0; };
            fprintf(f, "   %-34s %s %6u  %5.1f %5.1f %5.1f %5.1f %5.1f %5.1f\n", name.c_str(), !jit[name].empty() ? is64[name] ? "a64" : "a32" : "-  ", c, p(b[kA]),
                    p(b[kBTramp] + b[kBHost]), p(b[kCJit] + b[kCHost]), p(b[kD]), p(b[kESvc] + b[kEBlock] + b[kEHost]), p(b[kJitUnknown]));
        }
        fprintf(f, "   host leaf symbols per bucket (all guest threads, top 8 each)\n");
        for (int i = 1; i < kNB; i++) {
            if (leafs[i].empty()) continue;
            std::vector<std::pair<unsigned, std::string>> v;
            for (auto& [s, k] : leafs[i]) v.push_back({k, s});
            std::sort(v.rbegin(), v.rend());
            fprintf(f, "   [%s]\n", kBucketName[i]);
            for (size_t j = 0; j < v.size() && j < 8; j++) {
                std::string s = v[j].second;
                if (s.size() > 110) s.resize(110);
                fprintf(f, "     %6u %5.1f%%  %s\n", v[j].first, run_all ? 100.0 * v[j].first / run_all : 0.0, s.c_str());
            }
            std::vector<std::pair<unsigned, std::string>> ev;
            for (auto& [s, k] : entries[i]) ev.push_back({k, s});
            std::sort(ev.rbegin(), ev.rend());
            for (size_t j = 0; j < ev.size() && j < 4; j++) {
                std::string s = ev[j].second;
                if (s.size() > 104) s.resize(104);
                fprintf(f, "     %6u %5.1f%%  entered from JIT: %s\n", ev[j].first, run_all ? 100.0 * ev[j].first / run_all : 0.0, s.c_str());
            }
        }
        std::vector<std::pair<unsigned, std::string>> hv;
        unsigned hs = 0;
        for (auto& [n, k] : hostthr) { hv.push_back({k, n}); hs += k; }
        std::sort(hv.rbegin(), hv.rend());
        fprintf(f, "   other host threads (not guest): %u running samples (= %.2f CPUs), top 12\n", hs, ticks ? (double)hs / ticks : 0.0);
        for (size_t i = 0; i < hv.size() && i < 12; i++) fprintf(f, "     %6u  %s\n", hv[i].first, hv[i].second.c_str());
    }

    for (auto& [c, name] : byth) {
        const bool a64 = is64[name];
        unsigned js = 0;
        for (auto& [pc, k] : jit[name]) js += k;
        fprintf(f, "\n== %s (%s): %u running samples, %u in JIT code (%.0f%%)\n", name.c_str(), a64 ? "A64" : "A32", c, js,
                c ? 100.0 * js / c : 0.0);
        {
            std::map<std::string, unsigned> hi;   // host leaf image + symbol
            for (auto& [key, k] : hostk[name]) hi[std::get<3>(key)] += k;
            std::vector<std::pair<unsigned, std::string>> oi;
            for (auto& [img, k] : hi) oi.push_back({k, img});
            std::sort(oi.rbegin(), oi.rend());
            for (size_t i = 0; i < oi.size() && i < 15; i++) {
                std::string s = oi[i].second;
                if (s.size() > 110) s.resize(110);
                fprintf(f, "   host %5u %5.1f%%  %s\n", oi[i].first, 100.0 * oi[i].first / c, s.c_str());
            }
        }
        if (js) {
            std::map<std::pair<unsigned long long, unsigned char>, unsigned> byblock;   // block -> samples
            std::map<std::pair<unsigned long long, unsigned char>, unsigned> maxoff;   // block -> largest host offset sampled
            for (auto& [pc, k] : jit[name]) {
                const R& r = res[pc];
                byblock[{r.desc, r.fl}] += k;
                unsigned& m = maxoff[{r.desc, r.fl}];
                m = std::max(m, r.off);
            }
            std::vector<std::pair<unsigned, std::pair<unsigned long long, unsigned char>>> bb;
            for (auto& [k, v] : byblock) bb.push_back({v, k});
            std::sort(bb.rbegin(), bb.rend());
            fprintf(f, "   guest blocks: %zu (top 60; pc = block entry, T = Thumb)\n", bb.size());
            for (size_t i = 0; i < bb.size() && i < 60; i++) {
                const unsigned long long d = bb[i].second.first;
                const unsigned char fl = bb[i].second.second;
                if (!d) { fprintf(f, "   jit   %5u %5.1f%%  (not resolved)\n", bb[i].first, 100.0 * bb[i].first / c); continue; }
                if (d >> 63) {
                    const unsigned hi = (unsigned)(d & 0xffff);
                    fprintf(f, "   jit   %5u %5.1f%%  dynarmic helper %s (%s space)\n", bb[i].first, 100.0 * bb[i].first / c,
                            hi < kNHelper ? kHelper[hi] : "?", fl & 1 ? "shared" : "task");
                    continue;
                }
                char img[96] = "?";
                uint32_t base = 0;
                bool known = false;
                if (!(fl & 2)) known = ios_user_guest_image(atoi(name.c_str()), (uint32_t)d, img, sizeof img, &base);
                fprintf(f, "   guest %5u %5.1f%%  pc %s %-7s %s+%#x  (host +%#x max)\n", bb[i].first, 100.0 * bb[i].first / c,
                        gpc_str(d, fl & 2).c_str(), fl & 1 ? "shared" : "task", img, known ? (uint32_t)d - base : 0, maxoff[bb[i].second]);
            }
            // Every sampled block, for tools/pcprof_sym.py: raw <thread> <a32|a64> <s|t> <T 0|1> <pc> <samples> <image> <base>
            for (auto& [cnt, key] : bb) {
                const unsigned long long d = key.first;
                const unsigned char fl = key.second;
                if (!d || (d >> 63)) continue;
                char img[96] = "-";
                uint32_t base = 0;
                if (!(fl & 2) && !ios_user_guest_image(atoi(name.c_str()), (uint32_t)d, img, sizeof img, &base)) snprintf(img, sizeof img, "-");
                for (char* p = img; *p; p++) if (*p == ' ') *p = '_';
                fprintf(f, "   raw %s %s %s %d %llx %u %s %x\n", name.c_str(), fl & 2 ? "a64" : "a32", fl & 1 ? "s" : "t",
                        fl & 2 ? 0 : (int)((d >> 32) & 1), fl & 2 ? d & ((1ull << 56) - 1) : d & 0xffffffffull, cnt, img, base);
            }
        }
        {
            unsigned nw = 0;
            std::vector<std::pair<unsigned, std::string>> wv;
            for (auto& [k, v] : waits[name]) { wv.push_back({v, k}); nw += v; }
            std::sort(wv.rbegin(), wv.rend());
            fprintf(f, "   blocked samples: %u, stacks of %u (every 16th tick; top 12 host stacks)\n", blocked[name], nw);
            for (size_t i = 0; i < wv.size() && i < 12; i++) fprintf(f, "   wait  %5u  %s\n", wv[i].first, wv[i].second.c_str());
        }
        // Dispatcher samples: the guest PC each was headed to (the PC is stored before the jump to the dispatcher),
        // with its most common LR. Tells a missed direct link / RSB miss / plain indirect branch apart.
        std::vector<Peek>& pk = peeks[name];
        if (pk.empty()) continue;
        std::map<unsigned long long, std::pair<unsigned, std::map<unsigned long long, unsigned>>> tgt;   // target -> samples, lr -> n
        unsigned nd = 0;
        for (auto& p : pk) {
            if (res[p.host].desc != ((1ull << 63) | 2)) continue;   // return_to_dispatcher
            nd++;
            auto& e = tgt[a64 ? p.pc64 : p.gpc | (unsigned long long)(p.upper & 1) << 32];
            e.first++;
            e.second[a64 ? p.lr64 : p.lr]++;
        }
        std::vector<std::pair<unsigned, unsigned long long>> tv;
        for (auto& [k, v] : tgt) tv.push_back({v.first, k});
        std::sort(tv.rbegin(), tv.rend());
        fprintf(f, "   dispatcher targets: %u samples, %zu distinct (top 40; T = Thumb; lr = most common LR)\n", nd, tv.size());
        for (size_t i = 0; i < tv.size() && i < 40; i++) {
            unsigned long long lr = 0;
            unsigned lrn = 0;
            for (auto& [l, n] : tgt[tv[i].second].second) if (n > lrn) { lr = l; lrn = n; }
            if (a64) {
                fprintf(f, "   disp  %5u %5.1f%%  -> %010llx   lr %010llx (%u/%u)\n", tv[i].first, 100.0 * tv[i].first / c, tv[i].second,
                        lr, lrn, tv[i].first);
                fprintf(f, "   rawd %s a64 %llx 0 %u %llx\n", name.c_str(), tv[i].second, tv[i].first, lr);
                continue;
            }
            const unsigned g = (unsigned)tv[i].second;
            char img[96] = "?", limg[96] = "?";
            uint32_t base = 0, lbase = 0;
            const bool k1 = ios_user_guest_image(atoi(name.c_str()), g, img, sizeof img, &base);
            const bool k2 = ios_user_guest_image(atoi(name.c_str()), (unsigned)lr & ~1u, limg, sizeof limg, &lbase);
            fprintf(f, "   disp  %5u %5.1f%%  -> %08x%s %s+%#x   lr %08x %s+%#x (%u/%u)\n", tv[i].first, 100.0 * tv[i].first / c, g,
                    (tv[i].second >> 32) & 1 ? "T" : " ", img, k1 ? g - base : 0, (unsigned)lr, limg, k2 ? ((unsigned)lr & ~1u) - lbase : 0,
                    lrn, tv[i].first);
            fprintf(f, "   rawd %s a32 %x %d %u %x\n", name.c_str(), g, (int)((tv[i].second >> 32) & 1), tv[i].first, (unsigned)lr);
        }
    }
    fclose(f);
    fprintf(stderr, "[pcprof] wrote %s (%u ticks)\n", out_path.c_str(), ticks);
}

}  // namespace

// Started once the JIT pool is up (dual_map.cpp): polls for the trigger file every second.
void pcprof_start() {
    std::string dir;
    if (const char* d = getenv("IOSUSER_PCPROF_DIR"); d && *d) dir = d;
    else if (const char* h = getenv("HOME")) dir = std::string(h) + "/Documents";
    else return;
    const std::string trig = dir + "/pcprof", out = dir + "/pcprof.txt";
    std::thread([trig, out] {
        plat::set_thread_name("pcprof");
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            FILE* f = fopen(trig.c_str(), "r");
            if (!f) continue;
            int secs = 0;
            if (fscanf(f, "%d", &secs) != 1 || secs <= 0 || secs > 120) secs = 10;
            fclose(f);
            unlink(trig.c_str());
            fprintf(stderr, "[pcprof] sampling %d s\n", secs);
            run(out, secs);
        }
    }).detach();
}
#endif  // __APPLE__
