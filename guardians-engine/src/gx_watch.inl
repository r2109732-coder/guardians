// A one-shot data watch (diagnostic): a CPU data breakpoint on 4 bytes of one thread's memory, logging every write's
// instruction (module + offset), the value written and the game return addresses above it on that thread's stack.
// Included by gx_render.inl. Used to find who writes the tone mapper's -inf scale (cb2[0]) into its stack struct.
static volatile uint64_t g_watch_addr;
static volatile int32_t g_watch_hits;
static LONG CALLBACK watch_handler(EXCEPTION_POINTERS *e) {
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !g_watch_addr) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT *c = e->ContextRecord;
    static volatile int32_t seen;
    if (__atomic_add_fetch(&seen, 1, __ATOMIC_RELAXED) <= 4) hlog("own: watch: single step on thread %lu, Dr6 %llx", (unsigned long)GetCurrentThreadId(), (unsigned long long)c->Dr6);
    if (!(c->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    int32_t k = __atomic_add_fetch(&g_watch_hits, 1, __ATOMIC_RELAXED);
    const uint32_t v = *(const volatile uint32_t *)g_watch_addr;
    static volatile int32_t infs;
    c->Dr6 = 0;
    if (v != 0xff800000u && k > 4) return EXCEPTION_CONTINUE_EXECUTION;   // only -inf writes after the first few
    if (v == 0xff800000u && __atomic_add_fetch(&infs, 1, __ATOMIC_RELAXED) > 30) { c->Dr7 = 0; return EXCEPTION_CONTINUE_EXECUTION; }
    char at[64];
    where(c->Rip, at, sizeof at);
    char chain[256] = "";
    int m = 0, found = 0;
    const uint64_t *sp = (const uint64_t *)c->Rsp;
    for (int i = 0; i < 1024 && found < 12; i++) {
        if (!readable(sp + i, 8)) break;
        uint64_t r = sp[i];
        if (r >= g_game_lo && r < g_game_hi) { m += snprintf(chain + m, sizeof chain - m, " game+%llx", (unsigned long long)(r - g_game_lo)); found++; }
    }
    float f;
    memcpy(&f, &v, 4);
    hlog("own: watch %d: %llx written with %08x (%g) by %s; above:%s", k, (unsigned long long)g_watch_addr, v, f, at, chain);
    return EXCEPTION_CONTINUE_EXECUTION;
}
struct WatchReq { DWORD tid; uint64_t addr; };
static DWORD WINAPI watch_setter(void *p) {
    WatchReq *w = (WatchReq *)p;
    HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, w->tid);
    if (t) {
        SuspendThread(t);
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &c)) {
            c.Dr0 = w->addr;
            c.Dr7 = (c.Dr7 & ~0xf0003ull) | 1ull | (1ull << 16) | (3ull << 18);    // L0, write, 4 bytes
            c.Dr6 = 0;
            BOOL ok = SetThreadContext(t, &c);
            CONTEXT c2 = {};
            c2.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            GetThreadContext(t, &c2);
            hlog("own: watch set on thread %lu: %d; Dr0 %llx Dr7 %llx", (unsigned long)w->tid, (int)ok, (unsigned long long)c2.Dr0, (unsigned long long)c2.Dr7);
        }
        ResumeThread(t);
        CloseHandle(t);
    }
    delete w;
    return 0;
}
static void watch_start(uint64_t addr) {
    static bool started;
    if (started) return;
    started = true;
    g_watch_addr = addr;
    AddVectoredExceptionHandler(1, watch_handler);
    WatchReq *w = new WatchReq{GetCurrentThreadId(), addr};
    HANDLE h = CreateThread(NULL, 0, watch_setter, w, 0, NULL);
    if (h) { WaitForSingleObject(h, 2000); CloseHandle(h); }
    hlog("own: watching writes to %llx on thread %lu", (unsigned long long)addr, (unsigned long)GetCurrentThreadId());
    // self-test: one write of the same value from here must be caught (logged as a watch hit)
    volatile uint32_t *p = (volatile uint32_t *)addr;
    *p = *p;
    hlog("own: watch self-test done (%d hits so far)", (int)g_watch_hits);
}
