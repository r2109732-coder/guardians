// trace.cpp - a diagnostic for the game's imports (GUARDIANS_TRACE=1): each import goes through a thunk that records the
// call (function, thread, caller) in a ring and checks the process heap first; the first time the heap fails the
// check, the log gets the calls before it (the heap broke after the oldest of them that still passed). Slow: for
// finding heap corruption, not for play. GUARDIANS_TRACE_LOG=1 also logs each function's first calls.
#include "host.h"
#include <mutex>

struct TraceFn { std::string what; volatile LONG calls; };
static std::vector<TraceFn *> g_fns;
struct Rec { uint32_t fn, tid; uint64_t ra; double t; };
static Rec g_ring[64];
static volatile LONG64 g_pos;
static volatile LONG g_broken;
static std::mutex g_lock;

bool trace_on() {
    static int on = -1;
    if (on < 0) { wchar_t v[8]; on = GetEnvironmentVariableW(L"GUARDIANS_TRACE", v, 8) && v[0] == L'1'; if (on) hlog("trace: ON (imports traced, the heap checked at each call)"); }
    return on == 1;
}
static bool trace_log() {
    static int on = -1;
    if (on < 0) { wchar_t v[8]; on = GetEnvironmentVariableW(L"GUARDIANS_TRACE_LOG", v, 8) && v[0] == L'1'; }
    return on == 1;
}
static std::string ra_str(uint64_t ra) {
    Image *im = find_image(ra);
    char b[96];
    if (im) snprintf(b, sizeof b, "%s+0x%llx", im->name.c_str(), (unsigned long long)(ra - (uint64_t)im->base));
    else snprintf(b, sizeof b, "0x%llx", (unsigned long long)ra);
    return b;
}
extern "C" void trace_enter(uint64_t id, uint64_t ra) {
    if (g_broken) return;
    TraceFn *f = g_fns[id];
    LONG n = InterlockedIncrement(&f->calls);
    if (trace_log() && n <= 2) hlog("trace: %s (call %ld) from %s, thread %lu", f->what.c_str(), n, ra_str(ra).c_str(), GetCurrentThreadId());
    if (!HeapValidate(GetProcessHeap(), 0, NULL)) {
        if (InterlockedExchange(&g_broken, 1) == 0) {
            hlog("trace: THE HEAP FAILS ITS CHECK entering %s from %s (thread %lu); the calls before (oldest first):", f->what.c_str(),
                 ra_str(ra).c_str(), GetCurrentThreadId());
            LONG64 p = g_pos;
            for (LONG64 i = p - 64; i < p; i++) {
                if (i < 0) continue;
                Rec r = g_ring[i & 63];
                hlog("trace:   %9.3f thread %5u %s from %s", r.t, r.tid, g_fns[r.fn]->what.c_str(), ra_str(r.ra).c_str());
            }
        }
        return;
    }
    LONG64 i = InterlockedIncrement64(&g_pos) - 1;
    g_ring[i & 63] = {(uint32_t)id, GetCurrentThreadId(), ra, now_s()};
}

// the thunk: keeps the four argument registers and xmm0-3, calls trace_enter(id, return address), jumps to the target
static uint8_t *g_mem, *g_end;
void *trace_wrap(const std::string &what, void *target) {
    if (!trace_on() || !target) return target;
    std::lock_guard<std::mutex> g(g_lock);
    if (!g_mem || g_mem + 160 > g_end) {
        g_mem = (uint8_t *)VirtualAlloc(NULL, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        g_end = g_mem + (1 << 20);
    }
    uint64_t id = g_fns.size();
    g_fns.push_back(new TraceFn{what, 0});
    uint8_t *p = g_mem;
    auto emit = [&](std::initializer_list<uint8_t> b) { for (uint8_t x : b) *p++ = x; };
    auto imm64 = [&](uint64_t v) { memcpy(p, &v, 8); p += 8; };
    emit({0x51, 0x52, 0x41, 0x50, 0x41, 0x51});                          // push rcx, rdx, r8, r9
    emit({0x48, 0x83, 0xec, 0x68});                                      // sub rsp, 0x68
    emit({0xf3, 0x0f, 0x7f, 0x44, 0x24, 0x20});                          // movdqu [rsp+0x20], xmm0
    emit({0xf3, 0x0f, 0x7f, 0x4c, 0x24, 0x30});                          // movdqu [rsp+0x30], xmm1
    emit({0xf3, 0x0f, 0x7f, 0x54, 0x24, 0x40});                          // movdqu [rsp+0x40], xmm2
    emit({0xf3, 0x0f, 0x7f, 0x5c, 0x24, 0x50});                          // movdqu [rsp+0x50], xmm3
    emit({0x48, 0x8b, 0x94, 0x24, 0x88, 0x00, 0x00, 0x00});              // mov rdx, [rsp+0x88] (the return address)
    emit({0x48, 0xb9}); imm64(id);                                       // mov rcx, id
    emit({0x48, 0xb8}); imm64((uint64_t)&trace_enter);                   // mov rax, trace_enter
    emit({0xff, 0xd0});                                                  // call rax
    emit({0xf3, 0x0f, 0x6f, 0x44, 0x24, 0x20});                          // movdqu xmm0, [rsp+0x20]
    emit({0xf3, 0x0f, 0x6f, 0x4c, 0x24, 0x30});
    emit({0xf3, 0x0f, 0x6f, 0x54, 0x24, 0x40});
    emit({0xf3, 0x0f, 0x6f, 0x5c, 0x24, 0x50});
    emit({0x48, 0x83, 0xc4, 0x68});                                      // add rsp, 0x68
    emit({0x41, 0x59, 0x41, 0x58, 0x5a, 0x59});                          // pop r9, r8, rdx, rcx
    emit({0x48, 0xb8}); imm64((uint64_t)target);                         // mov rax, target
    emit({0xff, 0xe0});                                                  // jmp rax
    void *r = g_mem;
    g_mem = (uint8_t *)(((uintptr_t)p + 15) & ~(uintptr_t)15);
    return r;
}
