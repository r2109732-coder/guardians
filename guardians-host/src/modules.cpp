// modules.cpp - our implementations of console modules (and our overrides of Microsoft's), and the table the binder
// reads (g_overrides). Written from what the console's functions are documented / observed to do.
#include "host.h"
#include <map>
#include <algorithm>
#include <vector>
#include "winrt_obj.h"
#include <mutex>
#include <malloc.h>
#include <psapi.h>


// ---------------------------------------------------------------------------------------------------------------
// kernelx: the console's kernel functions Windows does not have
// The console the game believes it runs on: 2 Xbox One S (1080p), 3 Xbox One X (the game's own 4K: 3840x2160 render
// targets, a 9 GiB title budget), from the launcher's RESOLUTION (guardians.ini resolution=4k / 1080p, 4K by default).
// GUARDIANS_CONSOLE=<1..4> (test) overrides it.
static uint32_t g_console_type = 2;
static uint32_t console_type() {
    static int read;
    if (!read) {
        read = 1;
        wchar_t v[8];
        g_console_type = _wcsicmp(setting(L"title-0d174c79", L"resolution", L"4k").c_str(), L"1080p") ? 3 : 2;   // the launcher's RESOLUTION
        if (GetEnvironmentVariableW(L"GUARDIANS_CONSOLE", v, 8)) { int t = _wtoi(v); if (t >= 1 && t <= 4) g_console_type = (uint32_t)t; }
        hlog("console: Xbox One %s (type %u)", g_console_type >= 3 ? "X (4K)" : g_console_type == 2 ? "S" : "", g_console_type);
    }
    return g_console_type;
}
static DWORD WINAPI kx_GetConsoleType(void) { return console_type(); }
// GetSystemOSVersion(SYSTEMOSVERSIONINFO*): {BYTE major, BYTE minor, WORD build, WORD revision}: the console OS this
// build of the game expects (10.0.16232.1064)
static void WINAPI kx_GetSystemOSVersion(uint8_t *v) {
    if (!v) return;
    v[0] = 10; v[1] = 0;
    *(uint16_t *)(v + 2) = 16232;
    *(uint16_t *)(v + 4) = 1064;
}
// The console's processors: the game runs on 7 cores there and pins its threads to them (SetThreadAffinityMask /
// SetThreadIdealProcessorEx with console core numbers: 0x1..0x40, four threads on 0x40). Applied to Windows as given,
// console core i was this PC's logical processor i: cores 0+1, 2+3, 4+5 became the two SMT halves of one physical core
// each, so the game had ~3.5 cores, its streaming threads beside the render thread spinning on fences (the user's
// pop-in: terrain arriving late, random from run to run). Not applied at all, the threads spread over
// both CCDs and the frame rate fell 120 -> ~105 (the game's threads share a lot of data; CCD0 has the V-Cache).
// So each console core is one whole physical core here (both SMT threads), taken from the cores that share the last-
// level cache with logical processor 0, in order (wrapping when there are fewer than 7); GetSystemInfo reports 7
// processors. GUARDIANS_AFFINITY=raw (test): the masks applied as given; =free: kept, not applied.
static const uint64_t CONSOLE_CORES = 0x7f;
static int affinity_mode() {                                  // 0 cores (default), 1 raw, 2 free
    static int m = -1;
    if (m < 0) {
        wchar_t v[16] = L"";
        GetEnvironmentVariableW(L"GUARDIANS_AFFINITY", v, 16);
        m = !_wcsicmp(v, L"raw") ? 1 : !_wcsicmp(v, L"free") ? 2 : 0;
    }
    return m;
}
static uint64_t g_core_mask[7];                               // console core -> this PC's logical processors (group 0)
static BOOL CALLBACK core_map_make(PINIT_ONCE, PVOID, PVOID *) {
    std::vector<uint64_t> cores, l3;
    DWORD n = 0;
    GetLogicalProcessorInformationEx(RelationAll, NULL, &n);
    std::vector<uint8_t> buf(n);
    if (n && GetLogicalProcessorInformationEx(RelationAll, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)buf.data(), &n)) {
        for (DWORD o = 0; o < n;) {
            auto *e = (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf.data() + o);
            if (e->Relationship == RelationProcessorCore && e->Processor.GroupCount && e->Processor.GroupMask[0].Group == 0)
                cores.push_back((uint64_t)e->Processor.GroupMask[0].Mask);
            if (e->Relationship == RelationCache && e->Cache.Level == 3 && e->Cache.GroupMask.Group == 0) l3.push_back((uint64_t)e->Cache.GroupMask.Mask);
            o += e->Size;
        }
    }
    uint64_t first_l3 = ~0ull;
    for (uint64_t m : l3) if (m & 1) { first_l3 = m; break; }
    std::vector<uint64_t> order;
    for (uint64_t c : cores) if (c & first_l3) order.push_back(c);        // the cores sharing CPU 0's last-level cache first
    for (uint64_t c : cores) if (!(c & first_l3)) order.push_back(c);
    if (order.empty()) order.push_back(1);
    std::string t;
    for (int i = 0; i < 7; i++) {
        g_core_mask[i] = order[(size_t)i % order.size()];
        char b[32];
        snprintf(b, sizeof b, " %d->%#llx", i, (unsigned long long)g_core_mask[i]);
        t += b;
    }
    hlog("threads: console cores on this PC's physical cores (%zu cores, %zu sharing CPU 0's last-level cache):%s", cores.size(),
         (size_t)std::count_if(cores.begin(), cores.end(), [&](uint64_t c) { return (c & first_l3) != 0; }), t.c_str());
    return TRUE;
}
static uint64_t map_cores(uint64_t console_mask) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, core_map_make, NULL, NULL);
    uint64_t m = 0;
    for (int i = 0; i < 7; i++) if (console_mask >> i & 1) m |= g_core_mask[i];
    return m;
}
static std::mutex g_aff_lock;
static std::map<DWORD, uint64_t> g_aff_mask;                // thread id -> the mask the game set (console cores)
static std::map<DWORD, PROCESSOR_NUMBER> g_aff_ideal;       // thread id -> the console core it asked for
static void WINAPI kx_GetSystemInfo(SYSTEM_INFO *si) {
    GetSystemInfo(si);
    if (!si || affinity_mode() == 1) return;
    si->dwActiveProcessorMask = (DWORD_PTR)CONSOLE_CORES;
    si->dwNumberOfProcessors = 7;
}
static DWORD thread_id_of(HANDLE h) { return h == GetCurrentThread() ? GetCurrentThreadId() : GetThreadId(h); }
static DWORD_PTR WINAPI kx_SetThreadAffinityMask(HANDLE h, DWORD_PTR mask) {
    int mode = affinity_mode();
    if (mode == 1) return SetThreadAffinityMask(h, mask);
    if (!mask || (mask & ~(DWORD_PTR)CONSOLE_CORES)) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
    DWORD id = thread_id_of(h);
    if (!id) { SetLastError(ERROR_INVALID_HANDLE); return 0; }
    if (mode == 0 && !SetThreadAffinityMask(h, (DWORD_PTR)map_cores(mask))) return 0;
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 12)
        hlog("threads: thread %lu on console cores %#llx -> %s", (unsigned long)id, (unsigned long long)mask,
             mode == 0 ? "their physical cores here" : "kept, not applied (GUARDIANS_AFFINITY=free)");
    std::lock_guard<std::mutex> g(g_aff_lock);
    auto it = g_aff_mask.find(id);
    DWORD_PTR was = it == g_aff_mask.end() ? (DWORD_PTR)CONSOLE_CORES : (DWORD_PTR)it->second;
    g_aff_mask[id] = mask;
    return was;
}
static BOOL WINAPI kx_SetThreadIdealProcessorEx(HANDLE h, PROCESSOR_NUMBER *ideal, PROCESSOR_NUMBER *prev) {
    int mode = affinity_mode();
    if (mode == 1) return SetThreadIdealProcessorEx(h, ideal, prev);
    if (!ideal || ideal->Group != 0 || ideal->Number >= 7) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    DWORD id = thread_id_of(h);
    if (!id) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    if (mode == 0) {
        uint64_t m = map_cores(1ull << ideal->Number);
        PROCESSOR_NUMBER real = {0, (BYTE)(m ? __builtin_ctzll(m) : 0), 0};
        SetThreadIdealProcessorEx(h, &real, NULL);
    }
    std::lock_guard<std::mutex> g(g_aff_lock);
    auto it = g_aff_ideal.find(id);
    if (prev) { if (it != g_aff_ideal.end()) *prev = it->second; else { prev->Group = 0; prev->Number = 0; prev->Reserved = 0; } }
    g_aff_ideal[id] = *ideal;
    return TRUE;
}
// TitleMemoryStatus(TITLEMEMORYSTATUS*): {DWORD dwLength (0x40), DWORD reserved, total, available, legacy used / peak /
// available, title used, title available} (bytes). The title budget is the console's (5 GiB on One S).
static BOOL WINAPI kx_TitleMemoryStatus(uint64_t *s) {
    if (!s || *(uint32_t *)s != 0x40) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    const uint64_t budget = console_type() >= 3 ? 9ull << 30 : 5ull << 30;
    PROCESS_MEMORY_COUNTERS_EX pm = {};
    pm.cb = sizeof pm;
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
    uint64_t used = pm.PrivateUsage < budget ? pm.PrivateUsage : budget;
    {   // (measuring: what the game is told, the first time and every 10 s)
        static volatile LONG64 calls;
        static volatile LONG64 last_ms;
        LONG64 n = InterlockedIncrement64(&calls), now = (LONG64)GetTickCount64();
        if (n == 1 || now - last_ms >= 10000) {
            last_ms = now;
            hlog("kernelx: TitleMemoryStatus (call %lld): the process's private memory %llu MiB -> the game is told %llu MiB used, %llu MiB available of %llu",
                 (long long)n, (unsigned long long)(pm.PrivateUsage >> 20), (unsigned long long)(used >> 20), (unsigned long long)((budget - used) >> 20),
                 (unsigned long long)(budget >> 20));
        }
    }
    s[1] = budget;                                  // total
    s[2] = budget - used;                           // available
    s[3] = s[4] = s[5] = 0;                         // legacy (none)
    s[6] = used;                                    // title used
    s[7] = budget - used;                           // title available
    return TRUE;
}
void *tm_title_alloc(size_t size, size_t align);    // title_memory.cpp
void tm_title_free(void *p);
// XMemAlloc / XMemFree: attributes bits 24-28 = alignment (1 << max(4, n)), bits 29-32 = memory type (0: the CPU heap,
// zeroed; 1-9: graphics memory, committed pages)
static void *WINAPI kx_XMemAllocDefault(SIZE_T size, uint64_t attr) {
    uint32_t align_log = (uint32_t)(attr >> 24) & 0x1f, type = (uint32_t)(attr >> 29) & 0xf;
    if (type > 9) return NULL;
    if (type == 0) {
        void *p = _aligned_malloc(size ? size : 1, (size_t)1 << (align_log > 4 ? align_log : 4));
        if (p) memset(p, 0, size);
        return p;
    }
    // graphics memory: the console's 64 KiB pages in the title range (a buffer may run to the end of its page)
    static int title = -1;
    if (title < 0) { wchar_t v[4]; title = !(GetEnvironmentVariableW(L"GUARDIANS_XMEM_TITLE", v, 4) && v[0] == L'0'); }
    if (!title) return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return tm_title_alloc(size, (size_t)1 << (align_log > 16 ? align_log : 16));
}
static void WINAPI kx_XMemFreeDefault(void *p, uint64_t attr) {
    if (!p) return;
    if (((attr >> 29) & 0xf) == 0) _aligned_free(p);
    else if ((uint64_t)p >= 0x100000000ull && (uint64_t)p < 0x1000000000ull) tm_title_free(p);
    else VirtualFree(p, 0, MEM_RELEASE);
}
typedef void *(WINAPI *xalloc_t)(SIZE_T, uint64_t);
typedef void (WINAPI *xfree_t)(void *, uint64_t);
static xalloc_t g_xalloc = kx_XMemAllocDefault;
static xfree_t g_xfree = kx_XMemFreeDefault;
static SRWLOCK g_xmem_lock = SRWLOCK_INIT;
static HRESULT WINAPI kx_XMemSetAllocationHooks(xalloc_t a, xfree_t f) {
    if ((a == NULL) != (f == NULL)) return E_INVALIDARG;
    AcquireSRWLockExclusive(&g_xmem_lock);
    g_xalloc = a ? a : kx_XMemAllocDefault;
    g_xfree = f ? f : kx_XMemFreeDefault;
    ReleaseSRWLockExclusive(&g_xmem_lock);
    return S_OK;
}
static void *WINAPI kx_XMemAlloc(SIZE_T size, uint64_t attr) {
    AcquireSRWLockShared(&g_xmem_lock);
    xalloc_t a = g_xalloc;
    ReleaseSRWLockShared(&g_xmem_lock);
    return a(size, attr);
}
static void WINAPI kx_XMemFree(void *p, uint64_t attr) {
    AcquireSRWLockShared(&g_xmem_lock);
    xfree_t f = g_xfree;
    ReleaseSRWLockShared(&g_xmem_lock);
    f(p, attr);
}

HRESULT WINAPI tm_D3DMapEsramMemory(UINT flags, void *va, UINT count, const UINT *pages);   // title_memory.cpp
void *tm_title_alloc(size_t size, size_t align);                                           // title_memory.cpp
void tm_title_free(void *p);
std::string manifest_class_dll(const wchar_t *cls);                                       // package.cpp

// ---------------------------------------------------------------------------------------------------------------
// d3d11_x: our graphics (guardians-engine.dll) and graphics memory
static HMODULE engine_dll() {
    static HMODULE h;
    if (!h) {
        SetEnvironmentVariableW(L"GUARDIANS_ENGINE", L"own");     // our own device
        // the live shadow maps 4 times as wide as the console's in the 4K mode, twice in the lighter 1080p mode (gx_shadowres.inl)
        if (console_type() < 3 && !GetEnvironmentVariableW(L"GUARDIANS_SHADOW_RES", NULL, 0)) SetEnvironmentVariableW(L"GUARDIANS_SHADOW_RES", L"2048");
        h = LoadLibraryW((g_dir + L"guardians-engine.dll").c_str());
        hlog("d3d11_x: guardians-engine.dll %s", h ? "loaded" : "NOT FOUND");
    }
    return h;
}
typedef HRESULT (*create_device_t)(const void *, void **, void **, void *);
typedef uint64_t (*fn8_t)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static HRESULT WINAPI x_D3D11XCreateDeviceX(const void *params, void **device, void **context) {
    create_device_t f = (create_device_t)(void *)GetProcAddress(engine_dll(), "guardians_create_device");
    if (!f) return E_FAIL;
    HRESULT hr = f(params, device, context, NULL);
    hlog("d3d11_x: D3D11XCreateDeviceX -> 0x%08lx", (unsigned long)hr);
    return hr;
}
#define FWD8(NAME, EXPORT)                                                                                              \
    static uint64_t WINAPI NAME(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h) { \
        static fn8_t fn = (fn8_t)(void *)GetProcAddress(engine_dll(), EXPORT);                                         \
        return fn ? fn(a, b, c, d, e, f, g, h) : 0x80004005;                                                            \
    }
volatile LONG64 g_presents;                             // frames presented (the input recordings' frame clock)
static uint64_t WINAPI x_DXGIXPresentArray(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h) {
    static fn8_t fn = (fn8_t)(void *)GetProcAddress(engine_dll(), "guardians_present_array");
    InterlockedIncrement64(&g_presents);
    return fn ? fn(a, b, c, d, e, f, g, h) : 0x80004005;
}
FWD8(x_DXGIXSetVLineNotification, "guardians_set_vline")
FWD8(x_DXGIXGetFrameStatistics, "guardians_frame_statistics")
// D3DAllocateGraphicsMemory(size, alignment, desired GPU address, flags, void **out): committed pages (64 KiB granular)
static HRESULT WINAPI x_D3DAllocateGraphicsMemory(SIZE_T size, SIZE_T align, uint64_t desired, UINT flags, void **out) {
    if (!out) return E_INVALIDARG;
    *out = NULL;
    void *p = VirtualAlloc(desired ? (void *)desired : NULL, (size + 0xffff) & ~(SIZE_T)0xffff, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) return E_OUTOFMEMORY;
    *out = p;
    return S_OK;
}
static HRESULT WINAPI x_D3DFreeGraphicsMemory(void *p) {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
    return S_OK;
}

// ---------------------------------------------------------------------------------------------------------------
// vccorlib (C++/CX): activation. Every class the game activates comes through GetActivationFactoryByPCWSTR(class name,
// interface id, void **factory): ours first (winrt.cpp, as they are written), Windows' own otherwise; each is logged.
typedef HRESULT (*getfactory_t)(const wchar_t *, const GUID &, void **);
void *winrt_factory(const wchar_t *name, const GUID &iid, HRESULT *hr);    // winrt.cpp: NULL when not ours
static std::string guid_str(const GUID &g) {
    char b[48];
    snprintf(b, sizeof b, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1],
             g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return b;
}
// each class + interface is logged the first 3 times (the game asks for some every frame: CoreWindow), then every
// 10000th time with the count
static bool activation_log_wanted(const wchar_t *name, const GUID &iid, uint64_t *count) {
    static std::mutex lock;
    static std::map<std::wstring, uint64_t> seen;
    std::lock_guard<std::mutex> g(lock);
    wchar_t k[48];
    swprintf(k, 48, L"|%08lx%04x", (unsigned long)iid.Data1, iid.Data2);
    uint64_t n = ++seen[(name ? name : L"?") + std::wstring(k)];
    *count = n;
    return n <= 3 || n % 10000 == 0;
}
static HRESULT activation(const char *lib, const wchar_t *name, const GUID &iid, void **out) {
    HRESULT hr = E_NOINTERFACE;
    void *ours = winrt_factory(name, iid, &hr);
    if (ours) {
        *out = ours;
        uint64_t n;
        if (activation_log_wanted(name, iid, &n))
            hlog("activation: %s {%s}: ours%s", narrow(name ? name : L"?").c_str(), guid_str(iid).c_str(),
                 n == 3 ? " (not logged again but every 10000th time)" : n > 3 ? (" (" + std::to_string(n) + " times)").c_str() : "");
        return S_OK;
    }
    // classes the game's own DLLs implement (the manifest's in-process servers): their DllGetActivationFactory
    std::string dll = name ? manifest_class_dll(name) : "";
    if (!dll.empty()) {
        static std::recursive_mutex lock;
        std::lock_guard<std::recursive_mutex> g(lock);
        Image *im = load_image(dll);
        if (im) init_images(im);
        typedef HRESULT (WINAPI *dgaf_t)(HSTRING, void **);
        dgaf_t f = im ? (dgaf_t)image_export(im, "DllGetActivationFactory", 0) : NULL;
        if (!f) { hlog("activation: %s: %s has no DllGetActivationFactory", narrow(name).c_str(), dll.c_str()); return REGDB_E_CLASSNOTREG; }
        HSTRING h = hs_make(name);
        void *factory = NULL;
        HRESULT fr = f(h, &factory);
        hs_free(h);
        if (SUCCEEDED(fr) && factory) {
            fr = com_qi(factory, iid, out);
            com_release(factory);
        }
        hlog("activation: %s {%s}: the game's %s -> 0x%08lx", narrow(name).c_str(), guid_str(iid).c_str(), dll.c_str(), (unsigned long)fr);
        return fr;
    }
    // classes the title gets no factory for: Windows' own needs a package identity and fails
    // later, inside the call, where the game does not expect it; "not registered" is the failure it handles
    static const wchar_t *not_registered[] = {L"Windows.Storage.ApplicationData"};
    for (const wchar_t *n : not_registered)
        if (name && !wcscmp(name, n)) {
            static volatile LONG logged;
            if (InterlockedIncrement(&logged) <= 3) hlog("activation: %s: not registered (the game plays without it)", narrow(name).c_str());
            *out = NULL;
            return REGDB_E_CLASSNOTREG;
        }
    static getfactory_t real[2];
    int k = strcmp(lib, "vccorlib110.dll") == 0;
    if (!real[k]) real[k] = (getfactory_t)(void *)GetProcAddress(LoadLibraryExA(lib, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32),
                                                                   "?GetActivationFactoryByPCWSTR@@YAJPEAXAEAVGuid@Platform@@PEAPEAX@Z");
    hr = real[k] ? real[k](name, iid, out) : E_NOTIMPL;
    hlog("activation: %s {%s}: Windows' -> 0x%08lx", narrow(name ? name : L"?").c_str(), guid_str(iid).c_str(), (unsigned long)hr);
    return hr;
}
static HRESULT vc140_GetActivationFactoryByPCWSTR(const wchar_t *name, const GUID &iid, void **out) { return activation("vccorlib140.dll", name, iid, out); }
static HRESULT vc110_GetActivationFactoryByPCWSTR(const wchar_t *name, const GUID &iid, void **out) { return activation("vccorlib110.dll", name, iid, out); }


// ---------------------------------------------------------------------------------------------------------------
// etwplus: the console's event tracing. No tracing here: registration is refused (the title then sends no events).
static ULONG WINAPI etx_register(const void *provider, uint64_t *handle) {
    if (!provider || !handle) return ERROR_INVALID_PARAMETER;
    if (*handle) return ERROR_INVALID_HANDLE;
    *handle = 0;
    return ERROR_NOT_SUPPORTED;
}
static ULONG WINAPI etx_unregister(const void *provider, uint64_t *handle) {
    if (!provider || !handle) return ERROR_INVALID_PARAMETER;
    return *handle ? ERROR_INVALID_HANDLE : ERROR_SUCCESS;
}
static ULONG WINAPI etx_event_write(const void *descriptor, const void *provider, uint64_t handle, ULONG count, const void *data) {
    if (!descriptor || !provider) return ERROR_INVALID_PARAMETER;
    if (count && !data) return ERROR_INVALID_PARAMETER;
    return handle ? ERROR_INVALID_HANDLE : ERROR_NOT_SUPPORTED;
}
static ULONG WINAPI etx_fill_common_fields(void *, void *, void *) {
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 3) hlog("etwplus: EtxFillCommonFields_v7 called (no tracing here)");
    return ERROR_NOT_SUPPORTED;
}

// ---------------------------------------------------------------------------------------------------------------
// the ways out: logged with the caller (a session that ends says why), then Windows' own
static std::string ret_where(void *ra) {
    Image *im = find_image((uint64_t)ra);
    char b[96];
    HMODULE m = NULL;
    wchar_t path[MAX_PATH];
    if (im) snprintf(b, sizeof b, "%s+0x%llx", im->name.c_str(), (unsigned long long)((uint64_t)ra - (uint64_t)im->base));
    else if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ra, &m) && m &&
             GetModuleFileNameW(m, path, MAX_PATH)) {
        const wchar_t *f = wcsrchr(path, L'\\');
        snprintf(b, sizeof b, "%s+0x%llx", narrow(f ? f + 1 : path).c_str(), (unsigned long long)((uint64_t)ra - (uint64_t)m));
    } else snprintf(b, sizeof b, "%p", ra);
    return b;
}
static void game_stack(const char *what) {
    // walked frame by frame (RtlVirtualUnwind; the game's function tables are registered)
    CONTEXT ctx;
    RtlCaptureContext(&ctx);
    std::string s;
    for (int i = 0; i < 40 && ctx.Rip; i++) {
        if (i) s += " " + ret_where((void *)ctx.Rip);
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
        if (!fn) { ctx.Rip = *(DWORD64 *)ctx.Rsp; ctx.Rsp += 8; continue; }
        void *hd = NULL;
        DWORD64 est = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fn, &ctx, &hd, &est, NULL);
    }
    hlog("exit: %s; call chain:%s", what, s.c_str());
}
static void WINAPI kx_ExitProcess(UINT code) { game_stack(("ExitProcess(" + std::to_string(code) + ")").c_str()); ExitProcess(code); }
static BOOL WINAPI kx_TerminateProcess(HANDLE h, UINT code) {
    if (h == GetCurrentProcess() || GetProcessId(h) == GetCurrentProcessId()) game_stack(("TerminateProcess(" + std::to_string(code) + ")").c_str());
    return TerminateProcess(h, code);
}
// files.cpp: the C runtime's file calls with the console's paths mapped
FILE *__cdecl files_fopen(const char *path, const char *mode);
FILE *__cdecl files_fsopen(const char *path, const char *mode, int share);
int __cdecl files_fopen_s(FILE **out, const char *path, const char *mode);
FILE *__cdecl files_wfopen(const wchar_t *path, const wchar_t *mode);
int __cdecl files_rename(const char *from, const char *to);
int __cdecl files_remove(const char *path);
typedef void (__cdecl *exit_t)(int);
static HMODULE ucrt_mod() { static HMODULE h = LoadLibraryExW(L"ucrtbase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); return h; }
static void __cdecl crt_exit(int c) { game_stack(("exit(" + std::to_string(c) + ")").c_str()); ((exit_t)(void *)GetProcAddress(ucrt_mod(), "exit"))(c); }
static void __cdecl crt__exit(int c) { game_stack(("_exit(" + std::to_string(c) + ")").c_str()); ((exit_t)(void *)GetProcAddress(ucrt_mod(), "_exit"))(c); }
static void __cdecl crt_quick_exit(int c) { game_stack(("quick_exit(" + std::to_string(c) + ")").c_str()); ((exit_t)(void *)GetProcAddress(ucrt_mod(), "quick_exit"))(c); }
static void __cdecl crt_abort() { game_stack("abort()"); ((void (__cdecl *)())(void *)GetProcAddress(ucrt_mod(), "abort"))(); }
static void __cdecl crt_terminate() { game_stack("terminate()"); ((void (__cdecl *)())(void *)GetProcAddress(ucrt_mod(), "terminate"))(); }
static void __cdecl crt_cexit() { game_stack("_cexit()"); ((void (__cdecl *)())(void *)GetProcAddress(ucrt_mod(), "_cexit"))(); }

// the game's vectored exception handlers go behind ours (ours only logs, then lets the search go on), so the session
// log sees every exception before the game's own crash handler takes over
static PVOID WINAPI kx_AddVectoredExceptionHandler(ULONG first, PVECTORED_EXCEPTION_HANDLER h) {
    (void)first;
    return AddVectoredExceptionHandler(0, h);
}

// ---------------------------------------------------------------------------------------------------------------
// COM: CoCreateInstance / CoInitializeEx logged (classes the game makes, apartments it asks for)
static std::string clsid_str(REFCLSID c) {
    char b[48];
    snprintf(b, sizeof b, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned long)c.Data1, c.Data2, c.Data3, c.Data4[0], c.Data4[1],
             c.Data4[2], c.Data4[3], c.Data4[4], c.Data4[5], c.Data4[6], c.Data4[7]);
    return b;
}
HRESULT audio_create_instance(REFCLSID clsid, IUnknown *outer, DWORD ctx, REFIID iid, void **out, bool *handled);   // audio_out.cpp
static HRESULT WINAPI co_create_instance(REFCLSID clsid, IUnknown *outer, DWORD ctx, REFIID iid, void **out) {
    void *ra = __builtin_return_address(0);
    bool ours = false;
    HRESULT hr = audio_create_instance(clsid, outer, ctx, iid, out, &ours);
    if (!ours) hr = CoCreateInstance(clsid, outer, ctx, iid, out);
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 60)
        hlog("com: CoCreateInstance({%s}, iid {%s}, ctx %#lx) -> 0x%08lx from %s (thread %lu, apartment %s)", clsid_str(clsid).c_str(), clsid_str(iid).c_str(),
             ctx, (unsigned long)hr, ret_where(ra).c_str(), GetCurrentThreadId(), [] {
                 APTTYPE t; APTTYPEQUALIFIER q;
                 HRESULT r = CoGetApartmentType(&t, &q);
                 return r == CO_E_NOTINITIALIZED ? "none" : FAILED(r) ? "?" : t == APTTYPE_MTA ? "MTA" : t == APTTYPE_STA ? "STA" : t == APTTYPE_MAINSTA ? "main STA" : "other";
             }());
    return hr;
}
static HRESULT WINAPI co_initialize_ex(void *reserved, DWORD flags) {
    void *ra = __builtin_return_address(0);
    HRESULT hr = CoInitializeEx(reserved, flags);
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 40) hlog("com: CoInitializeEx(%#lx) -> 0x%08lx from %s (thread %lu)", flags, (unsigned long)hr, ret_where(ra).c_str(), GetCurrentThreadId());
    return hr;
}
// ---------------------------------------------------------------------------------------------------------------
extern const Override g_overrides[] = {
    {"vccorlib140.dll", "?GetActivationFactoryByPCWSTR@@YAJPEAXAEAVGuid@Platform@@PEAPEAX@Z", (void *)vc140_GetActivationFactoryByPCWSTR},
    {"vccorlib110.dll", "?GetActivationFactoryByPCWSTR@@YAJPEAXAEAVGuid@Platform@@PEAPEAX@Z", (void *)vc110_GetActivationFactoryByPCWSTR},
    {"kernelx.dll", "GetConsoleType", (void *)kx_GetConsoleType},
    {"kernelx.dll", "GetSystemOSVersion", (void *)kx_GetSystemOSVersion},
    {"kernelx.dll", "TitleMemoryStatus", (void *)kx_TitleMemoryStatus},
    {"kernelx.dll", "GetSystemInfo", (void *)kx_GetSystemInfo},
    {"kernelx.dll", "SetThreadAffinityMask", (void *)kx_SetThreadAffinityMask},
    {"kernelx.dll", "SetThreadIdealProcessorEx", (void *)kx_SetThreadIdealProcessorEx},
    {"kernelx.dll", "XMemAlloc", (void *)kx_XMemAlloc},
    {"kernelx.dll", "XMemFree", (void *)kx_XMemFree},
    {"kernelx.dll", "XMemAllocDefault", (void *)kx_XMemAllocDefault},
    {"kernelx.dll", "XMemFreeDefault", (void *)kx_XMemFreeDefault},
    {"kernelx.dll", "XMemSetAllocationHooks", (void *)kx_XMemSetAllocationHooks},
    {"d3d11_x.dll", "D3D11XCreateDeviceX", (void *)x_D3D11XCreateDeviceX},
    {"d3d11_x.dll", "DXGIXPresentArray", (void *)x_DXGIXPresentArray},
    {"d3d11_x.dll", "DXGIXSetVLineNotification", (void *)x_DXGIXSetVLineNotification},
    {"d3d11_x.dll", "DXGIXGetFrameStatistics", (void *)x_DXGIXGetFrameStatistics},
    {"d3d11_x.dll", "D3DAllocateGraphicsMemory", (void *)x_D3DAllocateGraphicsMemory},
    {"d3d11_x.dll", "D3DFreeGraphicsMemory", (void *)x_D3DFreeGraphicsMemory},
    {"d3d11_x.dll", "D3DMapEsramMemory", (void *)tm_D3DMapEsramMemory},
    {"kernelx.dll", "ExitProcess", (void *)kx_ExitProcess},
    {"combase.dll", "CoCreateInstance", (void *)co_create_instance},
    {"combase.dll", "CoInitializeEx", (void *)co_initialize_ex},
    {"kernelx.dll", "AddVectoredExceptionHandler", (void *)kx_AddVectoredExceptionHandler},
    {"kernelx.dll", "TerminateProcess", (void *)kx_TerminateProcess},
    {"ucrtbase.dll", "exit", (void *)crt_exit},
    {"ucrtbase.dll", "_exit", (void *)crt__exit},
    {"ucrtbase.dll", "quick_exit", (void *)crt_quick_exit},
    {"ucrtbase.dll", "abort", (void *)crt_abort},
    {"ucrtbase.dll", "terminate", (void *)crt_terminate},
    {"ucrtbase.dll", "_cexit", (void *)crt_cexit},
    {"ucrtbase.dll", "fopen", (void *)files_fopen},          // the C runtime's file calls: the console's paths mapped
    {"ucrtbase.dll", "_fsopen", (void *)files_fsopen},
    {"ucrtbase.dll", "fopen_s", (void *)files_fopen_s},
    {"ucrtbase.dll", "_wfopen", (void *)files_wfopen},
    {"ucrtbase.dll", "rename", (void *)files_rename},
    {"ucrtbase.dll", "remove", (void *)files_remove},
    {"etwplus.dll", "EtxRegister", (void *)etx_register},
    {"etwplus.dll", "EtxUnregister", (void *)etx_unregister},
    {"etwplus.dll", "EtxEventWrite", (void *)etx_event_write},
    {"etwplus.dll", "EtxFillCommonFields_v7", (void *)etx_fill_common_fields},
    {NULL, NULL, NULL},
};
