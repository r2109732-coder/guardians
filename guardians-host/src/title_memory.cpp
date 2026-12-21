// title_memory.cpp - the console's memory functions on Windows (kernelx): VirtualAlloc / VirtualFree / VirtualProtect
// with the console's flags, and title physical pages (AllocateTitlePhysicalPages / MapTitlePhysicalPages /
// FreeTitlePhysicalPages).
//
// The console's flags: MEM_GRAPHICS 0x10000000 (memory the GPU uses), MEM_LARGE_PAGES 0x20000000 (64 KiB pages),
// MEM_4MB_PAGES 0x80000000, 0x40000000 (title memory); protections add GPU / cache bits above the low byte
// (PAGE_NOCACHE, PAGE_WRITECOMBINE, PAGE_GPU_*): Windows gets MEM_COMMIT / MEM_RESERVE / MEM_TOP_DOWN / MEM_RESET(_UNDO)
// and the low protection byte (+ PAGE_GUARD).
//
// Physical pages: the console's physical memory is one page-file-backed section of 64 KiB
// units (PHYS_BYTES, SEC_RESERVE, committed as units are first handed out). A 64 KiB page is one unit, a 4 MiB page 64
// consecutive units. MapTitlePhysicalPages maps pages as views of the section, so every address a page is mapped at
// shares its bytes, as on the console. Views can only go into placeholders, so graphics reservations (MEM_RESERVE with
// MEM_GRAPHICS) are made as placeholders; a commit inside one replaces that part of the placeholder with private
// memory; unmapping and freeing turn the parts back into placeholders.
#include "host.h"
#include <map>
#include <mutex>
#include <vector>

#define XMEM_GRAPHICS 0x10000000u
#define XMEM_LARGE_PAGES 0x20000000u
#define XMEM_TITLE 0x40000000u
#define XMEM_4MB_PAGES 0x80000000u
#define WIN_TYPES (MEM_COMMIT | MEM_RESERVE | MEM_RESET | MEM_TOP_DOWN | MEM_RESET_UNDO)
#define PH_RESERVE 0x00040000u          // MEM_RESERVE_PLACEHOLDER
#define PH_REPLACE 0x00004000u          // MEM_REPLACE_PLACEHOLDER
#define PH_PRESERVE 0x00000002u         // MEM_PRESERVE_PLACEHOLDER
#define PH_COALESCE 0x00000001u         // MEM_COALESCE_PLACEHOLDERS

typedef PVOID (WINAPI *va2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID (WINAPI *mv3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL (WINAPI *uv2_t)(HANDLE, PVOID, ULONG);
static va2_t p_va2;
static mv3_t p_mv3;
static uv2_t p_uv2;
static void load_apis() {
    static bool done;
    if (done) return;
    done = true;
    HMODULE k = GetModuleHandleW(L"kernelbase.dll");
    p_va2 = (va2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
    p_mv3 = (mv3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
    p_uv2 = (uv2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
    if (!p_va2 || !p_mv3 || !p_uv2) hlog("memory: this Windows has no placeholders (VirtualAlloc2 / MapViewOfFile3): physical pages are private");
}

static std::recursive_mutex g_lock;
// The console's title address range: title allocations without an address go here, lowest free fit first, as on the
// console (the game's first allocation lands at 0x1_0000_0000; the game relies on title addresses being low).
#define TITLE_LO 0x100000000ull
#define TITLE_HI 0x1000000000ull
// What occupies the title range, as far as we know: our own allocations there, and regions of others found in the
// way (the game image, Windows' heaps). Placement is a first fit over this map, without asking Windows.
static std::map<uint64_t, uint64_t> g_title_used;     // base -> size
static uint64_t title_place(uint64_t size, uint64_t align) {
    uint64_t at = (TITLE_LO + align - 1) & ~(align - 1);
    for (auto &u : g_title_used) {
        if (u.first + u.second <= at) continue;
        if (at + size <= u.first) break;
        at = (u.first + u.second + align - 1) & ~(align - 1);
    }
    return at + size <= TITLE_HI ? at : 0;
}
static void title_taken(uint64_t at, uint64_t size) { if (at >= TITLE_LO && at < TITLE_HI) g_title_used[at] = size; }
// the spot was not free: whatever is there joins the map (its whole allocation)
static void title_blocked(uint64_t at) {
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery((void *)at, &mi, sizeof mi)) { g_title_used[at] = 0x10000; return; }
    uint64_t ab = (uint64_t)(mi.State == MEM_FREE ? mi.BaseAddress : mi.AllocationBase), p = ab;
    while (VirtualQuery((void *)p, &mi, sizeof mi) && mi.State != MEM_FREE && (uint64_t)mi.AllocationBase == ab) p = (uint64_t)mi.BaseAddress + mi.RegionSize;
    if (p <= at) p = at + 0x10000;
    g_title_used[ab] = p - ab;
}
static void title_freed(uint64_t a) { g_title_used.erase(a); }
static std::map<uint64_t, uint64_t> g_gfx;          // graphics reservations (placeholders): base -> size
static std::map<uint64_t, uint64_t> g_priv;         // private allocations made in them: base -> size
static volatile LONG g_log_n;
static bool log_ok(int limit = 400) { return InterlockedIncrement(&g_log_n) <= limit; }
static std::string caller(void *ra) {
    Image *im = find_image((uint64_t)ra);
    char b[96];
    if (im) snprintf(b, sizeof b, "%s+0x%llx", im->name.c_str(), (unsigned long long)((uint64_t)ra - (uint64_t)im->base));
    else snprintf(b, sizeof b, "%p", ra);
    return b;
}
static DWORD win_protect(DWORD p) {
    DWORD base = p & 0xff, r = base ? base : PAGE_READWRITE;
    if (p & PAGE_GUARD) r |= PAGE_GUARD;
    return r;
}
// graphics memory (MEM_GRAPHICS, physical pages): the GPU writes it whatever the CPU protection says, and our GPU work
// (guardians-engine.dll) writes it on the CPU, so it is always readable and writable here
static DWORD gfx_protect(DWORD p) {
    DWORD base = p & 0xff;
    if (base & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) return PAGE_EXECUTE_READWRITE;
    static volatile LONG logged;
    if (base != PAGE_READWRITE && !InterlockedExchange(&logged, 1))
        hlog("memory: graphics memory asked with protection %#lx is made read-write (the GPU writes it)", p);
    return PAGE_READWRITE;
}
static bool in_gfx(uint64_t a, uint64_t *base = nullptr, uint64_t *size = nullptr) {
    auto it = g_gfx.upper_bound(a);
    if (it == g_gfx.begin()) return false;
    --it;
    if (a >= it->first && a < it->first + it->second) { if (base) *base = it->first; if (size) *size = it->second; return true; }
    return false;
}

// ---- unmapping views. Windows will not unmap a view while a D3D12 heap lies over it (error 87, ERROR_INVALID_PARAMETER):
// the graphics engine opens heaps over the title's memory for the buffers the CPU and the GPU both write
// (guardians-engine gx_render.inl title_buffer), and the game frees memory with its buffers still placed there, as the
// console allows. Leaving a mission ended the game that way (2026-12-19: VirtualFree of the mission's graphics memory
// failed, which the game takes as fatal). So when Windows refuses, the engine lets go of its heaps over the view
// (guardians_memory_leaving) and the unmap is tried again; a buffer of the engine's still placed there holds the view
// until it is freed itself (once the GPU is past it).
static uint64_t alloc_end(uint64_t ab) {                 // the end of the allocation (view, placeholder, ...) at ab
    uint64_t p = ab;
    MEMORY_BASIC_INFORMATION mi;
    while (VirtualQuery((void *)p, &mi, sizeof mi) && (uint64_t)mi.AllocationBase == ab && mi.State != MEM_FREE) p = (uint64_t)mi.BaseAddress + mi.RegionSize;
    return p > ab ? p : ab + 0x10000;
}
static void engine_leaving(uint64_t a, uint64_t size) {
    typedef int (*leaving_t)(uint64_t, uint64_t);
    static leaving_t f;
    if (!f) {
        HMODULE m = GetModuleHandleW(L"guardians-engine.dll");
        if (m) f = (leaving_t)(void *)GetProcAddress(m, "guardians_memory_leaving");
    }
    if (f) f(a, size);
}
// keep: back to a placeholder (else the addresses are freed); wait_ms: how long to keep trying after the engine let go
static bool unmap_view(uint64_t ab, bool keep, int wait_ms) {
    if (p_uv2(GetCurrentProcess(), (void *)ab, keep ? PH_PRESERVE : 0)) return true;
    DWORD e = GetLastError();
    if (e != ERROR_INVALID_PARAMETER) { SetLastError(e); return false; }
    engine_leaving(ab, alloc_end(ab) - ab);
    for (int waited = 0;; waited += 5) {
        if (p_uv2(GetCurrentProcess(), (void *)ab, keep ? PH_PRESERVE : 0)) {
            static volatile LONG n;
            if (InterlockedIncrement(&n) <= 32) hlog("memory: the view at %llx unmapped once the graphics engine let go of it (%d ms)", (unsigned long long)ab, waited);
            return true;
        }
        if (waited >= wait_ms) break;
        Sleep(5);
    }
    SetLastError(ERROR_INVALID_PARAMETER);
    return false;
}
// views of released reservations Windows would not unmap yet (a buffer of the engine's still placed there): base -> size.
// Their addresses stay out of new allocations; they are unmapped as soon as Windows lets them go (stuck_retry).
static std::map<uint64_t, uint64_t> g_stuck;
static void stuck_retry() {
    if (g_stuck.empty()) return;
    static ULONGLONG next;
    ULONGLONG now = GetTickCount64();
    if (now < next) return;
    next = now + 500;
    for (auto it = g_stuck.begin(); it != g_stuck.end();) {
        if (p_uv2(GetCurrentProcess(), (void *)it->first, 0)) {
            hlog("memory: the view at %llx (%llu KiB), left from a released reservation, is unmapped now", (unsigned long long)it->first,
                 (unsigned long long)(it->second >> 10));
            title_freed(it->first);
            it = g_stuck.erase(it);
        } else ++it;
    }
}

// ---- placeholders: make [a, b) (64 KiB aligned, inside one graphics reservation) exactly one placeholder; what is
// mapped or private there goes back to placeholders first (views unmapped; private allocations released whole)
static bool make_placeholder(uint64_t a, uint64_t b, int wait_ms = 100) {
    // 1. views and private allocations overlapping [a, b) back to placeholders
    for (uint64_t p = a; p < b;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)p, &mi, sizeof mi)) return false;
        uint64_t rb = (uint64_t)mi.BaseAddress, re = rb + mi.RegionSize, ab = (uint64_t)mi.AllocationBase;
        if (mi.Type == MEM_MAPPED) {
            if (!unmap_view(ab, true, wait_ms)) { hlog("memory: unmapping the view at %llx failed (%lu)", (unsigned long long)ab, GetLastError()); return false; }
            continue;                                   // look again: now a placeholder
        }
        auto pr = g_priv.find(ab);
        if (pr != g_priv.end()) {
            if (ab < a || ab + pr->second > b)
                hlog("memory: private memory %llx+%llx goes back to a placeholder for %llx..%llx (its bytes outside are lost)",
                     (unsigned long long)ab, (unsigned long long)pr->second, (unsigned long long)a, (unsigned long long)b);
            if (!VirtualFree((void *)ab, 0, MEM_RELEASE | PH_PRESERVE)) { hlog("memory: freeing %llx back to a placeholder failed (%lu)", (unsigned long long)ab, GetLastError()); return false; }
            g_priv.erase(pr);
            continue;
        }
        p = re;
    }
    // 2. the placeholders over [a, b): coalesce them into one (from the first's start to the last's end), then split
    MEMORY_BASIC_INFORMATION first, last;
    VirtualQuery((void *)a, &first, sizeof first);
    VirtualQuery((void *)(b - 1), &last, sizeof last);
    uint64_t lo = (uint64_t)first.AllocationBase, hi = 0;
    {   // the last placeholder's end: walk its regions
        uint64_t ab = (uint64_t)last.AllocationBase, p = ab;
        MEMORY_BASIC_INFORMATION mi;
        while (VirtualQuery((void *)p, &mi, sizeof mi) && (uint64_t)mi.AllocationBase == ab) p = (uint64_t)mi.BaseAddress + mi.RegionSize;
        hi = p;
    }
    if ((uint64_t)first.AllocationBase != (uint64_t)last.AllocationBase) {
        if (!VirtualFree((void *)lo, hi - lo, MEM_RELEASE | PH_COALESCE)) {
            hlog("memory: coalescing placeholders %llx..%llx failed (%lu)", (unsigned long long)lo, (unsigned long long)hi, GetLastError());
            return false;
        }
    }
    if (lo < a && !VirtualFree((void *)lo, a - lo, MEM_RELEASE | PH_PRESERVE)) { hlog("memory: splitting at %llx failed (%lu)", (unsigned long long)a, GetLastError()); return false; }
    if (b < hi && !VirtualFree((void *)a, b - a, MEM_RELEASE | PH_PRESERVE)) { hlog("memory: splitting at %llx failed (%lu)", (unsigned long long)b, GetLastError()); return false; }
    return true;
}

// a commit inside a graphics reservation: the 64 KiB-aligned span becomes private memory (reserved), then the asked
// pages are committed; parts already private are committed as they are
// (VirtualQuery finds the end of a region by walking its page tables: ~10 ms per GB of committed memory after the
// address, under a lock the other threads' page faults wait for. The game commits and frees parts of its memory all the
// time while it streams, so a range inside one private allocation of ours is handled without asking.)
static bool in_priv(uint64_t a, uint64_t size) {
    auto it = g_priv.upper_bound(a);
    if (it == g_priv.begin()) return false;
    --it;
    return a >= it->first && a + size <= it->first + it->second;
}
static void *gfx_commit(uint64_t a, uint64_t size, DWORD prot) {
    if (size && in_priv(a, size) && VirtualAlloc((void *)a, size, MEM_COMMIT, prot)) return (void *)a;
    uint64_t lo = a & ~0xffffull, hi = (a + size + 0xffff) & ~0xffffull;
    for (uint64_t p = lo; p < hi;) {
        MEMORY_BASIC_INFORMATION mi;
        VirtualQuery((void *)p, &mi, sizeof mi);
        uint64_t ab = (uint64_t)mi.AllocationBase, re = (uint64_t)mi.BaseAddress + mi.RegionSize;
        if (re > hi) re = hi;
        if (mi.Type == MEM_MAPPED) { p = re; continue; }                 // a mapped page: already memory
        if (g_priv.count(ab)) { p = re; continue; }                      // private already
        // a placeholder run [p, run_end): up to the next non-placeholder or hi
        uint64_t q = p;
        while (q < hi) {
            MEMORY_BASIC_INFORMATION m2;
            VirtualQuery((void *)q, &m2, sizeof m2);
            if (m2.Type == MEM_MAPPED || g_priv.count((uint64_t)m2.AllocationBase)) break;
            q = (uint64_t)m2.BaseAddress + m2.RegionSize;
        }
        if (q > hi) q = hi;
        if (!make_placeholder(p, q)) return NULL;
        void *r = p_va2(GetCurrentProcess(), (void *)p, q - p, MEM_RESERVE | PH_REPLACE, PAGE_READWRITE, NULL, 0);
        if (!r) { hlog("memory: replacing placeholder %llx+%llx failed (%lu)", (unsigned long long)p, (unsigned long long)(q - p), GetLastError()); return NULL; }
        g_priv[p] = q - p;
        p = q;
    }
    // commit the asked pages region by region (a run may cross private allocations / mapped views)
    for (uint64_t p = a & ~0xfffull, e = (a + size + 0xfff) & ~0xfffull; p < e;) {
        MEMORY_BASIC_INFORMATION mi;
        VirtualQuery((void *)p, &mi, sizeof mi);
        uint64_t re = (uint64_t)mi.BaseAddress + mi.RegionSize;
        if (re > e) re = e;
        if (mi.Type != MEM_MAPPED && !VirtualAlloc((void *)p, re - p, MEM_COMMIT, prot)) {
            hlog("memory: commit %llx+%llx failed (%lu)", (unsigned long long)p, (unsigned long long)(re - p), GetLastError());
            return NULL;
        }
        if (mi.Type == MEM_MAPPED) { DWORD old; VirtualProtect((void *)p, re - p, prot, &old); }
        p = re;
    }
    return (void *)a;
}

static LPVOID WINAPI tm_VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD protect) {
    void *ra = __builtin_return_address(0);
    load_apis();
    DWORD t = type & WIN_TYPES, p = win_protect(protect);
    bool gfx = (type & XMEM_GRAPHICS) != 0;
    void *r = NULL;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    stuck_retry();
    uint64_t a = (uint64_t)addr;
    if (gfx) p = gfx_protect(protect);
    if (a && (t & MEM_COMMIT) && !(t & MEM_RESERVE) && in_gfx(a) && p_va2) {
        r = gfx_commit(a, size, gfx_protect(protect));
    } else if (gfx && (t & MEM_RESERVE) && !(t & MEM_COMMIT) && p_va2) {
        // a graphics reservation: a placeholder (4 MiB pages: 4 MiB aligned)
        uint64_t align = (type & XMEM_4MB_PAGES) ? 0x400000 : 0x10000;
        uint64_t sz = (size + 0xffff) & ~0xffffull;
        if (!a) {                                                     // in the title range
            for (int tries = 0; tries < 64 && !r; tries++) {
                uint64_t at = title_place(sz, align);
                if (!at) break;
                r = p_va2(GetCurrentProcess(), (void *)at, sz, MEM_RESERVE | PH_RESERVE, PAGE_NOACCESS, NULL, 0);
                if (r) title_taken(at, sz); else title_blocked(at);
            }
        }
        if (r) {
        } else if (a || align == 0x10000) {
            r = p_va2(GetCurrentProcess(), addr, sz, MEM_RESERVE | PH_RESERVE, PAGE_NOACCESS, NULL, 0);
            if (r) title_taken((uint64_t)r, sz);
        } else {
            uint8_t *big = (uint8_t *)p_va2(GetCurrentProcess(), NULL, sz + align, MEM_RESERVE | PH_RESERVE, PAGE_NOACCESS, NULL, 0);
            if (big) {
                uint64_t s = ((uint64_t)big + align - 1) & ~(align - 1);
                if (s > (uint64_t)big) VirtualFree(big, s - (uint64_t)big, MEM_RELEASE | PH_PRESERVE);
                if (s + sz < (uint64_t)big + sz + align) VirtualFree((void *)s, sz, MEM_RELEASE | PH_PRESERVE);
                if (s > (uint64_t)big) VirtualFree(big, 0, MEM_RELEASE);
                if (s + sz < (uint64_t)big + sz + align) VirtualFree((void *)(s + sz), 0, MEM_RELEASE);
                r = (void *)s;
            }
        }
        if (r) g_gfx[(uint64_t)r] = sz;
    } else {
        if (!a && (t & MEM_RESERVE)) {                               // in the title range
            uint64_t align = (type & XMEM_4MB_PAGES) ? 0x400000 : 0x10000, sz = (size + 0xffff) & ~0xffffull;
            for (int tries = 0; tries < 64 && !r; tries++) {
                uint64_t at = title_place(sz, align);
                if (!at) break;
                r = VirtualAlloc((void *)at, size, t, p);
                if (r) title_taken(at, sz); else title_blocked(at);
            }
        }
        if (!r) {
            r = VirtualAlloc(addr, size, t, p);
            if (r && a && (t & MEM_RESERVE)) title_taken((uint64_t)r & ~0xffffull, ((uint64_t)size + 0xffff) & ~0xffffull);
        }
        if (!r && a && (t & MEM_COMMIT) && !(t & MEM_RESERVE)) {     // a commit across separate reservations: region by region
            bool ok = true;
            for (uint64_t q = a & ~0xfffull, e = (a + size + 0xfff) & ~0xfffull; q < e && ok;) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery((void *)q, &mi, sizeof mi) || mi.State == MEM_FREE) { ok = false; break; }
                uint64_t re = (uint64_t)mi.BaseAddress + mi.RegionSize;
                if (re > e) re = e;
                ok = VirtualAlloc((void *)q, re - q, MEM_COMMIT, p) != NULL;
                q = re;
            }
            if (ok) r = addr;
        }
    }
    DWORD err = r ? 0 : GetLastError();
    static std::map<uint64_t, int> seen;
    uint64_t key = ((uint64_t)type << 32) | protect;
    if (!r || (seen[key]++ < 3 && log_ok()))
        hlog("memory: VirtualAlloc(%p, %llx, type %#lx, protect %#lx) -> %p%s%s from %s", addr, (unsigned long long)size, type, protect, r,
             r ? "" : " FAILED, error ", r ? "" : std::to_string(err).c_str(), caller(ra).c_str());
    if (!r) SetLastError(err);
    return r;
}

// graphics memory for XMemAlloc (types 1-9): 64 KiB pages in the title range, committed in full
void *tm_title_alloc(size_t size, size_t align) {
    if (align < 0x10000) align = 0x10000;
    uint64_t sz = (size + 0xffff) & ~0xffffull;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    for (int tries = 0; tries < 64; tries++) {
        uint64_t at = title_place(sz, align);
        if (!at) break;
        void *r = VirtualAlloc((void *)at, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (r) { title_taken(at, sz); return r; }
        title_blocked(at);
    }
    void *r = VirtualAlloc(NULL, sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!r) hlog("memory: graphics XMemAlloc of %llu bytes FAILED (%lu)", (unsigned long long)size, GetLastError());
    return r;
}
void tm_title_free(void *p) {
    std::lock_guard<std::recursive_mutex> g(g_lock);
    title_freed((uint64_t)p);
    VirtualFree(p, 0, MEM_RELEASE);
}

// a whole graphics reservation released piece by piece (when it cannot go back to one placeholder): views unmapped,
// private allocations and placeholders released; a view Windows will not unmap yet stays behind (g_stuck)
static bool release_pieces(uint64_t gb, uint64_t gs) {
    bool ok = true;
    for (uint64_t p = gb; p < gb + gs;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery((void *)p, &mi, sizeof mi)) return false;
        uint64_t ab = (uint64_t)mi.AllocationBase, re = (uint64_t)mi.BaseAddress + mi.RegionSize;
        if (mi.State == MEM_FREE || ab < gb) { p = re; continue; }
        uint64_t end = alloc_end(ab);
        if (end <= p) end = re;
        if (mi.Type == MEM_MAPPED) {
            if (!unmap_view(ab, false, 0)) {
                g_stuck[ab] = end - ab;
                title_taken(ab, end - ab);
                hlog("memory: the view at %llx (%llu KiB) stays mapped for now: a buffer of the graphics engine is still placed there; "
                     "the rest of the reservation at %llx is released", (unsigned long long)ab, (unsigned long long)((end - ab) >> 10), (unsigned long long)gb);
            }
        } else {
            g_priv.erase(ab);
            if (!VirtualFree((void *)ab, 0, MEM_RELEASE)) {
                hlog("memory: releasing %llx (part of the reservation at %llx) failed (%lu)", (unsigned long long)ab, (unsigned long long)gb, GetLastError());
                ok = false;
            }
        }
        p = end;
    }
    return ok;
}

static BOOL WINAPI tm_VirtualFree(LPVOID addr, SIZE_T size, DWORD type) {
    void *ra = __builtin_return_address(0);
    std::lock_guard<std::recursive_mutex> g(g_lock);
    stuck_retry();
    uint64_t a = (uint64_t)addr, gb = 0, gs = 0;
    if (type & MEM_RELEASE) title_freed(a);
    BOOL r;
    if (in_gfx(a, &gb, &gs) && p_va2) {
        if ((type & MEM_RELEASE) && a == gb && (size == 0 || size >= gs)) {
            // the whole reservation: everything back to placeholders, coalesced, released (else piece by piece)
            r = make_placeholder(gb, gb + gs, 0) && VirtualFree((void *)gb, 0, MEM_RELEASE);
            if (!r) r = release_pieces(gb, gs);
            if (r) g_gfx.erase(gb);
        } else {
            // part of it: decommit what is private (mapped pages stay until unmapped)
            uint64_t e = a + (size ? size : 0x10000);
            r = TRUE;
            bool done = in_priv(a, e - a) && VirtualFree((void *)a, e - a, MEM_DECOMMIT);   // (see in_priv)
            for (uint64_t p = a; p < e && !done;) {
                MEMORY_BASIC_INFORMATION mi;
                VirtualQuery((void *)p, &mi, sizeof mi);
                uint64_t re = (uint64_t)mi.BaseAddress + mi.RegionSize;
                if (re > e) re = e;
                if (mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE) r &= VirtualFree((void *)p, re - p, MEM_DECOMMIT);
                p = re;
            }
        }
    } else {
        DWORD t = type & (MEM_DECOMMIT | MEM_RELEASE);
        if ((t & MEM_RELEASE) && size) {
            MEMORY_BASIC_INFORMATION mi;
            VirtualQuery(addr, &mi, sizeof mi);
            if ((uint64_t)mi.AllocationBase == a) r = VirtualFree(addr, 0, MEM_RELEASE);
            else r = VirtualFree(addr, size, MEM_DECOMMIT);
        } else {
            r = VirtualFree(addr, size, t);
        }
    }
    if (!r && log_ok()) hlog("memory: VirtualFree(%p, %llx, %#lx) FAILED (error %lu) from %s", addr, (unsigned long long)size, type, GetLastError(), caller(ra).c_str());
    return r;
}

static BOOL WINAPI tm_VirtualProtect(LPVOID addr, SIZE_T size, DWORD protect, PDWORD old) {
    DWORD o = 0;
    bool gfx;
    { std::lock_guard<std::recursive_mutex> g(g_lock); gfx = in_gfx((uint64_t)addr); }
    BOOL r = VirtualProtect(addr, size, gfx ? gfx_protect(protect) : win_protect(protect), &o);
    if (old) *old = o;
    if (!r && log_ok()) hlog("memory: VirtualProtect(%p, %llx, %#lx) FAILED (error %lu)", addr, (unsigned long long)size, protect, GetLastError());
    return r;
}

// ---------------------------------------------------------------------------------------------------------------
// physical pages
#define PHYS_BYTES (16ull << 30)
#define UNITS (PHYS_BYTES >> 16)
#define CHUNK_SHIFT 30
#define NCHUNKS (PHYS_BYTES >> CHUNK_SHIFT)
#define PAGE4M_FLAG 0x8000000000000000ull       // our 4 MiB page numbers: first unit | this
static HANDLE g_section;
static uint8_t *g_chunk[NCHUNKS];                    // a view of each 1 GiB chunk (to commit and clear units)
static std::vector<uint64_t> g_used(UNITS / 64), g_committed(UNITS / 64), g_dirty(UNITS / 64);
static uint64_t g_hint, g_in_use, g_peak;
#define BIT(v, i) (((v)[(i) >> 6] >> ((i) & 63)) & 1)
#define SETB(v, i) ((v)[(i) >> 6] |= 1ull << ((i) & 63))
#define CLRB(v, i) ((v)[(i) >> 6] &= ~(1ull << ((i) & 63)))

static bool phys_init() {
    if (g_section) return true;
    g_section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE, (DWORD)(PHYS_BYTES >> 32), (DWORD)PHYS_BYTES, NULL);
    if (!g_section) { hlog("memory: the physical memory section (%llu MiB) failed (%lu)", PHYS_BYTES >> 20, GetLastError()); return false; }
    hlog("memory: physical memory: %llu MiB section of 64 KiB pages", PHYS_BYTES >> 20);
    return true;
}
// units [u, u + n): committed in the section and zeroed if they were used before
static bool units_ready(uint64_t u, uint64_t n) {
    for (uint64_t i = u; i < u + n; i++) {
        uint64_t c = i >> (CHUNK_SHIFT - 16);
        if (!g_chunk[c]) {
            g_chunk[c] = (uint8_t *)MapViewOfFile(g_section, FILE_MAP_WRITE, (DWORD)((c << CHUNK_SHIFT) >> 32), (DWORD)(c << CHUNK_SHIFT), (SIZE_T)1 << CHUNK_SHIFT);
            if (!g_chunk[c]) { hlog("memory: mapping physical chunk %llu failed (%lu)", (unsigned long long)c, GetLastError()); return false; }
        }
        uint8_t *p = g_chunk[c] + ((i & ((1ull << (CHUNK_SHIFT - 16)) - 1)) << 16);
        if (!BIT(g_committed, i)) {
            if (!VirtualAlloc(p, 0x10000, MEM_COMMIT, PAGE_READWRITE)) { hlog("memory: committing physical unit %llu failed (%lu)", (unsigned long long)i, GetLastError()); return false; }
            SETB(g_committed, i);
        } else if (BIT(g_dirty, i)) {
            memset(p, 0, 0x10000);
        }
        CLRB(g_dirty, i);
    }
    return true;
}
// n free units: a contiguous run when there is one (from the hint), else any free units
static bool take_units(uint64_t n, std::vector<uint64_t> &out, uint64_t align = 1) {
    for (int pass = 0; pass < 2; pass++) {
        uint64_t start = pass ? 0 : g_hint;
        for (uint64_t u = (start + align - 1) / align * align; u + n <= UNITS; u += align) {
            uint64_t k = 0;
            while (k < n && !BIT(g_used, u + k)) k++;
            if (k == n) {
                for (uint64_t i = 0; i < n; i++) { SETB(g_used, u + i); out.push_back(u + i); }
                g_hint = u + n;
                return true;
            }
            if (align == 1) u += k;                 // skip past the used unit
        }
    }
    if (align != 1) return false;
    for (uint64_t u = 0; u < UNITS && out.size() < n; u++) if (!BIT(g_used, u)) { SETB(g_used, u); out.push_back(u); }
    if (out.size() < n) { for (uint64_t u : out) CLRB(g_used, u); out.clear(); return false; }
    return true;
}

// AllocateTitlePhysicalPages(process, type, &count, pages)
static BOOL WINAPI tm_AllocateTitlePhysicalPages(HANDLE, ULONG type, ULONG_PTR *count, ULONG_PTR *pages) {
    void *ra = __builtin_return_address(0);
    std::lock_guard<std::recursive_mutex> g(g_lock);
    if (!count || !pages || !phys_init()) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    uint64_t n = *count;
    bool big = (type & XMEM_4MB_PAGES) != 0;
    if (!big && !(type & XMEM_LARGE_PAGES)) hlog("memory: AllocateTitlePhysicalPages with 4 KiB pages (type %#lx): given 64 KiB units", type);
    std::vector<uint64_t> units;
    bool ok;
    if (big) {
        ok = true;
        for (uint64_t i = 0; i < n && ok; i++) {
            std::vector<uint64_t> u;
            ok = take_units(64, u, 64);
            if (ok) { pages[i] = u[0] | PAGE4M_FLAG; units.insert(units.end(), u.begin(), u.end()); }
        }
    } else {
        ok = take_units(n, units);
        if (ok) for (uint64_t i = 0; i < n; i++) pages[i] = units[i];
    }
    if (!ok) {
        for (uint64_t u : units) CLRB(g_used, u);
        *count = 0;
        hlog("memory: AllocateTitlePhysicalPages(type %#lx, %llu pages) FAILED: out of physical memory (%llu MiB in use) from %s", type,
             (unsigned long long)n, (unsigned long long)(g_in_use >> 4), caller(ra).c_str());
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return FALSE;
    }
    g_in_use += units.size();
    if (g_in_use > g_peak) g_peak = g_in_use;
    static volatile LONG k;
    if (InterlockedIncrement(&k) <= 20) hlog("memory: AllocateTitlePhysicalPages(type %#lx, %llu pages) -> units %llu.. (%llu MiB in use) from %s", type,
                                             (unsigned long long)n, (unsigned long long)(units.empty() ? 0 : units[0]),
                                             (unsigned long long)(g_in_use >> 4), caller(ra).c_str());
    return TRUE;
}
static BOOL WINAPI tm_FreeTitlePhysicalPages(HANDLE, ULONG_PTR count, ULONG_PTR *pages) {
    std::lock_guard<std::recursive_mutex> g(g_lock);
    if (!pages) return FALSE;
    for (ULONG_PTR i = 0; i < count; i++) {
        uint64_t p = pages[i], n = (p & PAGE4M_FLAG) ? 64 : 1, u = p & ~PAGE4M_FLAG;
        for (uint64_t k = u; k < u + n && k < UNITS; k++) {
            if (BIT(g_used, k)) { CLRB(g_used, k); SETB(g_dirty, k); g_in_use--; }
        }
    }
    return TRUE;
}
// MapTitlePhysicalPages(va, count, type, protect, pages): pages NULL unmaps
static PVOID WINAPI tm_MapTitlePhysicalPages(PVOID va, ULONG_PTR count, ULONG type, ULONG protect, ULONG_PTR *pages) {
    void *ra = __builtin_return_address(0);
    load_apis();
    std::lock_guard<std::recursive_mutex> g(g_lock);
    stuck_retry();
    uint64_t psz = (type & XMEM_4MB_PAGES) ? 0x400000ull : (type & XMEM_LARGE_PAGES) ? 0x10000ull : 0x1000ull;
    uint64_t a = (uint64_t)va, span = psz * count;
    static volatile LONG k;
    bool log = InterlockedIncrement(&k) <= 30;
    if (psz == 0x1000 || !in_gfx(a) || !p_va2) {
        hlog("memory: MapTitlePhysicalPages(%p, %llu pages of %llu KiB, type %#lx) outside a graphics reservation or with 4 KiB pages: "
             "private memory there instead (from %s)", va, (unsigned long long)count, (unsigned long long)(psz >> 10), type, caller(ra).c_str());
        if (!pages) return VirtualFree(va, span, MEM_DECOMMIT) ? va : NULL;
        return VirtualAlloc(va, span, MEM_COMMIT, gfx_protect(protect));
    }
    if (!make_placeholder(a, a + span)) {
        hlog("memory: MapTitlePhysicalPages(%p, %llu pages) FAILED: the range could not be made a placeholder (from %s)", va, (unsigned long long)count, caller(ra).c_str());
        SetLastError(ERROR_INVALID_ADDRESS);
        return NULL;
    }
    if (!pages) {
        if (log) hlog("memory: MapTitlePhysicalPages(%p, %llu pages of %llu KiB) unmapped (from %s)", va, (unsigned long long)count, (unsigned long long)(psz >> 10), caller(ra).c_str());
        return va;
    }
    // the units, in address order; runs of consecutive units become one view each
    std::vector<uint64_t> units;
    for (ULONG_PTR i = 0; i < count; i++) {
        uint64_t p = pages[i], u = p & ~PAGE4M_FLAG, n = psz >> 16;
        if (u + n > UNITS) { hlog("memory: MapTitlePhysicalPages: page %#llx is not one of ours", (unsigned long long)p); SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
        for (uint64_t j = 0; j < n; j++) units.push_back(u + j);
    }
    DWORD prot = gfx_protect(protect);
    uint64_t views = 0;
    for (size_t i = 0; i < units.size();) {
        size_t j = i + 1;
        while (j < units.size() && units[j] == units[j - 1] + 1) j++;
        uint64_t at = a + (i << 16), n = j - i;
        if (!units_ready(units[i], n)) return NULL;
        if (at + (n << 16) < a + span && !VirtualFree((void *)at, n << 16, MEM_RELEASE | PH_PRESERVE)) {
            hlog("memory: splitting the placeholder at %llx failed (%lu)", (unsigned long long)at, GetLastError());
            return NULL;
        }
        void *v = p_mv3(g_section, GetCurrentProcess(), (void *)at, units[i] << 16, n << 16, PH_REPLACE, prot, NULL, 0);
        if (!v) {
            hlog("memory: mapping %llu units at %llx failed (%lu)", (unsigned long long)n, (unsigned long long)at, GetLastError());
            return NULL;
        }
        views++;
        i = j;
    }
    if (log) hlog("memory: MapTitlePhysicalPages(%p, %llu pages of %llu KiB, type %#lx, protect %#lx) -> %llu view(s) from %s", va,
                  (unsigned long long)count, (unsigned long long)(psz >> 10), type, protect, (unsigned long long)views, caller(ra).c_str());
    return va;
}

// ---------------------------------------------------------------------------------------------------------------
// ESRAM: the console's 32 MiB of fast graphics memory, one section here; D3DMapEsramMemory(flags, va, count, pages)
// maps its pages (flags 1: 64 KiB pages, 2: 4 MiB pages; page n = the section's bytes at n * page size) as views at
// va, inside a graphics reservation; no page list unmaps
#define ESRAM_BYTES (32ull << 20)
static HANDLE g_esram;
HRESULT WINAPI tm_D3DMapEsramMemory(UINT flags, void *va, UINT count, const UINT *pages) {
    void *ra = __builtin_return_address(0);
    load_apis();
    uint64_t psz = flags == 1 ? 0x10000ull : flags == 2 ? 0x400000ull : 0;
    uint64_t a = (uint64_t)va, span = psz * count;
    if (!psz || !count || count > ESRAM_BYTES / psz || (a & (psz - 1))) return E_INVALIDARG;
    if (pages) for (UINT i = 0; i < count; i++) if (pages[i] >= ESRAM_BYTES / psz) return E_INVALIDARG;
    std::lock_guard<std::recursive_mutex> g(g_lock);
    if (!g_esram) {
        g_esram = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, (DWORD)ESRAM_BYTES, NULL);
        if (!g_esram) { hlog("memory: the ESRAM section failed (%lu)", GetLastError()); return E_OUTOFMEMORY; }
        hlog("memory: ESRAM: a %llu MiB section", ESRAM_BYTES >> 20);
    }
    static volatile LONG k;
    bool log = InterlockedIncrement(&k) <= 12;
    if (!in_gfx(a) || !p_va2) {
        if (log) hlog("memory: D3DMapEsramMemory(%p, %u pages) outside a graphics reservation: private memory there (from %s)", va, count, caller(ra).c_str());
        if (!pages) return VirtualFree(va, span, MEM_DECOMMIT) ? S_OK : E_FAIL;
        return VirtualAlloc(va, span, MEM_COMMIT, PAGE_READWRITE) ? S_OK : E_OUTOFMEMORY;
    }
    if (!make_placeholder(a, a + span)) return E_FAIL;
    if (!pages) {
        if (log) hlog("memory: D3DMapEsramMemory(%p, %u pages of %llu KiB) unmapped (from %s)", va, count, (unsigned long long)(psz >> 10), caller(ra).c_str());
        return S_OK;
    }
    uint64_t views = 0;
    for (UINT i = 0; i < count;) {
        UINT j = i + 1;
        while (j < count && pages[j] == pages[j - 1] + 1) j++;
        uint64_t at = a + i * psz, n = (uint64_t)(j - i) * psz;
        if (at + n < a + span && !VirtualFree((void *)at, n, MEM_RELEASE | PH_PRESERVE)) {
            hlog("memory: splitting the placeholder at %llx for ESRAM failed (%lu)", (unsigned long long)at, GetLastError());
            return E_FAIL;
        }
        if (!p_mv3(g_esram, GetCurrentProcess(), (void *)at, (uint64_t)pages[i] * psz, n, PH_REPLACE, PAGE_READWRITE, NULL, 0)) {
            hlog("memory: mapping ESRAM at %llx failed (%lu)", (unsigned long long)at, GetLastError());
            return E_FAIL;
        }
        views++;
        i = j;
    }
    if (log) hlog("memory: D3DMapEsramMemory(%p, %u pages of %llu KiB, first page %u) -> %llu view(s) from %s", va, count, (unsigned long long)(psz >> 10),
                  pages[0], (unsigned long long)views, caller(ra).c_str());
    return S_OK;
}

void *title_memory_override(const char *name) {
    static const struct { const char *name; void *fn; } t[] = {
        {"VirtualAlloc", (void *)tm_VirtualAlloc},
        {"VirtualFree", (void *)tm_VirtualFree},
        {"VirtualProtect", (void *)tm_VirtualProtect},
        {"AllocateTitlePhysicalPages", (void *)tm_AllocateTitlePhysicalPages},
        {"FreeTitlePhysicalPages", (void *)tm_FreeTitlePhysicalPages},
        {"MapTitlePhysicalPages", (void *)tm_MapTitlePhysicalPages},
    };
    for (auto &e : t) if (!strcmp(e.name, name)) return e.fn;
    return NULL;
}
