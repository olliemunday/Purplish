// Debug: LX_PROF=<file>[,from,to]: samples every busy thread each 5 ms between those seconds and writes one line of
// addresses per sample (innermost first, module-relative for the program itself). tools/win-prof.py names and adds them up.
#include "plat/win/lx_int.h"

#include <tlhelp32.h>

#include <map>
#include <string>
#include <thread>
#include <vector>

namespace lx {
namespace {
struct Watched { HANDLE h; ULONG64 cycles; bool live; };

void sample_all(FILE* f, std::map<DWORD, Watched>& known, uint64_t self_base, uint64_t self_end, bool list) {
    if (list) {
        for (auto& k : known) k.second.live = false;
        HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 e;
        e.dwSize = sizeof e;
        for (BOOL ok = Thread32First(s, &e); ok; ok = Thread32Next(s, &e)) {
            if (e.th32OwnerProcessID != GetCurrentProcessId() || e.th32ThreadID == GetCurrentThreadId()) continue;
            auto it = known.find(e.th32ThreadID);
            if (it != known.end()) { it->second.live = true; continue; }
            HANDLE h = OpenThread(THREAD_ALL_ACCESS, FALSE, e.th32ThreadID);
            if (h) known[e.th32ThreadID] = {h, 0, true};
        }
        CloseHandle(s);
        for (auto it = known.begin(); it != known.end();) {
            if (it->second.live) ++it;
            else { CloseHandle(it->second.h); it = known.erase(it); }
        }
    }
    for (auto& k : known) {
        ULONG64 c = 0;
        if (!QueryThreadCycleTime(k.second.h, &c)) continue;
        const ULONG64 d = c - k.second.cycles;
        k.second.cycles = c;
        if (d < 2000000) continue;   // under about half a millisecond since the last look
        uint64_t pcs[32];
        int n = 0;
        if (SuspendThread(k.second.h) == (DWORD)-1) continue;
        CONTEXT x;
        x.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(k.second.h, &x)) {
            while (n < 32 && x.Rip) {
                pcs[n++] = x.Rip;
                DWORD64 base;
                PRUNTIME_FUNCTION r = RtlLookupFunctionEntry(x.Rip, &base, nullptr);
                if (!r) break;
                void* hd;
                DWORD64 est;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, x.Rip, r, &x, &hd, &est, nullptr);
            }
        }
        ResumeThread(k.second.h);
        fprintf(f, "%lu", k.first);
        for (int i = 0; i < n; i++) {
            HMODULE m = nullptr;
            char name[260];
            if (pcs[i] >= self_base && pcs[i] < self_end) fprintf(f, " %llx", (unsigned long long)(pcs[i] - self_base + 0x140000000ull));
            else if (GetModuleHandleExA(6, (LPCSTR)pcs[i], &m) && m && GetModuleFileNameA(m, name, 260)) {
                const char* b = strrchr(name, '\\');
                const char* t = b ? b + 1 : name;
                // the nearest export is good enough for system modules
                fprintf(f, " %s!%llx", t, (unsigned long long)(pcs[i] - (uint64_t)m));
            } else fprintf(f, " jit");
        }
        fputc('\n', f);
    }
}

struct Start {
    Start() {
        char* v = nullptr;
        size_t n = 0;
        if (_dupenv_s(&v, &n, "LX_PROF") || !v) return;
        std::string s = v;
        int from = 0, to = 1 << 30;
        const size_t c = s.find(',');
        if (c != std::string::npos) { sscanf(s.c_str() + c, ",%d,%d", &from, &to); s.resize(c); }
        std::thread([s, from, to] {
            FILE* f = fopen(s.c_str(), "w");
            if (!f) return;
            const uint64_t base = (uint64_t)GetModuleHandleW(nullptr);
            const auto* nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            Sleep((DWORD)from * 1000);
            std::map<DWORD, Watched> known;
            const ULONGLONG t0 = GetTickCount64();
            for (int i = 0; GetTickCount64() - t0 < (ULONGLONG)(to - from) * 1000; i++) { sample_all(f, known, base, base + nt->OptionalHeader.SizeOfImage, i % 20 == 0); Sleep(5); }
            fclose(f);
        }).detach();
    }
} g_start;
}  // namespace
}  // namespace lx