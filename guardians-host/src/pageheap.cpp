// pageheap.cpp - a diagnostic allocator for the game images (GUARDIANS_PAGEHEAP=1): every block of the CRT's malloc
// family and of HeapAlloc ends right at a no-access page, so a write past a block faults at the writing instruction
// (the crash log names it); freed blocks become no-access (a use after free faults too). Costs at least 8 KiB of
// address space and 4 KiB of memory per block: for finding heap corruption, not for play.
#include "host.h"
#include <unordered_map>
#include <mutex>

struct Block { uint8_t *base; size_t pages; size_t size; HANDLE heap; };
static std::unordered_map<uint64_t, Block> g_blocks;     // user pointer -> block
static std::mutex g_lock;
static volatile LONG64 g_count, g_bytes;

// GUARDIANS_PAGEHEAP: 1 = blocks end at a no-access page (16-byte aligned), 2 = blocks start right after a
// no-access page (catches writes before a block), 3 = like 1 with 8-byte alignment (smaller gap after the block)
static int g_mode = -1;
bool pageheap_on() {
    if (g_mode < 0) {
        wchar_t v[8];
        g_mode = GetEnvironmentVariableW(L"GUARDIANS_PAGEHEAP", v, 8) ? (v[0] - L'0') : 0;
        if (g_mode < 0 || g_mode > 3) g_mode = 0;
        if (g_mode) hlog("pageheap: ON, mode %d (%s)", g_mode, g_mode == 2 ? "no-access page before each block" : "no-access page after each block");
    }
    return g_mode > 0;
}
static void *ph_alloc(size_t size, size_t align, HANDLE heap, bool zero) {
    (void)zero;                                             // VirtualAlloc memory is zero
    if (align < 16) align = g_mode == 3 ? 8 : 16;
    size_t need = size ? size : 1;
    size_t pages = (need + align + 4095) / 4096 + 1;
    uint8_t *base = (uint8_t *)VirtualAlloc(NULL, pages * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!base) return NULL;
    DWORD old;
    uint8_t *p;
    if (g_mode == 2) {
        VirtualProtect(base, 4096, PAGE_NOACCESS, &old);
        p = base + 4096;
    } else {
        uint8_t *guard = base + (pages - 1) * 4096;
        VirtualProtect(guard, 4096, PAGE_NOACCESS, &old);
        p = (uint8_t *)(((uintptr_t)guard - need) & ~(uintptr_t)(align - 1));
    }
    std::lock_guard<std::mutex> g(g_lock);
    g_blocks[(uint64_t)p] = {base, pages, size, heap};
    InterlockedIncrement64(&g_count);
    InterlockedAdd64(&g_bytes, (LONG64)size);
    return p;
}
static bool ph_find(void *p, Block *b) {
    std::lock_guard<std::mutex> g(g_lock);
    auto it = g_blocks.find((uint64_t)p);
    if (it == g_blocks.end()) return false;
    *b = it->second;
    return true;
}
static void ph_free(void *p) {
    Block b;
    {
        std::lock_guard<std::mutex> g(g_lock);
        auto it = g_blocks.find((uint64_t)p);
        if (it == g_blocks.end()) return;
        b = it->second;
        g_blocks.erase(it);
    }
    DWORD old;
    VirtualProtect(b.base, b.pages * 4096, PAGE_NOACCESS, &old);  // kept reserved: a later use faults
    InterlockedAdd64(&g_bytes, -(LONG64)b.size);
}

// ---- the CRT (ucrtbase): blocks we did not make (made before, or by others) go to the real functions
typedef void *(__cdecl *malloc_t)(size_t);
typedef void (__cdecl *free_t)(void *);
typedef void *(__cdecl *realloc_t)(void *, size_t);
typedef size_t (__cdecl *msize_t)(void *);
static HMODULE ucrt() { static HMODULE h = LoadLibraryExW(L"ucrtbase.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32); return h; }
#define REAL(T, name) static T real = (T)(void *)GetProcAddress(ucrt(), name)
static void *__cdecl ph_malloc(size_t n) { return ph_alloc(n, 16, NULL, false); }
static void *__cdecl ph_calloc(size_t c, size_t n) { return ph_alloc(c * n, 16, NULL, true); }
static void __cdecl ph_crt_free(void *p) {
    if (!p) return;
    Block b;
    if (ph_find(p, &b)) { ph_free(p); return; }
    REAL(free_t, "free");
    real(p);
}
static void *__cdecl ph_realloc(void *p, size_t n) {
    if (!p) return ph_malloc(n);
    Block b;
    if (!ph_find(p, &b)) {
        static msize_t real_msize = (msize_t)(void *)GetProcAddress(ucrt(), "_msize");
        static free_t real_free = (free_t)(void *)GetProcAddress(ucrt(), "free");
        size_t old = real_msize(p);
        void *q = ph_malloc(n);
        if (q) memcpy(q, p, old < n ? old : n);
        real_free(p);
        return q;
    }
    if (!n) { ph_free(p); return NULL; }
    void *q = ph_alloc(n, 16, NULL, false);
    if (q) memcpy(q, p, b.size < n ? b.size : n);
    ph_free(p);
    return q;
}
static void *__cdecl ph_recalloc(void *p, size_t c, size_t n) {
    size_t old = 0;
    Block b;
    if (p && ph_find(p, &b)) old = b.size;
    void *q = ph_realloc(p, c * n);
    if (q && c * n > old) memset((uint8_t *)q + old, 0, c * n - old);
    return q;
}
static size_t __cdecl ph_msize(void *p) {
    Block b;
    if (ph_find(p, &b)) return b.size;
    REAL(msize_t, "_msize");
    return real(p);
}
static void *__cdecl ph_aligned_malloc(size_t n, size_t a) { return ph_alloc(n, a, NULL, false); }
static void __cdecl ph_aligned_free(void *p) {
    if (!p) return;
    Block b;
    if (ph_find(p, &b)) { ph_free(p); return; }
    REAL(free_t, "_aligned_free");
    real(p);
}
static void *__cdecl ph_aligned_realloc(void *p, size_t n, size_t a) {
    if (!p) return ph_alloc(n, a, NULL, false);
    Block b;
    if (!ph_find(p, &b)) {
        typedef void *(__cdecl *ar_t)(void *, size_t, size_t);
        REAL(ar_t, "_aligned_realloc");
        return real(p, n, a);
    }
    void *q = ph_alloc(n, a, NULL, false);
    if (q) memcpy(q, p, b.size < n ? b.size : n);
    ph_free(p);
    return q;
}
static size_t __cdecl ph_aligned_msize(void *p, size_t a, size_t o) {
    Block b;
    if (ph_find(p, &b)) return b.size;
    typedef size_t (__cdecl *am_t)(void *, size_t, size_t);
    REAL(am_t, "_aligned_msize");
    return real(p, a, o);
}

// ---- kernelx heaps
static LPVOID WINAPI ph_HeapAlloc(HANDLE h, DWORD flags, SIZE_T n) { return ph_alloc(n, 16, h, (flags & HEAP_ZERO_MEMORY) != 0); }
static BOOL WINAPI ph_HeapFree(HANDLE h, DWORD flags, LPVOID p) {
    if (!p) return TRUE;
    Block b;
    if (ph_find(p, &b)) { ph_free(p); return TRUE; }
    return HeapFree(h, flags, p);
}
static LPVOID WINAPI ph_HeapReAlloc(HANDLE h, DWORD flags, LPVOID p, SIZE_T n) {
    Block b;
    if (!ph_find(p, &b)) {
        SIZE_T old = HeapSize(h, 0, p);
        if (old == (SIZE_T)-1) return HeapReAlloc(h, flags, p, n);
        if (flags & HEAP_REALLOC_IN_PLACE_ONLY) return HeapReAlloc(h, flags, p, n);
        void *q = ph_alloc(n, 16, h, false);
        if (q) { memcpy(q, p, old < n ? old : n); HeapFree(h, 0, p); }
        return q;
    }
    if (flags & HEAP_REALLOC_IN_PLACE_ONLY) return n <= b.size ? p : NULL;
    void *q = ph_alloc(n, 16, h, false);
    if (q) memcpy(q, p, b.size < n ? b.size : n);
    ph_free(p);
    return q;
}
static SIZE_T WINAPI ph_HeapSize(HANDLE h, DWORD flags, LPCVOID p) {
    Block b;
    if (ph_find((void *)p, &b)) return b.size;
    return HeapSize(h, flags, p);
}
static BOOL WINAPI ph_HeapValidate(HANDLE h, DWORD flags, LPCVOID p) {
    Block b;
    if (p && ph_find((void *)p, &b)) return TRUE;
    return HeapValidate(h, flags, p);
}

void *pageheap_override(const std::string &m, const char *name) {
    if (!pageheap_on() || !name) return NULL;
    static const struct { const char *mod, *name; void *fn; } t[] = {
        {"ucrtbase.dll", "malloc", (void *)ph_malloc},
        {"ucrtbase.dll", "calloc", (void *)ph_calloc},
        {"ucrtbase.dll", "free", (void *)ph_crt_free},
        {"ucrtbase.dll", "realloc", (void *)ph_realloc},
        {"ucrtbase.dll", "_recalloc", (void *)ph_recalloc},
        {"ucrtbase.dll", "_msize", (void *)ph_msize},
        {"ucrtbase.dll", "_malloc_base", (void *)ph_malloc},
        {"ucrtbase.dll", "_calloc_base", (void *)ph_calloc},
        {"ucrtbase.dll", "_free_base", (void *)ph_crt_free},
        {"ucrtbase.dll", "_realloc_base", (void *)ph_realloc},
        {"ucrtbase.dll", "_msize_base", (void *)ph_msize},
        {"ucrtbase.dll", "_aligned_malloc", (void *)ph_aligned_malloc},
        {"ucrtbase.dll", "_aligned_free", (void *)ph_aligned_free},
        {"ucrtbase.dll", "_aligned_realloc", (void *)ph_aligned_realloc},
        {"ucrtbase.dll", "_aligned_msize", (void *)ph_aligned_msize},
        {"kernelx.dll", "HeapAlloc", (void *)ph_HeapAlloc},
        {"kernelx.dll", "HeapFree", (void *)ph_HeapFree},
        {"kernelx.dll", "HeapReAlloc", (void *)ph_HeapReAlloc},
        {"kernelx.dll", "HeapSize", (void *)ph_HeapSize},
        {"kernelx.dll", "HeapValidate", (void *)ph_HeapValidate},
    };
    for (auto &e : t) if (!_stricmp(e.mod, m.c_str()) && !strcmp(e.name, name)) return e.fn;
    return NULL;
}
