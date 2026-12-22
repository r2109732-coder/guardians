// gx_sample.inl - where the render thread and the playing threads spend their time, sampled (off by default).
// GUARDIANS_SAMPLE=<start s>:<seconds>[:<fps>] (fps: it waits until two seconds in a row ran below that rate): from then on each of those threads is stopped for a moment about 1000 times a
// second, its instruction pointer noted with the first engine return addresses on its stack, and let go again. The result
// goes to data\logs\samples.txt, one line a sample: "<thread> <module+offset> <engine offsets of the callers>"
// (addr2line names them from a DLL built with -g1). The sections of GUARDIANS_PROF say how long a part took; this says
// which instructions it was. Included by gx_render.inl after the workers.
struct SmpThread { DWORD tid; char name; HANDLE h; uint64_t top; };
static SmpThread g_smp_t[20];
static volatile int32_t g_smp_nt;
static int g_smp_on = -1;
static double g_smp_from, g_smp_len, g_smp_below;
struct SmpRec { char name; uint64_t ip; uint32_t ra[6]; uint32_t game[4]; };   // game: return addresses in the game's code
extern "C" IMAGE_DOS_HEADER __ImageBase;

// every thread of the process with the processor time it has used (100 ns)
#include <tlhelp32.h>
static std::unordered_map<DWORD, uint64_t> smp_times() {
    std::unordered_map<DWORD, uint64_t> m;
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (sn == INVALID_HANDLE_VALUE) return m;
    THREADENTRY32 te = {};
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(sn, &te); ok; ok = Thread32Next(sn, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
        HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME c, e, k, u;
        if (GetThreadTimes(h, &c, &e, &k, &u))
            m[te.th32ThreadID] = ((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime);
        CloseHandle(h);
    }
    CloseHandle(sn);
    return m;
}
// which threads were busy between two looks (a thread near 100 % is what the frame waits for)
static void smp_threads_log(const std::unordered_map<DWORD, uint64_t> &a, double secs) {
    typedef NTSTATUS (NTAPI *qit_t)(HANDLE, int, PVOID, ULONG, PULONG);
    static qit_t qit = (qit_t)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
    std::vector<std::pair<double, DWORD>> v;
    for (auto &x : smp_times()) { auto i = a.find(x.first); v.push_back({(double)(x.second - (i == a.end() ? 0 : i->second)) / 1e5 / secs, x.first}); }
    std::sort(v.rbegin(), v.rend());
    for (size_t i = 0; i < v.size() && i < 24; i++) {
        char w[128] = "?", ours = ' ';
        HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, v[i].second);
        void *start = NULL;
        if (h && qit && qit(h, 9 /* its start address */, &start, sizeof start, NULL) >= 0) where((uint64_t)start, w, sizeof w);
        if (h) CloseHandle(h);
        for (int k = 0; k < g_smp_nt; k++) if (g_smp_t[k].tid == v[i].second) ours = g_smp_t[k].name;
        hlog("own: samples: thread %5lu %c %5.1f%% of a processor, started at %s", v[i].second, ours, v[i].first, w);
    }
}
static DWORD WINAPI smp_thread(void *) {
    while (now_s() < g_smp_from) Sleep(50);
    for (int low = 0; g_smp_below > 0 && low < 2;) {
        uint64_t f0 = G.frames;
        double t0 = now_s();
        Sleep(1000);
        low = (double)(G.frames - f0) / (now_s() - t0) < g_smp_below ? low + 1 : 0;
    }
    hlog("own: samples: taken from now on for %.0f s", g_smp_len);
    const uint64_t img = (uint64_t)&__ImageBase;
    const IMAGE_NT_HEADERS64 *nt = (const IMAGE_NT_HEADERS64 *)(img + __ImageBase.e_lfanew);
    const IMAGE_SECTION_HEADER *s0 = IMAGE_FIRST_SECTION(nt);
    const uint64_t tlo = img + s0->VirtualAddress, thi = tlo + s0->Misc.VirtualSize;
    std::vector<SmpRec> out;
    out.reserve(400000);                          // (nothing allocates while a thread is stopped: it may hold the heap's lock)
    static uint64_t stack[1024];
    LARGE_INTEGER f, q;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q);
    int64_t next = q.QuadPart;
    const std::unordered_map<DWORD, uint64_t> t_was = smp_times();
    const double t_from = now_s(), end = t_from + g_smp_len;
    while (now_s() < end && out.size() + 24 < out.capacity()) {
        next += f.QuadPart / 1000;
        do { YieldProcessor(); QueryPerformanceCounter(&q); } while (q.QuadPart < next);
        int n = g_smp_nt;
        for (int i = 0; i < n && i < 20; i++) {
            SmpThread &t = g_smp_t[i];
            if (!t.h) {
                t.h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, t.tid);
                if (!t.h) continue;
            }
            CONTEXT c = {};
            c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (SuspendThread(t.h) == (DWORD)-1) continue;
            size_t got = 0;
            bool ok = GetThreadContext(t.h, &c);
            if (ok) {
                if (!t.top) {
                    MEMORY_BASIC_INFORMATION mi;
                    if (VirtualQuery((void *)c.Rsp, &mi, sizeof mi)) t.top = (uint64_t)mi.BaseAddress + mi.RegionSize;
                }
                got = t.top > c.Rsp ? (t.top - c.Rsp) / 8 : 0;
                if (got > 1024) got = 1024;
                for (size_t k = 0; k < got; k++) stack[k] = ((const volatile uint64_t *)c.Rsp)[k];
            }
            ResumeThread(t.h);
            if (!ok) continue;
            SmpRec r = {t.name, c.Rip, {}};
            int m = 0;
            for (size_t k = 0, g = 0; k < got && m < 6; k++) {
                uint64_t a = stack[k];
                if (g < 4 && a > 0x140001000ull && a < 0x146639000ull) {   // the game's image (mapped whole)
                    const uint8_t *p = (const uint8_t *)a;
                    if (p[-5] == 0xe8 || (p[-6] == 0xff && (p[-5] & 0x38) == 0x10) || (p[-3] == 0xff && (p[-2] & 0x38) == 0x10)) r.game[g++] = (uint32_t)(a - 0x140000000ull);
                }
                if (a <= tlo + 8 || a >= thi) continue;
                const uint8_t *p = (const uint8_t *)a;   // after a call instruction: a return address
                if (p[-5] == 0xe8 || (p[-6] == 0xff && (p[-5] & 0x38) == 0x10) || (p[-3] == 0xff && (p[-2] & 0x38) == 0x10) ||
                    (p[-2] == 0xff && (p[-1] & 0x38) == 0x10))
                    r.ra[m++] = (uint32_t)(a - img);
            }
            out.push_back(r);
        }
    }
    smp_threads_log(t_was, now_s() - t_from);
    FILE *fo = _wfopen((std::wstring(g_dir) + L"data\\logs\\samples.txt").c_str(), L"w");
    if (fo) {
        for (const SmpRec &r : out) {
            char w[128];
            if (r.ip >= img && r.ip < thi) snprintf(w, sizeof w, "engine+0x%llx", (unsigned long long)(r.ip - img));
            else where(r.ip, w, sizeof w);
            fprintf(fo, "%c %s", r.name, w);
            for (int k = 0; k < 6 && r.ra[k]; k++) fprintf(fo, " %x", r.ra[k]);
            if (!r.ra[0]) for (int k = 0; k < 4 && r.game[k]; k++) fprintf(fo, " g%x", r.game[k]);   // (only where the engine is not on the stack)
            fputc('\n', fo);
        }
        fclose(fo);
    }
    hlog("own: samples: %zu written to data\\logs\\samples.txt", out.size());
    return 0;
}
// the calling thread is sampled from now on (name: 'R' the render thread, 'P' a playing thread)
static void smp_join(char name) {
    static std::mutex lock;
    std::lock_guard<std::mutex> g(lock);
    if (g_smp_on < 0) {
        char v[32] = {};
        g_smp_on = env_get("GUARDIANS_SAMPLE", v, sizeof v) && sscanf(v, "%lf:%lf:%lf", &g_smp_from, &g_smp_len, &g_smp_below) >= 2;
        if (g_smp_on) { HANDLE h = CreateThread(NULL, 0, smp_thread, NULL, 0, NULL); if (h) CloseHandle(h); }
    }
    if (!g_smp_on || g_smp_nt >= 20) return;
    g_smp_t[g_smp_nt] = SmpThread{GetCurrentThreadId(), name, NULL, 0};
    __atomic_add_fetch(&g_smp_nt, 1, __ATOMIC_RELEASE);
}
