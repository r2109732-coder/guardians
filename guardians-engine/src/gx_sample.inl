// gx_sample.inl - where the render thread and the playing threads spend their time, sampled (off by default).
// GUARDIANS_SAMPLE=<start s>:<seconds>: from then on each of those threads is stopped for a moment about 1000 times a
// second, its instruction pointer noted with the first engine return addresses on its stack, and let go again. The result
// goes to data\logs\samples.txt, one line a sample: "<thread> <module+offset> <engine offsets of the callers>"
// (addr2line names them from a DLL built with -g1). The sections of GUARDIANS_PROF say how long a part took; this says
// which instructions it was. Included by gx_render.inl after the workers.
struct SmpThread { DWORD tid; char name; HANDLE h; uint64_t top; };
static SmpThread g_smp_t[20];
static volatile int32_t g_smp_nt;
static int g_smp_on = -1;
static double g_smp_from, g_smp_len;
struct SmpRec { char name; uint64_t ip; uint32_t ra[6]; };
extern "C" IMAGE_DOS_HEADER __ImageBase;

static DWORD WINAPI smp_thread(void *) {
    while (now_s() < g_smp_from) Sleep(50);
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
    const double end = now_s() + g_smp_len;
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
            for (size_t k = 0; k < got && m < 6; k++) {
                uint64_t a = stack[k];
                if (a <= tlo + 8 || a >= thi) continue;
                const uint8_t *p = (const uint8_t *)a;   // after a call instruction: a return address
                if (p[-5] == 0xe8 || (p[-6] == 0xff && (p[-5] & 0x38) == 0x10) || (p[-3] == 0xff && (p[-2] & 0x38) == 0x10) ||
                    (p[-2] == 0xff && (p[-1] & 0x38) == 0x10))
                    r.ra[m++] = (uint32_t)(a - img);
            }
            out.push_back(r);
        }
    }
    FILE *fo = _wfopen((std::wstring(g_dir) + L"data\\logs\\samples.txt").c_str(), L"w");
    if (fo) {
        for (const SmpRec &r : out) {
            char w[128];
            if (r.ip >= img && r.ip < thi) snprintf(w, sizeof w, "engine+0x%llx", (unsigned long long)(r.ip - img));
            else where(r.ip, w, sizeof w);
            fprintf(fo, "%c %s", r.name, w);
            for (int k = 0; k < 6 && r.ra[k]; k++) fprintf(fo, " %x", r.ra[k]);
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
        g_smp_on = env_get("GUARDIANS_SAMPLE", v, sizeof v) && sscanf(v, "%lf:%lf", &g_smp_from, &g_smp_len) == 2;
        if (g_smp_on) { HANDLE h = CreateThread(NULL, 0, smp_thread, NULL, 0, NULL); if (h) CloseHandle(h); }
    }
    if (!g_smp_on || g_smp_nt >= 20) return;
    g_smp_t[g_smp_nt] = SmpThread{GetCurrentThreadId(), name, NULL, 0};
    __atomic_add_fetch(&g_smp_nt, 1, __ATOMIC_RELEASE);
}
